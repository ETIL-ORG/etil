# Evolution / AST-Mutation Logging — Manifold Re-integration

**Date:** 2026-07-02
**Status:** Summary + opportunity memo (no code changes proposed here yet)
**Audience:** picking the AST-mutation work back up after the Manifold / Service
Manager / security detour.

---

## TL;DR

We stopped active work on AST-level mutation back around **v2.5.2** because the
evolution logging was too coarse to see *what the mutations were actually
doing*. We then spent v2.4–v2.17 building exactly the substrate that problem
needed — **Manifold** (named, RBAC'd, routable channels) and the **Service
Manager** (cross-session routing) — but never went back and rewired the
mutation code to use it. The channel *hook* for evolution even shipped
(`EvolveLogger` Phase 4d absorption), **but it is dormant**: nothing ever calls
`EvolveLogger::set_channels()`, so the 17 per-category `etil.evolution.<cat>`
channels never actually emit. Only `etil.evolution.generation.start/.end` are
live. The opportunity is to (a) turn the existing absorption on, and (b) enrich
the mutation call sites into fine-grained, per-decision channels so we can
finally analyze substitutions, grows, repairs, bridges, crossovers, and the
MCE "original impl vs mutated impl" comparison in real time.

---

## 1. Where we left the AST-mutation work

The last substantive evolution/mutation commits (newest first):

| Version | Commit | What |
|---------|--------|------|
| v2.5.2 | `a64fbc3` | Phase 4d — `EvolveLogger` absorbed into `etil.evolution.<category>` (the channel hook) |
| v2.5.2 | `f3da268` | Phase 4c — engine publishes `etil.evolution.generation.**` |
| v2.3.11 | `ea1fcee` | ConceptDAG Tier B — UCB contribution weighting |
| v2.3.x | (several) | ConceptDAG data structure, DAG-aware scheduling, variance-based contribution weights, DAG logging category |
| v2.2.x | `bc3757a`… | MCE Phase 1 — `evolve-chain` orchestration + sub-concept evolution, dictionary cache-invalidation fix, cross-type benchmarks |

**Why we broke off:** the diagnostics were a single flat, file-based narrative
(`YYYYMMDDThhmmss-evolve.log`). You could turn categories on/off with a bitmask,
but there was no way to *slice one mutation kind out in real time*, no
structured payloads to post-process, and no way for the TUI or an external
consumer to watch, say, only `substitute` decisions or only the type-repair
hops. Phases 4c/4d were the first stab at fixing that by pointing evolution at
Manifold — but they were minimal wiring, done just as the Manifold build was
ramping, and the mutation call sites themselves were never enriched.

## 2. What got built in the interim (the detour that became the platform)

The work since v2.5.2 was, in effect, "build the logging/observability
substrate properly, first":

- **Manifold** (`v2.4.2` → `v2.15.x`) — the I/O channel pipeline. Every
  diagnostic, language-I/O, evolution-trace, and MCP notification can flow
  through a **named channel**; producers `publish(msg)`, routes (pattern +
  transforms + sink) dispatch. Adds RBAC (7th `RolePermissions` domain), cycle
  detection, bounded dispatch, file/broker/SSE sinks, and a `MessageOrigin`
  tuple that uniquely identifies every event across the fleet. See
  `20260418B-IO-Channel-Pipeline-Architecture.md` and the logging-policy survey
  `20260418A` §11 (the no-direct-stdio rule).
- **Service Manager** (`v2.16.x`) — cross-session subsystem on top of Manifold:
  one session registers a named handler, any other calls it; 10-word
  angle-bracket TIL surface; manager-owned `etil.service.**` namespace. This is
  the "routing" layer — it can aggregate/relay channel traffic across sessions.
  See `20260502F-Service-Manager-Design.md`.
- **Security hardening** (`v2.17.0`, this week) — closed both audit Criticals
  (session hijack, Service Manager UAF) plus the Highs/Mediums/reachable Lows;
  NATS broker sink now off by default. Relevant here mainly because it hardened
  the very channel/RBAC machinery evolution logging would ride on.

Net result: we now have a **fleet-wide, named-channel, RBAC-gated, routable,
bounded** observability pipeline. That is precisely the tool the mutation
analysis wanted back at v2.5.2 — it just hasn't been pointed back at the
mutation code.

## 3. Current evolution-logging state (ground truth, 2026-07-02)

`EvolveLogger` (`include/etil/evolution/evolve_logger.hpp`):

- **17 categories** (`EvolveLogCategory`, a `uint32_t` bitmask): `Engine`,
  `Decompile`, `Substitute`, `Perturb`, `Move`, `ControlFlow`, `Grow`,
  `Shrink`, `Crossover`, `Repair`, `Compile`, `Fitness`, `Selection`,
  `Bridge`, `Diff`, `ASTDump`, `DAG`.
- **2 levels**: `Logical` (narrative), `Granular` (function-level tracing).
- **Owned by** `EvolutionEngine::logger_`; shared into `ASTGeneticOps` and
  `BridgeMap` via `set_logger()`.
- **Phase 4d channel absorption**: `log()/detail()` are *written* to publish
  onto `etil.evolution.<suffix>` where `suffix` comes from
  `category_channel_suffix()` (`engine`, `decompile`, `substitute`, `perturb`,
  `move`, `control`, `grow`, `shrink`, `crossover`, `repair`, `compile`,
  `fitness`, `selection`, `bridge`, `diff`, `ast-dump`, `dag`). Message tags
  carry `level`.

The gap — verified against current `src/`:

| Signal | Status |
|--------|--------|
| `etil.evolution.generation.start` / `.end` | **LIVE** — published directly by the engine (`src/evolution/evolution_engine.cpp:85,87`) to a `ChannelService`. |
| `etil.evolution.<category>` (17 channels) | **IMPLEMENTED BUT DORMANT** — the absorption code exists, but `EvolveLogger::set_channels()` is **never called** anywhere in `src/` or `examples/`. The logger's `channels_` stays `null`, so these channels never emit in any runtime. |
| Per-decision events (candidate chosen/rejected, type-compat filter, bridge hop, repair step, before/after AST diff) | **MISSING** — the mutation call sites emit coarse human-readable strings to the file, not structured per-decision events. |
| MCE "original impl vs mutated impl" comparison | **MISSING** as a channel — `evolve-sub` mutates a sub-concept but scores chain-level fitness; there is no channel that pairs the two for analysis. |

So the single highest-leverage fact: **the plumbing is built and the hook
shipped; it was just never turned on, and the call sites were never enriched.**

## 4. The opportunity — fine-grained mutation channels

Two layers of work, smallest-first.

### 4a. Turn on what already exists (near-zero risk)

Call `engine.logger().set_channels(channels)` wherever the evolution runtime
has a `ChannelService` in hand — the MCP interpret path
(`src/mcp/tool_handlers.cpp`, which already does `ctx.set_channels(channels)`)
and the REPL (`examples/simple_repl.cpp:421`, same). That alone makes all 17
`etil.evolution.<category>` channels go live with today's call sites, and a
TUI/file sink can immediately subscribe to, e.g., `etil.evolution.substitute`
or `etil.evolution.repair.**`.

### 4b. Enrich the mutation call sites (the real payoff)

Give the hot decisions their own sub-channels and **structured (JSON) payloads**
so a consumer can filter and post-process instead of scraping prose. Candidate
map (names illustrative):

- `etil.evolution.substitute.{candidate,type-filtered,selected,rejected}` —
  each carrying the mutation point, inferred type stack, the candidate word, and
  the `SignatureIndex::find_type_compatible()` verdict.
- `etil.evolution.grow` / `.shrink` / `.move` / `.control` — node added/removed,
  block moved, control-flow wrap/unwrap.
- `etil.evolution.repair.{shuffle,bridge-hop,adjacent-inverse-rejected}` —
  every `TypeRepair` step, including the rejected adjacent-inverse bridges.
- `etil.evolution.bridge.{lookup,insert,multi-hop}` — `BridgeMap` traversals.
- `etil.evolution.crossover.{cut,graft,type-mismatch}` — parent A/B cut points
  and graft outcome.
- `etil.evolution.fitness.{eval,error,nan}` — per-test-case results; the NaN /
  fitness-error path already routes to the evolution log, so channelizing it is
  a small step.
- `etil.evolution.diff` — before/after AST (the `Diff`/`ASTDump` categories
  already produce this textually).

### 4c. MCE / co-evolution comparison (your "original vs same word impl")

The specific thing you called out — comparing **the original word
implementation against the mutated word implementation**, at both sub-concept
and chain level. `evolve-sub ( sub-str chain-str -- n )` mutates a sub-concept
but evaluates chain-level fitness; nothing today pairs the two for analysis.
Proposed:

- `etil.evolution.mce.sub-mutated` — `(concept, original-impl-id,
  mutated-impl-id, sub-local-signal)`.
- `etil.evolution.mce.chain-fitness` — the chain-level score attributed back to
  that sub-mutation.
- `etil.evolution.mce.impl-compare` — the paired record: same concept, original
  vs mutated `ImplId`, sub-fitness vs chain-fitness delta.

This is what lets us see *why* a locally-worse sub-implementation wins at the
chain level (the whole point of MCE), which the flat log can't show.

### 4d. Consumer / routing story

Manifold + Service Manager already provide the delivery side: a TUI panel or a
file sink subscribes to a channel subtree (`etil.evolution.substitute.**`);
`RingBuffered` delivery + subscription filters keep high-rate decision channels
from overwhelming a consumer; RBAC gates who may read what; and the Service
Manager can aggregate a fleet of evolution runs onto one consumer. None of that
needs new infrastructure — only the producer side (4a/4b/4c).

**Status: 4a is DONE** (2026-07-02). `ExecutionContext::set_channels()` now
forwards to the attached engine's `EvolveLogger::set_channels()`, so every
existing `ctx.set_channels(channels)` site (MCP interpret path + REPL) lights up
all 17 `etil.evolution.<category>` channels. No regressions (192 evolution/
manifold/core tests green).

---

## 4.5 Architecture decision — **Logging as a Service** (2026-07-02)

**Decision (operator directive):** logging is provisioned and routed through the
**Service Manager**, not by each session wiring its own sinks. The Manifold
channels are the *transport*; a registered **logging service** is the
cross-session *control + aggregation plane*.

**Why the Service Manager.** It already gives us cross-session registration,
RBAC, and routing. A per-session file/TUI sink can only see *its own* run; a
logging service registered by a privileged/operator session can tap and
aggregate the evolution traffic of **every** session, and gives one place to set
levels/categories, add consumers, query recent history, and fan out to sinks.

**Shape (to be refined on the fly as we debug):**

- **Transport** — producers publish onto `etil.evolution.**` (done via 4a) and,
  later, the finer subtrees from 4b/4c. Decoupled and high-rate friendly.
- **The logging service** — a named handler in the Service Manager (e.g.
  `log.collector`). On registration its handler installs **channel taps**
  (routes with `RouteOwner::Service`, so they cascade-clean on `<unregister>`)
  onto the subtrees it aggregates (`etil.evolution.**` first; `etil.**` later).
- **Control surface** — service operations invoked with `<call>` / `<call-async>`
  (JSON args/result per the service wire format): `subscribe(pattern, sink)`,
  `set-level(category, level)`, `query(recent, filter)`,
  `attach-sink(file|tui|broker)`. This is what makes the mapping/granularity
  iteration cheap — change *what is collected* without touching producers.
- **High-rate vs control split** — recommend **channel taps** for the high-rate
  mutation events (the service subscribes; producers stay decoupled) and
  **service calls** only for the low-rate control operations. Avoid a
  `<call-async>` per log record.
- **Persistence** — a fleet-wide collector should `<detach>` so it outlives the
  registrant session (requires `services_detach` per the v2.17.0 SM-DETACH fix).

**Interactions with the v2.17.0 security model (must respect):**

- The service's own `etil.service.<name>.req/.reply` traffic rides the
  manager-private `etil.service.**` namespace, which is now **RBAC-closed to
  sessions** (SM2 fix) — only the manager (null principal) uses it. Fine: the
  collector reaches it through the normal `<register>`/`<call>` surface.
- The `etil.evolution.**` taps are subject to **normal channel RBAC** — the
  collector's session needs Read grants on those subtrees.
- If the logging service forwards **off-box** (broker sink), note audit **S4**:
  `channels_network_sink` is a **dead flag** (defined but never enforced) and
  the NATS sink is off by default. Close that enforcement gap before shipping a
  network-forwarding logging service.

**Open choices (decide as we go):** one collector vs per-category collectors;
which session/role owns it; structured-payload schema; whether the legacy
`EvolveLogger` file path stays in parallel or is retired once the service exists.

## 5. Proposed next steps (ordered)

1. ~~**Wire `set_channels` on the engine's logger** (4a).~~ **DONE 2026-07-02** —
   `ExecutionContext::set_channels` forwards to `EvolveLogger::set_channels`; all
   17 `etil.evolution.<category>` channels now emit.
2. **Stand up a minimal `log.collector` service** (§4.5) — register a handler
   that taps `etil.evolution.**` and writes to a sink; validate cross-session
   collection end-to-end. This is the "logging as a service" beachhead.
3. **Run AST mutations against it** and refine channel mapping/granularity **on
   the fly** — the granularity is expected to be discovered empirically while
   debugging, not designed up front. The service's `subscribe`/`set-level`
   surface makes this iteration cheap.
4. **Switch category payloads to structured JSON** (tags for
   generation/child/concept/impl-id) as the analysis needs demand.
5. **Add the finer sub-channels** for substitute / repair / bridge / crossover
   decisions (4b), highest-signal first, as they prove useful.
6. **MCE comparison channels** (4c) and a **TUI "mutation trace" consumer**.

## 6. Open questions for you

- **Granularity vs volume.** Per-decision channels can be very high-rate. Do we
  want them always-on (relying on RingBuffered + no subscribers = cheap), or
  gated behind the existing `EvolveLogLevel::Granular` + category mask?
- **Payload format.** String (keep it simple, matches today) vs structured JSON
  (filterable/analyzable). Recommendation: JSON for the new sub-channels, keep
  the legacy file lines as-is for continuity.
- **Legacy file logger.** Keep it in parallel (it's zero-overhead when Off), or
  migrate fully to channels once the consumer surface exists?
- **MCE identity.** What stably identifies "the same word implementation" across
  generations for the `impl-compare` pairing — is `ImplId` stable enough, or do
  we need a lineage id?

---

### Cross-references

- `docs/claude-design/20260418A-Logging-Infrastructure-Survey.md` — logging
  substrate + no-direct-stdio policy (§11).
- `docs/claude-design/20260418B-IO-Channel-Pipeline-Architecture.md` — full
  Manifold architecture.
- `docs/claude-design/20260405D-MCE-Phases-1-3-Implementation-Plan.md` — MCE
  design; `20260405A` review; `20260407A/B/C` validation + selection-mode
  experiments.
- `docs/claude-design/20260502F-Service-Manager-Design.md` — routing layer.
- Code: `include/etil/evolution/evolve_logger.hpp` (categories + Phase 4d hook),
  `src/evolution/evolve_logger.cpp` (`category_channel_suffix`),
  `src/evolution/evolution_engine.cpp:85,87` (live generation events),
  `include/etil/evolution/ast_genetic_ops.hpp` (mutation ops:
  `substitute_call`, `grow_node`, `mutate_control_flow`, `block_crossover`,
  `mutate`, `crossover`), `include/etil/evolution/bridge_map.hpp` (`BridgeMap`).
