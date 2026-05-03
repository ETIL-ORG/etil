#pragma once

// Copyright (c) 2026 Mark Deazley. All rights reserved.
// SPDX-License-Identifier: BSD-3-Clause

// TIL primitives for the cross-session Service Manager (Phase 3).
//
// Two words land in v2.16.4:
//   <evaluate> ( source-str -- )
//       Compile source against the services-bundle's Dictionary.
//       Definitions land there, not in the caller's session dict.
//
//   <'>       ( word-name-str -- xt | 0 )
//       Look up word-name in the services-bundle's Dictionary.
//       Push xt on success, 0 on miss (literal Integer 0, not Boolean —
//       a successful return pushes an Xt; 0 distinguishes from any xt).
//
// Both require services_enabled in the caller's RolePermissions.
// Standalone (no permissions set) is permitted.
//
// C++ identifier convention: prim_svc_* (angle brackets are not
// valid C++ identifier characters).

namespace etil::core { class ExecutionContext; }

namespace etil::services {

/// <evaluate> ( source-str -- )
/// Compiles source into the services-bundle's Dictionary.
bool prim_svc_evaluate(etil::core::ExecutionContext& ctx);

/// <'> ( word-name-str -- xt | 0 )
/// Looks up word-name in the services-bundle's Dictionary.
bool prim_svc_tick(etil::core::ExecutionContext& ctx);

} // namespace etil::services
