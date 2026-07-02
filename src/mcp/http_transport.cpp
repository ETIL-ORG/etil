// Copyright (c) 2026 Mark Deazley. All rights reserved.
// SPDX-License-Identifier: BSD-3-Clause

#include "etil/mcp/http_transport.hpp"
#include "etil/mcp/json_rpc.hpp"
#include "etil/core/logging.hpp"
#include "etil/manifold/service.hpp"
#include "etil/manifold/subject.hpp"
#include "etil/manifold/sink.hpp"
#include "etil/manifold/route_spec.hpp"

#ifdef ETIL_JWT_ENABLED
#include "etil/mcp/auth_config.hpp"
#include "etil/mcp/jwt_auth.hpp"
#include "etil/mcp/oauth_provider.hpp"
#endif

#ifdef ETIL_MONGODB_ENABLED
#include "etil/aaa/user_store.hpp"
#include "etil/aaa/audit_log.hpp"
#endif

#include <httplib.h>
#include <nlohmann/json.hpp>

namespace etil::mcp {

// Thread-local notification buffer — one per request thread.
// Thread-local pointer to the active chunked response sink.
// When non-null on the calling thread, send() writes SSE events directly to
// the sink for real-time streaming. Under Manifold's ThreadDispatcher
// (default since v2.8.3), sinks fire on a worker thread where active_sink
// is always null — those calls fall through to pending_notifications_,
// which the request thread drains after channels_->flush_for_tests().
namespace {
thread_local httplib::DataSink* active_sink = nullptr;

auto& log() {
    static auto logger = etil::core::logging::get("etil.http");
    return logger;
}

// Length-independent constant-time string comparison. Folds the length
// difference into the accumulator so neither the compared bytes nor the
// lengths leak via early exit (S12).
bool constant_time_equals(const std::string& a, const std::string& b) {
    unsigned char diff = static_cast<unsigned char>(a.size() ^ b.size());
    const size_t n = a.size();
    for (size_t i = 0; i < n; ++i) {
        // Index b modulo its length to keep every iteration doing identical
        // work even when the sizes differ; the size mismatch above already
        // forces a non-zero diff, so a false positive is impossible.
        unsigned char bc = b.empty() ? 0
            : static_cast<unsigned char>(b[i % b.size()]);
        diff |= static_cast<unsigned char>(a[i]) ^ bc;
    }
    return diff == 0;
}
}

HttpTransport::HttpTransport(HttpTransportConfig config)
    : config_(std::move(config))
    , server_(std::make_unique<httplib::Server>()) {
    // Bound the accepted request body independent of any upstream proxy so
    // a direct client on :8080 can't exhaust memory with a huge body (S11).
    if (config_.max_payload_bytes > 0) {
        server_->set_payload_max_length(config_.max_payload_bytes);
    }
}

HttpTransport::~HttpTransport() {
    shutdown();
}

/// Maximum pending notifications per request before dropping.
static constexpr size_t MAX_PENDING_NOTIFICATIONS = 1000;

void HttpTransport::send(const nlohmann::json& message) {
    if (active_sink) {
        // Streaming mode: write SSE event directly to the response sink.
        // Only effective on the request thread (active_sink is thread_local);
        // sinks running on a Manifold worker thread always take the
        // buffered path below.
        std::string event = "data: " + message.dump() + "\n\n";
        active_sink->write(event.c_str(), event.size());
    } else {
        // Fallback: buffer for batch response (non-streaming callers and
        // worker-thread sinks). Cap to prevent unbounded memory growth
        // from notification floods.
        std::lock_guard<std::mutex> lk(pending_notifications_mutex_);
        if (pending_notifications_.size() < MAX_PENDING_NOTIFICATIONS) {
            pending_notifications_.push_back(message);
        }
    }
}

void HttpTransport::clear_pending_notifications() {
    std::lock_guard<std::mutex> lk(pending_notifications_mutex_);
    pending_notifications_.clear();
}

std::vector<nlohmann::json> HttpTransport::drain_pending_notifications() {
    std::lock_guard<std::mutex> lk(pending_notifications_mutex_);
    std::vector<nlohmann::json> result;
    result.swap(pending_notifications_);
    return result;
}

void HttpTransport::finalize_sse_response(
    httplib::DataSink& sink,
    const std::optional<nlohmann::json>& response) {
    // Wait for Manifold's ThreadDispatcher (default since v2.8.3) to deliver
    // every publish enqueued during request handling. Without this, sinks
    // running on the worker thread (mcp_sse_out_sink, etc.) may still be
    // mid-flight when we close the response, dropping notifications.
    // Legacy single-session handler has no channels — skip the flush.
    if (session_callbacks_.channels) {
        session_callbacks_.channels->flush_for_tests();
    }

    // Drain notifications buffered by worker-thread sinks. The buffer is
    // shared (since v2.10.1); pre-fix it was thread_local and silently
    // lost everything fired across threads.
    auto pending = drain_pending_notifications();
    for (const auto& notif : pending) {
        std::string event = "data: " + notif.dump() + "\n\n";
        sink.write(event.c_str(), event.size());
    }

    if (response.has_value()) {
        std::string event = "data: " + response->dump() + "\n\n";
        sink.write(event.c_str(), event.size());
    }
    sink.done();
}

std::string HttpTransport::build_sse_body(
    const std::vector<nlohmann::json>& notifications,
    const nlohmann::json& response) {
    std::string body;
    for (const auto& notif : notifications) {
        body += "data: ";
        body += notif.dump();
        body += "\n\n";
    }
    body += "data: ";
    body += response.dump();
    body += "\n\n";
    return body;
}

void HttpTransport::run(MessageHandler handler) {
    handler_ = std::move(handler);
    setup_routes();

    log()->info("ETIL MCP server listening on {}:{}",
                config_.host, config_.port);

    server_->listen(config_.host, config_.port);
}

void HttpTransport::run(SessionMessageHandler handler, SessionCallbacks callbacks) {
    session_handler_ = std::move(handler);
    session_callbacks_ = std::move(callbacks);
    setup_session_routes();

    log()->info("ETIL MCP server listening on {}:{} (multi-session)",
                config_.host, config_.port);

    server_->listen(config_.host, config_.port);
}

void HttpTransport::shutdown() {
    if (server_) {
        server_->stop();
    }
}

// ---------------------------------------------------------------------------
// Legacy route setup (single-session, for STDIO compatibility)
// ---------------------------------------------------------------------------

void HttpTransport::setup_routes() {
    // POST /mcp — main JSON-RPC endpoint (legacy single-session)
    server_->Post("/mcp", [this](const httplib::Request& req, httplib::Response& res) {
        res.set_header("Access-Control-Allow-Origin", "*");
        res.set_header("Access-Control-Expose-Headers", "Mcp-Session-Id");

        if (!config_.allowed_origins.empty()) {
            auto origin = req.get_header_value("Origin");
            if (!origin.empty() && !validate_origin(origin)) {
                res.status = 403;
                res.set_content(R"({"error":"Forbidden: origin not allowed"})",
                                "application/json");
                return;
            }
        }

        if (!config_.api_key.empty()) {
            auto auth = req.get_header_value("Authorization");
            if (!validate_api_key(auth)) {
                res.status = 401;
                res.set_content(R"({"error":"Unauthorized: invalid or missing API key"})",
                                "application/json");
                return;
            }
        }

        nlohmann::json msg;
        try {
            msg = nlohmann::json::parse(req.body);
        } catch (const nlohmann::json::parse_error& e) {
            auto err = make_error(nullptr, JsonRpcError::ParseError,
                                  std::string("Parse error: ") + e.what());
            res.status = 200;
            res.set_content(err.dump(), "application/json");
            return;
        }

        bool is_notification = msg.is_object() && !msg.contains("id");

        if (is_notification) {
            // Notifications: run handler synchronously, return 202
            clear_pending_notifications();
            dispatch(msg);
            res.status = 202;
        } else {
            // Requests: stream SSE events via chunked content provider
            res.set_header("Cache-Control", "no-cache");
            res.set_header("X-Accel-Buffering", "no");

            nlohmann::json msg_copy = std::move(msg);

            res.set_chunked_content_provider(
                "text/event-stream",
                [this, msg_copy = std::move(msg_copy)]
                (size_t /*offset*/, httplib::DataSink &sink) -> bool {
                    active_sink = &sink;
                    clear_pending_notifications();
                    auto response = dispatch(msg_copy);
                    active_sink = nullptr;
                    finalize_sse_response(sink, response);
                    return true;
                }
            );
        }
    });

    // GET /mcp — SSE endpoint (not yet implemented)
    server_->Get("/mcp", [](const httplib::Request& /*req*/, httplib::Response& res) {
        res.status = 405;
        res.set_header("Allow", "POST, DELETE");
        res.set_content(R"({"error":"Method Not Allowed: SSE not yet supported"})",
                        "application/json");
    });

    // OPTIONS /mcp — CORS preflight
    server_->Options("/mcp", [](const httplib::Request& /*req*/, httplib::Response& res) {
        res.set_header("Access-Control-Allow-Origin", "*");
        res.set_header("Access-Control-Allow-Methods", "POST, GET, DELETE, OPTIONS");
        res.set_header("Access-Control-Allow-Headers",
                        "Content-Type, Authorization, Mcp-Session-Id, Accept");
        res.set_header("Access-Control-Max-Age", "86400");
        res.status = 204;
    });
}

// ---------------------------------------------------------------------------
// Multi-session route setup
// ---------------------------------------------------------------------------

void HttpTransport::setup_session_routes() {
    // POST /mcp — main JSON-RPC endpoint (multi-session)
    server_->Post("/mcp", [this](const httplib::Request& req, httplib::Response& res) {
        res.set_header("Access-Control-Allow-Origin", "*");
        res.set_header("Access-Control-Expose-Headers", "Mcp-Session-Id");

        // Origin validation
        if (!config_.allowed_origins.empty()) {
            auto origin = req.get_header_value("Origin");
            if (!origin.empty() && !validate_origin(origin)) {
                res.status = 403;
                res.set_content(R"({"error":"Forbidden: origin not allowed"})",
                                "application/json");
                return;
            }
        }

        // Dual-mode authentication: JWT preferred, API key fallback
        auto auth_header = req.get_header_value("Authorization");
        std::string jwt_user_id;
        std::string jwt_role;
        std::string jwt_email;
        bool authenticated = false;

#ifdef ETIL_JWT_ENABLED
        // Try JWT first
        if (!authenticated && config_.jwt_auth) {
            if (try_jwt_auth(auth_header, jwt_user_id, jwt_role, jwt_email)) {
                authenticated = true;
            }
        }
#endif

        // Fall back to API key
        if (!authenticated) {
            if (!config_.api_key.empty()) {
                if (validate_api_key(auth_header)) {
                    authenticated = true;
                } else {
                    res.status = 401;
                    res.set_content(R"({"error":"Unauthorized: invalid or missing credentials"})",
                                    "application/json");
                    return;
                }
            } else {
                // No auth configured — allow all
                authenticated = true;
            }
        }

        // Parse JSON body
        nlohmann::json msg;
        try {
            msg = nlohmann::json::parse(req.body);
        } catch (const nlohmann::json::parse_error& e) {
            auto err = make_error(nullptr, JsonRpcError::ParseError,
                                  std::string("Parse error: ") + e.what());
            res.status = 200;
            res.set_content(err.dump(), "application/json");
            return;
        }

        bool is_initialize = msg.is_object() && msg.contains("method") &&
                             msg["method"].is_string() &&
                             msg["method"].get<std::string>() == "initialize";
        bool is_notification = msg.is_object() && !msg.contains("id");

        if (is_initialize) {
            // Create a new session via the server (pass JWT identity if present)
            std::string new_session = session_callbacks_.create_session(
                jwt_user_id, jwt_role, jwt_email);
            if (new_session.empty()) {
                res.status = 503;
                res.set_content(R"({"error":"Service Unavailable: max sessions reached"})",
                                "application/json");
                return;
            }

            // Stream SSE events via chunked content provider
            res.set_header("Mcp-Session-Id", new_session);
            res.set_header("Cache-Control", "no-cache");
            res.set_header("X-Accel-Buffering", "no");

            nlohmann::json msg_copy = std::move(msg);

            res.set_chunked_content_provider(
                "text/event-stream",
                [this, msg_copy = std::move(msg_copy),
                 new_session = std::move(new_session)]
                (size_t /*offset*/, httplib::DataSink &sink) -> bool {
                    active_sink = &sink;
                    clear_pending_notifications();
                    auto response = session_handler_(new_session, msg_copy);
                    active_sink = nullptr;
                    finalize_sse_response(sink, response);
                    return true;
                }
            );
            return;
        }

        // Non-initialize requests require a valid session ID
        auto client_session = req.get_header_value("Mcp-Session-Id");
        if (client_session.empty()) {
            res.status = 400;
            res.set_content(R"({"error":"Bad Request: missing Mcp-Session-Id header"})",
                            "application/json");
            return;
        }

        if (!session_callbacks_.has_session(client_session)) {
            res.status = 404;
            res.set_content(R"({"error":"Not Found: invalid session ID"})",
                            "application/json");
            return;
        }

        // Bind the addressed session to the authenticated identity (S1 IDOR
        // fix). Without this, any authenticated client could drive another
        // user's session by supplying its Mcp-Session-Id.
        if (session_callbacks_.session_owner_matches &&
            !session_callbacks_.session_owner_matches(client_session, jwt_user_id)) {
            res.status = 403;
            res.set_content(R"({"error":"Forbidden: session does not belong to caller"})",
                            "application/json");
            return;
        }

        if (is_notification) {
            // Notifications: run handler synchronously, return 202
            clear_pending_notifications();
            session_handler_(client_session, msg);
            res.status = 202;
        } else {
            // Requests: stream SSE events via chunked content provider
            res.set_header("Cache-Control", "no-cache");
            res.set_header("X-Accel-Buffering", "no");

            nlohmann::json msg_copy = std::move(msg);
            std::string session_copy = std::move(client_session);

            res.set_chunked_content_provider(
                "text/event-stream",
                [this, msg_copy = std::move(msg_copy),
                 session_copy = std::move(session_copy)]
                (size_t /*offset*/, httplib::DataSink &sink) -> bool {
                    active_sink = &sink;
                    clear_pending_notifications();
                    auto response = session_handler_(session_copy, msg_copy);
                    active_sink = nullptr;
                    finalize_sse_response(sink, response);
                    return true;
                }
            );
        }
    });

    // GET /mcp — §17 Phase B long-lived SSE stream. Client connects
    // with its Mcp-Session-Id and receives etil.mcp.out.notification.**
    // messages filtered by session as SSE events. Heartbeats every 15s
    // keep intermediaries from closing the connection. Stream exits
    // cleanly when the client disconnects (write fails).
    server_->Get("/mcp", [this](const httplib::Request& req, httplib::Response& res) {
        res.set_header("Access-Control-Allow-Origin", "*");

        // Auth + session-id checks. GET SSE is only useful after a
        // POST /mcp initialize has allocated a session. Uses the same
        // dual-mode (JWT or API-key) auth as POST so JWT-only deployments
        // are not left with an unauthenticated SSE subscribe (S2).
        std::string jwt_user_id;
        if (!authenticate_request(req.get_header_value("Authorization"), jwt_user_id)) {
            res.status = 401;
            res.set_content(
                R"({"error":"Unauthorized: invalid or missing credentials"})",
                "application/json");
            return;
        }
        auto client_session = req.get_header_value("Mcp-Session-Id");
        if (client_session.empty() ||
            !session_callbacks_.has_session(client_session)) {
            res.status = 400;
            res.set_content(
                R"({"error":"Missing or unknown Mcp-Session-Id"})",
                "application/json");
            return;
        }
        // Only the owning identity may subscribe to a session's SSE stream (S1).
        if (session_callbacks_.session_owner_matches &&
            !session_callbacks_.session_owner_matches(client_session, jwt_user_id)) {
            res.status = 403;
            res.set_content(
                R"({"error":"Forbidden: session does not belong to caller"})",
                "application/json");
            return;
        }

        // ChannelService must be wired for SSE streaming; if absent,
        // fall back to the legacy 405 so clients don't hang forever
        // against a server that can't actually publish.
        auto* channels = session_callbacks_.channels;
        if (!channels) {
            res.status = 405;
            res.set_header("Allow", "POST, DELETE");
            res.set_content(
                R"({"error":"GET /mcp SSE requires ChannelService wiring"})",
                "application/json");
            return;
        }

        res.set_header("Cache-Control", "no-cache");
        res.set_header("X-Accel-Buffering", "no");

        res.set_chunked_content_provider(
            "text/event-stream",
            [channels, session_id = client_session]
            (size_t /*offset*/, httplib::DataSink& sink) -> bool {
                // Install a per-connection subject route on
                // etil.mcp.out.notification.** filtered by session_id,
                // plus etil.mcp.out.log / .progress / .resource.updated
                // / .tools.list_changed for the richer MCP notification
                // set. The sink pushes messages onto the subject; the
                // loop below drains them and writes SSE events.
                auto subject = std::make_shared<etil::manifold::ChannelSubject>();
                etil::manifold::RouteSpec spec;
                spec.channel_pattern = "etil.mcp.out.**";
                spec.tag_filter["session_id"] = session_id;
                spec.sink = etil::manifold::make_subject_sink(subject);
                auto handle = channels->add_route(std::move(spec));

                // Poll cadence: 500ms means heartbeat roughly every
                // 15s (30 ticks) while giving us prompt detection of
                // client disconnect via sink.is_writable().
                int ticks_since_heartbeat = 0;
                const int kHeartbeatEvery = 30;  // ~15s at 500ms/tick
                while (true) {
                    etil::manifold::Message msg;
                    bool got = subject->pop_wait(msg, /*wait_ms=*/500);
                    if (!sink.is_writable()) break;
                    if (got) {
                        std::string payload;
                        if (msg.payload.type() == typeid(std::string)) {
                            try {
                                payload = std::any_cast<std::string>(msg.payload);
                            } catch (...) {}
                        }
                        // Send the JSON-RPC notification envelope
                        // synthesized from the channel + payload string.
                        // emit_notification-produced payloads are raw
                        // strings; wrap them for MCP clients.
                        nlohmann::json envelope = {
                            {"jsonrpc", "2.0"},
                            {"method", "notifications/message"},
                            {"params", {{"level", "info"}, {"data", payload}}}
                        };
                        std::string event = "data: " + envelope.dump() + "\n\n";
                        if (!sink.write(event.c_str(), event.size())) break;
                        ticks_since_heartbeat = 0;
                    } else if (++ticks_since_heartbeat >= kHeartbeatEvery) {
                        // Heartbeat comment — SSE-spec way to keep the
                        // connection open without a fake data event.
                        const char* hb = ": heartbeat\n\n";
                        if (!sink.write(hb, std::strlen(hb))) break;
                        ticks_since_heartbeat = 0;
                    }
                }
                channels->remove_route(handle);
                sink.done();
                return true;
            }
        );
    });

    // DELETE /mcp — terminate session
    server_->Delete("/mcp", [this](const httplib::Request& req, httplib::Response& res) {
        res.set_header("Access-Control-Allow-Origin", "*");

        // Same dual-mode auth as POST so JWT-only deployments can't have
        // sessions terminated by an unauthenticated DELETE (S2).
        std::string jwt_user_id;
        if (!authenticate_request(req.get_header_value("Authorization"), jwt_user_id)) {
            res.status = 401;
            res.set_content(R"({"error":"Unauthorized: invalid or missing credentials"})",
                            "application/json");
            return;
        }

        auto client_session = req.get_header_value("Mcp-Session-Id");
        if (client_session.empty() ||
            !session_callbacks_.has_session(client_session)) {
            res.status = 404;
            res.set_content(R"({"error":"Not Found: invalid session ID"})",
                            "application/json");
            return;
        }
        // Only the owning identity may terminate a session (S1).
        if (session_callbacks_.session_owner_matches &&
            !session_callbacks_.session_owner_matches(client_session, jwt_user_id)) {
            res.status = 403;
            res.set_content(R"({"error":"Forbidden: session does not belong to caller"})",
                            "application/json");
            return;
        }

        session_callbacks_.destroy_session(client_session);

        res.status = 200;
        res.set_content(R"({"status":"session terminated"})", "application/json");
    });

#ifdef ETIL_JWT_ENABLED
    if (config_.jwt_auth && config_.auth_config) {
        // POST /auth/device — initiate OAuth device flow.
        //
        // Request:  { "provider": "github" }
        // Response: { "device_code":"...", "user_code":"WDJB-MJHT",
        //             "verification_uri":"https://github.com/login/device",
        //             "expires_in":900, "interval":5 }
        server_->Post("/auth/device", [this](const httplib::Request& req,
                                              httplib::Response& res) {
            res.set_header("Access-Control-Allow-Origin", "*");

            nlohmann::json body;
            try {
                body = nlohmann::json::parse(req.body);
            } catch (...) {
                res.status = 400;
                res.set_content(R"({"error":"Invalid JSON"})",
                                "application/json");
                return;
            }

            if (!body.contains("provider") || !body["provider"].is_string()) {
                res.status = 400;
                res.set_content(
                    R"({"error":"Missing required field: provider"})",
                    "application/json");
                return;
            }

            std::string provider_name = body["provider"].get<std::string>();

            if (!config_.oauth_providers) {
                res.status = 400;
                res.set_content(
                    R"({"error":"No OAuth providers configured"})",
                    "application/json");
                return;
            }

            auto it = config_.oauth_providers->find(provider_name);
            if (it == config_.oauth_providers->end()) {
                res.status = 400;
                res.set_content(
                    R"({"error":"Unknown provider: )" + provider_name + "\"}",
                    "application/json");
                return;
            }

            auto device_resp = it->second->request_device_code();
            if (!device_resp) {
                res.status = 502;
                res.set_content(
                    R"({"error":"Provider unavailable"})",
                    "application/json");
                return;
            }

            nlohmann::json response = {
                {"device_code", device_resp->device_code},
                {"user_code", device_resp->user_code},
                {"verification_uri", device_resp->verification_uri},
                {"expires_in", device_resp->expires_in},
                {"interval", device_resp->interval}
            };
            res.set_content(response.dump(), "application/json");
        });

        // POST /auth/poll — poll device code status.
        //
        // Request:  { "provider": "github", "device_code": "..." }
        // Response (pending):  { "status": "pending" }
        // Response (granted):  { "token":"eyJ...", "role":"researcher",
        //                        "expires_in":86400 }
        // Response (error):    { "status":"expired_token", "error":"..." }
        server_->Post("/auth/poll", [this](const httplib::Request& req,
                                            httplib::Response& res) {
            res.set_header("Access-Control-Allow-Origin", "*");

            nlohmann::json body;
            try {
                body = nlohmann::json::parse(req.body);
            } catch (...) {
                res.status = 400;
                res.set_content(R"({"error":"Invalid JSON"})",
                                "application/json");
                return;
            }

            if (!body.contains("provider") || !body["provider"].is_string() ||
                !body.contains("device_code") ||
                !body["device_code"].is_string()) {
                res.status = 400;
                res.set_content(
                    R"({"error":"Missing required fields: provider, device_code"})",
                    "application/json");
                return;
            }

            std::string provider_name = body["provider"].get<std::string>();
            std::string device_code = body["device_code"].get<std::string>();

            if (!config_.oauth_providers) {
                res.status = 400;
                res.set_content(
                    R"({"error":"No OAuth providers configured"})",
                    "application/json");
                return;
            }

            auto it = config_.oauth_providers->find(provider_name);
            if (it == config_.oauth_providers->end()) {
                res.status = 400;
                res.set_content(
                    R"({"error":"Unknown provider: )" + provider_name + "\"}",
                    "application/json");
                return;
            }

            auto poll_result = it->second->poll_device_code(device_code);
            if (!poll_result) {
                res.status = 502;
                res.set_content(
                    R"({"error":"Provider unavailable"})",
                    "application/json");
                return;
            }

            switch (poll_result->status) {
            case PollResult::Status::Pending:
                res.set_content(R"({"status":"pending"})",
                                "application/json");
                return;

            case PollResult::Status::SlowDown: {
                nlohmann::json resp = {
                    {"status", "slow_down"},
                    {"interval", poll_result->interval}
                };
                res.set_content(resp.dump(), "application/json");
                return;
            }

            case PollResult::Status::ExpiredToken: {
                nlohmann::json resp = {
                    {"status", "expired_token"},
                    {"error", poll_result->error_description}
                };
                res.set_content(resp.dump(), "application/json");
                return;
            }

            case PollResult::Status::AccessDenied: {
                nlohmann::json resp = {
                    {"status", "access_denied"},
                    {"error", poll_result->error_description}
                };
                res.set_content(resp.dump(), "application/json");
                return;
            }

            case PollResult::Status::Error: {
                nlohmann::json resp = {
                    {"status", "error"},
                    {"error", poll_result->error_description}
                };
                res.status = 502;
                res.set_content(resp.dump(), "application/json");
                return;
            }

            case PollResult::Status::Granted:
                break;  // fall through to token minting
            }

            // Granted: validate via user info and mint ETIL JWT
            auto user_info = it->second->get_user_info(
                poll_result->access_token);
            if (!user_info) {
                res.status = 401;
                res.set_content(
                    R"({"error":"Failed to validate provider token"})",
                    "application/json");
                return;
            }

            std::string user_id =
                provider_name + ":" + user_info->provider_id;

#ifdef ETIL_MONGODB_ENABLED
            {
                auto default_role = config_.auth_config->role_for(user_id);
                etil::aaa::on_login_success(
                    config_.user_store, config_.audit_log,
                    user_info->email, user_id, default_role,
                    provider_name, "device_flow");
            }
#endif

            auto role = config_.auth_config->role_for(user_id);
            auto token = config_.jwt_auth->mint_token(
                user_id, user_info->email, role);

            nlohmann::json response = {
                {"token", token},
                {"role", role},
                {"expires_in", config_.auth_config->jwt_ttl_seconds}
            };
            res.set_content(response.dump(), "application/json");
        });

        // POST /auth/token — exchange a provider access token for ETIL JWT.
        //
        // Request:  { "provider": "github", "access_token": "gho_..." }
        // Response: { "token":"eyJ...", "role":"researcher",
        //             "expires_in":86400 }
        server_->Post("/auth/token", [this](const httplib::Request& req,
                                             httplib::Response& res) {
            res.set_header("Access-Control-Allow-Origin", "*");

            nlohmann::json body;
            try {
                body = nlohmann::json::parse(req.body);
            } catch (...) {
                res.status = 400;
                res.set_content(R"({"error":"Invalid JSON"})",
                                "application/json");
                return;
            }

            if (!body.contains("provider") ||
                !body["provider"].is_string() ||
                !body.contains("access_token") ||
                !body["access_token"].is_string()) {
                res.status = 400;
                res.set_content(
                    R"({"error":"Missing required fields: provider, access_token"})",
                    "application/json");
                return;
            }

            std::string provider_name = body["provider"].get<std::string>();
            std::string access_token =
                body["access_token"].get<std::string>();

            if (!config_.oauth_providers) {
                res.status = 400;
                res.set_content(
                    R"({"error":"No OAuth providers configured"})",
                    "application/json");
                return;
            }

            auto it = config_.oauth_providers->find(provider_name);
            if (it == config_.oauth_providers->end()) {
                res.status = 400;
                res.set_content(
                    R"({"error":"Unknown provider: )" + provider_name + "\"}",
                    "application/json");
                return;
            }

            auto user_info = it->second->get_user_info(access_token);
            if (!user_info) {
                res.status = 401;
                res.set_content(
                    R"({"error":"Invalid provider access token"})",
                    "application/json");
                return;
            }

            std::string user_id =
                provider_name + ":" + user_info->provider_id;

#ifdef ETIL_MONGODB_ENABLED
            {
                auto default_role = config_.auth_config->role_for(user_id);
                etil::aaa::on_login_success(
                    config_.user_store, config_.audit_log,
                    user_info->email, user_id, default_role,
                    provider_name, "token_exchange");
            }
#endif

            auto role = config_.auth_config->role_for(user_id);
            auto token = config_.jwt_auth->mint_token(
                user_id, user_info->email, role);

            nlohmann::json response = {
                {"token", token},
                {"role", role},
                {"expires_in", config_.auth_config->jwt_ttl_seconds}
            };
            res.set_content(response.dump(), "application/json");
        });

        // OPTIONS /auth/* — CORS preflight for all auth endpoints.
        auto auth_cors = [](const httplib::Request& /*req*/,
                            httplib::Response& res) {
            res.set_header("Access-Control-Allow-Origin", "*");
            res.set_header("Access-Control-Allow-Methods",
                           "POST, OPTIONS");
            res.set_header("Access-Control-Allow-Headers",
                           "Content-Type, Authorization");
            res.set_header("Access-Control-Max-Age", "86400");
            res.status = 204;
        };
        server_->Options("/auth/device", auth_cors);
        server_->Options("/auth/poll", auth_cors);
        server_->Options("/auth/token", auth_cors);
    }
#endif

    // OPTIONS /mcp — CORS preflight
    server_->Options("/mcp", [](const httplib::Request& /*req*/, httplib::Response& res) {
        res.set_header("Access-Control-Allow-Origin", "*");
        res.set_header("Access-Control-Allow-Methods", "POST, GET, DELETE, OPTIONS");
        res.set_header("Access-Control-Allow-Headers",
                        "Content-Type, Authorization, Mcp-Session-Id, Accept");
        res.set_header("Access-Control-Max-Age", "86400");
        res.status = 204;
    });
}

// ---------------------------------------------------------------------------
// Validation helpers
// ---------------------------------------------------------------------------

bool HttpTransport::validate_origin(const std::string& origin) const {
    if (config_.allowed_origins.empty()) {
        return true;
    }
    for (const auto& allowed : config_.allowed_origins) {
        if (origin == allowed) {
            return true;
        }
    }
    return false;
}

bool HttpTransport::validate_api_key(const std::string& auth_header) const {
    if (config_.api_key.empty()) {
        return true;
    }
    const std::string prefix = "Bearer ";
    if (auth_header.size() <= prefix.size()) {
        return false;
    }
    if (auth_header.substr(0, prefix.size()) != prefix) {
        return false;
    }
    // Constant-time comparison to avoid a byte-by-byte timing side channel
    // that would let an attacker recover the API key (S12).
    return constant_time_equals(auth_header.substr(prefix.size()),
                                config_.api_key);
}

std::optional<nlohmann::json> HttpTransport::dispatch(const nlohmann::json& msg) {
    try {
        return handler_(msg);
    } catch (const std::exception& e) {
        log()->error("MCP handler exception: {}", e.what());
        return make_error(nullptr, JsonRpcError::InternalError,
                          std::string("Server error: ") + e.what());
    } catch (...) {
        log()->error("MCP handler unknown exception");
        return make_error(nullptr, JsonRpcError::InternalError,
                          "Unknown internal server error");
    }
}

#ifdef ETIL_JWT_ENABLED
bool HttpTransport::try_jwt_auth(const std::string& auth_header,
                                  std::string& out_user_id,
                                  std::string& out_role,
                                  std::string& out_email) const {
    if (!config_.jwt_auth) return false;

    const std::string prefix = "Bearer ";
    if (auth_header.size() <= prefix.size()) return false;
    if (auth_header.substr(0, prefix.size()) != prefix) return false;

    auto token = auth_header.substr(prefix.size());
    auto claims = config_.jwt_auth->validate_token(token);
    if (!claims) return false;

    out_user_id = claims->sub;
    out_role = claims->role;
    out_email = claims->email;
    return true;
}
#endif

bool HttpTransport::authenticate_request(const std::string& auth_header,
                                         std::string& out_user_id) const {
    out_user_id.clear();

#ifdef ETIL_JWT_ENABLED
    if (config_.jwt_auth) {
        std::string role, email;
        if (try_jwt_auth(auth_header, out_user_id, role, email)) {
            return true;
        }
    }
#endif

    if (!config_.api_key.empty()) {
        return validate_api_key(auth_header);
    }

    // No credential configured — allow all (anonymous, empty user_id).
    // Matches the POST /mcp fallback so the three verbs behave identically.
    return true;
}

} // namespace etil::mcp
