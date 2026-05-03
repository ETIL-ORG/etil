# Service Manager — Implementation Plan

**Date:** 2026-05-02
**Status:** Active. Implements `20260502F` (canonical Service Manager design — V2).
**Audience:** ETIL server / Manifold authors / future me (the executor)
**Related:**
- `20260502F-Service-Manager-Design.md` (canonical design)
- `20260502E-Service-Registry-Implementation-Plan.md` (**SUPERSEDED**; V1 plan)
- `20260403A-feature-branch-workflow.md` (branch + version conventions)
- `~/.claude/projects/-home-mdeazley/memory/feedback_branch_land_in_flight_first.md`
- `~/.claude/projects/-home-mdeazley/memory/feedback_actionable_errors.md`
- `~/.claude/projects/-home-mdeazley/memory/feedback_no_direct_stdio_logging.md`

This plan supersedes `20260502E`. It carries the v0/v1 lesson per `502C` §8 + `502F` §15: **each touch point includes a "Current behavior" subsection** that confirms the cited code pattern exists. Plus the design corrections from `502F`:

- One drain thread + one `ExecutionContext` (manager-owned), NOT per-service.
- Shared services-dictionary; registrants compile via `<evaluate>`.
- Replies via Manifold subscriptions, NOT `std::promise`.
- Handler ctx carries the registrant's `session_id` (Q3) so publishes attribute correctly.
- moodycamel was reverted (K2 chosen). Phase 2 (RouteOwnership) carries forward unchanged.

---

## 1. Scope

Implement everything in `20260502F`:

- 10 TIL words: `service-{evaluate, tick, register, unregister, detach, call, call-async, reply, list, stats}`
- New subsystem `etil::services` (header + impl + tests + benchmarks)
- `ServiceManager` singleton parallel to `ChannelService` on `McpServer`
- One drain thread that subscribes to `etil.service.**.req` (wildcard) and dispatches to handlers
- Manager-owned `InterpreterBundle` (services-bundle): Dictionary, Interpreter, EvolutionEngine, SelectionEngine. The Interpreter is used by `<evaluate>` for compilation AND by the drain thread for handler invocation. Single bundle per server.
- Cycle detection for <call> → <call> (via per-call `call_chain`)
- Audit publications on `etil.aaa.audit.service.{registered, unregistered, detached, called, malformed-request}`
- Benchmarks landing as a **measurement substrate** (not a merge gate at this implementation stage). Targets from 502F §16 (P50 < 10µs / P99 < 50µs intra-process <call>; Manifold publish > 1M msg/s) are aspirational — captured numbers from Phase 7 will inform future tuning rather than blocking the branch.

**Out of scope** (per `502F` §1, §14): streaming replies, cross-process services, A1/A2 from `20260426B` §5 (separate future doc), per-caller rate limits, services_admin UI tooling.

---

## 2. Branch + version strategy

The `cross-session-services` branch already has 5 commits ahead of master:

```
0f7d4cd  v2.16.3  Revert moodycamel (K2 per 502F §13)
abee225          docs: 20260502F canonical Service Manager design
75c545b  v2.16.2  Phase 2 — RolePermissions services_* + RouteSpec ownership + reverse indices
ff65c96  v2.16.1  Phase 1 — moodycamel ConcurrentQueue dependency landing  (reverted in v2.16.3)
91e0447  v2.16.0  Bump version
```

This plan adds 6 more patch commits:

- **v2.16.4** — Phase 3: bootstrap-Dictionary refactor + services-bundle + `<evaluate>` + `<'>`
- **v2.16.5** — Phase 4: `ServiceManager` core (types, drain thread, wildcard subscription, handler invocation under swapped permissions/session_id ctx). Driven via C++ test fixtures (no TIL register/call yet).
- **v2.16.6** — Phase 5: TIL `<register>`, `<unregister>`, `<call>`, `<reply>` + cycle detection
- **v2.16.7** — Phase 6: TIL `<call-async>`, `<detach>`, `<list>`, `<stats>`
- **v2.16.8** — Phase 7: Benchmarks (`tests/benchmark/service_rpc_latency.cpp` + `manifold_throughput.cpp`). Measurement substrate; numbers inform future tuning, not a merge gate at this implementation stage.
- **v2.16.9** — Phase 8: README + CLAUDE.md + multi-session E2E + super-push prep

Single `ETIL_GIT_REMOTE=<deploy-remote> super-push.sh` at the end. CI green → `github-push.sh`.

If a phase exceeds expected LOC by >50%, split at sensible boundaries (Phase 4 most likely candidate — see §6).

---

## 3. Phase 3 — Bootstrap-Dictionary refactor + services-bundle + <evaluate> / <'>

**v2.16.4.**

**Goal:** the Service Manager exists as a server-wide subsystem holding its own `InterpreterBundle` (services-bundle). TIL words `<evaluate>` and `<'>` work — they compile/look-up against the services-bundle's Dictionary. No registry yet, no drain thread yet, no `<register>` yet.

**Current behavior (verified):**

- `bootstrap_interpreter(mode, out, err, startup_files)` lives at `include/etil/core/interpreter_bootstrap.hpp:73`. Returns a `unique_ptr<InterpreterBundle>` (Dictionary + Interpreter + Selection + Evolution). Used today by `examples/simple_repl.cpp:404` (REPL) and `src/mcp/session.cpp` (each MCP session creates one). **No refactor needed** — this function is exactly what we want; we'll call it for the services-bundle the same way.
- `Interpreter::evaluate_string(const std::string& code)` lives at `include/etil/core/interpreter.hpp:59`. Already used by the MCP `interpret` tool (via the v2.14.1 fix). We'll call it from `<evaluate>` to compile source into the services-bundle's Dictionary.
- `Dictionary::lookup(const std::string& name)` returns `std::optional<WordImpl*>` (verify exact signature at implementation; the existing `prim_tick` uses it). We'll use the same call from `<'>`.
- `McpServer` is constructed in `src/mcp/mcp_server.cpp`; `channels_` is instantiated near the top of the constructor. The parallel `services_` field will be instantiated right after `channels_`.

**Files to add:**

- `include/etil/services/service_manager.hpp` — declares `ServiceManager` (just the bundle holder + `dict()` accessor for now; full registry lands in Phase 4).
- `src/services/service_manager.cpp` — implements the constructor (calls `bootstrap_interpreter(BootstrapMode::Mcp, ...)` for the services-bundle).
- `include/etil/services/service_primitives.hpp` — declarations of `prim_service_evaluate`, `prim_service_tick`.
- `src/services/service_primitives.cpp` — implementations.
- `tests/unit/test_service_evaluate.cpp` — round-trip a TIL definition through the services-bundle.

**Files to modify:**

- `include/etil/mcp/mcp_server.hpp` — add `etil::services::ServiceManager& services()` accessor and `services_` field.
- `src/mcp/mcp_server.cpp` — instantiate `ServiceManager` after `channels_` in the constructor; pass `channels_.get()` to its constructor (Phase 4 will use the channel ref; Phase 3 stores it for forward-compat).
- `include/etil/core/execution_context.hpp` — add `etil::services::ServiceManager* services()` accessor parallel to `channels()` (line 315). Forward-declare in `etil::services` namespace.
- `src/core/execution_context.cpp` — wire the accessor.
- `src/mcp/tool_handlers.cpp` (or wherever per-call ExecutionContext is set up) — set `ctx.set_services(server->services_.get())` on per-call ctx setup, parallel to the existing `set_channels` call.
- `src/core/primitives.cpp` — register `<evaluate>` and `<'>` in `prim_table[]`.
- `src/CMakeLists.txt` — add new `ETIL_SERVICES_SOURCES` list, gated on a new `option(ETIL_BUILD_SERVICES "Build cross-session Service Registry" ON)` — re-add the option that was reverted in v2.16.3.
- `data/help.til` — help metadata for the 2 new words.
- `tests/CMakeLists.txt` — add `unit/test_service_evaluate.cpp` to `etil_tests`.
- `tests/unit/test_primitives.cpp` — bump `concept_count` expectation by 2 (now 397 → 399).

**Implementation note:** the `ETIL_BUILD_SERVICES` option re-enters here. The v2.16.3 revert removed it because moodycamel was the only consumer; now Phase 3+ are the consumers. The option is gated against `ETIL_WASM_TARGET` (services use threading; not WASM-compatible).

**TIL surface:**

```
<evaluate> ( source-str -- )
    Compile source against the services-bundle's Dictionary.
    Definitions land there, not in the caller's session dict.
    Anything the source leaves on the stack is left on the CALLER's stack.

<'> ( word-name-str -- xt true | false )
    Look up word-name in the services-bundle's Dictionary.
    Conventional Boolean-flag-at-TOS conditional return: success
    pushes (xt, true), miss pushes (false). Mirrors s'.
```

**Permission:** `services_enabled` required for both words (per `502F` §9).

**Test plan (`tests/unit/test_service_evaluate.cpp`):**

- Compile a simple definition via `<evaluate>`: assert it lands in services-bundle's Dictionary, NOT in the caller's dict.
- `<'>` on a previously-defined word pushes (xt, true).
- `<'>` on an undefined word pushes (false) — no xt.
- `<evaluate>` followed by direct execution via `execute_xt` (C++ side) — confirm the xt is callable.

**Change shape:** ~250 LOC + tests.

---

## 4. Phase 4 — ServiceManager core (drain thread + handler invocation)

**v2.16.5.**

**Goal:** the manager's drain thread runs. It subscribes to `etil.service.**.req`, drains messages, looks up the matching service entry, swaps in registrant's permissions + session_id, invokes the handler-xt, restores ctx state. No TIL `<register>` yet — driven by C++ test fixtures.

**Current behavior (verified):**

- `ChannelService::observe(pattern, principal)` returns `shared_ptr<HeapObservable>` per `include/etil/manifold/service.hpp:133-135`. The wildcard `etil.service.**.req` will be the manager's subscription pattern.
- `HeapObservable` drain happens via `obs-subscribe` (TIL) or directly via `execute_pipeline` (C++) — verified during the 20260429A async-pipeline gap work. The manager's drain thread will use the C++ path, calling `execute_pipeline` against its own pipeline + observer.
- `ExecutionContext::permissions()` and `set_permissions()` exist (line 315/316). `session_id()` and `set_session_id()` exist (line 336/337). RAII guard pattern: save/swap on entry, restore on exit; matches the v2.15.4 `pipeline-wait-timeout!` deadline-restore pattern.
- `WordImpl::FunctionPtr` for built-in primitives is `bool(*)(ExecutionContext&)`. Compiled-body invocation goes through `Interpreter::execute_xt(WordImpl* xt)` (verify exact name; if absent, `Interpreter` has equivalent by-name).

**Files to add:**

- Extend `include/etil/services/service_manager.hpp` with: `ServiceEntry`, `ServiceRequest`, `ServiceHandle` types; `register_handler` / `dispatch_request` / `unregister_handler` private methods (called from C++ tests in this phase, from TIL primitives in Phase 5).
- Extend `src/services/service_manager.cpp` with: drain thread + `drain_loop()`, wildcard subscription setup at construction, RAII permissions/session_id/out_ swap during `invoke_handler`.
- `tests/unit/test_service_manager_core.cpp` — C++ tests for the dispatch loop using direct C++ register / call.

**Files to modify:**

- `include/etil/manifold/sinks.hpp` — add a `make_subject_sink_for(shared_ptr<ChannelSubject>)` helper if not already public (verify; observable_primitives uses it internally). The manager needs a subject it can read from in its drain loop.
- `tests/CMakeLists.txt` — add `unit/test_service_manager_core.cpp`.

**Cycle detection** lives here as part of the dispatch path: each `ServiceRequest` carries `vector<pair<service_name, caller_session_id>> call_chain`. When the manager dispatches a request whose handler then calls another service, the new request inherits the chain + appends the new entry; the manager checks the chain for cycles before dispatching.

**Drain loop sketch:**

```cpp
void ServiceManager::drain_loop() {
    auto subject = wildcard_subject_;  // shared_ptr captured at ctor
    while (!stop_flag_.load()) {
        Message msg;
        if (!subject->pop_wait(msg, 100 /*ms*/)) {
            if (subject->is_closed()) break;
            continue;  // spurious wake / timeout
        }
        // Parse channel name to extract service_name (after "etil.service.", before ".req")
        auto name = parse_service_name(msg.channel);
        if (!name) { audit_malformed(msg); continue; }

        std::unique_ptr<ServiceEntry> entry_copy;  // or shared_ptr<const ServiceEntry>
        {
            absl::MutexLock lock(&mu_);
            auto it = services_.find(*name);
            if (it == services_.end()) { audit_unknown(*name, msg); continue; }
            // Don't copy whole entry; capture handler_xt + owner_permissions + owner_session_id by value/pointer.
            entry_ref = ...;
        }
        invoke_handler(entry_ref, msg);
    }
}

void ServiceManager::invoke_handler(const ServiceEntry& entry, const Message& msg) {
    auto& ctx = services_bundle_->interp->context();
    auto saved_perms = ctx.permissions();
    auto saved_sid   = ctx.session_id();
    auto saved_out   = ctx.out_ptr();   // verify accessor name
    ctx.set_permissions(&entry.owner_permissions);
    ctx.set_session_id(entry.owner_session_id);   // Q3 — handler publishes attribute to registrant
    ctx.set_out_ptr(caller_out_ptr_for(msg));     // tee handler stdout to caller's buffer
    ServiceRequest req = decode_request(msg);     // pulls request_id, args, reply_channel from msg headers
    current_request_ = &req;                      // thread-local
    try {
        execute_xt(entry.handler_xt, ctx);
    } catch (...) {
        publish_handler_error(req, "exception in handler");
    }
    current_request_ = nullptr;
    ctx.set_out_ptr(saved_out);
    ctx.set_session_id(saved_sid);
    ctx.set_permissions(saved_perms);
}
```

**Test plan (`tests/unit/test_service_manager_core.cpp`):**

- Register a C++ handler via internal `register_handler` API. Publish a request on `etil.service.<name>.req`. Verify the handler fires on the drain thread; verify the manager's ctx has the registrant's permissions + session_id during the invocation; verify they're restored after.
- Register two handlers with different `session_id`s. Publish to each; verify the right handler fires for each.
- Handler that calls `<call>` to itself (cycle); verify call_chain detects.
- Handler that throws; verify the error path publishes a reply with `error` field.

**Change shape:** ~400 LOC + tests. **Possible split:** 4a (drain thread + wildcard sub setup) → 4b (handler invocation + permissions swap + cycle detect) → 4c (cleanup hooks). Single commit unless LOC overruns.

---

## 5. Phase 5 — TIL surface (sync): register / unregister / call / reply

**v2.16.6.**

**Goal:** `<register>`, `<unregister>`, `<call>`, `<reply>` work from TIL. A registrant in session A can register a handler; a caller in session B can call it; the handler fires on the manager thread (per Phase 4); the reply round-trips via Manifold.

**Current behavior (verified):**

- TIL primitives are registered in `prim_table[]` per `src/core/primitives.cpp:3791-3798`. New words slot in alongside existing service-* words from Phase 3.
- `pipeline-wait-timeout!` (from v2.15.4) sets a process-global wall-clock deadline used by `<call>`'s reply wait. Read via `etil::core::get_pipeline_wait_timeout_seconds()` (verify exact name; mirrors `pipeline-wait-timeout!`'s impl).
- `obs-message-write` and `channel-publish` patterns are the Manifold publish entry points — `<call>` uses one of these to publish its request + handler uses one for `<reply>`.
- `obs-subscribe` is what drives the caller's reply-channel drain. With v2.15.4's tick-budget fix + pipeline-wait-timeout, an `obs-take 1` followed by `obs-subscribe` blocks for one message or until deadline.

**TIL surface:**

```
<register> ( name xt -- handle )
    name: service name (string)
    xt:   handler xt (must be from services-bundle dict; use <'>)
    Captures owner_permissions + owner_session_id from caller's ctx.
    Returns integer handle.
    Permission: services_enabled AND services_register.

<unregister> ( handle -- )
    Caller must be the registrant or have services_admin.
    Cascades route cleanup (already covered by Phase 2 RouteOwnership).
    Permission: services_enabled.

<call> ( name args-map -- result-map )
    Synchronous. Subscribes to per-call reply channel; publishes request;
    drains reply for one message; honors pipeline-wait-timeout!.
    Permission: services_enabled AND services_call_grants matches.

<reply> ( request-id result-map -- )
    Called from inside the handler. Publishes result-map on the
    current request's reply_channel. Uses thread-local current_request_
    (set by manager's invoke_handler). The request-id arg is required for
    forward-compat with future P2-style out-of-order replies (502F §5);
    v1 ignores it after a sanity check that it matches current_request_->request_id.
    Permission: services_enabled (handler context).
```

**Files to add:**

- Extend `src/services/service_primitives.cpp` with the 4 new prims.
- `tests/til/test_service_basic.til` + `.sh` — TIL fixture exercising the round-trip with two synthetic sessions.
- `tests/unit/test_service_til.cpp` — unit tests using two `Session` objects sharing an `McpServer` (or a test fixture that constructs the minimum).

**Files to modify:**

- `src/core/primitives.cpp` — register the 4 new words. Bump `concept_count` expectation in `tests/unit/test_primitives.cpp` by 4 (399 → 403).
- `data/help.til` — help metadata for 4 words.

**Channel-cleanup integration test** (per `502F` §10):

- A's handler calls `channel-tap-nats` once at register-time. Verify the route is attributed to `RouteOwner::Service` with A's session_id and the service's handle.
- B calls A's service. B's per-call reply route is `RouteOwner::Session` with B's session_id.
- B finishes the call. Reply route is removed.
- A's session ends. Service is unregistered (cascade); A's tap route is removed via `routes_for_service(handle)`.
- Verify final route count returns to baseline.

**Change shape:** ~350 LOC + TIL fixture + cleanup tests.

---

## 6. Phase 6 — TIL surface (async + introspection)

**v2.16.7.**

**Goal:** `<call-async>`, `<detach>`, `<list>`, `<stats>`.

**Current behavior (verified):**

- `HeapObservable` is the return type for async primitives. `<call-async>` returns `( request-id reply-obs )` — the observable yields the result-map once when the reply arrives.
- `<detach>` is a flag flip on the entry; no infrastructure changes needed since the design (`502F` §10) makes detached services trivially supported.

**TIL surface:**

```
<call-async>   ( name args-map -- request-id reply-obs )
<detach>       ( handle -- )
<list>         ( -- array-of-maps )    # each map: {name, owner_session_id, detached, total_handled, in_flight, created_at_us}
<stats>        ( name -- map )         # per-service counters
```

**Files to modify:**

- `src/services/service_primitives.cpp` — add 4 new prims.
- `data/help.til`.
- `src/core/primitives.cpp` — register. Bump `concept_count` by 4 (403 → 407).
- `tests/til/test_service_async.til` + `.sh`.

**Detach v1 limit** (per `502F` §10): detached services keep their handler_xt and the services-bundle stays alive. The owner_session_id stays in the entry as historical metadata but no longer triggers cleanup on session destruction.

**Change shape:** ~250 LOC + TIL fixtures.

---

## 7. Phase 7 — Benchmarks (measurement substrate, not a merge gate)

**v2.16.8.**

**Goal:** stand up the benchmark harness so we can *measure* where we are vs. the 502F §16 aspirational targets. The targets (P50 < 10µs / P99 < 50µs intra-process <call>; Manifold publish > 1M msg/s) are intentionally ambitious; at this implementation stage they are not gates on the branch landing. Captured numbers go in the commit message and inform whether the next sprint should be a Service Manager perf pass.

**Current behavior (verified):**

- Google Benchmark configured at `cmake/Dependencies.cmake:78-98`. Existing pattern at `examples/benchmark.cpp` uses `BENCHMARK(BM_FunctionName)` macros.
- `tests/benchmark/` directory does NOT exist today — create it.

**Files to add:**

- `tests/benchmark/service_rpc_latency.cpp`:
  - `BM_ServiceCallSync_Empty` — empty args / empty reply. Targets: P50 < 10µs, P99 < 50µs.
  - `BM_ServiceCallSync_SmallMap` — 4-key map args + reply. Same targets.
  - `BM_ServiceCallAsync_Throughput` — fire 1000 async calls; measure throughput (calls/sec).
  - `BM_ServiceRegisterUnregister` — register+unregister cycle. Target: < 1ms (no thread spin-up since manager has only one).
- `tests/benchmark/manifold_throughput.cpp`:
  - `BM_ChannelPublish_NoSubs` — Target: > 5M msg/s.
  - `BM_ChannelPublish_SingleSub_NoTransforms` — Target: > 1M msg/s.
  - `BM_ChannelPublish_SingleSub_RBAC` — Target: > 500K msg/s.
  - `BM_ChannelPublish_SingleSub_AsyncDispatch` — Target: > 200K msg/s.
- `tests/CMakeLists.txt` — register a new `etil_service_bench` target.

**Implementation-stage discipline.** Targets miss → record the gap clearly in the commit message and identify the restructure that would close it; don't quietly relax the documented target. A future perf sprint can pick up the restructure (likely candidates: bypass JSON for the inline path; pre-installed thread-local reply-channel pool keyed by `(caller-session, handler-name)`; rate-limited / batched audit publishes; a thread-local result-capture slot that lets `<reply>` skip the publish/subscribe round-trip entirely on the inline path). The Phase 7 commit lands an inline-dispatch fast path for sync `<call>` (drain-thread cv handoff removed) as a first such restructure.

**Change shape:** ~300 LOC of benchmark code.

---

## 8. Phase 8 — Documentation + final E2E + super-push

**v2.16.9.**

**Files to modify:**

- `README.md` — new "Appendix V.5: Service Manager" section between Appendix V (Manifold) and Appendix W (RolePermissions). Includes: 10 TIL words table, 5 RBAC fields table, channel-cleanup semantics, 30-line worked example.
- `CLAUDE.md` — Key Concepts entry under existing Manifold section: ~10 lines pointing at `502F` (canonical design).
- `tests/til/test_service_e2e_multisession.til` — fixture creating two synthetic sessions, registering a service from one, calling from another, exercising channel cleanup AND detach.

**Final super-push:** `ETIL_GIT_REMOTE=<deploy-remote> scripts/super-push.sh --message "..."`.

**Memory updates after super-push lands:**

- Write `~/.claude/projects/-home-mdeazley/memory/project_service_manager_shipped.md` (v2.16.9 lands; cross-session services are live; ITC implementation per `20260426B` is structurally complete for the core surface).
- Remove `~/.claude/projects/-home-mdeazley/memory/project_manifold_e2e_validation_gate.md` if not already removed (gate-open work was done in v2.15.4; superseded by services shipping).

---

## 9. Cross-cutting concerns

### 9.1 RBAC — actionable errors

Every TIL word's RBAC denial includes (per `feedback_actionable_errors.md`):
- The word that failed (e.g., `<register>`)
- The service name involved
- The missing permission with its exact role-config field name (`services_register`)
- The remediation (TIL form for role-admin words OR roles.json edit + restart)

### 9.2 Logging

Every service lifecycle event publishes onto `etil.aaa.audit.service.{registered, unregistered, detached, called, malformed-request}`. No direct stderr; use `etil::core::logging::get("etil.services")` for diagnostics. Per `feedback_no_direct_stdio_logging.md`.

### 9.3 Wall-clock cancellation

Caller's `<call>` honors `pipeline-wait-timeout!` (the v2.15.4 knob) for its `obs-subscribe` reply-drain deadline. No new timeout primitive.

### 9.4 Cycle detection

Per Phase 4: each `ServiceRequest` carries `call_chain` of `(service_name, caller_session_id)` tuples; `<call>` checks before enqueue. Independent of Manifold's existing cycle detection (which doesn't apply here since reply path uses dedicated reply channels with unique names).

### 9.5 Channel cleanup

Already covered by Phase 2 (v2.16.2) `RouteOwnership` machinery. Service-handler-installed routes get `RouteOwner::Service` automatically because the manager's ctx has session_id set to registrant's (Q3); the registrant identity flows naturally.

### 9.6 Concurrency

The manager's `services_bundle_->interp` (and its underlying ExecutionContext) is single-threaded — the drain thread is the sole caller of `execute_xt` against it. `<evaluate>` runs on caller's thread and ALSO compiles into the same Dictionary, so it must serialize with the drain thread's xt invocation. Mutex `services_mu_` on the manager. Brief contention; <evaluate> is rare relative to <call>.

---

## 10. Risks + open issues

### 10.1 Risks

- **Benchmark targets miss.** Mitigation: at this implementation stage Phase 7 is a measurement substrate, not a merge gate. The benchmarks land + the captured numbers + the deltas vs. the aspirational target are documented in the commit message, and the restructure path is identified for a future perf sprint.
- **Phase 4 LOC overrun.** Manager's drain loop + ctx swap + cycle detect + cleanup hooks could exceed 400 LOC. Mitigation: split into 4a/4b/4c if so.
- **Long branch (already 5 commits + 6 more = 11 patch commits + the v2.16.0 minor bump).** Mitigation: rebase against master after each phase if master churns.
- **`Session::~Session` destruction order.** Services must clean up BEFORE channels (services trigger their own route removals which need ChannelService alive). Test this explicitly.
- **services-bundle's `EvolutionEngine` shared with the server's** (per E-Shared decision; `502F` §14 Q2). If a service handler calls `evolve-seed!`, it affects all sessions' evolution work. Document as an expected behavior; revisit if it becomes operationally surprising.
- **`Interpreter::evaluate_string` from `<evaluate>` interleaves with drain thread's `execute_xt`** under the same Interpreter. Mutex on the manager (§9.6) handles this; brief contention but no deadlock risk since the drain thread doesn't take any other locks during invoke_handler.

### 10.2 Open issues — disposition

Carried from `502F` §14:

1. **Wall-clock cancellation inside the handler** — accepted as v1 limit (handler-side runaways bounded by tick budget per existing primitives).
2. **EvolutionEngine sharing** — accepted: shared with server (E-Shared per user decision).
3. **Service-to-service cycle detection** — implemented in Phase 4.
4. **HeapObservable streaming replies** — out of scope; future `<call-stream>` if requested.
5. **Per-caller rate limits** — defer to first overload incident.
6. **`<list>` admin permissions** — v1: any session with `services_enabled` can list.
7. **`<evaluate>` source compilation context** — single Interpreter on manager; serialized via mutex with drain-thread xt invocation.
8. **Services-bundle bootstrap** — uses existing `bootstrap_interpreter(BootstrapMode::Mcp, ...)` unchanged.

---

## 11. Verification

The branch is mergeable when ALL of these are green:

1. **Per-commit:** debug + release `scripts/build.sh all` + `scripts/test.sh all` pass.
2. **Phase 7 benchmarks:** harness lands and runs cleanly; numbers captured in the commit message. Aspirational targets from 502F §16 are not gates at this implementation stage.
3. **Phase 5 / 8 TIL fixtures:** new tests pass via auto-discovered CTest.
4. **Channel-cleanup regression:** `tests/unit/test_route_ownership.cpp` (already shipped Phase 2) still passes; new test in Phase 5 asserts handler-installed-route is removed on <unregister>.
5. **`scripts/inspect-nats.sh conns` baseline:** no new long-lived NATS connections from `etil-mcp-http` after deploy (services are in-process; broker count stays flat outside any NATS-using handler tests).
6. **CI green** on the deploy-remote push.

After CI green and deploy verified: `github-push.sh`.

---

## 12. What ships

When this branch lands on master, ETIL gains:

- **`etil::services::ServiceManager`** — server-wide singleton parallel to `ChannelService`.
- **One drain thread + one InterpreterBundle (services-bundle)** owned by the manager.
- **Shared services-dictionary** registrants compile into via `<evaluate>`.
- **10 TIL words**: `service-{evaluate, tick, register, unregister, detach, call, call-async, reply, list, stats}`.
- **Benchmark substrate** for `<call>` latency + Manifold throughput (502F §16 targets remain aspirational; current numbers in the v2.16.8 commit message identify the restructure required to close the gap).
- **Structural channel cleanup** (Phase 2 already shipped): RouteOwnership cascade on session destruction + service unregister.
- **Manifold publish/dispatch baseline** (the `502A` §3.1 gap closed in Phase 7 benchmarks).

ITC implementation per `20260426B` becomes complete for the core surface. A1 + A2 (cross-session pub/sub primitives) remain a separate future doc when an observability use case names them.
