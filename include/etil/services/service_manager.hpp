#pragma once

// Copyright (c) 2026 Mark Deazley. All rights reserved.
// SPDX-License-Identifier: BSD-3-Clause

// Cross-session Service Manager — server-wide subsystem parallel to
// ChannelService. Owns one InterpreterBundle (the "services-bundle")
// whose Dictionary is shared across all sessions for cross-session
// service definitions.
//
// Phase 3 (v2.16.4): bundle holder + dict()/interp() accessors, and
// the TIL primitives <evaluate>/<'>.
//
// Phase 4 (v2.16.5): adds the ServiceEntry/ServiceRequest/ServiceHandle
// types, a wildcard subscription on etil.service.**.req, a single drain
// thread that pops messages and dispatches to the registered handler
// xt under a swapped permissions+session_id ctx. The TIL surface
// (<register>, <unregister>, <call>, <reply>, ...) lands in Phase 5+.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <ostream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>

#include "etil/manifold/message.hpp"
#include "etil/manifold/route_spec.hpp"
#include "etil/mcp/role_permissions.hpp"

namespace etil::core {
class Dictionary;
class Interpreter;
class WordImpl;
struct InterpreterBundle;
}

namespace etil::manifold {
class ChannelService;
class ChannelSubject;
}

namespace etil::services {

/// Opaque integer handle returned by register_handler. Stable for the
/// lifetime of the registration; never reused even after unregister.
using ServiceHandle = uint64_t;

/// Per-service state held in the manager's services_ map. The handler
/// xt is add_ref'd on registration and released on unregister; the
/// owner_permissions is a deep copy (the registrant's RolePermissions
/// can mutate independently after register without changing the
/// snapshot the handler runs under).
struct ServiceEntry {
    ServiceHandle handle = 0;
    std::string name;
    std::string owner_session_id;
    /// Snapshot of registrant's permissions captured at register time.
    /// When `owner_standalone == true` the snapshot is meaningless and
    /// the manager installs nullptr (standalone mode) into the handler
    /// ctx; otherwise it installs &owner_permissions. This preserves
    /// the convention that nullptr-perms means "all allowed", and
    /// default-constructed RolePermissions (which is restrictive)
    /// never accidentally substitutes for it.
    etil::mcp::RolePermissions owner_permissions;
    bool owner_standalone = false;
    etil::core::WordImpl* handler_xt = nullptr;  // add_ref'd
    bool detached = false;
    int64_t created_at_us = 0;
    std::atomic<size_t>   in_flight{0};
    std::atomic<uint64_t> total_handled{0};
    std::atomic<uint64_t> total_failed{0};

    ServiceEntry() = default;
    ServiceEntry(const ServiceEntry&) = delete;
    ServiceEntry& operator=(const ServiceEntry&) = delete;

    /// Releases the handler_xt ref taken at register time. Defined in the
    /// .cpp because WordImpl is incomplete here. Owning the ref through the
    /// entry's lifetime (rather than releasing eagerly in unregister) is
    /// what makes the shared_ptr-held-across-dispatch fix for SM1 safe: an
    /// in-flight dispatch keeps the entry — and therefore the xt — alive.
    ~ServiceEntry();
};

/// Decoded service-call request — what the drain thread builds from
/// each inbound Message before invoking the handler. Phase 4 carries
/// the original Message by value so the handler-side TIL words
/// (Phase 5+) can introspect headers/payload.
///
/// `call_chain` carries the ancestry of nested <call>s for cycle
/// detection: each entry is (service_name, caller_session_id). When a
/// handler invokes <call>, the new request inherits this chain plus
/// its own entry. The manager rejects a dispatch whose service_name
/// already appears in the chain.
struct ServiceRequest {
    std::string service_name;
    std::string request_id;
    std::string reply_channel;
    std::string caller_session_id;
    etil::manifold::Message msg;
    std::vector<std::pair<std::string, std::string>> call_chain;
};

/// Server-wide Service Manager. One per `McpServer`; instantiated
/// after `channels_` so it can hold a non-owning ChannelService
/// reference for the wildcard subscription.
class ServiceManager {
public:
    /// Construct the manager.
    ///
    /// channels: non-owning ref to the server's ChannelService. When
    /// non-null, the constructor wires a wildcard subscription on
    /// `etil.service.**.req` and spawns the single drain thread. When
    /// null (unit tests that don't need dispatch), the bundle is still
    /// created but no thread is spawned and dispatch_request_for_test
    /// is the only entry point.
    ///
    /// out/err: optional sinks for the services-bundle's
    /// stdout/stderr. Default to /dev/null so production server
    /// startup is silent. Tests can pass an ostringstream to inspect
    /// handler diagnostics.
    explicit ServiceManager(etil::manifold::ChannelService* channels,
                            std::ostream* out = nullptr,
                            std::ostream* err = nullptr);

    ~ServiceManager();

    ServiceManager(const ServiceManager&) = delete;
    ServiceManager& operator=(const ServiceManager&) = delete;

    /// The services-bundle's Dictionary. <evaluate> compiles into it;
    /// <'> looks up xts from it. Shared across all sessions.
    etil::core::Dictionary& dict();

    /// The services-bundle's Interpreter. <evaluate> calls
    /// evaluate_string() against this. Single Interpreter; the
    /// bundle_mu_ serializes <evaluate> with the drain thread's
    /// handler invocation.
    etil::core::Interpreter& interp();

    /// Non-owning channel service ref — drain thread + audit publishes
    /// route through this. May be null in tests.
    etil::manifold::ChannelService* channels() const { return channels_; }

    /// Recursive mutex serializing all access to the services-bundle's
    /// Interpreter / ExecutionContext. <evaluate> on the caller's
    /// thread acquires it for the compile; the drain thread acquires
    /// it during invoke_handler. Recursive so the inline-dispatch
    /// fast path (Phase 7) plus a handler that itself does a nested
    /// `<call>` can re-enter without deadlock.
    std::recursive_mutex& bundle_mutex() { return bundle_mu_; }

    /// Register a C++/TIL handler xt under `name`. Captures
    /// `owner_session_id` and a *copy* of `owner_perms` (nullptr is
    /// treated as standalone — owner_permissions left at default-
    /// constructed RolePermissions, which is restrictive). The xt is
    /// add_ref'd. Returns the handle, or 0 on failure (duplicate name,
    /// null xt, etc.).
    ServiceHandle register_handler(std::string name,
                                   etil::core::WordImpl* xt,
                                   std::string owner_session_id,
                                   const etil::mcp::RolePermissions* owner_perms);

    /// Remove a registration by handle. Releases the xt's ref. Returns
    /// false if the handle is unknown.
    bool unregister_handler(ServiceHandle handle);

    /// Snapshot of registered names — for tests and Phase 6 <list>.
    std::vector<std::string> service_names() const;

    /// True if the named service is registered.
    bool has_service(const std::string& name) const;

    /// Snapshot of an entry's counters — for tests and Phase 6
    /// <stats> / <list>. Returns false if the named service is not
    /// registered. The out-pointer fields are populated by value
    /// (copying atomics).
    struct EntryStats {
        ServiceHandle handle = 0;
        std::string name;
        std::string owner_session_id;
        bool detached = false;
        int64_t created_at_us = 0;
        size_t in_flight = 0;
        uint64_t total_handled = 0;
        uint64_t total_failed = 0;
    };
    bool stats_for(const std::string& name, EntryStats& out) const;

    /// Mark a registered service as detached — its handler outlives
    /// its registrant's session per 502F §10. Returns false on
    /// unknown handle. Audits etil.aaa.audit.service.detached.
    bool set_detached(ServiceHandle handle);

    /// Synchronous dispatch entry point — bypasses the wildcard
    /// queue. Used by:
    ///   - the sync `<call>` TIL prim (Phase 7 inline-dispatch fast
    ///     path: caller's thread invokes the handler directly,
    ///     skipping the cv handoff to the drain thread)
    ///   - C++ unit tests (deterministic, single-threaded)
    /// Returns true if the handler was invoked successfully (handler
    /// returned true). Audit publishes still fire when channels are
    /// attached. The bundle_mutex() is acquired recursively so
    /// nested inline calls (handler-calls-handler) don't deadlock.
    bool dispatch_inline(etil::manifold::Message msg);

    /// Backward-compat alias — earlier phases used the _for_test
    /// name. Kept so existing test fixtures don't have to update.
    bool dispatch_request_for_test(etil::manifold::Message msg) {
        return dispatch_inline(std::move(msg));
    }

    /// Per-handler context the drain thread sets immediately before
    /// execute_xt and clears after — handler-side TIL primitives
    /// (Phase 5+: <reply>) consult this thread-local to know what
    /// request they're servicing. Returns nullptr when no handler
    /// invocation is in flight on the current thread.
    static const ServiceRequest* current_request();

private:
    void start_drain_thread();
    void stop_drain_thread();
    void drain_loop();

    /// Parse `etil.service.<name>.req` → name. Returns empty string on
    /// non-match.
    static std::string parse_service_name(const std::string& channel);

    /// Build a ServiceRequest from an inbound message.
    static ServiceRequest decode_request(etil::manifold::Message msg);

    /// Dispatch one decoded request — looks up entry, performs cycle
    /// check, invokes handler under swapped ctx. Returns true on
    /// success; false on any failure (handler unknown, cycle, handler
    /// returned false, exception). Audit publishes fire on each
    /// terminal outcome when channels are attached.
    bool dispatch_one(ServiceRequest req);

    /// Invoke the handler xt with the bundle's ctx swapped to the
    /// owner's permissions + session_id. RAII restores afterward.
    /// bundle_mu_ MUST be held.
    bool invoke_handler(const ServiceEntry& entry, const ServiceRequest& req);

    /// Audit helpers — no-ops when channels_ is null. Each publishes
    /// a string payload on the named channel.
    void audit(const std::string& channel,
               const std::string& service_name,
               const std::string& detail);

    std::unique_ptr<etil::core::InterpreterBundle> bundle_;
    etil::manifold::ChannelService* channels_;  // non-owning
    std::unique_ptr<std::ostream> out_sink_;
    std::unique_ptr<std::ostream> err_sink_;

    // Wildcard subscription state — populated when channels_ != null.
    std::shared_ptr<etil::manifold::ChannelSubject> wildcard_subject_;
    std::thread drain_thread_;
    std::atomic<bool> stop_flag_{false};

    // services_ map and the bundle's Interpreter are guarded by
    // separate mutexes: services_mu_ is fine-grained around the map
    // (register/unregister/lookup); bundle_mu_ serializes the
    // Interpreter (<evaluate> from a caller's thread vs. the drain
    // thread's invoke_handler). dispatch_one acquires services_mu_
    // briefly to copy entry refs out, then drops it before taking
    // bundle_mu_ for the actual invocation.
    mutable std::mutex services_mu_;
    absl::flat_hash_map<std::string, std::shared_ptr<ServiceEntry>>
        services_;  // guarded by services_mu_
    absl::flat_hash_map<ServiceHandle, std::string>
        handle_to_name_;  // guarded by services_mu_
    std::atomic<ServiceHandle> next_handle_{1};

    std::recursive_mutex bundle_mu_;
};

} // namespace etil::services
