// Copyright (c) 2026 Mark Deazley. All rights reserved.
// SPDX-License-Identifier: BSD-3-Clause

#include "etil/services/service_primitives.hpp"

#include "etil/core/dictionary.hpp"
#include "etil/core/execution_context.hpp"
#include "etil/core/heap_object.hpp"
#include "etil/core/heap_string.hpp"
#include "etil/core/interpreter.hpp"
#include "etil/core/value_helpers.hpp"
#include "etil/core/word_impl.hpp"
#include "etil/mcp/role_permissions.hpp"
#include "etil/services/service_manager.hpp"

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

} // namespace etil::services
