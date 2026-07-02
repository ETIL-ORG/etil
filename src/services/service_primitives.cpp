// Copyright (c) 2026 Mark Deazley. All rights reserved.
// SPDX-License-Identifier: BSD-3-Clause

#include "etil/services/service_primitives.hpp"

#include "etil/core/dictionary.hpp"
#include "etil/core/execution_context.hpp"
#include "etil/core/heap_array.hpp"
#include "etil/core/heap_map.hpp"
#include "etil/core/heap_object.hpp"
#include "etil/core/heap_observable.hpp"
#include "etil/core/heap_string.hpp"
#include "etil/core/interpreter.hpp"
#include "etil/core/json_primitives.hpp"
#include "etil/core/logging.hpp"
#include "etil/core/pipeline_wait.hpp"
#include "etil/core/secure_random.hpp"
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

// services_register gate — for the words that read/write the shared
// cross-session services dictionary (<evaluate>, <'>). Without it, a
// session holding only services_enabled could define/redefine words in
// the process-wide dict visible to every other session's handlers, or
// extract any word's xt (N2). Standalone (null perms) is permitted.
bool require_services_register(etil::core::ExecutionContext& ctx,
                               const char* word_name) {
    auto* perms = ctx.permissions();
    if (!perms) return true;  // standalone
    if (!perms->services_enabled) {
        ctx.err() << "Error: " << word_name
                  << ": services disabled (role.services_enabled=false)\n"
                     "  Fix: set role flag  services_enabled: true  in roles.json\n";
        return false;
    }
    if (!perms->services_register) {
        ctx.err() << "Error: " << word_name
                  << ": modifying the shared services dictionary requires "
                     "role.services_register=true\n"
                     "  Fix: set role flag  services_register: true  in roles.json\n";
        return false;
    }
    return true;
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

    // Permission gate (after pop so we can release on denial). <evaluate>
    // writes into the shared cross-session dictionary, so it needs
    // services_register — not merely services_enabled (N2).
    if (!require_services_register(ctx, "<evaluate>")) {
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
        std::lock_guard<std::recursive_mutex> blk(mgr->bundle_mutex());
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

    // <'> extracts an xt from the shared services dictionary; treat it as
    // part of the registration surface and require services_register (N2).
    if (!require_services_register(ctx, "<'>")) {
        hs->release();
        return false;
    }

    auto* mgr = require_manager(ctx, "<'>");
    if (!mgr) { hs->release(); return false; }

    std::string name(hs->view());
    hs->release();

    // Hold bundle_mutex across the lookup + add_ref (SM6). The shared
    // services dictionary is mutated under this same lock by <evaluate>
    // and by drain-thread handlers that define words; an unlocked read
    // could observe a torn map mid-insert/rehash and add_ref a bogus
    // WordImpl*.
    etil::core::WordImpl* impl = nullptr;
    {
        std::lock_guard<std::recursive_mutex> blk(mgr->bundle_mutex());
        auto result = mgr->dict().lookup(name);
        if (!result) {
            ctx.data_stack().push(etil::core::Value(false));
            return true;
        }
        impl = result->get();
        impl->add_ref();
    }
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

std::string mint_request_id(const std::string& caller_session_id) {
    // The request id is embedded in the per-call reply channel name. Make
    // it unguessable (128 CSPRNG bits) so a session cannot predict another
    // call's reply channel to intercept or forge a reply (SM10). A short
    // sanitized session prefix is kept for log/debug readability only.
    std::string sid = caller_session_id.empty() ? "anon" : caller_session_id;
    // Sanitize the session_id for inclusion in a channel name (only
    // dot is special in Manifold patterns; replace with '-').
    for (auto& c : sid) if (c == '.') c = '-';
    return sid + "-" + etil::core::secure_random_hex(16);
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
            const bool more_specific = !best || score > best_specificity;
            // Deny wins ties at equal specificity, matching channel RBAC
            // (rbac.cpp), so an explicit deny can't be bypassed purely by
            // ordering it after an equally-specific allow in the config (N1).
            const bool deny_breaks_tie =
                best && score == best_specificity &&
                g.effect == etil::mcp::ServiceGrant::Effect::Deny &&
                best->effect != etil::mcp::ServiceGrant::Effect::Deny;
            if (more_specific || deny_breaks_tie) {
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
        ctx.err() << "Error: <register>: could not register '" << name << "'\n"
                     "  Cause: the name is already registered, is invalid\n"
                     "         (allowed: lowercase [a-z0-9._-], no wildcards,\n"
                     "         no 'req'/'reply'/'system'/'etil' segments), or\n"
                     "         the global service cap was reached.\n"
                     "  Fix: <unregister> the existing handle, or pick a valid unique name.\n";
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

namespace {

// Shared call setup: pops + validates args/name, runs RBAC, installs
// the per-call reply subscription, publishes the request. Consumes
// args_map (releases it). Returns a populated CallSetup; `error_json`
// is empty on success, otherwise carries the error map the caller
// should push.
struct CallSetup {
    std::shared_ptr<etil::manifold::ChannelSubject> reply_subject;
    std::string request_id;
    std::string reply_channel;
    nlohmann::json error_json;  // empty when accepted
    bool ok() const { return error_json.empty(); }
};

/// dispatch_mode: how the request reaches the handler.
///   Inline — sync `<call>`: dispatch on the caller's thread via
///            ServiceManager::dispatch_inline. Reply lands in
///            reply_subject before this function returns. Avoids the
///            cv handoff to the drain thread (Phase 7 fast path).
///   ViaWildcard — async `<call-async>`: publish the request onto
///            etil.service.<n>.req so the manager's drain thread
///            picks it up and runs the handler off-thread.
enum class DispatchMode { Inline, ViaWildcard };

CallSetup make_call_setup(etil::core::ExecutionContext& ctx,
                          const char* word_name,
                          const std::string& name,
                          etil::core::HeapMap* args_map,
                          DispatchMode mode) {
    CallSetup setup;

    auto* svc = ctx.channels();
    auto* mgr = ctx.services();
    if (!svc || !mgr) {
        ctx.err() << "Error: " << word_name
                  << ": no channel service or service manager attached\n";
        args_map->release();
        return setup;
    }

    setup.request_id = mint_request_id(ctx.session_id());
    setup.reply_channel = "etil.service." + name + ".reply." + setup.request_id;
    std::string req_channel = "etil.service." + name + ".req";

    // Subscribe to reply BEFORE dispatching the request — otherwise a
    // very fast handler could publish-and-drop before the route is in.
    setup.reply_subject = std::make_shared<etil::manifold::ChannelSubject>();
    etil::manifold::RouteSpec reply_spec;
    reply_spec.channel_pattern = setup.reply_channel;
    reply_spec.sink = etil::manifold::make_subject_sink(setup.reply_subject);
    reply_spec.delivery_mode = etil::manifold::DeliveryMode::Inline;
    // Session-owned so Phase 2's RouteOwnership cleanup tears it down
    // if the caller's session ends mid-call.
    reply_spec.owner.kind = etil::manifold::RouteOwner::Session;
    reply_spec.owner.session_id = ctx.session_id();
    auto reply_handle = svc->add_route(std::move(reply_spec), nullptr);
    if (!reply_handle.valid()) {
        ctx.err() << "Error: " << word_name
                  << ": failed to install reply subscription on '"
                  << setup.reply_channel << "'\n";
        args_map->release();
        setup.reply_subject.reset();
        return setup;
    }
    setup.reply_subject->set_cleanup(svc->weak_from_this(), reply_handle);

    // Build the request message. Payload is JSON-serialized args.
    nlohmann::json args_json = etil::core::heap_map_to_json(*args_map);
    args_map->release();

    etil::manifold::Message req_msg;
    req_msg.channel = std::move(req_channel);
    req_msg.payload = args_json.dump();
    req_msg.payload_type = std::type_index(typeid(std::string));
    req_msg.tags["service-request-id"]     = setup.request_id;
    req_msg.tags["service-reply-channel"]  = setup.reply_channel;
    req_msg.tags["service-caller-session"] = ctx.session_id();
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

    if (mode == DispatchMode::Inline) {
        // Run the handler on this thread. dispatch_inline takes
        // bundle_mu_ recursively, runs invoke_handler, returns once
        // the handler (and its <reply>) has completed. The reply
        // publish lands in reply_subject before we return.
        bool ok = mgr->dispatch_inline(std::move(req_msg));
        if (!ok) {
            // Could be: unknown handler, cycle, handler returned false,
            // handler exception. Surface as error map; reply_subject
            // may be empty (no reply was published).
            setup.error_json = {
                {"error", "handler-failed"},
                {"service", name},
                {"request-id", setup.request_id},
            };
        }
        return setup;
    }

    // ViaWildcard: publish the request and let the drain thread
    // dispatch it asynchronously. principal=nullptr — manager-owned
    // namespace, gated TIL-side.
    auto outcome = svc->publish(std::move(req_msg), /*principal=*/nullptr);
    if (!outcome.accepted) {
        setup.error_json = {
            {"error", "publish-rejected"},
            {"service", name},
            {"request-id", setup.request_id},
        };
    }
    return setup;
}

} // namespace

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

    auto setup = make_call_setup(ctx, "<call>", name, args_map,
                                 DispatchMode::Inline);
    if (!setup.reply_subject) return false;  // hard error already reported
    if (!setup.ok()) {
        auto* err_map = etil::core::json_to_heap_map(setup.error_json);
        ctx.data_stack().push(etil::core::Value::from(err_map));
        return true;
    }
    auto& reply_subject = setup.reply_subject;
    const auto& request_id = setup.request_id;

    // Drain one reply. With Phase 7's inline-dispatch path the
    // handler ran synchronously on this thread, so the reply
    // publish has already pushed onto reply_subject by the time we
    // get here — pop_wait(0) returns immediately. A non-trivial wait
    // window is still honored as a safety net for handlers that
    // hand off to another thread internally (rare, but legal).
    auto deadline = etil::core::compute_pipeline_deadline();
    bool got = false;
    etil::manifold::Message reply;
    // First try a no-wait poll: covers the common inline-dispatch case
    // where the reply is already queued.
    if (reply_subject->pop_wait(reply, /*wait_ms=*/0)) {
        got = true;
    } else {
        while (true) {
            if (std::chrono::steady_clock::now() >= deadline) break;
            if (reply_subject->pop_wait(reply, /*wait_ms=*/50)) { got = true; break; }
            if (reply_subject->is_closed()) break;
        }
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

// --- Phase 6 prims: <call-async> / <detach> / <list> / <stats> -----------

namespace {

// Build a HeapMap snapshot of an EntryStats — shared by <list> and
// <stats>. Caller owns the returned map (refcount=1).
etil::core::HeapMap*
entry_stats_to_map(const ServiceManager::EntryStats& s) {
    auto* m = new etil::core::HeapMap();
    m->set("handle",            etil::core::Value(static_cast<int64_t>(s.handle)));
    m->set("name",              etil::core::Value::from(
                                    etil::core::HeapString::create(s.name)));
    m->set("owner_session_id",  etil::core::Value::from(
                                    etil::core::HeapString::create(s.owner_session_id)));
    m->set("detached",          etil::core::Value(s.detached));
    m->set("created_at_us",     etil::core::Value(s.created_at_us));
    m->set("in_flight",         etil::core::Value(static_cast<int64_t>(s.in_flight)));
    m->set("total_handled",     etil::core::Value(static_cast<int64_t>(s.total_handled)));
    m->set("total_failed",      etil::core::Value(static_cast<int64_t>(s.total_failed)));
    return m;
}

} // namespace

// <call-async> ( name-str args-map -- request-id-str reply-obs )
// Non-blocking. Sets up the reply subscription + publishes the
// request, then returns immediately with the request-id and a
// HeapObservable wrapping the reply ChannelSubject. Caller drains
// via the standard obs-* surface.
//
// On hard failure (no channel service, route install failed): pops
// nothing extra, prints diagnostic, returns false.
// On publish-rejected: pushes (request-id, false) — the false stands
// in for "no observable; the publish was rejected". Callers should
// dup-check the second return.
bool prim_svc_call_async(etil::core::ExecutionContext& ctx) {
    auto* args_map = etil::core::pop_map(ctx);
    if (!args_map) {
        ctx.err() << "Error: <call-async>: TOS must be a map (args)\n";
        return false;
    }
    auto* hs = etil::core::pop_string(ctx);
    if (!hs) {
        ctx.err() << "Error: <call-async>: service name (string) must be below args-map\n";
        ctx.data_stack().push(etil::core::Value::from(args_map));
        return false;
    }
    std::string name(hs->view());
    hs->release();

    if (!require_services_call_grant(ctx, "<call-async>", name)) {
        args_map->release();
        return false;
    }

    auto setup = make_call_setup(ctx, "<call-async>", name, args_map,
                                 DispatchMode::ViaWildcard);
    if (!setup.reply_subject) return false;  // hard error already reported
    if (!setup.ok()) {
        // publish-rejected: surface request-id + false instead of an
        // observable. The caller can compose this into their own error
        // handling. Subject's destructor removes the route automatically
        // when reply_subject's last shared_ptr drops.
        ctx.data_stack().push(etil::core::Value::from(
            etil::core::HeapString::create(setup.request_id)));
        ctx.data_stack().push(etil::core::Value(false));
        return true;
    }

    // Wrap the subject in a HeapObservable. The observable owns a
    // shared_ptr to the subject; on destruction the underlying route
    // auto-removes via the cleanup hook installed in make_call_setup.
    auto* obs = etil::core::HeapObservable::channel_subscription(
        setup.reply_subject);

    ctx.data_stack().push(etil::core::Value::from(
        etil::core::HeapString::create(setup.request_id)));
    ctx.data_stack().push(etil::core::Value::from(obs));
    return true;
}

// <detach> ( handle -- )
bool prim_svc_detach(etil::core::ExecutionContext& ctx) {
    auto opt = ctx.data_stack().pop();
    if (!opt) return false;
    if (opt->type != etil::core::Value::Type::Integer) {
        ctx.err() << "Error: <detach>: handle must be an integer\n";
        ctx.data_stack().push(*opt);
        return false;
    }
    auto handle = static_cast<etil::services::ServiceHandle>(opt->as_int);

    if (!require_services_enabled(ctx, "<detach>")) return false;

    auto* mgr = require_manager(ctx, "<detach>");
    if (!mgr) return false;

    // Detach is a persistence primitive — the service (and its routes)
    // outlives the registrant's session. It requires the dedicated
    // services_detach capability, which operators withhold to prevent
    // exactly this (SM-DETACH). services_admin implies it (an admin may
    // detach any service); standalone (null perms) is exempt as usual.
    if (auto* dperms = ctx.permissions();
        dperms && !dperms->services_detach && !dperms->services_admin) {
        ctx.err() << "Error: <detach>: detach not permitted "
                     "(role.services_detach=false)\n"
                     "  Fix: set role flag  services_detach: true  in roles.json\n";
        return false;
    }

    // Owner-or-services_admin enforcement (only when permissions
    // attached). Mirrors <unregister>.
    auto* perms = ctx.permissions();
    if (perms && !perms->services_admin) {
        std::string match_name;
        for (const auto& n : mgr->service_names()) {
            etil::services::ServiceManager::EntryStats st{};
            if (mgr->stats_for(n, st) && st.handle == handle) {
                match_name = n;
                break;
            }
        }
        if (match_name.empty()) {
            ctx.err() << "Error: <detach>: handle " << handle << " not found\n";
            return false;
        }
        etil::services::ServiceManager::EntryStats st{};
        mgr->stats_for(match_name, st);
        if (st.owner_session_id != ctx.session_id()) {
            ctx.err() << "Error: <detach>: only the registrant ('"
                      << st.owner_session_id
                      << "') or a session with services_admin may detach '"
                      << match_name << "'\n"
                         "  Fix: have the registrant detach, or set\n"
                         "       services_admin: true on this role.\n";
            return false;
        }
    }

    if (!mgr->set_detached(handle)) {
        ctx.err() << "Error: <detach>: unknown handle " << handle << "\n";
        return false;
    }
    return true;
}

// <list> ( -- array-of-maps )
bool prim_svc_list(etil::core::ExecutionContext& ctx) {
    if (!require_services_enabled(ctx, "<list>")) return false;
    auto* mgr = require_manager(ctx, "<list>");
    if (!mgr) return false;

    // Cross-session recon guard (SM7): without services_admin a session
    // only sees its own services. Standalone (null perms) sees all.
    auto* perms = ctx.permissions();
    const bool admin = !perms || perms->services_admin;
    const std::string& caller_sid = ctx.session_id();

    auto* arr = new etil::core::HeapArray();
    for (const auto& n : mgr->service_names()) {
        etil::services::ServiceManager::EntryStats st{};
        if (!mgr->stats_for(n, st)) continue;  // raced with unregister
        if (!admin && st.owner_session_id != caller_sid) continue;
        arr->push_back(etil::core::Value::from(entry_stats_to_map(st)));
    }
    ctx.data_stack().push(etil::core::Value::from(arr));
    return true;
}

// <stats> ( name-str -- map )
// On miss returns an error map { "error": "not-found", "name": <name> }
// for symmetry with <call>'s error encoding.
bool prim_svc_stats(etil::core::ExecutionContext& ctx) {
    auto* hs = etil::core::pop_string(ctx);
    if (!hs) {
        ctx.err() << "Error: <stats>: service name (string) required\n";
        return false;
    }
    if (!require_services_enabled(ctx, "<stats>")) {
        hs->release();
        return false;
    }
    auto* mgr = require_manager(ctx, "<stats>");
    if (!mgr) { hs->release(); return false; }

    std::string name(hs->view());
    hs->release();

    // Cross-session recon guard (SM7): without services_admin a session
    // may only stat its own services; others report not-found so their
    // existence and owner aren't disclosed. Standalone sees all.
    auto* perms = ctx.permissions();
    const bool admin = !perms || perms->services_admin;

    etil::services::ServiceManager::EntryStats st{};
    if (!mgr->stats_for(name, st) ||
        (!admin && st.owner_session_id != ctx.session_id())) {
        nlohmann::json err = {
            {"error", "not-found"},
            {"name", name},
        };
        ctx.data_stack().push(etil::core::Value::from(
            etil::core::json_to_heap_map(err)));
        return true;
    }
    ctx.data_stack().push(etil::core::Value::from(entry_stats_to_map(st)));
    return true;
}

} // namespace etil::services
