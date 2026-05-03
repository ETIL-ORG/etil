# Service Registry — Design (Layer-B-from-scratch)

**Date:** 2026-05-02
**Status:** **SUPERSEDED 2026-05-02** by `20260502F-Service-Manager-Design.md`. This V1 design assumed each service had its own worker thread + `ExecutionContext` aliasing the registrant's session state, and that replies routed through `std::promise` for hot-path latency. User dialog corrected the design: services are server-wide entities (not session tenants), the manager owns ONE drain thread + ONE `ExecutionContext`, registrants compile handler source into a shared services-dictionary, and replies route through Manifold subscriptions. See `502F` for the canonical design. The §8 channel-cleanup work and §11 F5 RouteOwnership cascade carry forward unchanged (already shipped in Phase 2 v2.16.2).
**Original status:** Active design. Replaces the Layer B sketch in `20260426B` §5; written under the constraint "design as if Layer A doesn't exist; identify the internal facilities at the end."
**Audience:** ETIL server / Manifold authors / future me
**Related:**
- `20260502C-Cross-Session-Services-Design-Rethink.md` (the rethink that retired the 3-phase plan and forwarded here)
- `20260426B-Cross-Session-Services-Architecture.md` §1–4, §6 (use case, codebase facts, ecosystem candidates, build-on-moodycamel recommendation — all still valid)
- `20260429B-Manifold-E2E-Validation-Results.md` (Manifold E2E gate-open declaration; prerequisite cleared)
- `20260426A-Manifold-Cross-Session-ITC-Survey.md` (gap analysis)

This is a **design doc**, not an implementation plan. The implementation plan is a separate document, written *after* this design is reviewed.

---

## 1. Purpose

Multi-MCP-session cooperation: **one operator, multiple TUI clients each driving a long-running interpreter session on the deployment host, services exposed by one session and called by another.** Concrete patterns the operator wants:

- Session A loads a 100MB corpus into its evolution engine; session B runs `service-call corpus-lookup …` to query it without re-loading.
- Session A registers a fitness oracle for a long-running evolution; session B watches the oracle's progress; session C calls the oracle on ad-hoc inputs.
- Session A owns the dictionary of a complex domain language; session B asks A "what does word X do?" via `service-call`.

**In scope:** typed request / response between sessions, RBAC-enforced, in-process, sub-50µs P99 latency intra-process.

**Out of scope:** streaming replies (HeapObservable returns) — deferred. Cross-process / cross-host services — deferred (the broker path remains for that). Service discovery beyond name lookup — deferred.

---

## 2. Design constraints (carried from `20260426B` §1)

- All in-process, in-memory. **No TCP/IP**, no kernel transitions on the hot path beyond futex-wake.
- **No external broker.** The point is the in-process case.
- **Sub-µs intra-process unicast latency target class.**
- **RBAC-aware.** Services run under the registrant's permissions; callers must be authorized to call them.
- **Compatible with Phase 5a `ThreadDispatcher`.**

---

## 3. The user-visible model

A TIL programmer writes:

```forth
# Owner session — register a service
: my-add-handler  ( request-args -- result-args )
    s" a" map-get
    swap s" b" map-get
    +
    map-new swap s" sum" swap map-set
;
s" math.add" ' my-add-handler service-register

# Caller session — call it
map-new 3 s" a" swap map-set 4 s" b" swap map-set
s" math.add" swap service-call
s" sum" map-get .  # prints 7
```

**Observable properties:**

- The handler runs **with the registrant's permissions**, not the caller's. (Caller might be allowed to call the service but not allowed to do everything the handler does internally.)
- The handler runs **with access to the registrant's session state** — its dictionary, evolution engine, channel service, file I/O permissions. (Otherwise the corpus-lookup use case is impossible: the corpus lives in the registrant's heap.)
- The handler runs **on a thread other than the caller's**, so the caller can be blocked on `service-call` without the handler being unable to make progress.
- The caller's `service-call` blocks until the handler returns or until a timeout (`pipeline-wait-timeout!` from v2.15.4) fires.
- The handler can publish on Manifold channels during execution (e.g., progress updates) and those publications appear under the registrant's session-id, not the caller's.
- The handler's `type cr` output goes to **the caller's** TUI (the operator wants visibility on what their service is computing for them) — but only stdout-via-`type`/`emit`-class words; `etil::core::logging` calls go to the registrant's logger (debug logs of a service are operationally the registrant's concern).

The last property is delicate. It means the handler ExecutionContext has split-output semantics: **stdout to the caller, structured-logs to the registrant**. See §11 for the internal facility this implies.

---

## 4. TIL surface

```
service-register     ( name xt -- handle )
service-unregister   ( handle -- )
service-detach       ( handle -- )                    # service outlives owner session
service-call         ( name args-map -- result-map )  # synchronous; blocks
service-call-async   ( name args-map -- request-id reply-obs )
service-reply        ( request-id result-map -- )     # called from inside handler
service-list         ( -- array-of-maps )
service-stats        ( name -- map )
```

**Notes:**

- `service-register` returns an integer handle (similar shape to LoopHandle / RouteHandle). Used by `-unregister` / `-detach`.
- `service-call` is the common case. The async variant is for fire-and-forget or for callers that need to overlap several calls.
- `service-reply` is called *from inside the handler xt*. The handler's last act before returning. (Alternative: the handler returns the reply on the data stack and the registry publishes for it. Both are workable; reply-from-handler is more flexible because it lets the handler send progress updates as separate publications and the final result via `service-reply`.)
- `service-call` honors the existing `pipeline-wait-timeout!` knob for its wall-clock cap. No new timeout primitive.

**Names:** the `service-` prefix matches the existing TIL convention (`channel-`, `obs-`, `evolve-`, `dict-`). Names sit inside whatever pattern the registrant chooses — e.g., `math.add`, `corpus.lookup.foo`, `etil.system.health` (the last requires a future `services_admin` role; reserved namespace pattern).

---

## 5. Data model

```cpp
namespace etil::services {

struct ServiceRequest {
    uint64_t request_id;
    std::string caller_session_id;          // from caller's ctx
    HeapMap* args;                          // caller pushes; refcounted
    std::optional<std::chrono::steady_clock::time_point> deadline;
    std::shared_ptr<std::promise<HeapMap*>> reply_promise;   // resolved by service-reply
    std::ostream* caller_stdout;            // for the handler's type/emit output
};

struct ServiceEntry {
    std::string name;
    std::string owner_session_id;
    etil::mcp::RolePermissions owner_permissions;   // captured by value at register
    etil::core::WordImpl* handler_xt;       // refcounted; addref on register, release on unregister
    SessionBundle* owner_bundle;            // shared dict / evolution engine / channels (nullable on detach)
    bool detached = false;
    std::atomic<size_t> in_flight{0};
    std::atomic<uint64_t> total_handled{0};
    std::chrono::system_clock::time_point created_at;
    std::chrono::steady_clock::time_point last_request_at;
    moodycamel::ConcurrentQueue<ServiceRequest> queue;
    // Per-service worker thread state:
    std::thread worker;
    std::atomic<bool> worker_stop{false};
    std::condition_variable worker_cv;
    std::mutex worker_mu;
};

class ServiceRegistry {
public:
    ServiceHandle register_service(std::string name, WordImpl* handler,
                                    const SessionContext& owner);
    bool unregister(ServiceHandle h, const SessionContext& caller);
    bool detach(ServiceHandle h, const SessionContext& caller);
    HeapMap* call_sync(std::string_view name, HeapMap* args,
                       const SessionContext& caller,
                       std::chrono::steady_clock::time_point deadline);
    AsyncCall call_async(std::string_view name, HeapMap* args,
                          const SessionContext& caller);
    std::vector<ServiceInfo> list() const;
    ServiceStats stats(std::string_view name) const;
    void on_session_destroyed(const std::string& session_id);  // cleanup hook
private:
    absl::flat_hash_map<std::string, std::unique_ptr<ServiceEntry>> services_;
    mutable absl::Mutex mu_;
    std::atomic<uint64_t> next_request_id_{1};
};

} // namespace etil::services
```

**Key choices:**

- **Per-service worker thread.** Each registered service spawns a dedicated `std::thread`. Reasoning: a slow handler must not block other services' requests, and "single-threaded per service" matches `20260426B` §6 item 5's v1 decision (no worker pools per service).
- **`moodycamel::ConcurrentQueue` for the request queue.** MPMC is what we want (multi-caller per service). License: BSD or Boost (dual-licensed).
- **`owner_permissions` captured by value at register time.** A snapshot. If the registrant's role is later edited via `role-grant-*` words, the in-flight service does NOT pick up the change. (Matches the Manifold pattern: `ChannelService` already snapshots permissions for `add_route`'s `principal` parameter.)
- **`owner_bundle` is a borrowed pointer to the registrant's `SessionBundle`** (which holds the dictionary, evolution engine, channel service). When the registrant's session ends and the service is detached, `owner_bundle` cannot remain valid — see §7 detach lifecycle for the discipline.
- **`std::promise<HeapMap*>` for synchronous reply.** Standard library; no new dep. The promise is held by the request, resolved by `service-reply`. The caller blocks on `future::wait_until(deadline)`.
- **Reply path: NOT via Manifold.** The original `20260426B` §5 sketch routed replies through a uniquely-named Manifold channel (`etil.service.reply.<owner_sid>.<request_id>`). That gives free RBAC and observability, but adds a dispatcher hop on the hot path that the sub-50µs P99 target cannot absorb easily. Direct `std::promise` is simpler and faster. RBAC for replies is unnecessary (only the caller can claim its own reply via the future it owns).

---

## 6. Hot path

`service-call name args-map`:

1. Caller TIL primitive looks up the named service (registry hash-map read under shared lock; fast). RBAC check: `services_call_grants` pattern-match.
2. Allocate a `ServiceRequest` on the heap. Populate: fresh `request_id`, caller's session-id, `args` (refcount transferred from data stack), deadline (now + `pipeline-wait-timeout!` value or no deadline if 0), `reply_promise`, `caller_stdout`.
3. Push the request onto `service.queue` via `enqueue()`. Notify the worker thread via `worker_cv.notify_one()`.
4. Caller obtains `reply_promise->get_future()` and blocks on `wait_until(deadline)`.
5. Worker pops the request, sets up its ExecutionContext (see §11 for the internal facility this needs), invokes `handler_xt`, expects the handler to call `service-reply` which resolves the promise.
6. Caller's `wait_until` returns; caller pops the result map off the future and pushes it on the data stack. `service-call` returns.

**On deadline expiry** (caller-side): caller's future-wait times out. Caller marks the request as cancelled (a flag on `ServiceRequest`); the handler's `service-reply` will silently no-op when it sees the cancellation flag. Caller pushes an empty map (or per the conditional-return convention, `false`) and returns.

**On handler crash** (worker-side): worker thread's exception handler catches; sets `reply_promise` to an exceptional state with a "handler crashed: <reason>" payload. Caller's future-wait wakes with the exceptional reply. Increments `service.exceptions` counter.

**On unregister mid-flight** (any side): worker thread checks `service.worker_stop` after each handler invocation. In-flight requests at unregister time complete (handler either finishes or is bounded by deadline); subsequent enqueue attempts fail with a "service unregistered" reply.

**Reply latency target** (carried from `20260502A` §3.1): P50 < 10 µs, P99 < 50 µs, intra-process. Achievable with `std::promise` + condvar wake on a co-located thread; benchmarks will validate during implementation.

---

## 7. Lifecycle

### Register

```forth
s" math.add" ' my-add-handler service-register
```

- RBAC: requires `services_enabled` AND `services_register`.
- Captures `owner_permissions = ctx.permissions()` (by value).
- Captures `owner_bundle = current SessionBundle*` (borrowed).
- Spawns worker thread; thread enters its drain loop.
- Returns integer handle.

### Unregister

```forth
my-handle service-unregister
```

- RBAC: caller must be either the owner session or have `services_admin`.
- Sets `worker_stop = true`; notifies `worker_cv`; joins worker (bounded by deadline as in `ThreadDispatcher::shutdown`, detach if it doesn't exit).
- Drains remaining queue: each pending request gets `reply_promise` resolved with "service unregistered" error.
- Releases handler xt refcount.
- Removes from registry.

### Detach

```forth
my-handle service-detach
```

- RBAC: `services_detach`. The detach is owner-side (the registrant says "this outlives me"); operationally also useful for admin-side migrations.
- Sets `detached = true`. The service's `owner_bundle` pointer is invalidated when the registrant's session ends (see "Owner session destruction" below).
- Detached services need a different state-access discipline: they cannot rely on `owner_bundle` after the registrant exits. Either:
  - **(D1)** Detached services capture *copies* of all the state they need at register-time (dict snapshot, evolution engine snapshot). Heavyweight; only worth it for services that don't need much state.
  - **(D2)** Detached services accept that the registrant's session must outlive their useful life, and `service-detach` is renamed to "service-survive-temporary-disconnect" (with the discipline that the registrant must come back).
  - **(D3)** Detached services are owned by an "anchor session" (a server-internal pseudo-session) which holds its own `SessionBundle` snapshot. Mid-weight; matches `20260426B` §5 Layer B's hint.

D3 is the cleanest option. Postpone the snapshot mechanism (D1's heavy lift) until a real detached use case names what state it needs. v1: detach succeeds but the service's accessible state is whatever the anchor session bundle provides (which is initially empty — basically the standalone-mode state). Document this limit; revisit when the first detached use case lands.

### Owner session destruction

`Session::~Session()` calls `ServiceRegistry::on_session_destroyed(this->session_id)`:

- For each non-detached service owned by this session: `unregister` (silently — no caller to report to).
- For each detached service owned by this session: transfer ownership to the anchor session. If D1/D2/D3 above is unresolved at implementation time, the safe path is to also unregister detached services with a logged warning ("detach not fully supported in v1").

---

## 8. Channel cleanup and route ownership

**Why this section exists:** the original draft of this doc was silent on what happens to Manifold routes a service handler installs (e.g., `channel-tap-nats`, `obs-loop-channels`, `channel-add-transform`). Two real failure modes follow from that silence:

- **Per-service leak.** A handler installs a long-lived route at register-time (e.g., a NATS source the service depends on). When `service-unregister` fires, the source is orphaned — the worker thread exits but the route lives forever.
- **Per-call leak.** A handler installs a route on every invocation but never removes it. After N calls, the broker holds N orphan routes.

This is not a Service-Registry-specific bug; the broader Manifold surface has the same gap when a regular MCP session ends with routes installed. A4 from `20260426B` §5 was the named fix; `20260502C` §3 originally punted A4 to a future doc. This section **retracts that deferral for A4** and folds it into the Service Registry design, because services are exactly the use case that makes the A4 work load-bearing rather than speculative.

A1 and A2 from `20260426B` §5 remain out of scope per `20260502C` §3.

### 8.1 Route ownership model

Every route registered via `ChannelService::add_route` carries an `owner` discriminator:

```cpp
enum class RouteOwner : uint8_t {
    Process,    // hard-wired audit / bootstrap routes; never auto-removed
    Session,    // installed by a session (TUI, REPL); removed when that session ends
    Service,    // installed by a service handler; removed when the service unregisters
};

struct RouteOwnership {
    RouteOwner kind = RouteOwner::Process;
    std::string session_id;         // populated for Session and Service
    uint64_t service_handle = 0;    // populated for Service only
};
```

`RouteSpec` gains a `RouteOwnership owner;` field. `add_route(spec, principal)` is extended to accept ownership context; existing callers default to `RouteOwner::Process` for backward compatibility.

### 8.2 How callers determine ownership

Three categories:

- **Process-owned.** C++ code in `default_service.cpp` / `mcp_server.cpp` registers audit and bootstrap routes at server start. These remain immortal. The default `RouteOwner::Process` covers the existing call sites without a code change.
- **Session-owned.** TIL primitives that wrap `add_route` (`channel-tap-nats`, `obs-loop-channels`, `channel-add-transform`, etc.) read `ctx.session_id()` and pass it as the ownership context. The `ExecutionContext` already carries enough state to identify the calling session — verify the accessor exists at implementation time; if not, the implementation plan adds it.
- **Service-owned.** When a service handler runs on the per-service worker thread, the `ServiceWorkerContext` (facility F1, see §11) carries both the registrant's `session_id` AND the `service_handle`. Any `add_route` call from inside the handler picks up `RouteOwner::Service` automatically through the same ctx-introspection path. Handlers don't need a new TIL word for this — `channel-tap-nats` and friends DTRT.

### 8.3 Cleanup triggers

**Session destruction** (`Session::~Session()`):
1. Look up all services owned by this session (registry has a session_id → service_handles index).
   - Non-detached services: cascade `service-unregister` for each (which triggers their own route cleanup per the next bullet).
   - Detached services: transfer to anchor session per §7 detach lifecycle.
2. Look up all routes owned by this session (channel service has a session_id → route_handles index).
3. `remove_route(handle)` for each. The dispatcher's existing route-removal flow handles the rest.

**Service unregister** (`service-unregister` or via cascade above):
1. Look up all routes owned by this service-handle.
2. `remove_route(handle)` for each. Includes both the register-time setup routes and any per-call routes that leaked from this service.
3. Worker thread join + queue drain, per §7 unregister.

**Detached service whose registrant session ends:**
1. Routes owned by the service stay; ownership now traces to the anchor session.
2. Admin (`services_admin` role) can `service-unregister` the detached service, which triggers route cleanup as above.

### 8.4 Per-call leak — bounded but not eliminated

This design bounds per-call route leaks to **the lifetime of the service**, not the lifetime of the process. A handler that installs N routes per call and never removes them piles up N×(call count) routes — but they all disappear at service-unregister. Acceptable for v1.

For services that need per-call cleanup (e.g., handler taps a unique NATS subject per call), the handler is responsible for symmetric `remove_route` at end of call. This matches the existing Manifold pattern: callers of `add_route` are expected to call `remove_route` when done.

If per-call leaks become a real problem in practice, a future facility would be: introspect "routes installed during this `service-call`" via a per-call route-installation set on `ServiceWorkerContext`; auto-remove at handler exit. Defer until benchmarks or operational pain demand it.

### 8.5 Indices required

To make the cleanup triggers efficient, two new reverse indices on `ChannelService`:

- `routes_by_session: hash_map<string, vector<RouteHandle>>` — populated on `add_route` when owner is Session or Service; consulted by session destruction.
- `routes_by_service: hash_map<uint64_t, vector<RouteHandle>>` — populated on `add_route` when owner is Service; consulted by service unregister.

Indices are mutated under the existing `mu_` mutex on `DefaultChannelService`; no new locking primitives.

### 8.6 What this DOESN'T cover

- **Routes a handler installs into another session's namespace.** A handler that taps a channel pattern matching another session's traffic doesn't leak into the other session's ownership; the route still belongs to the service that installed it. Cross-session impact is a routing concern (A1's `target_session_id`), not an ownership concern.
- **Loops** (`obs-loop-channels`) — installed via `LoopHandle`, not `RouteHandle`. Loops have their own removal path (`channel-remove-loop`); the same ownership tracking should apply (`LoopOwnership` mirrors `RouteOwnership`). Implementation-time TODO; same design.
- **Subscriptions** (the `observe()` path that returns a HeapObservable) — not routes. Subscriptions are owned by the HeapObservable refcount; when the subscriber drops the observable, the subscription releases. No additional cleanup needed.

---

## 9. RBAC

New fields in `RolePermissions` (per `20260426B` §5 "Layer B" RBAC sketch, validated):

```cpp
bool services_enabled = false;
bool services_register = false;
bool services_detach = false;
std::vector<ServiceGrant> services_call_grants;   // pattern + effect
bool services_admin = false;
```

`ServiceGrant` mirrors `ChannelGrant`'s shape (pattern + allow/deny). Unlike channels, services have a single "callable?" bit per grant — no `actions` bitmask (services are call-only from the caller's perspective; register / detach / admin are separate role bits).

**Reserved name patterns** (`etil.system.*`) bypass `services_register` but require `services_admin`. Prevents random sessions from hijacking system-level service names.

**Hard-wired no-op:** if `services_enabled = false` for either caller or owner, the operation fails with an actionable error per `feedback_actionable_errors.md`. Pattern matches existing `channels_enabled` checks.

**Audit trail:** every register / unregister / detach / call publishes onto `etil.aaa.audit.service.{registered, unregistered, detached, called}`. Matches the existing channel-audit pattern; reuses Manifold's audit infrastructure.

---

## 10. Failure modes

| Failure | Detected where | Behavior |
|---|---|---|
| Service not found | caller-side, before enqueue | `service-call` pushes `false` (conditional-return convention); error message names the service and points at `service-list` |
| RBAC denial | caller-side, before enqueue | `service-call` pushes `false`; error names the missing role grant and the role name |
| Queue full | caller-side, after enqueue attempt | moodycamel ConcurrentQueue is unbounded; we'd see this only if memory-pressure imposes a soft cap. Defer until benchmarks show a need. |
| Caller-side deadline expiry | caller-side, on `wait_until` timeout | `service-call` pushes `false`; cancellation flag set so handler's eventual reply is dropped |
| Handler crashed | worker-side, exception caught | `reply_promise` resolved with exception; caller sees `false` + error message naming the service and the exception; service.exceptions counter bumped |
| Handler returned without `service-reply` | worker-side, post-handler check | Reply promise resolved with "handler did not call service-reply" error; same caller path as crash |
| Registry-side unregister during in-flight call | worker-side, drain | All pending requests get "service unregistered" reply; in-flight requests are allowed to complete (bounded by deadline) |
| Owner session destroyed | `Session::~Session()` | Cleanup hook unregisters all non-detached owned services |
| Anchor session unavailable for detach (v1 limit) | register-time when `detached` is requested before anchor session is ready | Detach fails with "detach not yet supported"; registrant sees explicit error |

All caller-facing errors follow `feedback_actionable_errors.md`: include the word, the service name, the failing action, and the remediation step (e.g., "use service-list to see registered services" / "ask role-admin to grant services_call for pattern X").

---

## 11. Internal facilities that emerge

This is the section the rethink (`20260502C` §4) said would surface the actual primitives Layer B needs. They are:

### F1. Per-handler `ExecutionContext` factory

The handler runs on a per-service worker thread, not on the owner session's interpret thread. It needs an `ExecutionContext` that:

- **Shares heavy state** with the owner session: `Dictionary`, `EvolutionEngine`, `ChannelService`. These are pointer-shared; the handler reads (and may mutate, transactionally) the same dictionary the owner has.
- **Has its own data stack and call stack.** Handlers must not corrupt the owner session's REPL stack.
- **Has the registrant's `RolePermissions` (snapshot)** set as `ctx.permissions()`, restored on exit. This is the "A5-equivalent" — but it's an internal facility of the service worker, not a Manifold-level concept.
- **Has a tee'd `out_`** that splits stdout to the *caller's* `out_` (so the operator sees what their call produced) and discards / drops the registrant's own logger destination. This is the "A3-equivalent" — but it's an output-tee on the worker ctx, not a sink-side wrapper.

Implementation sketch: `ServiceWorkerContext` is a thin wrapper around `ExecutionContext` that the worker thread instantiates per-request. Most state pointers are aliases; only the stacks and the permissions / out_ swap-on-entry are per-request.

### F2. Request-id-to-promise registry

When the handler calls `service-reply`, the registry needs to find the matching `std::promise` to resolve. Either:

- **(P1)** The worker thread holds the in-flight request's promise as a thread-local; `service-reply` from the worker reads it directly. Simplest. Limit: handler can only reply to "the request currently being handled"; cannot reply to multiple requests in parallel from one handler invocation. Acceptable for v1.
- **(P2)** Global hash-map `{request_id -> promise}` keyed by the request_id parameter `service-reply` takes. Allows handlers to reply out-of-order. Heavier; defer unless P1 turns out to be limiting.

Go with P1. `service-reply ( request-id result-map -- )` accepts a request_id arg for symmetry / future-compat, but v1 ignores it and replies to the current in-flight request always; logs a warning if the arg doesn't match.

### F3. Reply channel naming convention (NOT NEEDED)

`20260426B` §5 proposed `etil.service.reply.<owner_sid>.<request_id>`. The new design uses `std::promise` directly (§5 last bullet), so no reply channel is needed. The audit channel `etil.aaa.audit.service.called` is the only Manifold artifact a service-call generates.

### F4. Anchor session for detached services

Server-internal pseudo-session that owns detached services after their registrant exits. Hold a `SessionBundle` snapshot (per the D3 detach option in §7). v1 limit: anchor session's bundle is empty / standalone-equivalent, so detached services can only do work that doesn't need the registrant's state.

### F5. Route attribution + cascade cleanup (the folded-in A4)

The `RouteSpec::owner` field, the two reverse indices on `ChannelService` (`routes_by_session`, `routes_by_service`), and the cascade-on-destruction logic in `Session::~Session()` and `service-unregister`. Detail in §8.

This was the A4 work item from `20260426B` §5. It was originally classified as "Layer A — independently shippable" and `20260502C` §3 deferred it to a future doc. Folding it into the Service Registry design here is the right call because:

- Without F5, the Service Registry leaks routes by construction whenever a handler installs one (§8 explanation).
- F5 also fixes the broader Manifold session-route leak that exists today for non-service callers — solving two problems with one set of indices.
- The implementation cost is small (the indices, the cascade logic, the `RouteOwnership` field on RouteSpec) compared to the design clarity it provides.

A1 (target_session_id route filter) and A2 (channels_cross_session role flag) remain out of scope per `20260502C` §3 — they are independent Layer-A primitives whose use cases are still speculative.

---

## 12. Open questions (carried into implementation review)

1. **Wall-clock cancellation inside the handler.** `pipeline-wait-timeout!` bounds the *caller's* wait. The handler thread itself can run forever if the user-code is uncooperative (runaway loop, blocking I/O). v2.15.4's tick-budget machinery applies (every TIL primitive ticks) — but a long native call from a primitive isn't bounded. Acceptable for v1; revisit if a real handler hangs.
2. **Does the handler ctx need its own `EvolutionEngine` random state?** Sharing state with the owner means parallel calls from different sessions interleave RNG draws non-deterministically. Probably fine (services are not expected to be reproducible in the same way evolution runs are), but worth testing for deterministic-fitness use cases.
3. **`service-call` from inside a handler** (cross-service composition). Allowed. The cycle-detection burden falls on Manifold's existing layer 1+2 (visited-trace + hop-TTL) only if the call path goes through a Manifold channel — which it doesn't in this design (replies are direct promises). New cycle-detection scheme needed for service-to-service: `request.call_chain` carries the chain of `(service_name, caller_session_id)` tuples; cycle-detect on insert; reject with "service call cycle detected" error.
4. **Reply marshalling for HeapObservable.** Out of scope per §1, but the design choice "reply via std::promise" makes this hard to add later. If a stream-reply use case emerges, the right primitive is `service-call-stream` returning a HeapObservable + `service-reply-chunk` from the handler. New TIL words; no retrofit on `service-call`.
5. **Per-caller rate limits / queue fairness.** moodycamel's MPMC is FIFO globally; any caller can flood. Defer until first overload incident; possible mitigation: per-caller-per-service quota (similar to `channel_publish_quota`).
6. **`service-list` and `service-stats` permissions.** Should listing all services require `services_admin`, or is "I can see what's registered" benign? Probably benign; defer to first user-facing leak concern.
7. **Detach — D1 vs D2 vs D3.** §7 picks D3 with v1 limits. Revisit when a real detached use case lands and tells us what state it needs.

---

## 13. Forward path

The next document is the implementation plan (separate file, written *after* this design is reviewed). It will:

- Cite specific source files to touch (`include/etil/services/*.hpp`, `src/services/*.cpp`, `src/mcp/auth_config.cpp`, `src/mcp/role_permissions.hpp`, `cmake/Dependencies.cmake`, `LICENSES/`).
- Specify the per-phase patch bumps and the moodycamel license-audit checklist.
- Include benchmarks (`tests/benchmark/service_rpc_latency.cpp`) with the merge-gate targets baked in as test assertions per `20260502A` §3.1 (still valid).
- Include a **"current behavior" section per touch point** confirming the pattern exists — the lesson from the `20260502B` premature-plan failure (per `20260502C` §8).
- Treat A1, A2, A4 (the *true* Layer A items per `20260502C` §3) as a **separate, future doc**, written if and when an observability use case names them.

---

## 14. Summary

- One subsystem: **Service Registry**, namespace `etil::services`.
- Backed by per-service worker threads and `moodycamel::ConcurrentQueue`.
- Replies via `std::promise`, not Manifold channels (eliminates a hop on the hot path).
- 8 TIL words: `service-{register, unregister, detach, call, call-async, reply, list, stats}`.
- 5 new RBAC fields in `RolePermissions`.
- **5 internal facilities** (F1 worker ctx factory, F2 request-id-to-promise via thread-local, F3 — nothing, F4 anchor session for detached, F5 route attribution + cascade cleanup).
- **Channel cleanup is structural** (§8): every route knows its owner (Process / Session / Service); session destruction cascades through services and routes; service unregister cascades through routes.
- The "Layer A" items A3 and A5 from `20260426B` §5 do not appear separately; their conceptual content is folded into F1 (the per-handler ctx factory).
- **A4 (session-lifecycle route cleanup) IS folded into this design** as F5 / §8 — retracts the A4 deferral in `20260502C` §3.
- A1 (target_session_id) and A2 (channels_cross_session) from `20260426B` §5 remain out of scope; future independent doc if needed.
