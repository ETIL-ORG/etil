# Service Registry — Implementation Plan

**Date:** 2026-05-02
**Status:** **SUPERSEDED 2026-05-02** by the design shift in `20260502F-Service-Manager-Design.md`. Phases 1+2 from this plan WERE implemented (v2.16.0 minor bump; v2.16.1 moodycamel dep; v2.16.2 RolePermissions services_* + RouteSpec RouteOwnership + reverse indices) — Phase 2 carries forward unchanged into the new design; Phase 1 (moodycamel) is no longer load-bearing under the V2 design (`502F` §13). Phases 3-7 are NOT being implemented as written here; the new implementation plan will be `20260502G-Service-Manager-Implementation-Plan.md` (forthcoming after `502F` is reviewed).
**Original status:** Active. Implements the design in `20260502D` (Service Registry from-scratch + folded-in A4 channel cleanup).
**Audience:** ETIL server / Manifold authors / future me (executor of this plan)
**Related:**
- `20260502D-Service-Registry-Design.md` (the design this plan executes)
- `20260502C-Cross-Session-Services-Design-Rethink.md` (rethink + retired plans)
- `20260403A-feature-branch-workflow.md` (branch + version conventions)
- `~/.claude/projects/-home-mdeazley/memory/feedback_branch_land_in_flight_first.md` (branch policy)
- `~/.claude/projects/-home-mdeazley/memory/feedback_actionable_errors.md` (error message convention)
- `~/.claude/projects/-home-mdeazley/memory/feedback_no_direct_stdio_logging.md` (logging policy)

This plan supersedes the retired `20260502B`. It carries forward the v0 lesson per `20260502C` §8: **each touch point includes a "Current behavior" subsection** confirming the pattern exists in the codebase.

---

## 1. Scope

Implement everything in `20260502D` on a single feature branch:

- 8 TIL words: `service-{register, unregister, detach, call, call-async, reply, list, stats}`
- 5 RBAC fields in `RolePermissions`
- New subsystem `etil::services` (header + impl + tests + benchmarks)
- moodycamel ConcurrentQueue dependency (BSD/Boost dual-licensed; header-only)
- A4 channel cleanup: `RouteOwnership` field on `RouteSpec`, two reverse indices on `ChannelService`, cascade cleanup in `Session::~Session()` and `service-unregister`
- Benchmarks with merge-gate numerical targets (P50 < 10µs, P99 < 50µs intra-process; Manifold publish > 1M msg/s)

**Out of scope** (per `20260502D` §1, §11): streaming replies (HeapObservable returns), cross-process services, A1 (`RouteSpec::target_session_id` filter), A2 (`channels_cross_session` role flag), per-caller rate limits, `services_admin` UI tooling.

---

## 2. Branch + version strategy

- Branch: `cross-session-services` (created via `scripts/branch.sh cross-session-services`; auto-bumps minor v2.15.x → **v2.16.0**).
- 7 phase commits via `scripts/version-bump.sh patch`:
  - **v2.16.1** — Phase 1: license audit + moodycamel via FetchContent + LICENSES/ entry + ETIL_BUILD_SERVICES option
  - **v2.16.2** — Phase 2: RolePermissions services_* + RouteSpec RouteOwnership + auth_config parser + reverse indices on ChannelService
  - **v2.16.3** — Phase 3: ServiceRegistry core (types, worker thread, promise plumbing, ServiceWorkerContext, AnchorSession) — no TIL yet
  - **v2.16.4** — Phase 4: TIL surface sync — `service-{register, unregister, call, reply}` + cleanup integration + cycle detection
  - **v2.16.5** — Phase 5: TIL surface async + introspection — `service-{call-async, detach, list, stats}`
  - **v2.16.6** — Phase 6: Benchmarks — `service_rpc_latency.cpp` + `manifold_throughput.cpp` (merge gate)
  - **v2.16.7** — Phase 7: README + CLAUDE.md + multi-session TIL fixture + super-push prep
- Single `ETIL_GIT_REMOTE=<deploy-remote> super-push.sh` at the end. CI green → `github-push.sh`.

If a phase exceeds expected LOC by >50%, split into sub-commits at sensible boundaries.

---

## 3. Pre-flight checklist (before `branch.sh`)

1. `git status` clean on master.
2. `git branch --list` shows no unmerged feature branches (apart from old abandoned ones the previous session noted).
3. Master synced with both remotes — or, if 5 docs commits remain unpushed locally, accept they ride into the branch as ancestors and push together at super-push time.
4. Run `scripts/inspect-nats.sh conns` once and record the count. Phase 6's benchmarks should not change it.
5. Confirm `etil_repl` and `etil_mcp_server` build green at v2.15.4 (`scripts/build.sh all && scripts/test.sh all`).

---

## 4. Phase 1 — moodycamel license audit + dependency landing

**Goal:** add the header-only moodycamel ConcurrentQueue under `FetchContent`, gated behind `ETIL_BUILD_SERVICES=ON` (default). No service code yet — just the dependency surface.

**Current behavior (verified):**
- `cmake/Dependencies.cmake` exists (414 lines per the previous Explore agent's map). Uses a mix of `find_package` and `FetchContent`. The NATS broker section at lines 354–390 is the closest pattern to mimic (find first, FetchContent fallback). Header-only deps don't need that complexity.
- `src/CMakeLists.txt` exposes a single `etil` static library plus `etil_mcp`. Adding new sources to `etil` is the standard pattern (used by `pipeline_wait.cpp` in v2.15.1).
- No `LICENSES/` directory exists yet (`ls /home/mdeazley/workspace/evolutionary-til/LICENSES 2>&1` will return ENOENT). New top-level dir.

**License audit checklist (must complete before this commit):**
1. Fetch `https://github.com/cameron314/concurrentqueue/blob/v1.0.4/LICENSE.md` and confirm BSD-2-Clause + Boost dual-license.
2. Compute `sha256sum` of the v1.0.4 release tarball; pin in `URL_HASH`.
3. Copy LICENSE text verbatim into new file `LICENSES/moodycamel-concurrentqueue.LICENSE`.
4. Confirm inbound=outbound contributor convention by reading the project's CONTRIBUTING.md (or absence of one); cite confirmation in commit message.

**Files to modify / add:**
- `LICENSES/moodycamel-concurrentqueue.LICENSE` (new)
- `cmake/Dependencies.cmake` — add `FetchContent_Declare(moodycamel ...)` block + `FetchContent_MakeAvailable(moodycamel)`
- Top-level `CMakeLists.txt` — add `option(ETIL_BUILD_SERVICES "Build cross-session Service Registry" ON)`
- `src/CMakeLists.txt` — when `ETIL_BUILD_SERVICES` is ON, add `target_include_directories(etil PUBLIC ${moodycamel_SOURCE_DIR})` (the include dir for the header-only lib).

**Test plan:** `scripts/build.sh all && scripts/test.sh all` clean with `-DETIL_BUILD_SERVICES=ON` (default) and `-DETIL_BUILD_SERVICES=OFF`. No new behavioral tests yet.

**Change shape:** ~30 LOC + LICENSE text (~20 lines verbatim).

---

## 5. Phase 2 — RolePermissions + RouteSpec ownership + reverse indices

**Goal:** plumb the schema changes that Layer B and the channel-cleanup machinery both need. No service code, no TIL surface — just types + parser + `ChannelService` indices.

**Current behavior (verified):**
- `RolePermissions` is at `include/etil/mcp/role_permissions.hpp:19–77` (per the Explore agent). Channels section at lines 57–63 (`channels_enabled`, `channel_grants`, etc.). `auth_config.cpp` parses these in `parse_roles` (lines 157–255) and `parse_role_permissions` (lines 369–427). The channels section parser is at ~lines 224–235 — tight read pattern.
- `RouteSpec` is at `include/etil/manifold/route_spec.hpp:58–76` (8 fields today; clean room for additions per `20260502D` §8.1).
- `add_route` is on `ChannelService` interface — accepts `RouteSpec` plus `principal: const RolePermissions*`. Need to verify whether the existing signature can be extended additively (default-arg new fields) or needs an overload. Read at implementation time.
- `DefaultChannelService` holds a `routes_` map (`absl::flat_hash_map<RouteHandle, shared_ptr<RouteState>>`) under `mu_` (per `default_service.cpp:489–544`). Adding two reverse indices (`routes_by_session`, `routes_by_service`) under the same `mu_` is structurally minor.

**Files to modify:**
- `include/etil/mcp/role_permissions.hpp` — add 5 services_* fields after the channels section (line ~63):
  ```cpp
  // Cross-Session Services (per 20260502D §9)
  bool services_enabled = false;
  bool services_register = false;
  bool services_detach = false;
  std::vector<ServiceGrant> services_call_grants;
  bool services_admin = false;
  ```
  Define `ServiceGrant { std::string pattern; bool allow = true; }` (mirrors `ChannelGrant` shape).
- `include/etil/manifold/route_spec.hpp` — forward-declare `etil::mcp::RolePermissions`; add:
  ```cpp
  enum class RouteOwner : uint8_t { Process = 0, Session = 1, Service = 2 };
  struct RouteOwnership {
      RouteOwner kind = RouteOwner::Process;
      std::string session_id;
      uint64_t service_handle = 0;
  };
  ```
  Add `RouteOwnership owner;` field to `RouteSpec`.
- `include/etil/manifold/service.hpp` — extend `add_route` signature: `RouteHandle add_route(RouteSpec spec, const RolePermissions* principal, RouteOwnership owner = {});` (default arg keeps existing callers working as `RouteOwner::Process`).
- `src/manifold/default_service.cpp` — `add_route` populates the two reverse indices when `owner.kind != Process`. `remove_route` cleans them up. Both under `mu_`.
- `src/mcp/auth_config.cpp` — extend `parse_role_permissions` with 5 new field reads following the existing channels pattern. New JSON keys: `services_enabled`, `services_register`, `services_detach`, `services_call_grants` (array of `{pattern, effect}` objects), `services_admin`.
- `tests/unit/test_auth_config.cpp` — extend role-roundtrip tests to cover the 5 new fields.
- New unit test `tests/unit/test_route_ownership.cpp` — verify reverse-index population on add_route/remove_route, and that `routes_for_session("X")` returns the expected set.

**Change shape:** ~150 LOC + tests.

**Test plan:** `scripts/test.sh all` green (no regressions in existing channel tests since add_route gains a default-arg parameter); new unit tests for the parser + reverse indices pass.

**Patch commit:** v2.16.2.

---

## 6. Phase 3 — ServiceRegistry core (no TIL yet)

**Goal:** the `etil::services` subsystem stands up. Types, worker thread per service, promise plumbing, `ServiceWorkerContext` (F1), `AnchorSession` (F4). No TIL primitives yet.

**Current behavior (verified):**
- No `etil::services` namespace exists today (`grep -rn "namespace etil::services" /home/mdeazley/workspace/evolutionary-til/include /home/mdeazley/workspace/evolutionary-til/src` returns nothing). Greenfield.
- `Session` lives at `include/etil/mcp/session.hpp:49–98`; destructor at `src/mcp/session.cpp:131–142`. The destructor today calls `bundle->interp->shutdown()` and cleans up `home_dir`. Adding service-cleanup + route-cleanup hooks here is the integration point.
- `SessionBundle` is the holder of a session's `Dictionary`, `EvolutionEngine`, `ChannelService` reference, etc. Need to verify the exact set at implementation time so `ServiceWorkerContext`'s pointer-aliasing pattern is correct.
- `McpServer` holds `sessions_` map. The `ChannelService` is server-wide (one instance). The `ServiceRegistry` should be the same shape — one per `McpServer`, accessed via `McpServer::services()`.
- `ExecutionContext::permissions()` at `include/etil/core/execution_context.hpp:315`. Already mutable via `set_permissions`. Need to verify session_id is accessible from ctx; if not, add an accessor (`session_id()` returning a `string_view` from a new `string session_id_` field).

**Files to add:**
- `include/etil/services/service_registry.hpp` — public types per `20260502D` §5: `ServiceHandle`, `ServiceEntry`, `ServiceRequest`, `ServiceInfo`, `ServiceStats`, `ServiceRegistry` class. F4 `AnchorSession` is internal.
- `include/etil/services/service_worker_context.hpp` — F1 facility. Wraps `ExecutionContext` for worker-thread invocation; sets up service_handle + permissions + tee'd out_ on construction; restores on destruction (RAII).
- `src/services/service_registry.cpp` — implementation. Per-service worker thread, moodycamel queue, std::promise reply path. Channel cleanup on unregister (consume `routes_by_service[handle]` from `ChannelService`).
- `src/services/service_worker_context.cpp` — implementation of F1.
- `src/CMakeLists.txt` — new `ETIL_SERVICES_SOURCES` list; conditionally appended when `ETIL_BUILD_SERVICES=ON`.
- `tests/unit/test_service_registry.cpp` — register/unregister, queue push/pop under MPMC contention, ServiceWorkerContext setup/teardown, AnchorSession transfer-on-detach (basic).

**Files to modify:**
- `include/etil/mcp/mcp_server.hpp` — add `ServiceRegistry& services()` accessor.
- `src/mcp/mcp_server.cpp` — instantiate ServiceRegistry at construction; pass through to SessionBundle on session creation so handlers can find it.
- `include/etil/mcp/session.hpp` / `src/mcp/session.cpp` — destructor calls `services_.on_session_destroyed(session_id_)` AND iterates `channels_->routes_for_session(session_id_)` calling `remove_route` for each (the §8 cascade). Need both cleanups; order matters (services first since they may trigger their own route removals).
- `include/etil/core/execution_context.hpp` — verify session_id accessor exists; add if not.

**Change shape:** ~400 LOC + comprehensive unit tests. Largest phase.

**Test plan:**
- Register/unregister service in C++ (no TIL); verify worker thread starts and stops cleanly.
- MPMC contention: 4 caller threads × 1000 calls × 1 service; verify ordering (per-caller FIFO), no lost requests.
- ServiceWorkerContext sets ctx.permissions to owner_permissions; restores on destruction even if handler throws (RAII test).
- Session destruction triggers service cleanup (no TIL yet — invoke C++ destructor directly).
- AnchorSession receives detached service when registrant ends; subsequent admin-side unregister works.

**Patch commit:** v2.16.3.

---

## 7. Phase 4 — TIL surface (sync) + cleanup integration

**Goal:** `service-register`, `service-unregister`, `service-call`, `service-reply` work from TIL. Channel cleanup integration tested. Cycle detection for service-call → service-call.

**Current behavior (verified):**
- TIL primitive registration pattern: `register_word(name, make_primitive(name, fn, inputs, outputs))`. See existing manifold primitives in `src/manifold/til_primitives.cpp:1611+` for the registration block.
- Help metadata pattern in `data/help.til` — see `pipeline-wait-timeout!` entries (added in v2.15.1) as a recent example.
- `ctx.channels()` returns the server-wide `ChannelService*`. `ctx.services()` will be the parallel accessor (added in this phase).
- The existing `pipeline-wait-timeout!` global atomic at `src/core/pipeline_wait.cpp` is the cancellation-deadline source `service-call` will read.

**Files to add:**
- `include/etil/services/service_primitives.hpp` — declarations.
- `src/services/service_primitives.cpp` — implementations of the 4 sync TIL words.
- `tests/til/test_service_basic.til` + `.sh` — single-process test driving register/call/reply via two synthetic sessions (same harness pattern as `test_pipeline_wait_timeout.{til,sh}` from v2.15.4).

**Files to modify:**
- `src/core/primitives.cpp` — register the 4 new words in `prim_table[]`. Stack effects per `20260502D` §4.
- `data/help.til` — add ~16 lines of help metadata (4 lines per word: description, stack-effect, category="services", prerequisites).
- `tests/CMakeLists.txt` — picked up automatically by `file(GLOB_RECURSE TIL_TEST_SCRIPTS …)` (no explicit add_test).
- `include/etil/core/execution_context.hpp` — add `services()` accessor mirroring `channels()`.
- `src/services/service_registry.cpp` — handler invocation site sets up `ServiceWorkerContext`, runs the xt, expects `service-reply` from inside.

**Cycle detection** (per `20260502D` §12 open Q3):
- Each `ServiceRequest` carries `std::vector<std::pair<std::string, std::string>> call_chain` (service_name + caller_session_id).
- `service-call` checks: if the current handler ctx's request already has `(target_service, this_caller_session)` in its chain, reject with "service call cycle detected" error.
- Test: A registers, B registers, A calls B which calls A which would call B again — second call to B detected.

**Channel cleanup integration test:**
- Service A registers a handler that during register-time invokes `channel-tap-nats` (via TIL). Verify the route is attributed to A's service-handle (`RouteOwner::Service`).
- `service-unregister` A. Verify the route is removed (check via `channel-list` or the new reverse-index introspection).
- Per-call: A's handler installs a route per call, unregisters it explicitly. Verify no leak.
- Per-call leak: A's handler installs a route per call, never unregisters. After 100 calls, verify 100 routes attributed to A; `service-unregister` removes all 100.

**Change shape:** ~300 LOC + TIL fixture + cleanup tests.

**Test plan:** all of the above unit + TIL integration tests pass. Existing test suites remain green.

**Patch commit:** v2.16.4.

---

## 8. Phase 5 — TIL surface (async + introspection)

**Goal:** `service-call-async`, `service-detach`, `service-list`, `service-stats`.

**Current behavior (verified):**
- HeapObservable is at `include/etil/core/heap_observable.hpp`. Used as the return type for `obs-*` words. `service-call-async` returns `( request-id reply-obs )` — the observable yields the reply once, then completes.
- `obs-*` words wrap their state in `HeapObservable::*` factory methods. Need to add a new variant for "promise-backed observable" (one-shot, future-resolved).

**Files to modify:**
- `src/services/service_primitives.cpp` — add the 4 async/introspection words.
- `include/etil/core/heap_observable.hpp` — add `HeapObservable::from_promise(std::shared_future<HeapMap*>)` factory if it doesn't exist (verify; if it does, reuse).
- `data/help.til` — 16 more lines of metadata.
- `src/core/primitives.cpp` — register the 4 new words in `prim_table[]`.
- `tests/til/test_service_async.til` + `.sh` — async + list + stats tests.

**Detach v1 limit** per `20260502D` §7 / F4: detach succeeds, but the anchor session's bundle is empty/standalone-equivalent. Document in the help text. Test that detach + registrant exit + admin-side unregister works for a service that doesn't depend on registrant state.

**Change shape:** ~200 LOC + TIL fixtures.

**Patch commit:** v2.16.5.

---

## 9. Phase 6 — Benchmarks (merge gate)

**Goal:** the numerical targets from `20260502A` §3.1 (still valid per `20260502C` §6) are met. Targets baked in as `state.SkipWithError` if missed — restructure-not-relax.

**Current behavior (verified):**
- Google Benchmark is configured at `cmake/Dependencies.cmake` line 83 (per the Explore agent). Existing benchmark at `examples/benchmark.cpp` uses `BENCHMARK(BM_FunctionName)` macro pattern.
- `tests/benchmark/` directory does NOT exist today (verify at implementation time; if absent, create).

**Files to add:**
- `tests/benchmark/service_rpc_latency.cpp` — 4-5 benchmarks:
  - `BM_ServiceCallSync_Empty` — service-call with empty args / empty reply. Targets: P50 < 10µs, P99 < 50µs.
  - `BM_ServiceCallSync_SmallMap` — args = 4-key map, reply = 4-key map. Targets: same.
  - `BM_ServiceCallAsync_Throughput` — fire 1000 async calls, measure throughput (calls/sec).
  - `BM_ServiceRegisterUnregister` — register+unregister cycle. Target: < 1ms (worker thread spin-up dominates).
- `tests/benchmark/manifold_throughput.cpp` — 3 benchmarks:
  - `BM_ChannelPublish_NoSubs` — publish to a channel with no subscribers. Target: > 5M msg/s.
  - `BM_ChannelPublish_SingleSub_NoTransforms` — Target: > 1M msg/s.
  - `BM_ChannelPublish_SingleSub_RBAC` — Target: > 500K msg/s.
  - `BM_ChannelPublish_SingleSub_AsyncDispatch` — Target: > 200K msg/s (ThreadDispatcher hop).
- `tests/CMakeLists.txt` — register benchmark targets following `etil_benchmark` pattern.

**Restructure-not-relax discipline:** if a target misses, the implementation changes, not the target. Possible restructures: switch from MPMC moodycamel to MPSC (1 queue per service per caller); inline the dispatcher hop for service-call only; preallocate ServiceRequest pool; remove std::shared_ptr from the hot path.

**Change shape:** ~300 LOC of benchmark code.

**Patch commit:** v2.16.6.

---

## 10. Phase 7 — README + CLAUDE.md + multi-session E2E + super-push prep

**Goal:** documentation + final E2E + branch ready to super-push.

**Files to modify:**
- `README.md` — new appendix between Appendix V (Manifold) and Appendix W (RolePermissions), e.g., "Appendix V.5: Service Registry" or "Appendix V-bis". Includes the 8 TIL words, the 5 RBAC fields, channel-cleanup semantics, and a 30-line worked example.
- `CLAUDE.md` — Key Concepts entry under existing Manifold section: ~10 lines pointing at the design + implementation docs.
- `tests/til/test_service_e2e_multisession.til` — TIL fixture creating two synthetic sessions, registering a service from one, calling it from the other, exercising both channel cleanup and detach. Run via `etil_repl --quiet` with synthesized `Session` objects in the harness.

**Change shape:** ~300 LOC of docs + E2E.

**Patch commit:** v2.16.7.

**Final super-push:** `ETIL_GIT_REMOTE=<deploy-remote> scripts/super-push.sh --message "..."`.

---

## 11. Cross-cutting concerns

### 11.1 RBAC — actionable errors

Every TIL word's RBAC denial includes (per `feedback_actionable_errors.md`):
- The word that failed
- The service name (or pattern) involved
- The missing permission with its exact role-config field name
- The remediation step (TIL form for the role-admin words OR roles.json edit + restart)

### 11.2 Logging

Every service lifecycle event publishes onto `etil.aaa.audit.service.{registered, unregistered, detached, called}`. No direct stderr; use `etil::core::logging::get("etil.services")` for diagnostics. Per `feedback_no_direct_stdio_logging.md`.

### 11.3 Wall-clock cancellation

Caller's `service-call` honors `pipeline-wait-timeout!` (the v2.15.4 knob) for its `wait_until` deadline. No new timeout primitive. If the timeout is 0 (disabled), the call blocks indefinitely.

### 11.4 Cycle detection

Per §7 above, services maintain a per-request `call_chain` of `(service_name, caller_session_id)` tuples. `service-call` detects cycles before enqueue. Independent of Manifold's existing cycle detection (which doesn't apply since the reply path bypasses Manifold per `20260502D` §5 last bullet).

### 11.5 Channel cleanup discipline

§8 above. Routes carry `RouteOwnership`; cascade cleanup is structural. Per-call leaks bounded by service lifetime.

### 11.6 Coding standards

C++20 per project CLAUDE.md. `concept` is reserved (avoid as identifier). `std::expected` not available; use `std::optional` + bool. `etil::services` namespace; `services/` subdir under `src/` and `include/etil/`.

---

## 12. Risks + open issues

### 12.1 Risks

- **Benchmark targets miss.** Mitigation: Phase 6 is the merge gate; restructure rather than relax.
- **moodycamel header bloat.** Header-only, ~few KLOC. Track in commit message if libetil grows noticeably.
- **Phase 3 LOC overrun.** Largest phase; ServiceWorkerContext + cleanup machinery + AnchorSession may exceed 400 LOC. Split into 3a (registry types + worker), 3b (ServiceWorkerContext), 3c (cleanup + AnchorSession) if so.
- **Long branch (7 commits + minor bump).** Mitigation: rebase against master after each phase if master churns.
- **`Session::~Session` destructor order.** Services must clean up BEFORE channels (services trigger their own route removals which need ChannelService alive). Test this explicitly with a destruction-order regression test.
- **ExecutionContext session_id accessor may not exist.** If absent, add it in Phase 3 (small change, but counts against Phase 3 LOC).

### 12.2 Open issues — disposition

Carried from `20260502D` §12:
1. **Wall-clock cancellation inside the handler** — accepted as v1 limit (handler-side runaways bounded by tick budget per existing primitives).
2. **EvolutionEngine RNG sharing** — accepted as v1 behavior (services aren't expected to be reproducible the way evolution runs are).
3. **Service-to-service cycle detection** — implemented in Phase 4 per §7 above.
4. **HeapObservable streaming replies** — out of scope; future `service-call-stream` if requested.
5. **Per-caller rate limits** — defer to first overload incident.
6. **`service-list` admin permissions** — v1: any session with `services_enabled` can list; revisit if information leak emerges.
7. **Detach D1 vs D2 vs D3** — D3 chosen with v1 limit (anchor session's bundle empty); revisit when first detached use case names what state it needs.

---

## 13. Verification

The branch is mergeable when ALL of these are green:

1. **Per-commit:** debug + release `scripts/build.sh all` and `scripts/test.sh all` pass.
2. **Phase 6 benchmarks:** numerical targets met (or work restructured).
3. **Phase 4 + 7 TIL fixtures:** new tests pass via auto-discovered CTest.
4. **Channel-cleanup regression:** new test asserts that after register-handler-installs-route + unregister, the route count returns to baseline.
5. **`scripts/inspect-nats.sh conns` baseline:** no new long-lived NATS connections from `etil-mcp-http` after deploy (services are in-process; broker count must be flat outside any NATS-using handler tests).
6. **CI green** on the deploy-remote push.

After CI green and deploy verified: `github-push.sh`.

---

## 14. What ships

When this branch lands on master:

- **Service Registry** — typed cross-session RPC subsystem under `etil::services`.
- **8 TIL words** for register / unregister / call (sync + async) / reply / detach / list / stats.
- **5 RBAC fields** governing service registration, calls, detachment, and admin.
- **Sub-50µs P99 service-call latency** intra-process (benchmarked).
- **Structural channel cleanup** (folded-in A4): routes carry `RouteOwnership`; cascade cleanup on session destruction and service unregister; no more orphan-route leaks from session ends.
- **Manifold publish/dispatch baseline** documented (the §3.1 gap from `20260502A` closed).
- **moodycamel ConcurrentQueue** vendored as a header-only dependency under proper LICENSES manifest.

ITC implementation per `20260426B` becomes complete for the core surface. Future Layer A primitives (A1, A2) can be designed independently when an observability use case names them.
