# Cross-Session Services — Scope Decision

**Date:** 2026-05-02
**Status:** **SUPERSEDED 2026-05-02** by `20260502C-Cross-Session-Services-Design-Rethink.md`. The §1 use-case decision and the §3 benchmark / license-audit prerequisites still hold; the §2 three-phase scope (Layer A subset → Layer B → Layer A remainder) is obsolete because A3 and A5 turned out to be Layer B internals, not independently-shippable Layer A items. See `20260502C` §3 for the layering critique and §6 for which decisions carry forward.
**Original status:** Decision doc satisfying §8 items 1–2 of `20260426B`; tees up items 3–5
**Audience:** ETIL server / Manifold authors
**Related:**
- `20260426A-Manifold-Cross-Session-ITC-Survey.md` (gap analysis)
- `20260426B-Cross-Session-Services-Architecture.md` (architecture, §8 decision gate)
- `20260429B-Manifold-E2E-Validation-Results.md` (gate-open declaration; prerequisite cleared 2026-05-02)

---

## 1. Use case — confirmed (§8 item 1)

**Decision: yes, the use case is worth building.**

Concrete driver: a single operator runs **multiple TUI client sessions locally** (each its own MCP session), each driving a long-running ETIL **interpreter session on the deployment host**. The operator wants those interpreter sessions to **cooperate**:

- Session A computes intermediate state; session B asks A for a result.
- Session A streams progress; session B watches.
- Session A registers a long-lived service (e.g. a fitness evaluator, a corpus loader, an evolution oracle); other sessions invoke it without each having to re-load its state.
- A single TUI dashboard subscribes to "what's happening across all my interpreter sessions" without polling.

This is **a sustained operational pattern**, not a one-off. MongoDB + polling (the §8 item 1 alternative) does not fit: the cooperation is interactive, sub-second, and event-shaped, not store-and-query. The §1 design constraints from `20260426B` (in-process, no broker, sub-µs intra-process unicast, RBAC-aware) apply directly.

---

## 2. Scope — Layer A subset + Layer B (§8 item 2)

**Decision: ship a Layer A subset *first* as Layer B's structural enabler, then Layer B, then the Layer A remainder as observability/polish.**

This is *not* "Layer A only" or "Layer B only" — both are needed for the use case above. It *is* a refinement of the §8 item 2 default ("Layer B priority; Layer A only if dependency analysis demands"): dependency analysis below shows three of the five Layer A items are real prerequisites of Layer B, and two are not.

### 2.1 Dependency analysis

Mapping each Layer A item from `20260426B` §5 against what Layer B's `service-call` actually needs:

| Layer A item | Required by Layer B? | Reasoning |
|---|---|---|
| **A1** — `RouteSpec::target_session_id` filter | **No (substitutable)** | Layer B uses uniquely-named reply channels (`etil.service.reply.<owner_sid>.<request_id>`); request-id uniqueness already isolates one caller's reply from another's. A1 becomes valuable for cross-session pub/sub independent of services. |
| **A2** — `channels_cross_session` role flag | **No (separate concern)** | Gates A1+A4. Layer B has its own RBAC: `services_enabled`, `services_register`, `services_call_grants`. |
| **A3** — Subscriber-context tee sink | **YES** | When a service handler runs `type cr` to report progress, that output must reach the **caller's** TUI, not the owner's. A3 captures the subscribing session's `ExecutionContext::out_` at subscribe time so Manifold can re-tee on each delivery. Without this, `service-call` is silent from the caller's perspective even when the handler prints. |
| **A4** — Session-lifecycle hook | **No (parallel)** | Layer B has its own `Session::~Session()` cleanup for owned services (per the `detached` semantics in `20260426B` §5 Layer B). A4 cleans up Manifold *routes*; B cleans up *services*. They're independent passes through the same destructor. |
| **A5** — RBAC propagation to async xt | **YES** | The service handler xt runs on the owner's event loop but in response to a request from the caller. The handler must execute under **owner_permissions** (captured at `service-register` time), not under whatever permissions the dispatcher thread inherited. A5 stores `RolePermissions*` on the route and applies it at dispatch — exactly what B needs. |

**Verdict:**

- **A3 + A5 are hard prerequisites** of Layer B. Ship first.
- **A1, A2, A4 are not B prerequisites.** Ship after B, in a separate Layer A Phase 2 once specific observability use cases (TUI dashboard subscribing across sessions, audit feeds, etc.) are concrete.

### 2.2 Phase plan

Three phases, each ~one feature branch ending in a super-push:

**Phase 1 — Layer A subset (~300 LOC + tests)**
- A3: subscriber-context tee sink — `~200 LOC`
- A5: RBAC propagation to async xt — `~100 LOC`
- Tests: Phase 5a `ThreadDispatcher` + a multi-session unit test verifying delivered-output reaches the subscriber's `ExecutionContext::out_` and runs under the registrant's `RolePermissions`.

**Phase 2 — Layer B Service Registry (~600–800 LOC + tests + benchmarks)**
- `ServiceEntry` + `ServiceRequest` types
- `service-register`, `service-detach`, `service-unregister`, `service-call`, `service-call-async`, `service-reply`, `service-list`, `service-stats`
- `services_*` RBAC fields in `RolePermissions`
- moodycamel ConcurrentQueue dependency (after license audit — §3 below)
- Per-call `std::promise` + condvar wake on the hot path
- Benchmark — `tests/benchmark/service_rpc_latency.cpp` (§3 below)

**Phase 3 — Layer A remainder (~140 LOC + tests)** *— deferred until a use case names a TIL word*
- A1: `RouteSpec::target_session_id` + dispatch filter — `~50 LOC`
- A2: `channels_cross_session` role flag — `~30 LOC`
- A4: session-lifecycle route cleanup — `~60 LOC`

### 2.3 Why this ordering

- **Smallest viable Layer B** — Phase 1 ships only the A items B can't function without; Phase 3 isn't blocking anything.
- **Failures contained** — if Phase 1 surfaces deeper issues with the dispatcher or RBAC propagation, we discover them on a 300-LOC change, not buried in 800 LOC of new RPC.
- **Layer A Phase 2 (Phase 3 above) ships under demand** — a real cross-session TUI feature can name the A1/A2/A4 it needs and that becomes the spec; speculative pub/sub features tend to overfit.
- **No dependency-cycle risk** — Phase 2 doesn't need anything from Phase 3.

---

## 3. Carry-forward — §8 items 3 and 4

These are NOT decided here but are the prerequisites Phase 2 must satisfy before its branch is created.

### 3.1 Benchmarks (§8 item 3)

Two new files, written **before** Phase 2 implementation, with numerical targets baked in as test assertions:

- `tests/benchmark/manifold_throughput.cpp` — establishes the publish/dispatch baseline that didn't exist when `20260426A` was written (it called this out as a gap). Targets:
  - **Publish (single subscriber, no transforms): > 1M msg/s**
  - **Publish + RBAC check (1 channel grant): > 500K msg/s**
  - **Publish + ThreadDispatcher hop + subscriber: > 200K msg/s**
- `tests/benchmark/service_rpc_latency.cpp` — Phase 2 quality gate. Targets:
  - **`service-call` round-trip P50 < 10 µs** (intra-process, no payload, simple xt)
  - **`service-call` round-trip P99 < 50 µs**
  - **No allocation in the hot path beyond the queued `ServiceRequest` and the `std::promise`**

If Phase 2 cannot hit these, the work is restructured before merge — not relaxed targets.

### 3.2 License audit (§8 item 4)

Two new dependencies for Phase 2:

- **moodycamel ConcurrentQueue** — BSD or Boost (dual-licensed). Repository: `https://github.com/cameron314/concurrentqueue`. Header-only.
- **rigtorp SPSCQueue** — MIT. Repository: `https://github.com/rigtorp/SPSCQueue`. Header-only. *Optional*: only needed if the per-call reply path benefits from SPSC over MPMC; can be deferred to a Phase 2.5 if the MPMC path is fast enough on its own.

Add to `cmake/Dependencies.cmake` via `FetchContent` only after:
1. Confirming licence text in repo HEAD against the LICENCES manifest.
2. Including upstream LICENSE in our `LICENSES/` dir.
3. Brief CLA review (both projects accept patches under inbound=outbound; no CLA needed for our consumption — confirm before adding).

---

## 4. What lands next — §8 item 5

Per the original §8 item 5 wording, the next document to write is the implementation plan:

`docs/claude-design/<date>-Cross-Session-Services-Phase-1-Implementation-Plan.md`

Phase 1 only — Layer A subset (A3 + A5). It will:

- Cite specific source files to touch (`src/manifold/dispatcher.cpp`, `src/manifold/default_service.cpp`, `include/etil/manifold/service.hpp`, the `RouteSpec` struct, etc. — verified at write-time, not asserted from this doc).
- Specify per-phase patch bumps per `20260403A-feature-branch-workflow.md` and the new "land in-flight branch first" policy (`feedback_branch_land_in_flight_first.md`).
- Include the test plan (multi-session unit test for A3 + A5; integration test exercising both via a TIL fixture).

Phase 2 and Phase 3 implementation plans are written **after** their respective predecessors land on master — not pre-committed here.

---

## 5. Open issues to defer to Phase 2's plan

From `20260426B` §6, items that don't need to be decided to start Phase 1 but must be settled before Phase 2 starts:

- **Cancellation** — the per-call deadline + cooperative tick check belongs in Phase 2's `service-call`. Carry-forward note for the Phase 2 plan: align with the `pipeline-wait-timeout!` knob shipped in v2.15.4 (similar wall-clock-vs-tick separation).
- **Reply marshalling for HeapObservable returns** — defer; v1 of `service-call` returns `HeapMap` only. A `service-call-stream` variant returning a HeapObservable can be a Phase 2.5 once a use case requests it.
- **Echo / cycle detection across services** — Manifold already has cycle detection; Phase 2 will need to verify it covers the `service-call` → handler-publishes → `service-call` chain. Test, don't redesign.
- **TIL handler concurrency / worker pool** — confirm v1 is single-threaded per service. Pool support is not in scope.

`20260426B` §6 items 1, 3, 4 (perf baseline, queue fairness, detached service ownership) are addressed in §3 above (baseline = benchmarks; fairness = Phase 2 plan; detached ownership = Phase 2 plan).

---

## 6. Summary

- §8 item 1 — **decided yes** (multi-TUI cooperation is the operational driver).
- §8 item 2 — **decided: Layer A subset (A3+A5) → Layer B → Layer A remainder**. Three phases.
- §8 item 3 — **prerequisite for Phase 2**: write benchmarks first with numerical targets.
- §8 item 4 — **prerequisite for Phase 2**: license audit + LICENSES manifest update.
- §8 item 5 — **next document**: Phase 1 implementation plan (Layer A subset).
