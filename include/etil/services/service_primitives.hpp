#pragma once

// Copyright (c) 2026 Mark Deazley. All rights reserved.
// SPDX-License-Identifier: BSD-3-Clause

// TIL primitives for the cross-session Service Manager.
//
// Phase 3 (v2.16.4):
//   <evaluate> ( source-str -- )
//   <'>        ( word-name-str -- xt true | false )
//
// Phase 5 (v2.16.6):
//   <register>   ( name-str xt -- handle )
//   <unregister> ( handle -- )
//   <call>       ( name-str args-map -- result-map )
//   <reply>      ( request-id-str result-map -- )
//
// All words require services_enabled in the caller's RolePermissions.
// Standalone (no permissions set) is permitted.
//
// C++ identifier convention: prim_svc_* (angle brackets are not
// valid C++ identifier characters).

namespace etil::core { class ExecutionContext; }

namespace etil::services {

/// <evaluate> ( source-str -- )
/// Compiles source into the services-bundle's Dictionary.
bool prim_svc_evaluate(etil::core::ExecutionContext& ctx);

/// <'> ( word-name-str -- xt true | false )
/// Looks up word-name in the services-bundle's Dictionary.
bool prim_svc_tick(etil::core::ExecutionContext& ctx);

/// <register> ( name-str xt -- handle )
/// Captures owner_session_id + owner_permissions from caller's ctx.
/// Permission: services_enabled AND services_register.
bool prim_svc_register(etil::core::ExecutionContext& ctx);

/// <unregister> ( handle -- )
/// Caller must be the registrant (matching session_id) or carry
/// services_admin. Permission: services_enabled.
bool prim_svc_unregister(etil::core::ExecutionContext& ctx);

/// <call> ( name-str args-map -- result-map )
/// Synchronous round-trip via Manifold. Honors pipeline-wait-timeout!
/// for the reply drain. Permission: services_enabled AND a matching
/// services_call_grants entry.
bool prim_svc_call(etil::core::ExecutionContext& ctx);

/// <reply> ( request-id-str result-map -- )
/// Called from inside a service handler. v1 ignores request-id (uses
/// the thread-local current request) but logs a warning if it's
/// non-empty and doesn't match. Permission: services_enabled.
bool prim_svc_reply(etil::core::ExecutionContext& ctx);

} // namespace etil::services
