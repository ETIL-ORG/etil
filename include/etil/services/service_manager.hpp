#pragma once

// Copyright (c) 2026 Mark Deazley. All rights reserved.
// SPDX-License-Identifier: BSD-3-Clause

// Cross-session Service Manager — server-wide subsystem parallel to
// ChannelService. Owns one InterpreterBundle (the "services-bundle")
// whose Dictionary is shared across all sessions for cross-session
// service definitions.
//
// Phase 3 (v2.16.4) scope (per docs/claude-design/20260502G):
//   - ServiceManager owns the services-bundle (Dictionary + Interpreter
//     + Selection + Evolution).
//   - dict() accessor for primitives that look up registered handler xts.
//   - interp() accessor for primitives that compile source into the
//     services-bundle.
//   - No registry, no drain thread, no <register>/<call> yet — those
//     land in Phases 4-6.

#include <memory>
#include <ostream>

namespace etil::core {
class Dictionary;
class Interpreter;
struct InterpreterBundle;
}

namespace etil::manifold { class ChannelService; }

namespace etil::services {

/// Server-wide Service Manager. One per `McpServer`; instantiated
/// after `channels_` so it can hold a non-owning ChannelService
/// reference for Phase 4's wildcard subscription.
class ServiceManager {
public:
    /// Construct the manager with a non-owning channel service ref.
    /// Bootstraps the services-bundle via bootstrap_interpreter() in
    /// Mcp mode. The bundle's stdout/stderr go to /dev/null sinks
    /// (caller-side <evaluate> writes diagnostics through the caller's
    /// ctx.err()); handler invocations (Phase 4+) install per-call
    /// out streams.
    ///
    /// channels: non-owning ref to the server's ChannelService. May be
    /// null in tests; Phase 4 will require it for wildcard subscription.
    explicit ServiceManager(etil::manifold::ChannelService* channels);

    ~ServiceManager();

    ServiceManager(const ServiceManager&) = delete;
    ServiceManager& operator=(const ServiceManager&) = delete;

    /// The services-bundle's Dictionary. <evaluate> compiles into it;
    /// <'> looks up xts from it. Shared across all sessions.
    etil::core::Dictionary& dict();

    /// The services-bundle's Interpreter. <evaluate> calls
    /// evaluate_string() against this. Single Interpreter; Phase 4
    /// adds a mutex serializing <evaluate> with the drain thread's
    /// handler invocation.
    etil::core::Interpreter& interp();

    /// Non-owning channel service ref — Phase 4 wires the manager's
    /// drain thread against this.
    etil::manifold::ChannelService* channels() const { return channels_; }

private:
    std::unique_ptr<etil::core::InterpreterBundle> bundle_;
    etil::manifold::ChannelService* channels_;  // non-owning
    std::unique_ptr<std::ostream> out_sink_;
    std::unique_ptr<std::ostream> err_sink_;
};

} // namespace etil::services
