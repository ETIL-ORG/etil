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
// Phase 6 (v2.16.7):
//   <call-async> ( name-str args-map -- request-id-str reply-obs )
//   <detach>     ( handle -- )
//   <list>       ( -- array-of-maps )
//   <stats>      ( name-str -- map )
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

/// <call-async> ( name-str args-map -- request-id-str reply-obs )
/// Non-blocking variant of <call>. Subscribes to the reply channel,
/// publishes the request, and returns immediately with the request-id
/// and a HeapObservable channel-subscription. The caller drains it
/// via the standard obs-* surface; each emitted message is a HeapMap
/// with a `payload` key holding the JSON-encoded result map.
/// Permission: services_enabled AND services_call_grants matches.
bool prim_svc_call_async(etil::core::ExecutionContext& ctx);

/// <detach> ( handle -- )
/// Mark the registered service as outliving its registrant's session
/// (502F §10). Permission: services_enabled AND (owner OR
/// services_admin).
bool prim_svc_detach(etil::core::ExecutionContext& ctx);

/// <list> ( -- array-of-maps )
/// Returns an array of per-service stat maps. Each element has keys
/// {handle, name, owner_session_id, detached, in_flight,
///  total_handled, total_failed, created_at_us}.
/// Permission: services_enabled (any session may list in v1).
bool prim_svc_list(etil::core::ExecutionContext& ctx);

/// <stats> ( name-str -- map )
/// Returns a single service's stat map (same shape as <list>'s
/// elements). On miss, returns {error: "not-found", name: <name>}.
/// Permission: services_enabled.
bool prim_svc_stats(etil::core::ExecutionContext& ctx);

} // namespace etil::services
