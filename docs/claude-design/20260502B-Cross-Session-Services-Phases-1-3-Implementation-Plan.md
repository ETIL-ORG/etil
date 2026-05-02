# Cross-Session Services — Phases 1–3 Implementation Plan

**Date:** 2026-05-02
**Status:** **SUPERSEDED 2026-05-02 (never implemented)** by `20260502C-Cross-Session-Services-Design-Rethink.md`. This plan was premised on Layer A items A3 and A5 being independently-shippable Phase 1 work; a code-grounded read showed they have no consumer until Layer B's service handler exists, so the entire phase model collapses. A new implementation plan will be drafted only after `20260502D` (Layer-B-from-scratch design) is reviewed. No code from this plan was ever committed.
**Original status:** Implementation plan; supersedes the per-phase plan tee-up in `20260502A` §4 (all three phases ship on one branch instead)
**Audience:** ETIL server / Manifold authors / future me
**Related:**
- `20260426A-Manifold-Cross-Session-ITC-Survey.md` (gap analysis)
- `20260426B-Cross-Session-Services-Architecture.md` (architecture)
- `20260502A-Cross-Session-Services-Scope-Decision.md` (§8 items 1–4 decisions)
- `20260403A-feature-branch-workflow.md` (branch + version conventions)
- `~/.claude/projects/-home-mdeazley/memory/feedback_branch_land_in_flight_first.md` (in-flight branch policy)

---

## 1. Context

`20260502A` decided the use case is worth building (multi-TUI cooperation), the scope is Layer A subset → Layer B → Layer A remainder, and benchmarks + license audit are Phase 2 prerequisites. This document is the implementation plan that turns that decision into a sequence of commits.

**Branch model:** all three phases ship on a single feature branch `cross-session-services`, as a sequence of patch-bumped commits. Single super-push at the end. Reasoning: the three phases share a moodycamel dependency, share `RolePermissions` schema changes, and share a TIL fixture for end-to-end verification — splitting them across separate feature branches would multiply the version-collision pain we documented in `feedback_branch_land_in_flight_first.md` for no architectural benefit.

**Pre-flight (do before `branch.sh`):**
1. Confirm no other unmerged feature branches exist locally (`git branch | grep -v master`). Per the in-flight policy, any unmerged branch lands first.
2. Confirm `master` is at the v2.15.x line cleanly synced with both the deployment remote and `origin`.
3. Set baseline by running `scripts/inspect-nats.sh` once to record current broker connection counts (Phase 2's benchmark output will be compared against this).

---

## 2. Branch + version strategy

- Branch: `cross-session-services`, created via `scripts/branch.sh cross-session-services` (auto-bumps minor v2.15.x → **v2.16.0**).
- Phase commits, each with patch bump via `scripts/version-bump.sh patch`:
  - **v2.16.1** — Phase 1.1 (A5: RBAC propagation in ThreadDispatcher)
  - **v2.16.2** — Phase 1.2 (A3: subscriber-context tee sink)
  - **v2.16.3** — Phase 2.0 (license audit landing — moodycamel via FetchContent)
  - **v2.16.4** — Phase 2.1 (RolePermissions services_* fields + auth_config parser)
  - **v2.16.5** — Phase 2.2 (`ServiceEntry` / `ServiceRequest` types + ServiceRegistry singleton)
  - **v2.16.6** — Phase 2.3 (TIL surface: `service-register`, `service-unregister`, `service-call`, `service-reply`)
  - **v2.16.7** — Phase 2.4 (`service-call-async`, `service-detach`, `service-list`, `service-stats`)
  - **v2.16.8** — Phase 2.5 (benchmarks: `tests/benchmark/service_rpc_latency.cpp`, `manifold_throughput.cpp` — gate the merge if targets miss)
  - **v2.16.9** — Phase 3.1 (A1: `RouteSpec::target_session_id` + dispatch filter)
  - **v2.16.10** — Phase 3.2 (A2: `channels_cross_session` role flag)
  - **v2.16.11** — Phase 3.3 (A4: session-lifecycle route cleanup hook)
  - **v2.16.12** — README + CLAUDE.md updates; gate on full local + deployed E2E pass
- Single `ETIL_GIT_REMOTE=<deploy-remote> super-push.sh` at the end. If the version range collides with anything that lands on master in the meantime, `super-push.sh::resolve_version_conflict` auto-bumps.
- After CI green and deploy verified: `github-push.sh`.

The 12 patch bumps are an upper bound — adjacent ones may merge into a single commit if the work fits naturally (e.g., A2 is small enough to fold into A1 if neither needs a separate review). Stay closer to one-commit-per-Layer-A-item and one-commit-per-major-Phase-2-stage.

---

## 3. Phase 1 — Layer A subset (A3 + A5)

**Goal:** ship the two Layer A primitives Layer B has hard dependencies on.

### 3.1 A5 — RBAC propagation to async xt (lands first)

**Why first:** A5 changes the `DeliveryFn` callback contract on `ThreadDispatcher`. Doing it first means A3 can be written against the new contract directly, instead of being patched twice.

**Files:**

- `src/manifold/dispatcher.cpp:67–110` — `td_run` worker loop. The current closure invocation at line 89 (`if (st->deliver) st->deliver(item.state, item.msg);`) carries no permissions context.
- `include/etil/manifold/dispatcher.hpp` — extend `DeliveryFn` signature OR add a sibling `RolePermissions const*` field to the queued item.
- `src/manifold/default_service.cpp:494–544` — `dispatch()`: at enqueue time (line 541), capture the *route's* `RolePermissions*` (registrant's, captured at `add_route` time) and stash it on the item.
- `include/etil/manifold/route_spec.hpp:58–76` — `RouteSpec` gains a `RolePermissions const* registrant_permissions = nullptr;` field. Captured at `add_route` from the registering session's `ExecutionContext`.
- `include/etil/core/execution_context.hpp:528–540` — confirm `permissions()` accessor exists; if not, add. The dispatcher will set `ctx->set_permissions(item.registrant_permissions)` for the duration of the handler call, restoring on exit.

**Change shape:** ~100 LOC + tests.

**Test plan:**
- New unit test: register a route from a session bound to role A; publish from a session bound to role B; assert handler sees role A's permissions.
- Regression: existing `test_manifold_async_dispatch.cpp` cases (currently `DISABLED_*` per `ETIL_MANIFOLD_ASYNC_DISPATCH_ENABLED`) — verify they still pass once enabled. If the flag flip is too disruptive, leave it off and test under the new path with a manually-instantiated `ThreadDispatcher`.

**Patch commit:** v2.16.1.

### 3.2 A3 — Subscriber-context tee sink

**Files:**

- `src/manifold/til_primitives.cpp:639–668` — `prim_channel_subscribe()`: at the point the subject's callback is wrapped (line 652), capture `ctx.out()` from the subscribing context. Wrap the observer to re-tee onto that captured stream during each delivery, even when the dispatcher invokes from a different thread.
- `src/manifold/til_primitives.cpp:1020–1087` — same pattern for the `mcp-on-*` family.
- `src/core/observable_primitives.cpp:303–325` — `prim_obs_subscribe`: same pattern.
- `include/etil/core/execution_context.hpp:528–540` — `out_` is `std::ostream*`. Capturing the pointer is safe as long as the subscribing session outlives the subscription (Phase 3 A4 will tighten this with explicit cleanup; for Phase 1, document the lifetime invariant).
- New helper: a small `SubscriberOutputContext { std::ostream* out; }` carried on the route or the captured closure. Wraps each delivery so the handler's `type cr` writes to the captured stream rather than whatever `ctx.out()` evaluates to on the worker thread.

**Change shape:** ~200 LOC + tests.

**Test plan:**
- New TIL fixture in `tests/til/` (single colon-def driving `channel-subscribe` from a session, publishing from a different one — exercised via a unit test that creates two `Session` objects sharing a `ChannelService`).
- Assert the subscribing session's `out_` receives the handler's output even when the publishing session's thread runs the dispatch.
- Add a CTest entry following the auto-discovered `file(GLOB_RECURSE TIL_TEST_SCRIPTS …)` pattern in `tests/CMakeLists.txt:332–343`.

**Patch commit:** v2.16.2.

---

## 4. Phase 2 — Layer B Service Registry

**Goal:** the typed cross-session RPC subsystem that makes the multi-TUI cooperation use case real.

### 4.1 Phase 2.0 — moodycamel ConcurrentQueue dependency (license audit landing)

**License audit checklist (per `20260502A` §3.2) — must complete BEFORE this commit:**
1. Read upstream LICENSE on `https://github.com/cameron314/concurrentqueue` HEAD (BSD or Boost — dual-licensed).
2. Copy the LICENSE text into `LICENSES/moodycamel-concurrentqueue.LICENSE`.
3. Confirm inbound=outbound contributor convention (no CLA needed for our consumption; cite confirmation in commit message).

**Files:**

- `cmake/Dependencies.cmake:1–414` — add after line 403 (after the existing optional broker / jemalloc sections):
  ```cmake
  # moodycamel ConcurrentQueue (header-only, BSD/Boost dual-licensed)
  FetchContent_Declare(
      moodycamel
      URL https://github.com/cameron314/concurrentqueue/archive/refs/tags/v1.0.4.tar.gz
      URL_HASH SHA256=<pinned at write-time>
  )
  FetchContent_MakeAvailable(moodycamel)
  ```
  Then in `src/CMakeLists.txt` under the etil target: `target_include_directories(etil PUBLIC ${moodycamel_SOURCE_DIR})`.
- `LICENSES/moodycamel-concurrentqueue.LICENSE` — new file with upstream LICENSE.
- `cmake/Dependencies.cmake` — option to disable: `option(ETIL_BUILD_SERVICES "Build cross-session Service Registry" ON)`. If OFF, the FetchContent block and the Phase 2.2+ sources are gated.

**Change shape:** ~30 LOC across the two files + the LICENSE text (verbatim).

**Test plan:** verify clean build with `-DETIL_BUILD_SERVICES=ON` (default) and `-DETIL_BUILD_SERVICES=OFF`. No new behavioral tests yet.

**Patch commit:** v2.16.3.

### 4.2 Phase 2.1 — RolePermissions services_* fields + auth_config parser

**Files:**

- `include/etil/mcp/role_permissions.hpp:19–77` — add after the channels section (line 63):
  ```cpp
  // Cross-Session Services (per 20260502A scope decision)
  bool services_enabled = false;          // master switch
  bool services_register = false;         // may register at all
  bool services_detach = false;           // may detach (outlives session)
  std::vector<ServiceGrant> services_call_grants;  // pattern + allow/deny
  bool services_admin = false;            // list/stats/admin
  ```
  `ServiceGrant` struct mirrors the existing `ChannelGrant` shape: `{pattern, effect}`.
- `src/mcp/auth_config.cpp:224–235` and `369–427` — add 5 parser calls following the existing channels-section pattern. New JSON fields: `services_enabled`, `services_register`, `services_detach`, `services_call_grants` (array of `{pattern, effect}` objects), `services_admin`.
- `tests/unit/test_auth_config.cpp` — extend role-roundtrip tests to cover the new fields.

**Change shape:** ~100 LOC + parser tests.

**Test plan:** unit tests for the parser; round-trip a roles.json sample with services_* set, parse, verify field values.

**Patch commit:** v2.16.4.

### 4.3 Phase 2.2 — ServiceEntry / ServiceRequest + Registry singleton

**Files (all new):**

- `include/etil/services/service_registry.hpp` — `ServiceEntry`, `ServiceRequest`, `ServiceRegistry` types per `20260426B` §5 Layer B.
- `src/services/service_registry.cpp` — implementation. Per-service moodycamel queue. `ServiceRegistry` is a singleton accessed via `ChannelService::services()` (or owned by `McpServer` and exposed via session bundle).
- `src/CMakeLists.txt` — new `ETIL_SERVICES_SOURCES` set, gated on `ETIL_BUILD_SERVICES`.
- Wire into `src/mcp/mcp_server.cpp` so the registry is created at server start and a reference is plumbed into each session bundle.

**Key types (sketch — refine in the actual implementation):**

```cpp
struct ServiceEntry {
    std::string name;
    std::string owner_session_id;
    RolePermissions owner_permissions;       // captured at register
    moodycamel::ConcurrentQueue<ServiceRequest> request_queue;
    bool detached = false;
    std::chrono::steady_clock::time_point last_request_at;
    std::chrono::system_clock::time_point created_at;
    std::atomic<size_t> in_flight{0};
    std::atomic<uint64_t> total_handled{0};
    WordImplPtr handler_xt;
};

struct ServiceRequest {
    uint64_t request_id;
    std::string caller_session_id;
    RolePermissions const* caller_permissions;   // borrow; lifetime = caller session
    std::string reply_channel;                   // etil.service.reply.<owner_sid>.<request_id>
    HeapMap* payload;
    std::optional<std::chrono::steady_clock::time_point> deadline;
};
```

**Change shape:** ~250 LOC + unit tests.

**Test plan:** unit tests for register/lookup/unregister, queue push/pop under MPMC contention, detached-service ownership transfer.

**Patch commit:** v2.16.5.

### 4.4 Phase 2.3 — TIL surface (synchronous half)

**Files:**

- `include/etil/services/service_primitives.hpp` — declarations.
- `src/services/service_primitives.cpp` — implementations.
- `src/core/primitives.cpp` — registration entries (mirroring how observable / manifold primitives are wired).
- `data/help.til` — help metadata for each new word.

**TIL surface (this commit only):**

| Word | Stack effect | Notes |
|---|---|---|
| `service-register` | `( name xt -- handle )` | Captures owner_permissions; queues handler |
| `service-unregister` | `( handle -- )` | In-flight requests fail with a documented reason |
| `service-call` | `( name args-map -- result-map )` | Synchronous; uses `std::promise` + condvar; honors `pipeline-wait-timeout!` for the wall-clock cap |
| `service-reply` | `( request-id result-map -- )` | Called from inside the handler xt |

**Hot path note:** `service-call` allocates one `ServiceRequest`, pushes it onto the owner's queue, awaits a per-call `std::promise` resolved when the reply arrives on `reply_channel`. The handler runs on the **owner's** event loop (single-threaded — see open issue 5.1). Reply is published via Manifold, so it inherits cycle detection + RBAC for free.

**Change shape:** ~250 LOC + unit tests.

**Test plan:**
- Single-process unit test: Session A registers `add` service; Session B calls it; verify result.
- Verify caller's `service-call` returns false (and propagates a reason) when the service is unregistered mid-call.
- Verify wall-clock timeout via `pipeline-wait-timeout!` cancels a stuck handler.

**Patch commit:** v2.16.6.

### 4.5 Phase 2.4 — TIL surface (async half + introspection)

**TIL surface (this commit):**

| Word | Stack effect | Notes |
|---|---|---|
| `service-call-async` | `( name args-map -- request-id reply-obs )` | Reply observable yields the result-map when ready |
| `service-detach` | `( handle -- )` | Service outlives owner session; requires `services_detach` permission |
| `service-list` | `( -- array-of-maps )` | Each map: `{name, owner_session_id, detached, total_handled, in_flight}` |
| `service-stats` | `( name -- map )` | Per-service counters + queue depth |

**Files:** same as Phase 2.3, additive only.

**Change shape:** ~150 LOC + unit tests.

**Patch commit:** v2.16.7.

### 4.6 Phase 2.5 — Benchmarks (gate the merge)

**Files (new):**

- `tests/benchmark/service_rpc_latency.cpp` — Google Benchmark harness following the `examples/benchmark.cpp:1–51` pattern.
  - **Targets baked in as `state.SkipWithError(…)` if missed:** P50 < 10 µs, P99 < 50 µs intra-process. No allocation in the hot path beyond `ServiceRequest` + `std::promise` (verify via tcmalloc tracking or counter on `operator new`).
- `tests/benchmark/manifold_throughput.cpp` — establishes the publish/dispatch baseline `20260426A` called out as a gap.
  - **Targets:** publish (single sub, no transforms) > 1M msg/s; publish + RBAC > 500K msg/s; publish + ThreadDispatcher hop > 200K msg/s.
- `tests/CMakeLists.txt` — register the new benchmarks under the existing benchmark pattern (cf. `etil_benchmark` target wiring).

**If targets miss:** the work is restructured before merge, not relaxed. Possible restructures: switch from MPMC moodycamel to MPSC (one queue per service per caller pair); inline the dispatcher hop for service-call only; preallocate ServiceRequest pool.

**Change shape:** ~200 LOC of benchmark code.

**Patch commit:** v2.16.8.

---

## 5. Phase 3 — Layer A remainder (A1 + A2 + A4)

**Goal:** complete the Layer A surface for non-services use cases (TUI dashboards subscribing across sessions; audit feeds; debug taps).

### 5.1 Phase 3.1 — A1: RouteSpec::target_session_id filter

**Files:**

- `include/etil/manifold/route_spec.hpp:58–76` — add `std::optional<std::string> target_session_id;` (after line 75).
- `src/manifold/default_service.cpp:494–544` — `dispatch()`: when iterating subscribers, if the route's `target_session_id` is set, only deliver to subscribers whose session_id matches.
- `src/manifold/til_primitives.cpp` — extend `add_route` /  `channel-subscribe` TIL words to accept an optional target-session argument.

**Change shape:** ~50 LOC + tests.

**Test plan:** publish to a channel with two subscribers from different sessions; verify only the targeted session receives.

**Patch commit:** v2.16.9.

### 5.2 Phase 3.2 — A2: channels_cross_session role flag

**Files:**

- `include/etil/mcp/role_permissions.hpp:57–63` — add `bool channels_cross_session = false;` in the channels section.
- `src/mcp/auth_config.cpp:224–235` — parser entry.
- `src/manifold/default_service.cpp` — gate Phase 3.1's `target_session_id` and Phase 3.3's session-cleanup hook behind this flag. RBAC denial path follows the existing `channels_enabled` pattern.

**Change shape:** ~30 LOC + tests.

**Patch commit:** v2.16.10.

### 5.3 Phase 3.3 — A4: session-lifecycle route cleanup

**Files:**

- `src/mcp/session.cpp:131–142` — `Session::~Session()`: iterate routes owned by this session (need a way to find them — add a `routes_by_owner` index on `DefaultChannelService`) and call `remove_route()` for each.
- `include/etil/manifold/service.hpp` — add `routes_by_owner` accessor / index.
- `src/manifold/default_service.cpp` — populate the index on `add_route`; remove from index on `remove_route`.

**Open question to resolve in this commit:** what about routes the session registered with `--detached`-equivalent semantics? Probably none for routes (Layer B detach is for services); `Session::~Session()` cleans up everything route-side.

**Change shape:** ~80 LOC + tests.

**Test plan:** create session, register route, destroy session, verify route is gone (publish goes to no one).

**Patch commit:** v2.16.11.

---

## 6. Phase 4 — Documentation + final E2E

**v2.16.12.**

- README.md: new Appendix section for Cross-Session Services (TIL surface table, RBAC fields table, example fixture).
- CLAUDE.md: brief mention under "Key Concepts" (one paragraph + pointer to design docs).
- Local E2E: extend `tests/til/` with a multi-session fixture exercising `service-register` → `service-call` round-trip end-to-end.
- Deployed E2E: extend `tests/e2e/manifold/` with `services_loopback.til` if a multi-session SSH harness is feasible; otherwise document as a manual smoke test.
- Memory updates: write `project_cross_session_services_in_flight.md` while the branch is open; remove on land.

---

## 7. Cross-cutting concerns

### 7.1 RBAC

Every new TIL word is permission-checked at entry, before any work. Pattern matches existing manifold primitives:
```cpp
const auto* perms = ctx.permissions();
if (perms && !perms->services_enabled) {
    ctx.err() << "Error: service-X: services_enabled=false in role config\n";
    return false;
}
```
Pre-check pattern from `feedback_actionable_errors.md` — error message includes the word, the missing permission, and how to fix it.

### 7.2 Logging

Every service lifecycle event publishes on a Manifold channel (`etil.service.lifecycle.{registered,unregistered,detached,call,reply}`). No direct stderr; use `etil::core::logging::get("etil.services")` for diagnostics. Consistent with `feedback_no_direct_stdio_logging.md`.

### 7.3 Error handling per primitive

- `service-call` returns `( result-map )` on success; conditional-return convention applies if a failure path is needed (see CLAUDE.md "Conditional Return Convention").
- Handler xts that throw or fault: caught in the dispatcher, logged on `etil.services.handler.error`, reply sent with an `error: <reason>` field on the result-map.
- Wall-clock timeout via `pipeline-wait-timeout!` (already shipped in v2.15.4) bounds `service-call` waits.

### 7.4 Tests

Each commit includes its own unit tests. The branch's full debug + release ctest pass is the merge gate per `feedback_integration_requires_e2e.md`. Phase 4 adds the deployed E2E.

### 7.5 Cycle detection

Manifold already has cycle detection (`20260418B` §X). Phase 2 must verify it covers `service-call` → handler-publishes-on-channel-X → another-service-call. New unit test in Phase 2.2 to confirm.

---

## 8. Risks + open issues

### 8.1 Risks

- **Benchmark targets** may not be hit on first pass. Mitigation: Phase 2.5 is gated, restructure-not-relax (see §4.6).
- **A5 disrupts existing dispatcher tests.** Some `DISABLED_*` tests under `ETIL_MANIFOLD_ASYNC_DISPATCH_ENABLED` may regress when re-enabled with the new permissions context. Mitigation: enable them progressively, fix the one that breaks, repeat.
- **moodycamel header may exceed library size budget.** Header-only, ~few-KLOC. Should be fine but track in commit message if libetil grows noticeably.
- **Long branch** (12 commits is more than typical). Mitigation: a rebase against master after each Phase boundary keeps the diff clean. If master has churned significantly by Phase 3, consider mid-branch landing of Phase 1+2 as their own super-push, then continuing with Phase 3 on a fresh branch.

### 8.2 Open issues to resolve during implementation

Most carried from `20260426B` §6 and `20260502A` §5:

1. **Cancellation primitive** — `pipeline-wait-timeout!` covers wall-clock; cooperative tick checks inside long-running handlers are a separate gap. Document; defer concrete fix to a follow-up branch unless it blocks Phase 2.
2. **HeapObservable replies** — v1 returns `HeapMap` only. `service-call-stream` is a Phase 2.5+ extension if requested.
3. **Per-caller rate limits / queue fairness** — design exists in `20260426B` §6 item 3; defer to first-real-overload incident, not pre-built.
4. **Detached service admin UI** — `services_admin` role can `service-list` and `service-unregister` orphaned services. No CLI added in this branch; admin uses the TIL surface directly.
5. **TIL handler concurrency / worker pool** — single-threaded per service in v1. Pool support is post-this-branch.
6. **Reserved name patterns (`etil.system.*`)** — bypass register-permission but require `services_admin`. Implementation lands in Phase 2.2 as part of `ServiceRegistry::register_service`.

---

## 9. Verification — end-to-end

The branch is mergeable when ALL of these are green:

1. **Per-commit:** debug + release `scripts/build.sh all` and `scripts/test.sh all` pass.
2. **Phase 2.5 benchmarks:** numerical targets met (or the work is restructured).
3. **Local E2E (Phase 4):** new multi-session TIL fixture round-trips `service-register` → `service-call`.
4. **Deployed E2E (Phase 4 or post-deploy):** if a multi-session SSH harness exists by then, services_loopback.til runs against the deployed server and exits 0; otherwise manual smoke test documented.
5. **Broker connection inventory:** `scripts/inspect-nats.sh` shows no new long-lived NATS connections from etil-mcp-http (this work is in-process; broker count must be flat).
6. **CI green** on the deploy-remote push.

---

## 10. What ships

When this branch lands on master, ETIL gains:

- A typed cross-session RPC subsystem (`service-*` TIL surface) with RBAC, lifetime management, and benchmarked sub-50µs P99 latency.
- Cross-session pub/sub primitives (`channels_cross_session` role flag + `target_session_id` route filter) for observability use cases.
- A subscriber-context tee sink so handler output reaches the right TUI.
- Benchmarked publish/dispatch baselines for Manifold (the gap `20260426A` called out).
- moodycamel ConcurrentQueue as a vendored dependency.

Cross-session ITC implementation per `20260426B` is then **complete for the core surface**; further extensions (streaming replies, cancellation, worker pools) become discrete follow-ups on demand.
