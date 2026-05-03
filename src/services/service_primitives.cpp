// Copyright (c) 2026 Mark Deazley. All rights reserved.
// SPDX-License-Identifier: BSD-3-Clause

#include "etil/services/service_primitives.hpp"

#include "etil/core/dictionary.hpp"
#include "etil/core/execution_context.hpp"
#include "etil/core/heap_map.hpp"
#include "etil/core/heap_object.hpp"
#include "etil/core/heap_string.hpp"
#include "etil/core/interpreter.hpp"
#include "etil/core/json_primitives.hpp"
#include "etil/core/logging.hpp"
#include "etil/core/pipeline_wait.hpp"
#include "etil/core/value_helpers.hpp"
#include "etil/core/word_impl.hpp"
#include "etil/manifold/channel_name.hpp"
#include "etil/manifold/message.hpp"
#include "etil/manifold/service.hpp"
#include "etil/manifold/sink.hpp"
#include "etil/manifold/subject.hpp"
#include "etil/mcp/role_permissions.hpp"
#include "etil/services/service_manager.hpp"

#include <atomic>
#include <chrono>
#include <memory>
#include <nlohmann/json.hpp>
#include <typeindex>

namespace etil::services {

namespace {

// services_enabled gate. Standalone (perms == nullptr) is permitted.
// On denial: actionable error per feedback_actionable_errors.md naming
// the role-config field the user must change.
bool require_services_enabled(etil::core::ExecutionContext& ctx,
                              const char* word_name) {
    auto* perms = ctx.permissions();
    if (!perms) return true;  // standalone
    if (perms->services_enabled) return true;
    ctx.err() << "Error: " << word_name
              << ": services disabled (role.services_enabled=false)\n"
                 "  Fix: set role flag  services_enabled: true  in roles.json\n";
    return false;
}

ServiceManager* require_manager(etil::core::ExecutionContext& ctx,
                                const char* word_name) {
    auto* mgr = ctx.services();
    if (!mgr) {
        ctx.err() << "Error: " << word_name
                  << ": no service manager attached to this context\n"
                     "  Fix: this is a server bug — services should be wired by the MCP layer\n";
    }
    return mgr;
}

} // namespace

// <evaluate> ( source-str -- )
// Compile source against the services-bundle's Dictionary.
bool prim_svc_evaluate(etil::core::ExecutionContext& ctx) {
    auto* hs = etil::core::pop_string(ctx);
    if (!hs) {
        ctx.err() << "Error: <evaluate> requires a string\n";
        return false;
    }

    // Permission gate (after pop so we can release on denial).
    if (!require_services_enabled(ctx, "<evaluate>")) {
        hs->release();
        return false;
    }

    // Tainted-input gate matches `evaluate` semantics — services run
    // with the registrant's permissions in Phase 4+, so an untrusted
    // string compiled here would persist into the shared dict.
    auto* perms = ctx.permissions();
    if (perms && hs->is_tainted() && !perms->evaluate_tainted) {
        ctx.err() << "Error: <evaluate> on tainted input not permitted\n"
                     "  Fix: set role flag  evaluate_tainted: true  in roles.json\n";
        hs->release();
        return false;
    }

    auto* mgr = require_manager(ctx, "<evaluate>");
    if (!mgr) { hs->release(); return false; }

    std::string code(hs->view());
    hs->release();

    // Track call depth so a recursive <evaluate> chain is bounded.
    if (!ctx.enter_call()) {
        ctx.err() << "Error: <evaluate>: maximum call depth exceeded\n";
        return false;
    }

    // Compile against the services-bundle's Interpreter. Definitions
    // land in the shared services-dictionary; anything left on the
    // stack is left on the bundle's stack (Phase 3 limitation — Phase 4
    // will introduce a stack bridge if needed).
    //
    // bundle_mutex serializes this compile with the drain thread's
    // handler invocation (Phase 4) so the single Interpreter is never
    // touched concurrently. Brief contention; <evaluate> is rare
    // relative to <call>.
    bool ok;
    {
        std::lock_guard<std::mutex> blk(mgr->bundle_mutex());
        ok = mgr->interp().evaluate_string(code);
    }

    ctx.exit_call();
    return ok;
}

// <'> ( word-name-str -- xt true | false )
// Look up word-name in the services-bundle's Dictionary. Conventional
// Boolean-flag-at-TOS conditional return (matches s' at primitives.cpp).
// On success: push xt then true. On miss: push false (no xt).
bool prim_svc_tick(etil::core::ExecutionContext& ctx) {
    auto* hs = etil::core::pop_string(ctx);
    if (!hs) {
        ctx.err() << "Error: <'> requires a string word-name\n";
        return false;
    }

    if (!require_services_enabled(ctx, "<'>")) {
        hs->release();
        return false;
    }

    auto* mgr = require_manager(ctx, "<'>");
    if (!mgr) { hs->release(); return false; }

    std::string name(hs->view());
    hs->release();

    auto result = mgr->dict().lookup(name);
    if (!result) {
        ctx.data_stack().push(etil::core::Value(false));
        return true;
    }
    auto* impl = result->get();
    impl->add_ref();
    ctx.data_stack().push(etil::core::Value::from_xt(impl));
    ctx.data_stack().push(etil::core::Value(true));
    return true;
}

// --- Phase 5 prims: <register> / <unregister> / <call> / <reply> ---------

namespace {

auto& svc_log() {
    static auto logger = etil::core::logging::get("etil.services");
    return logger;
}

// Process-global counter for synthesizing request IDs. Combined with
// the caller's session_id and a millisecond timestamp it's unique
// enough for v1; Phase 6+ may switch to a UUID library if needed.
std::atomic<uint64_t> g_next_request_id{1};

std::string mint_request_id(const std::string& caller_session_id) {
    auto seq = g_next_request_id.fetch_add(1, std::memory_order_relaxed);
    auto ms  = std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch()).count();
    std::string sid = caller_session_id.empty() ? "anon" : caller_session_id;
    // Sanitize the session_id for inclusion in a channel name (only
    // dot is special in Manifold patterns; replace with '-').
    for (auto& c : sid) if (c == '.') c = '-';
    return sid + "-" + std::to_string(ms) + "-" + std::to_string(seq);
}

// services_call_grants pattern matcher. Mirrors the channel grant
// procedure in src/manifold/rbac.cpp (most-specific match wins; an
// explicit Deny on the most-specific match blocks the call). Returns
// true when the call is allowed; on denial writes an actionable
// diagnostic and returns false.
bool require_services_call_grant(etil::core::ExecutionContext& ctx,
                                 const char* word_name,
                                 const std::string& service_name) {
    auto* perms = ctx.permissions();
    if (!perms) return true;  // standalone

    if (!perms->services_enabled) {
        ctx.err() << "Error: " << word_name
                  << ": services disabled (role.services_enabled=false)\n"
                     "  Fix: set role flag  services_enabled: true  in roles.json\n";
        return false;
    }

    // Walk grants, pick the longest matching pattern. ServiceGrant uses
    // the same `*` (one segment) / `**` (any depth) semantics as
    // ChannelGrant — channel_matches handles both.
    const etil::mcp::ServiceGrant* best = nullptr;
    size_t best_specificity = 0;
    for (const auto& g : perms->services_call_grants) {
        if (etil::manifold::channel_matches(g.pattern, service_name)) {
            // "Specificity" = pattern length minus wildcard chars; same
            // shape as the ChannelGrant ranking.
            size_t score = g.pattern.size();
            for (char c : g.pattern) if (c == '*') --score;
            if (!best || score > best_specificity) {
                best = &g;
                best_specificity = score;
            }
        }
    }

    if (!best) {
        ctx.err() << "Error: " << word_name
                  << ": no services_call_grants entry matches '"
                  << service_name << "'\n"
                     "  Fix: add to your role in roles.json:\n"
                     "         {\"pattern\": \"" << service_name
                  << "\", \"effect\": \"allow\"}\n";
        return false;
    }

    if (best->effect == etil::mcp::ServiceGrant::Effect::Deny) {
        ctx.err() << "Error: " << word_name
                  << ": services_call_grants explicit deny on '"
                  << service_name << "' (pattern '" << best->pattern << "')\n"
                     "  Fix: remove the deny entry, or call a service\n"
                     "       that doesn't match this pattern.\n";
        return false;
    }
    return true;
}

} // namespace

// <register> ( name-str xt -- handle )
// Register handler-xt as the implementation of `name`. Captures the
// caller's session_id + permissions snapshot. Returns the integer
// handle on success; pushes nothing on failure (returns false).
bool prim_svc_register(etil::core::ExecutionContext& ctx) {
    auto xt_opt = ctx.data_stack().pop();
    if (!xt_opt) return false;
    if (xt_opt->type != etil::core::Value::Type::Xt || !xt_opt->as_ptr) {
        ctx.err() << "Error: <register>: TOS must be an xt\n";
        ctx.data_stack().push(*xt_opt);
        return false;
    }

    auto* hs = etil::core::pop_string(ctx);
    if (!hs) {
        ctx.err() << "Error: <register>: name (string) must be below xt on stack\n";
        ctx.data_stack().push(*xt_opt);
        return false;
    }

    auto* perms = ctx.permissions();
    if (perms) {
        if (!perms->services_enabled) {
            ctx.err() << "Error: <register>: services disabled (role.services_enabled=false)\n"
                         "  Fix: set role flag  services_enabled: true  in roles.json\n";
            hs->release();
            xt_opt->release();
            return false;
        }
        if (!perms->services_register) {
            ctx.err() << "Error: <register>: registration not permitted (role.services_register=false)\n"
                         "  Fix: set role flag  services_register: true  in roles.json\n";
            hs->release();
            xt_opt->release();
            return false;
        }
    }

    auto* mgr = require_manager(ctx, "<register>");
    if (!mgr) { hs->release(); xt_opt->release(); return false; }

    std::string name(hs->view());
    hs->release();

    auto* xt = xt_opt->as_xt_impl();
    auto handle = mgr->register_handler(name, xt,
                                        ctx.session_id(), perms);
    // register_handler internally add_ref'd the xt; release our pop ref.
    xt_opt->release();

    if (handle == 0) {
        ctx.err() << "Error: <register>: '" << name
                  << "' is already registered (or name was empty)\n"
                     "  Fix: <unregister> the existing handle first, or pick a unique name.\n";
        return false;
    }

    ctx.data_stack().push(etil::core::Value(static_cast<int64_t>(handle)));
    return true;
}

// <unregister> ( handle -- )
// Owner-or-admin enforcement on top of services_enabled.
bool prim_svc_unregister(etil::core::ExecutionContext& ctx) {
    auto opt = ctx.data_stack().pop();
    if (!opt) return false;
    if (opt->type != etil::core::Value::Type::Integer) {
        ctx.err() << "Error: <unregister>: handle must be an integer\n";
        ctx.data_stack().push(*opt);
        return false;
    }
    auto handle = static_cast<etil::services::ServiceHandle>(opt->as_int);

    if (!require_services_enabled(ctx, "<unregister>")) return false;

    auto* mgr = require_manager(ctx, "<unregister>");
    if (!mgr) return false;

    // Owner-or-admin check (when permissions are attached). Look up
    // the entry by name via the handle → name index, then compare
    // owner_session_id to the caller's. A null perms means standalone
    // and no enforcement is needed.
    auto* perms = ctx.permissions();
    if (perms && !perms->services_admin) {
        // Find the name for this handle by scanning service_names() —
        // small N, simpler than exposing a handle-to-name accessor.
        std::string match_name;
        for (const auto& n : mgr->service_names()) {
            etil::services::ServiceManager::EntryStats st{};
            if (mgr->stats_for(n, st) && st.handle == handle) {
                match_name = n;
                break;
            }
        }
        if (match_name.empty()) {
            ctx.err() << "Error: <unregister>: handle " << handle
                      << " not found\n";
            return false;
        }
        etil::services::ServiceManager::EntryStats st{};
        mgr->stats_for(match_name, st);
        if (st.owner_session_id != ctx.session_id()) {
            ctx.err() << "Error: <unregister>: only the registrant ('"
                      << st.owner_session_id
                      << "') or a session with services_admin may unregister '"
                      << match_name << "'\n"
                         "  Fix: have the registrant unregister, or set\n"
                         "       services_admin: true on this role.\n";
            return false;
        }
    }

    if (!mgr->unregister_handler(handle)) {
        ctx.err() << "Error: <unregister>: unknown handle " << handle << "\n";
        return false;
    }
    return true;
}

// <call> ( name-str args-map -- result-map )
// Synchronous round-trip via Manifold. Subscribes to a per-call reply
// channel, publishes the request, drains one reply with the
// pipeline-wait-timeout deadline. Always pushes a result-map (an
// "error" key indicates failure paths like timeout).
bool prim_svc_call(etil::core::ExecutionContext& ctx) {
    auto* args_map = etil::core::pop_map(ctx);
    if (!args_map) {
        ctx.err() << "Error: <call>: TOS must be a map (args)\n";
        return false;
    }
    auto* hs = etil::core::pop_string(ctx);
    if (!hs) {
        ctx.err() << "Error: <call>: service name (string) must be below args-map\n";
        ctx.data_stack().push(etil::core::Value::from(args_map));
        return false;
    }

    std::string name(hs->view());
    hs->release();

    if (!require_services_call_grant(ctx, "<call>", name)) {
        args_map->release();
        return false;
    }

    auto* svc = ctx.channels();
    if (!svc) {
        ctx.err() << "Error: <call>: no channel service available on this context\n";
        args_map->release();
        return false;
    }

    std::string request_id = mint_request_id(ctx.session_id());
    std::string reply_channel = "etil.service." + name + ".reply." + request_id;
    std::string req_channel   = "etil.service." + name + ".req";

    // Subscribe to reply BEFORE publishing the request — otherwise a
    // very fast handler could publish-and-drop before the route is in.
    auto reply_subject = std::make_shared<etil::manifold::ChannelSubject>();
    etil::manifold::RouteSpec reply_spec;
    reply_spec.channel_pattern = reply_channel;
    reply_spec.sink = etil::manifold::make_subject_sink(reply_subject);
    reply_spec.delivery_mode = etil::manifold::DeliveryMode::Inline;
    // Tag the reply route as Session-owned so Phase 2's RouteOwnership
    // cleanup tears it down if the caller's session ends mid-call.
    reply_spec.owner.kind = etil::manifold::RouteOwner::Session;
    reply_spec.owner.session_id = ctx.session_id();
    auto reply_handle = svc->add_route(std::move(reply_spec), nullptr);
    if (!reply_handle.valid()) {
        ctx.err() << "Error: <call>: failed to install reply subscription on '"
                  << reply_channel << "'\n";
        args_map->release();
        return false;
    }
    reply_subject->set_cleanup(svc->weak_from_this(), reply_handle);

    // Build + publish the request. Payload is JSON-serialized args.
    nlohmann::json args_json = etil::core::heap_map_to_json(*args_map);
    args_map->release();

    etil::manifold::Message req_msg;
    req_msg.channel = req_channel;
    req_msg.payload = args_json.dump();
    req_msg.payload_type = std::type_index(typeid(std::string));
    req_msg.tags["service-request-id"]    = request_id;
    req_msg.tags["service-reply-channel"] = reply_channel;
    req_msg.tags["service-caller-session"]= ctx.session_id();
    // Propagate inbound call_chain (set by an outer <call> invocation)
    // so the manager can detect a service-to-service cycle. Read from
    // the current request when this <call> is itself running inside a
    // handler.
    if (auto* outer = etil::services::ServiceManager::current_request()) {
        std::string chain;
        for (const auto& [n, s] : outer->call_chain) {
            if (!chain.empty()) chain.push_back(';');
            chain += n + "@" + s;
        }
        if (!chain.empty()) chain.push_back(';');
        chain += outer->service_name + "@" + outer->caller_session_id;
        req_msg.tags["service-call-chain"] = std::move(chain);
    }

    // Publish with principal=nullptr: the etil.service.** channel
    // namespace is owned by the manager and access is gated TIL-side
    // by services_enabled + services_call_grants (already enforced
    // above). Bypassing channel RBAC here means the caller doesn't
    // also need channels_enabled / a per-channel grant on every
    // etil.service.<n>.req name.
    auto outcome = svc->publish(std::move(req_msg), /*principal=*/nullptr);
    if (!outcome.accepted) {
        // Reply route auto-removes when reply_subject goes out of scope.
        nlohmann::json err_obj = {
            {"error", "publish-rejected"},
            {"service", name},
            {"request-id", request_id},
        };
        auto* err_map = etil::core::json_to_heap_map(err_obj);
        ctx.data_stack().push(etil::core::Value::from(err_map));
        return true;
    }

    // Drain one reply with the wall-clock deadline. The timeout knob
    // is process-global and was added in v2.15.4 specifically so that
    // synchronous Manifold round-trips are bounded.
    auto deadline = etil::core::compute_pipeline_deadline();
    bool got = false;
    etil::manifold::Message reply;
    while (true) {
        if (std::chrono::steady_clock::now() >= deadline) break;
        if (reply_subject->pop_wait(reply, /*wait_ms=*/50)) { got = true; break; }
        if (reply_subject->is_closed()) break;
    }

    nlohmann::json result_json;
    if (got) {
        try {
            const auto* str_payload =
                std::any_cast<std::string>(&reply.payload);
            if (!str_payload) {
                result_json = {
                    {"error", "reply-payload-type-mismatch"},
                    {"service", name},
                    {"request-id", request_id},
                };
            } else {
                result_json = nlohmann::json::parse(*str_payload);
                if (!result_json.is_object()) {
                    nlohmann::json wrapped = {
                        {"value", result_json},
                    };
                    result_json = std::move(wrapped);
                }
            }
        } catch (const nlohmann::json::parse_error& e) {
            result_json = {
                {"error", "reply-json-parse"},
                {"service", name},
                {"request-id", request_id},
                {"detail", e.what()},
            };
        }
    } else {
        result_json = {
            {"error", "timeout"},
            {"service", name},
            {"request-id", request_id},
        };
    }

    auto* result_map = etil::core::json_to_heap_map(result_json);
    ctx.data_stack().push(etil::core::Value::from(result_map));
    return true;
}

// <reply> ( request-id-str result-map -- )
// Called from inside a handler. Publishes result-map (JSON-serialized)
// onto the current request's reply_channel. v1 ignores request-id but
// warns if non-empty and doesn't match.
bool prim_svc_reply(etil::core::ExecutionContext& ctx) {
    auto* result_map = etil::core::pop_map(ctx);
    if (!result_map) {
        ctx.err() << "Error: <reply>: TOS must be a result map\n";
        return false;
    }
    auto* hs = etil::core::pop_string(ctx);
    if (!hs) {
        ctx.err() << "Error: <reply>: request-id (string) must be below result-map\n";
        ctx.data_stack().push(etil::core::Value::from(result_map));
        return false;
    }

    if (!require_services_enabled(ctx, "<reply>")) {
        hs->release();
        result_map->release();
        return false;
    }

    auto* req = etil::services::ServiceManager::current_request();
    if (!req) {
        ctx.err() << "Error: <reply>: not in a service handler context\n"
                     "  Fix: <reply> is only valid inside a handler invoked via <call>.\n";
        hs->release();
        result_map->release();
        return false;
    }

    std::string supplied_id(hs->view());
    hs->release();
    if (!supplied_id.empty() && supplied_id != req->request_id) {
        if (svc_log()) {
            svc_log()->warn(
                "<reply>: request-id mismatch (supplied='{}' current='{}'); "
                "v1 ignores the supplied id and replies to the current request",
                supplied_id, req->request_id);
        }
    }

    if (req->reply_channel.empty()) {
        ctx.err() << "Error: <reply>: current request has no reply channel\n";
        result_map->release();
        return false;
    }

    auto* svc = ctx.channels();
    if (!svc) {
        ctx.err() << "Error: <reply>: no channel service available\n";
        result_map->release();
        return false;
    }

    nlohmann::json result_json = etil::core::heap_map_to_json(*result_map);
    result_map->release();

    etil::manifold::Message m;
    m.channel = req->reply_channel;
    m.payload = result_json.dump();
    m.payload_type = std::type_index(typeid(std::string));
    m.tags["service-request-id"] = req->request_id;
    m.tags["service-name"]       = req->service_name;
    // Same rationale as <call>: manager-owned channel namespace,
    // gated TIL-side by services_enabled.
    auto outcome = svc->publish(std::move(m), /*principal=*/nullptr);
    if (!outcome.accepted) {
        if (svc_log()) {
            svc_log()->warn("<reply>: publish rejected on '{}' (cycle={} ttl={} rbac={})",
                            req->reply_channel,
                            outcome.cycle_blocked, outcome.ttl_exhausted,
                            outcome.denied_by_rbac);
        }
        return false;
    }
    return true;
}

} // namespace etil::services
