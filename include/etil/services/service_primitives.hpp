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
//   <'>       ( word-name-str -- xt true | false )
//       Look up word-name in the services-bundle's Dictionary.
//       Conventional Boolean-flag-at-TOS conditional return: success
//       pushes (xt, true), miss pushes (false). Mirrors s'.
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

/// <'> ( word-name-str -- xt true | false )
/// Looks up word-name in the services-bundle's Dictionary.
bool prim_svc_tick(etil::core::ExecutionContext& ctx);

} // namespace etil::services
