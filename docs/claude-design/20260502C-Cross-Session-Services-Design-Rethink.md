# Cross-Session Services — Design Rethink

**Date:** 2026-05-02
**Status:** Active. Supersedes the per-phase scope decision in `20260502A` and the implementation plan in `20260502B`. Critiques the layering in `20260426B`. Forwards to `20260502D` for the new Layer-B-first design.
**Audience:** ETIL server / Manifold authors / future me
**Related:**
- `20260426A-Manifold-Cross-Session-ITC-Survey.md` (gap analysis — still valid)
- `20260426B-Cross-Session-Services-Architecture.md` (architecture — partially superseded; see §3 critique)
- `20260502A-Cross-Session-Services-Scope-Decision.md` (**RETIRED** — see top-of-doc status line)
- `20260502B-Cross-Session-Services-Phases-1-3-Implementation-Plan.md` (**RETIRED** — see top-of-doc status line)
- `20260502D-Service-Registry-Design.md` (forthcoming, Layer-B-first design)

---

## 1. Why this doc exists

Two days after the Manifold E2E gate opened (and immediately after `20260502A` + `20260502B` proposed a 3-phase plan to ship Cross-Session Services), I started reading the codebase to begin Phase 1 implementation. Two discoveries in rapid succession invalidated the plan's framing:

1. **A5 (RBAC propagation to async xt) has no consumer today.** The dispatcher worker thread invokes `ISink::accept(Message)` and built-in `ITransform::apply(Message)`. Neither runs TIL xt's. There is no `XtTransform`. Loop transform xt's installed via `channel-add-transform` are wrapped via `HeapObservable::map_with_cancel` and run on the *subscriber's* thread in the *subscriber's* `ExecutionContext` — not on the dispatcher thread.
2. **A3 (subscriber-context tee sink) also has no consumer today.** `prim_channel_subscribe` and the `mcp-on-*` family return Observables; the user drives them with `obs-subscribe` on their own thread/ctx. The xt callback fires in the subscriber's ctx already — no tee needed.

Both A3 and A5 turn out to be the same conceptual thing — *preserve some session/registrant state across a thread hop into the dispatcher* — and that thread hop **does not happen anywhere in the codebase today**. The first place it will happen is Layer B's service handler invocation. So "Layer A" is not a separable layer; it's a list of facilities Layer B will need internally.

The plan-doc revisions I tried to layer on top of this discovery (first dropping A5, then dropping A3 too) made the framing more honest but kept fighting the architecture doc's premise. Stopping and rethinking the architecture is the right move.

---

## 2. What was actually discovered (verbatim)

For traceability — these are the conversation findings, distilled:

> Loop transform xt's (`channel-add-transform`) are wrapped via `HeapObservable::map_with_cancel` and run on the subscriber's thread in the subscriber's `ExecutionContext`. They already get the right permissions for free.
>
> `mcp-on-*` family returns an Observable; xt callbacks fire when the subscriber drains it — same story, subscriber's thread.
>
> The dispatcher worker only invokes `ISink::accept(Message)` and built-in `ITransform::apply(Message)`. Neither runs TIL xt's. There's no `XtTransform` in the codebase.

Verified by direct reading of `src/manifold/dispatcher.cpp` (~lines 67-118), `src/manifold/default_service.cpp` (~lines 489-544 for dispatch; ~lines 58-100 for `apply_transforms_and_deliver`), `src/manifold/til_primitives.cpp` (`prim_channel_subscribe` at 639-668; `mcp_on_channel_internal` at 1020-1042; loop transform wrapping at 845-852), and `src/core/observable_primitives.cpp` (`prim_obs_subscribe` at 303-325).

Also verified: zero references to `ExecutionContext`, `ctx.`, or `get_ctx` anywhere in `dispatcher.cpp`, `default_service.cpp`, or `sinks.cpp`. The dispatcher-side code is `Message`-only.

---

## 3. Critique of `20260426B`'s "two-layer" framing

`20260426B` §5 organizes the work into:

> Layer A — Extend Manifold for fan-out / observability across sessions
> Layer B — New "Service Registry" subsystem for typed request/response

with five Layer A items (A1–A5). The implicit claim is that Layer A is independently useful: "observability and best-effort fan-out across sessions. Good enough for telemetry, audit, debug taps." (`20260426B` §5 "Why both layers" first bullet.)

**Where the framing breaks down:**

- **A3 and A5 are not Layer-A primitives** — they are dispatcher-thread facilities for an xt-running route, and no xt-running route exists outside Layer B's service handlers. Reading them as "Layer A" suggests they could ship and be useful before Layer B; they cannot.
- **A1 (`RouteSpec::target_session_id`) and A4 (session-lifecycle route cleanup) are real Layer-A primitives** — they extend the Manifold pub/sub surface with no Layer B dependency. A TUI dashboard that subscribes across sessions could use them today (well, after they ship).
- **A2 (`channels_cross_session` role flag)** is a meta-primitive that gates A1 + A4. It's also Layer A in the meaningful sense.

So the actual decomposition is:

| Item | What it really is |
|---|---|
| A1, A2, A4 | True Layer A — cross-session pub/sub primitives. Independently useful. |
| A3, A5 | Internal facilities of any subsystem that runs an xt on the dispatcher thread. No standalone use case. **Belong with whichever subsystem first introduces such a path.** |
| Layer B | The first (and currently only) such subsystem. |

The §5 claim "Layer A alone: good enough for telemetry…" is **only true if 'Layer A' means {A1, A2, A4}** — not the full A1-A5. The five-item grouping conflates two different categories.

**What's salvageable from `20260426B`:**

- §1 (use case), §2 (codebase facts), §3 (C++ ecosystem candidates), §4 (build-on-moodycamel-+-rigtorp recommendation), §5 Layer B description (~75 lines of Layer B detail), §6 (open questions), §7 (Manifold E2E gate prerequisite — already satisfied 2026-05-02).

**What needs rewriting:**

- §5 Layer A description (replace with a {A1, A2} list — A4 was originally here but `20260502D` §8 folds it into the Service Registry design; see "Revision" note below).
- §5 "Why both layers" section (the Layer-A-alone use case is real but smaller; Layer B alone is essentially the whole product).
- §8 decision-gate items (item 2 "pick scope" is moot under the new framing — Layer B is what ships; A1/A2 ship if and when an observability use case names them).

`20260426B` itself does not need to be edited or retired. It remains a useful design-input snapshot. The new design proceeds in `20260502D` and explicitly forwards to `20260426B` for the still-valid sections.

**Revision (after `20260502D` review):** A4 (session-lifecycle route cleanup) was originally classified here as "Layer A — defer to a future doc". `20260502D` §8 + F5 retracts that deferral and folds A4 into the Service Registry design. Reasoning: without A4, services leak Manifold routes by construction whenever a handler installs one (`channel-tap-nats`, `obs-loop-channels`, etc.). A4 was the named fix for this leak; bundling it with the Service Registry design (a) closes the gap structurally rather than as a documentation footnote on handler responsibility, (b) also fixes the broader pre-existing Manifold session-route leak that affects non-service callers (TUI sessions installing taps), and (c) costs little incremental work since the same `RouteOwnership` field + reverse indices serve both the per-service and per-session cleanup paths. **A1 and A2 remain out of scope for this design pass.**

---

## 4. The Layer-B-first design pass (forward reference)

`20260502D-Service-Registry-Design.md` (forthcoming, this same session if time permits) writes Layer B from scratch under the constraint:

> Design as if Layer A doesn't exist. At the end, list the internal facilities that turn out to be needed.

Expected outcomes:

- The "internal facilities" list **will** include something equivalent to A3 (capture subscriber-side stream for tee) and A5 (capture registrant permissions for handler invocation), but framed as Layer B internals, not separately-shipping Layer A items.
- The "internal facilities" list **may also** include things `20260426B` didn't anticipate — e.g., a per-service handler `ExecutionContext` lifetime model, a request-id-to-promise registry, a reply channel naming convention.
- A1, A2 will not appear in `20260502D`. They become a separate, independent design doc — written if/when a cross-session pub/sub use case emerges (TUI dashboard, audit feed, debug tap subscribing across sessions). The Manifold E2E gate-open declaration unblocks that work too, but it has no current driver.
- **A4** was originally listed here too (deferred), but the channel-cleanup question revealed services need it structurally. `20260502D` §8 + F5 fold A4 into the Service Registry design.

---

## 5. Concrete actions

This doc, when committed, takes the following actions:

1. **Marks `20260502A` retired.** Adds a `**Status:** SUPERSEDED by 20260502C` line at its top. The doc remains in history for traceability; its scope-decision content is replaced by §6 of this doc (decisions restated under the new framing).
2. **Marks `20260502B` retired.** Adds the same status line. The implementation plan was premature; a new one will be drafted *after* `20260502D` lands and is reviewed.
3. **Does NOT edit `20260426B`.** It remains a design-input snapshot. Readers should consult §3 of this doc for the layering critique before acting on `20260426B` §5.
4. **Forwards to `20260502D`** for the new design.

---

## 6. Decisions, restated

The decisions from `20260502A` that **still hold** under the new framing:

- §1 — Yes, the use case is worth building (multi-TUI / multi-interpreter-session cooperation).
- §3.1 — Benchmarks remain a Phase 2 prerequisite. Numerical targets stand: `service-call` round-trip P50 < 10 µs, P99 < 50 µs intra-process; Manifold publish > 1M msg/s.
- §3.2 — License audit for moodycamel ConcurrentQueue (BSD/Boost) remains the Phase 2 prerequisite. rigtorp SPSCQueue (MIT) is still optional, decided per-design in `20260502D`.

The decisions that **are obsolete** under the new framing:

- §2.1 — Dependency analysis (A3+A5 as Layer B prerequisites) was premised on A3+A5 being Layer A items. Under the new framing, A3+A5 are Layer B internals that don't need a separate phase.
- §2.2 — "Three phases" is reduced to "one design pass + one implementation pass for the Service Registry; A1/A2/A4 are out of scope until a use case emerges."

The decisions that **are open** under the new framing (carried into `20260502D`):

- What does the per-service handler `ExecutionContext` look like? Does the service own one (long-lived), or does each request synthesize a fresh one?
- How are the captured `RolePermissions` invalidated when the registering session's role config changes?
- Does the reply channel naming convention need RBAC overrides, or do the existing `etil.service.*` patterns suffice?
- What's the cancellation story given the v2.15.4 `pipeline-wait-timeout!` knob — is it sufficient for `service-call` waits, or does the service handler need its own wall-clock budget?

---

## 7. What this changes about the branch state

- Branch `cross-session-services` was created from master at v2.15.4 → v2.16.0, then deleted (no real work was done on it; the v2.16.0 bump commit is gone).
- No code was written. The implementation plan in `20260502B` is retired without ever being acted on.
- The design rethink + new Layer-B design land as docs-only commits on master.

A new feature branch will be created when `20260502D` (and any subsequent implementation plan) is reviewed and ready for execution. Until then, master is the working surface.

---

## 8. Lessons (for future design docs in this codebase)

Worth recording so the same trap doesn't recur:

- **Validate "Layer X is independently useful" claims by finding a real consumer in the codebase or a real use case in the user's words.** A speculative consumer ("a TUI dashboard might want this") is not enough. The claim should survive "what would actually consume this code on day one?"
- **Distinguish between *primitives that compose into a feature* (Layer A in the original framing) and *internal facilities of a subsystem* (what A3+A5 actually are).** The former are independently testable, shippable, and useful. The latter become coherent only with the subsystem they support.
- **A code-grounded read of the implementation surface should precede the implementation plan, not follow it.** The plan in `20260502B` was written with file:line citations harvested by an Explore agent, but the agent didn't synthesize whether the cited code actually contained the *pattern* the plan was extending. Future implementation plans should include a short "current behavior" section per touch point that confirms the pattern exists.
