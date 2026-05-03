# Service Manager — Canonical Design

**Date:** 2026-05-02
**Status:** Active. Canonical design for the cross-session Service Manager. Supersedes `20260502D` (V1 design) and renders `20260502E` (V1 implementation plan) obsolete.
**Audience:** ETIL server / Manifold authors / future me
**Related:**
- `20260502C-Cross-Session-Services-Design-Rethink.md` (the rethink that retired 502A+B)
- `20260502D-Service-Registry-Design.md` (**SUPERSEDED**; V1 design — assumed registrant-coupled handlers)
- `20260502E-Service-Registry-Implementation-Plan.md` (**SUPERSEDED**; V1 plan — based on V1 design)
- `20260426A-Manifold-Cross-Session-ITC-Survey.md` (gap analysis; still valid)
- `20260426B-Cross-Session-Services-Architecture.md` §1, §3, §6 (still valid; §5 layering critique stands per `502C` §3)
- `20260429B-Manifold-E2E-Validation-Results.md` (gate-open; prerequisite cleared)

---

## 1. Why this doc exists (the V1 → V2 shift)

`20260502D` proposed per-service worker threads each with their own ExecutionContext, std::promise replies, and tight coupling to the registrant session's state. Through dialog with the user, three fundamental corrections emerged:

1. **Service is not a tenant of a session.** It's a server-wide entity that *all* sessions can call. Coupling it to the registrant session was unjustified; it warps detach semantics, creates destruction-order subtleties, and forces an aliasing model that doesn't reflect the use case.
2. **Service handler is not an interpreter.** It's just a TIL word that runs when a request arrives. The Service Manager doesn't need to be an interpreter; it needs to be a *channel-routing layer with one execution context for handler invocation*.
3. **Handlers must run in the background.** TIL subscriptions today only drain when the subscriber actively calls `obs-subscribe`. For a service to respond when the registrant is at the REPL prompt or otherwise busy, the Service Manager owns a **dedicated drain thread** that pulls requests off the request channel and invokes handlers automatically.

This doc captures the corrected design. Phase 1 work on the branch (moodycamel dependency) is no longer load-bearing; Phase 2 work (RouteOwnership cascade cleanup) is fully retained — see §13.

---

## 2. Purpose (unchanged from `502D` §1)

Multi-MCP-session cooperation: one operator, multiple TUI clients each driving a long-running interpreter session on the deployment host, services exposed by one session and called by another. Concrete patterns:

- Session A loads a 100MB corpus into a service's heap; sessions B/C call `<call> corpus.lookup …` to query without re-loading.
- Session A registers a fitness oracle; session B watches its progress; session C calls it on ad-hoc inputs.
- Session A defines a complex domain-language interpreter as a service; session B asks A's service "evaluate this expression."

**In scope:** typed request/response between sessions, RBAC-enforced, in-process, sub-50µs P99 latency target.

**Out of scope:** streaming replies (defer); cross-process services (broker path remains); A1/A2 from `20260426B` §5 (cross-session pub/sub primitives — separate independent doc when an observability use case names them).

---

## 3. Architecture

```
┌──────────────────────────────────────────────────────────────────────┐
│  McpServer (one per process)                                         │
│                                                                      │
│  ┌──────────────────┐    ┌──────────────────────────────────────┐   │
│  │  Sessions[]      │    │  ServiceManager (one per process)     │   │
│  │  (interpreter    │───►│                                       │   │
│  │   sessions, each │    │  ┌──────────────────────────────────┐│   │
│  │   with its own   │    │  │  Services map (name → entry)     ││   │
│  │   Dictionary,    │    │  │  Services-dictionary (shared)    ││   │
│  │   Interpreter,   │    │  │  ServiceExecutionContext (one)   ││   │
│  │   stack, etc.)   │    │  │  Drain thread (one)              ││   │
│  │                  │    │  │  Wildcard request subscription    ││   │
│  └──────────────────┘    │  └──────────────────────────────────┘│   │
│         │                └──────────────────────────────────────┘   │
│         │                              ▲                             │
│         │                              │ subscribes to               │
│         │                              │ etil.service.**.req          │
│         │                              │                             │
│         ▼                              │                             │
│  ┌──────────────────────────────────────────────────────────────┐   │
│  │  ChannelService (one per process)                             │   │
│  │  - request channels: etil.service.<name>.req                  │   │
│  │  - reply channels:   etil.service.<name>.reply.<request_id>   │   │
│  │  - audit channels:   etil.aaa.audit.service.{registered,...}  │   │
│  └──────────────────────────────────────────────────────────────┘   │
│                                                                      │
└──────────────────────────────────────────────────────────────────────┘
```

**Five facts that anchor the design:**

1. **`ServiceManager` is a server-wide singleton** — one per `McpServer`, parallel to `ChannelService`. Not session-owned.
2. **The manager owns ONE drain thread.** Not per-service. The thread subscribes to a wildcard pattern (`etil.service.**.req`), drains as messages arrive, dispatches to the matching service's handler.
3. **The manager owns ONE `ExecutionContext`** — the *service execution context*. Not an `Interpreter` — an `ExecutionContext`, which is the runtime substrate (data stack, call stack, dictionary reference, heap, permissions slot) without the parsing/REPL machinery. Used for ALL handler invocations; permissions and `session_id` swapped per-request.
4. **The manager owns a SHARED services-dictionary.** Bootstrapped with built-ins. Registrants compile handler source into it via `<evaluate>`. All services can call each other's helper words within this dictionary.
5. **Reply path is Manifold publish/subscribe**, not `std::promise`. A unique reply channel per request; the caller subscribes before publishing the request and drains the reply on its own thread. This adds one dispatcher hop on the reply but eliminates an entire parallel queueing/futex mechanism.

---

## 4. The user-visible model

A TIL programmer writes:

```forth
# In the OWNER session — define the handler in the services-dict.
s| : my-add-handler  ( request-args -- result-args )
     s" a" map-get
     swap s" b" map-get
     +
     map-new swap s" sum" swap map-set ; |
<evaluate>

# Get the xt of the just-defined word from the services-dict.
# <'> uses conditional-return: ( -- xt true | false )
s" my-add-handler" <'> 0= if abort" services-bundle missing my-add-handler" then

# Register it as the handler for "math.add".
s" math.add" swap <register>   # ( name xt -- handle )

# In a CALLER session (different MCP session) — call the service.
map-new 3 s" a" swap map-set 4 s" b" swap map-set
s" math.add" swap <call>       # ( name args -- result )
s" sum" map-get .                    # prints 7
```

**Observable properties:**

- The handler runs **in the Service Manager's thread + ExecutionContext**, NOT in the registrant's interpreter. The registrant can be at the REPL prompt, blocked on a long computation, or even gone (if the service is detached) — the handler still fires.
- The handler runs with **the registrant's `RolePermissions` snapshot** (captured at register time). This is what authorizes the handler's actions inside the service ctx.
- The handler runs with **the registrant's `session_id` set on the ctx** (per the user's Q3 answer). When the handler publishes on Manifold channels, those publishes carry the registrant's session_id as origin — the operator can audit "session A's service published on channel Y" cleanly.
- The handler can call **any word in the services-dictionary** (built-ins + anything any registrant has defined via `<evaluate>`). It cannot call words from the registrant's session-private dictionary.
- The handler's `type cr` output goes to **the caller's stdout** (the operator wants to see what their call produced). Achieved by swapping the manager's ctx `out_` to point at the caller's `out_` for the duration of the call.
- The caller's `<call>` blocks until the handler replies or until `pipeline-wait-timeout!` fires.

---

## 5. TIL surface

10 words. Decomposed define/register per Q2. Naming convention: **angle-bracket prefix** (`<...>`) marks every Service Manager surface word, distinguishing it visually from session-local TIL words and from Manifold's `channel-*` / `obs-*` families. The `<'>` word is the services-side analog of the standard tick `'`.

```
<evaluate>     ( source-str -- )                        # compile source into services-dict
<'>            ( word-name-str -- xt true | false )    # look up xt in services-dict (services-side tick)
<register>     ( name xt -- handle )                    # register xt as handler for name
<unregister>   ( handle -- )                            # remove handler
<detach>       ( handle -- )                            # service outlives owner session
<call>         ( name args-map -- result-map )          # synchronous; blocks
<call-async>   ( name args-map -- request-id reply-obs )# non-blocking
<reply>        ( request-id result-map -- )             # called from inside handler
<list>         ( -- array-of-maps )                     # introspection
<stats>        ( name -- map )                          # introspection per service
```

Notes:

- **`<evaluate>` is THE bridge** from session-private TIL source to the services-dict. Source is interpreted against the manager's services-dict. Definitions land there. Anything the source LEAVES on the stack is left on the *caller session's* stack, so the source can end with `' some-word` to push an xt — but the cleaner pattern is to define then `<'>` separately.
- **`<'>`** is parallel to the standard `'` (tick) but operates on the services-dict instead of the session's dict. The angle-bracket form keeps the semantic association ("`<'>` is `'` for the services namespace") while making the namespace explicit at every call site. Uses the conventional Boolean-flag-at-TOS conditional return (success: `xt true`; miss: `false`), mirroring `s'`.
- **`<call>` cycle detection** — the manager maintains a per-call `call_chain` of `(service_name, caller_session_id)`; a handler that calls another service whose handler calls back into the first detects the cycle before enqueue.
- **`<reply>`** uses a thread-local "current request_id" the manager sets before invoking the handler. The `request-id` argument is required for forward-compat (P2-style out-of-order replies in a future version) but v1 ignores it and always replies to the current in-flight request, logging a warning if the arg doesn't match.
- **Naming rationale.** The angle brackets make Service Manager calls instantly recognizable in TIL source ("this word crosses sessions"), avoid the visual overhead of a long `service-` prefix, and `<'>` preserves the convention that lookup-an-xt is spelled with a tick. The angle-bracket characters `<` and `>` are valid in TIL word names (the tokenizer treats them as ordinary characters; existing precedent: comparison ops `<`, `>`, `<=`, `>=` already use them as standalone words).

---

## 6. Data model

```cpp
namespace etil::services {

struct ServiceEntry {
    std::string                   name;
    std::string                   owner_session_id;   // captured at register; never re-resolved
    etil::mcp::RolePermissions    owner_permissions;  // captured by value
    etil::core::WordImpl*         handler_xt;         // refcounted; addref on register, release on unregister
    bool                          detached = false;
    std::atomic<size_t>           in_flight{0};
    std::atomic<uint64_t>         total_handled{0};
    std::atomic<uint64_t>         total_failed{0};
    std::chrono::system_clock::time_point created_at;
    std::chrono::steady_clock::time_point last_request_at;
};

struct ServiceRequest {
    uint64_t                                                request_id;
    std::string                                             caller_session_id;
    HeapMap*                                                args;          // refcount transferred from caller
    std::string                                             reply_channel; // etil.service.<name>.reply.<request_id>
    std::optional<std::chrono::steady_clock::time_point>    deadline;
    // Cycle detection state (call chain so far)
    std::vector<std::pair<std::string, std::string>>        call_chain;
};

class ServiceManager {
public:
    explicit ServiceManager(ChannelService* channels,
                            Dictionary&      services_dict);
    ~ServiceManager();

    // TIL-side surface (called from caller session's interpreter)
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

    // Cleanup hook — called from Session::~Session()
    void on_session_destroyed(const std::string& session_id);

    Dictionary& services_dict() { return services_dict_; }

private:
    void drain_loop();                  // runs on drain_thread_
    void invoke_handler(ServiceEntry& entry, ServiceRequest& req);

    ChannelService*               channels_;
    Dictionary&                   services_dict_;
    std::unique_ptr<ExecutionContext> service_ctx_;     // F1 — manager-owned
    std::thread                   drain_thread_;       // F2 — single drain worker
    std::atomic<bool>             stop_flag_{false};
    // Wildcard subscription handle (subscribes to etil.service.**.req at construction)
    RouteHandle                   wildcard_route_;
    std::shared_ptr<ChannelSubject> wildcard_subject_;

    mutable absl::Mutex           mu_;
    absl::flat_hash_map<std::string, std::unique_ptr<ServiceEntry>> services_ ABSL_GUARDED_BY(mu_);
    absl::flat_hash_map<std::string, std::vector<std::string>>      services_by_session_ ABSL_GUARDED_BY(mu_);

    std::atomic<uint64_t>         next_request_id_{1};

    // Currently-handling request — set by drain thread before invoke;
    // read by <reply> (which runs on the same thread).
    thread_local static ServiceRequest* current_request_;
};

} // namespace etil::services
```

**Key choices:**

- `owner_permissions` snapshot by value. If the registrant's role is later edited, the in-flight service does NOT pick up the change. (Same as `502D`.)
- `handler_xt` refcounted. Released on unregister.
- `services_by_session_` reverse index — `Session::~Session()` cleanup looks up which services this session registered, cascades unregisters for non-detached.
- `wildcard_subject_` — the manager's drain thread reads from this. Single subscription matches all `etil.service.*.req` channels.
- `current_request_` thread-local — `<reply>` consults it. P1 strategy from `502D` §11 F2 (one in-flight request per call, no per-id lookup).

---

## 7. Hot path

`<call> name args-map` (caller side):

1. Look up `name` in `services_` (read under `mu_`); fast hash-map.
2. RBAC check: `caller.permissions->services_call_grants` pattern-match. Audit fires either way.
3. Allocate `ServiceRequest` on the heap. Populate fresh `request_id`, caller's session_id, args refcount-transfer, deadline (now + `pipeline-wait-timeout!`), reply_channel = `"etil.service." + name + ".reply." + to_string(request_id)`.
4. Subscribe to the reply channel via `channels_->observe(reply_channel, caller.permissions)`.
5. Publish the request on `"etil.service." + name + ".req"` with the request payload encoded into the message body (HeapMap serialized to JSON or carried as a typed payload; choose at implementation time).
6. Drain the reply subscription with `obs-subscribe ['] reply-capture` for ONE message, honoring the deadline. The drain runs on the caller's thread.
7. On reply: extract result-map, remove the reply route (`channels_->remove_route(reply_handle)`), release the request, push the result.
8. On timeout: same cleanup, push false (per conditional-return convention).

Manager drain thread (one global loop):

1. Drain wildcard subject for next message.
2. Parse channel name → service_name. Look up `services_[service_name]`.
3. If not found, audit + drop (race condition: caller published just before unregister).
4. Decode args from message payload back into HeapMap.
5. Set `current_request_` thread-local to the request.
6. Save `service_ctx_->permissions()` and `session_id()`. Set them to `entry.owner_permissions` and `entry.owner_session_id` (per Q3).
7. Save `service_ctx_->out_`. Set it to caller's stdout (looked up from McpServer's session map by caller_session_id).
8. Execute `entry.handler_xt` against `service_ctx_`. Handler runs; calls `<reply>` which publishes on the reply channel; returns.
9. Restore `out_`, `session_id`, `permissions`. Clear `current_request_`. Bump counters.

Failure modes per §11.

---

## 8. Lifecycle

**Define a handler:**

```forth
s| : my-handler ( args ) ... ; |  <evaluate>
```

The source is interpreted against `services_dict_` on the caller session's thread (caller's interpret-tool worker thread or REPL thread). Definitions land in the services-dict permanently. `<evaluate>` does NOT spawn the manager's drain thread — that's already running.

**Register:**

```forth
s" my-handler" <'>   # ( -- xt true | false )
0= if abort" services-bundle missing my-handler" then
s" math.add" swap <register>   # ( name xt -- handle )
```

- RBAC: requires `services_enabled` AND `services_register`.
- Captures `owner_permissions = caller.permissions` (by value), `owner_session_id = caller.session_id`.
- Refcounts `handler_xt`.
- Inserts into `services_` map and `services_by_session_` index.
- Audit on `etil.aaa.audit.service.registered`.
- Returns integer handle.

**Unregister:**

- RBAC: caller must be owner_session OR have `services_admin`.
- Removes from maps. Releases handler_xt refcount.
- Cascades route cleanup via `channels_->routes_for_service(handle.id)` and `remove_route` on each (per Phase 2's RouteOwnership). Catches any routes the handler installed during register-time setup.
- In-flight requests for this service: their replies are silently dropped (caller will time out and clean up its own reply route); future enqueues fail with "service unregistered" reply.
- Audit on `etil.aaa.audit.service.unregistered`.

**Detach:**

- RBAC: `services_detach` permission.
- Sets `entry.detached = true`. The owner_session_id stays in the entry as historical metadata but no longer triggers cleanup on session destruction.
- Audit on `etil.aaa.audit.service.detached`.
- Detached services trivially work: handler_xt lives in the services-dict (which the manager owns), captured permissions live on the entry. No anchor-session machinery needed.

**Owner session destruction** (`Session::~Session()`):

1. Call `services_->on_session_destroyed(this->id)`:
   - Look up `services_by_session_[this->id]`.
   - For each service: if `detached == false`, unregister (cascading per above). If `detached == true`, skip.
   - Remove the session from `services_by_session_`.
2. Call `channels_->routes_for_session(this->id)` and `remove_route` for each. Cleans up any session-owned routes (TUI taps, etc.) that aren't otherwise covered.

Order matters: services first (their unregister cascades to service-owned routes via `routes_for_service`); then plain session-owned routes. Both are bounded (no unbounded loops).

---

## 9. RBAC

Five fields in `RolePermissions` (already shipped Phase 2 v2.16.2):

```cpp
bool services_enabled  = false;             // master switch
bool services_register = false;             // may register at all
bool services_detach   = false;             // may detach
std::vector<ServiceGrant> services_call_grants;  // pattern + allow/deny
bool services_admin    = false;             // list/stats/admin
```

RBAC checks at TIL primitive entry, before any work. Pattern from `feedback_actionable_errors.md`: error message names the word, the missing permission, and the remediation (TIL form for role-admin words OR roles.json edit + restart).

`services_admin` is required to:
- `<unregister>` a service the caller didn't register (admin-side cleanup of orphans).
- Register names matching reserved patterns (e.g., `etil.system.*`).
- Always allowed `<list>` / `<stats>` regardless of services_enabled (defer until a leak concern emerges; current default = anyone with `services_enabled` can list).

---

## 10. Channel cleanup (folded-in A4, already shipped Phase 2 v2.16.2)

The `RouteOwnership` machinery shipped in Phase 2 covers this design unchanged:

- **Routes the manager itself installs** (the wildcard request-channel subscription, audit channels) — `RouteOwner::Process`. Immortal.
- **Routes a service handler installs during execution** — `RouteOwner::Service`, with `service_handle` populated; `session_id` populated with the registrant's session_id (per Q3). Two-way indexing (by session AND by service) means: if registrant session ends and service is non-detached → cascade via session index; if service is unregistered → cascade via service index.
- **Routes a caller installs** (e.g., the per-call reply channel subscription) — `RouteOwner::Session`, caller's session_id. Caller's `<call>` removes the reply route on completion or timeout. If caller's session dies mid-call, the cascade in `Session::~Session()` cleans up.

No new cleanup code needed in this design beyond what Phase 2 already shipped.

---

## 11. Failure modes

| Failure | Detected | Behavior |
|---|---|---|
| Service not found at call time | caller pre-enqueue | `<call>` pushes false; error names the service; pointer to `<list>` |
| RBAC denial (services_enabled / call_grants) | caller pre-enqueue | `<call>` pushes false; error names missing permission |
| Caller deadline expiry | caller `obs-subscribe` drain | `<call>` removes reply route, pushes false; eventual handler reply silently dropped |
| Manager drain thread can't decode request payload | drain thread | Skips message, audits on `etil.aaa.audit.service.malformed-request` |
| Handler throws / faults | drain thread try-catch | Reply published with `{error: "<reason>"}`; service.total_failed++ |
| Handler doesn't call <reply> | drain thread post-handler check | Reply with `{error: "handler did not call <reply>"}` |
| Service unregistered mid-flight | caller (via timeout) + drain thread (looking up unknown service) | Both paths handled symmetrically |
| Service handler invokes <call> recursively, creating cycle | call_chain check in caller pre-enqueue | `<call>` pushes false; error names the cycle |
| Owner session destroyed | `Session::~Session()` → `services_->on_session_destroyed` | Cascade-unregister non-detached services; preserve detached |

---

## 12. Internal facilities (the F-list, V2)

- **F1: `ServiceExecutionContext`** — single `ExecutionContext` owned by the `ServiceManager`. NOT an `Interpreter`. Has its own data stack, call stack, and points at the services-dictionary. The `permissions` and `session_id` are swapped per-handler-invocation (RAII guard); `out_` is swapped to point at the caller's stdout for the duration. Refcounted heap state (HeapMap, etc.) is global to the process so no copying needed.
- **F2: Drain thread** — single `std::thread` owned by `ServiceManager`. Runs `drain_loop()` for the manager's lifetime. Subscribes to `etil.service.**.req` (wildcard) and processes one message at a time. Bounded shutdown matching `ThreadDispatcher::shutdown` discipline (set stop, wake via `obs-stop` or sentinel, join with timeout-then-detach).
- **F3: Services-dictionary** — a `Dictionary` instance owned by `ServiceManager`. Bootstrapped with built-ins by the same code that bootstraps session dictionaries (factor out the bootstrap into a callable function). Registrants compile their handler source into it via `<evaluate>`. Visible only via `<'>`; sessions cannot otherwise reach into it.
- **F4: RouteOwnership cascade** — already shipped Phase 2 v2.16.2. Covers cleanup with no additional code in this design.

What's gone vs `502D` §11:
- F1 was per-service ctx; now ONE ctx total.
- F2 was per-service worker thread; now ONE thread total.
- F3 was nothing (replies via `std::promise`); now F3 is the services-dictionary, and reply path uses Manifold subscriptions.
- F4 was anchor-session for detached services; now gone — detached services need no anchor since they're already self-contained in the manager's state.
- F5 was route attribution; renamed to F4 here (it's still the cleanup mechanism, just the only cleanup mechanism we need).

---

## 13. Implications for the in-flight branch

The `cross-session-services` branch has v2.16.0 (bump), v2.16.1 (Phase 1 — moodycamel), v2.16.2 (Phase 2 — RolePermissions+RouteOwnership) committed locally.

- **v2.16.0** (minor bump): keep.
- **v2.16.1** (moodycamel): **NO LONGER LOAD-BEARING**. The Service Manager doesn't use moodycamel — its drain thread reads from a Manifold subscription, not an MPMC queue. Two options:
  - **(K1) Keep dormant** — the dependency lands but nothing imports `<concurrentqueue.h>`. ~30 LOC of CMake + a vendored LICENSE file. Minor cost; might be useful for future work.
  - **(K2) Revert** — `git revert ff65c96` (or rebase the commit out before push). Cleaner; one less unused dep on the branch.
- **v2.16.2** (RolePermissions services_* + RouteOwnership + reverse indices): **fully retained**. Every piece is used by this design exactly as written.

Decision on K1/K2 carries forward to the next implementation plan (502G — to be written after this design is reviewed).

---

## 14. Open questions

Mostly unchanged from `502D` §12, with two new entries:

1. **Wall-clock cancellation inside the handler** — `pipeline-wait-timeout!` covers the *caller's* wait. The drain thread's handler-invocation can run forever if the handler is uncooperative. Tick-budget machinery from v2.15.4 applies (every TIL primitive ticks); a runaway native call from a primitive isn't bounded. Acceptable for v1.
2. **EvolutionEngine in the services-dict context** — does the manager's `ExecutionContext` get an `EvolutionEngine`? Lazy or eager? Probably yes (services that do evolution work need it); decide between "shared with the server's engine" or "manager has its own". Defer to implementation time.
3. **Service-to-service cycle detection** — implemented in §5/§7 via call_chain. Tested in implementation plan.
4. **HeapObservable streaming replies** — out of scope; future `<call-stream>` if requested.
5. **Per-caller rate limits** — defer to first overload incident.
6. **`<list>` admin permissions** — v1: any session with `services_enabled` can list. Revisit if leak emerges.
7. **NEW: `<evaluate>` source compilation context** — when source is interpreted, what `ExecutionContext` is used? Probably a **transient ctx pointing at the services-dict**, distinct from the manager's drain-thread ctx (so a registrant's `<evaluate>` doesn't interfere with an in-flight handler invocation). Implementation will need to confirm.
8. **NEW: Services-dict bootstrap** — what built-ins land in the services-dict? Probably the same set as session dicts (numerics, stack ops, control flow, map/array/string ops, channel ops). Refactor the existing bootstrap call to operate on a parameter Dictionary instead of always the session's. Touch points TBD at implementation time.

---

## 15. Forward path

`20260502E` (V1 implementation plan) is **superseded** by this design's existence and will be replaced by a new implementation plan (target name: `20260502G-Service-Manager-Implementation-Plan.md`) written *after* this design is reviewed.

The new plan will:

- Cite specific source files to touch (now including `include/etil/services/service_manager.hpp`, `src/services/service_manager.cpp`, the bootstrap-Dictionary refactor, ServiceManager wiring into McpServer, etc.).
- Specify per-phase patch bumps starting from **v2.16.3** (since v2.16.0–v2.16.2 are already on the branch).
- Include a **"current behavior" section per touch point** — the lesson from `502B`'s premature-failure carries forward.
- Include benchmarks with the merge-gate numerical targets (P50 < 10µs, P99 < 50µs intra-process; Manifold publish > 1M msg/s).
- Make the K1/K2 decision concrete (revert v2.16.1 or keep dormant).

Estimated phase shape (refine in the plan):

- Phase 3 (v2.16.3): Bootstrap-Dictionary refactor + services-dictionary instantiation + `<evaluate>` + `<'>`. Tests: round-trip a TIL definition through the services-dict.
- Phase 4 (v2.16.4): `ServiceManager` core types + drain thread + wildcard subscription + handler invocation under swapped-permissions/session_id ctx. No TIL `<register>` yet — drive via C++ test fixtures.
- Phase 5 (v2.16.5): TIL `<register>` + `<unregister>` + `<call>` + `<reply>` + cycle detection.
- Phase 6 (v2.16.6): `<call-async>` + `<detach>` + `<list>` + `<stats>`.
- Phase 7 (v2.16.7): Benchmarks (merge gate).
- Phase 8 (v2.16.8): README + CLAUDE.md + multi-session E2E + super-push.

Total: 6 patch commits (was 7 in `502E`; one fewer because moodycamel work is folded into the K1/K2 decision rather than its own phase).

---

## 16. Summary

- One subsystem: **`etil::services::ServiceManager`**. Server-wide singleton.
- **Single drain thread + single `ExecutionContext`** owned by the manager. Not an Interpreter.
- **Shared services-dictionary** that all registrants compile into via `<evaluate>`.
- **10 TIL words**: `service-{evaluate, tick, register, unregister, detach, call, call-async, reply, list, stats}`.
- **5 RBAC fields** in `RolePermissions` — already shipped Phase 2 (v2.16.2).
- **4 internal facilities** (F1 ServiceExecutionContext, F2 drain thread, F3 services-dict, F4 RouteOwnership cascade — F4 already shipped).
- **Replies via Manifold subscriptions** (not `std::promise`). Eliminates a parallel queueing mechanism.
- **Handler publishes carry the registrant's session_id** as origin (Q3).
- **moodycamel dependency is no longer load-bearing.** K1/K2 to decide.
- The "Layer A" items A3 and A5 from `20260426B` §5 still don't appear separately; A5's conceptual content is folded into F1's per-call permissions+session_id swap. A1 and A2 remain out of scope.
