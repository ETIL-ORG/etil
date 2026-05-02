#pragma once

// Copyright (c) 2026 Mark Deazley. All rights reserved.
// SPDX-License-Identifier: BSD-3-Clause

/// RouteSpec — declarative wiring of a channel pattern to a sink through
/// zero or more transforms. Registered with ChannelService::add_route.
///
/// Delivery modes and overflow policy per doc B §22.2.

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <absl/container/flat_hash_map.h>

#include "etil/manifold/sink.hpp"
#include "etil/manifold/transform.hpp"

namespace etil::manifold {

/// How a route's sink is driven.
enum class DeliveryMode : uint8_t {
    /// Fixed-size ring buffer; producer never blocks. Default for
    /// ordinary routes. Overflow policy selects which end drops.
    RingBuffered  = 0,

    /// No buffer; producer thread drives sink synchronously. Used for
    /// hard-wired audit/security/bootstrap channels where a drop is a
    /// correctness failure. Producer latency is bounded by sink write
    /// time (typically a file append).
    Inline        = 1,

    /// Inline with a short timeout — available for sinks that can
    /// conceivably wedge. Not in the default palette. Reserved for
    /// future use; behavior currently equivalent to Inline.
    InlineBounded = 2,
};

/// Who installed a route. Drives the cascade-cleanup logic in
/// Session::~Session() and ServiceRegistry::unregister so routes don't
/// outlive their installer. See docs/claude-design/20260502D-Service-
/// Registry-Design.md §8.
enum class RouteOwner : uint8_t {
    /// Hard-wired bootstrap / audit routes installed by C++ code at server
    /// start. Never auto-removed; default for backward compatibility with
    /// the existing add_route(spec, principal) signature.
    Process = 0,
    /// Installed by a session (TUI / REPL via channel-tap-nats etc.).
    /// Removed when that session ends.
    Session = 1,
    /// Installed by a service handler running on the per-service worker
    /// thread. Removed when the service unregisters (which itself
    /// cascades on session destruction unless the service is detached).
    Service = 2,
};

/// Ownership context attached to every RouteSpec; populated by the TIL
/// primitive that wraps add_route based on the calling ExecutionContext.
struct RouteOwnership {
    RouteOwner kind = RouteOwner::Process;
    std::string session_id;        // populated for Session and Service
    uint64_t service_handle = 0;   // populated for Service only
};

/// What to drop on RingBuffered overflow.
enum class OverflowPolicy : uint8_t {
    /// Drop the oldest buffered message (keep newest). Default —
    /// matches what MCP clients typically want to see (doc B §17.8).
    DropFirst = 0,

    /// Drop the newest arriving message (keep oldest). Useful for
    /// audit-style retention where first-seen is authoritative.
    DropLast  = 1,
};

inline constexpr size_t kDefaultRingCapacity = 16;

/// A route wires a channel pattern to a sink through a transform chain.
/// Pattern supports dotted channel names plus `*` (one segment) and
/// `**` (any depth). Tag filter requires exact key/value match on all
/// provided pairs (empty = no filter).
struct RouteSpec {
    std::string channel_pattern;
    absl::flat_hash_map<std::string, std::string> tag_filter;
    std::vector<std::shared_ptr<ITransform>> transforms;
    std::shared_ptr<ISink> sink;

    DeliveryMode   delivery_mode   = DeliveryMode::RingBuffered;
    size_t         buffer_capacity = kDefaultRingCapacity;
    OverflowPolicy overflow_policy = OverflowPolicy::DropFirst;

    /// Cycle-detection layer 3 (doc B §20.3). When true, the router
    /// drops messages whose origin.(hostname, app_startup_us) matches
    /// this process's own origin before delivering to the sink, and
    /// emits an audit on etil.aaa.audit.channel.echo-dropped. Set
    /// this on routes that consume broker-replayed traffic to avoid
    /// local-echo amplification; leave it false (default) for
    /// ordinary local publishes.
    bool reject_own_origin = false;

    /// Who installed this route. Drives cascade cleanup. Defaults to
    /// Process so existing call sites in C++ code (audit + bootstrap
    /// routes) keep their immortal semantics without modification.
    /// TIL-side primitives that wrap add_route populate this from the
    /// calling ExecutionContext. See 20260502D §8.
    RouteOwnership owner;
};

/// Opaque handle returned by add_route. Passed to remove_route and to
/// `channel-sink-stats` for introspection.
struct RouteHandle {
    uint64_t id = 0;

    bool valid() const { return id != 0; }
    bool operator==(const RouteHandle& o) const { return id == o.id; }
    bool operator!=(const RouteHandle& o) const { return id != o.id; }
};

} // namespace etil::manifold
