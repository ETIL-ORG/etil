# log.collector — Phases 1–5 Review

**Date:** 2026-07-03
**Scope:** The "logging as a service" work — turning evolution/AST-mutation
logging into a cross-session Service Manager service (`log.collector`) with a
real route lifetime.
**Status:** Phases 1–5 complete and deployed. Shipped across **v2.18.0**
(foundation + Phases 1–3) and **v2.19.0** (Phases 4–5).

**Source docs**
- `20260702C-Evolution-Logging-Manifold-Reintegration.md` §4.5 — architecture.
- `20260702D-Log-Collector-Service-Implementation-Plan.md` — the 5-phase plan.
- `20260703A-Log-Collector-Lifetime.md` — Phase 4–5 as-built + RBAC.

---

## 1. Goal & architecture (recap)

Evolution logging is provisioned and routed through the **Service Manager**,
not by each session wiring its own sink. Two layers:

- **Transport** — producers publish on server-wide Manifold channels
  (`etil.evolution.**`, 17 `etil.evolution.<category>` subtrees). Lit up by
  `ExecutionContext::set_channels()` → `EvolveLogger::set_channels()`.
- **Control plane** — a registered `log.collector` service installs channel
  **taps** (server-wide, so one collector captures every session) and exposes
  control ops over `<call>`. High-rate mutation events flow over the taps;
  only low-rate control goes through service calls.

```
producers ──publish──▶ etil.evolution.**  (server-wide channels)
                              │  taps (RouteOwner::Service)
                              ▼
        ┌─ log.collector service (services-bundle) ─┐
any session ──<call>──▶  file-on/off, mq-on/off,    │
        │   collect, status → tap/untap sinks        │
        └─────────────────────────────────────────────┘
                              │
                     file sink / NATS sink
```

## 2. Phase-by-phase results

### Phase 1 — bundle vocabulary ✅ (v2.18.0)

**Problem:** the services-bundle interpreter boots with **empty startup
files**, so `builtins.til` is absent and self-hosted words like `variable`
(needed for handler handle-state) don't exist — only C++ primitives.

**Resolution:** option (a), zero C++ change. `create` and `,` *are*
primitives, so `s" : variable create 0 , ;" <evaluate>` defines `variable`
into the bundle, after which the mechanism words compile normally.
`<evaluate>` is per-line, so each bundle def is a single line.

### Phase 2 — services-bundle mechanism + dispatcher ✅ (v2.18.0)

`log-collector-handler` compiled into the shared bundle: reads `op` from the
args-map and dispatches via nested `s=` string compares, `<reply>`ing a
result map. Handle state (`_lc-file-h`, `_lc-mq-h`, `_lc-pattern`) lives in
bundle `variable`s. Registered as `log.collector`. Each `-on` removes its
prior tap first (idempotent re-arm).

### Phase 3 — caller-side high-level words ✅ (v2.18.0)

`data/log-collector-service.til` — the loadable package. Public words build
the args map and `<call> log.collector`, so the *service* runs while the
ergonomic surface stays the same, now cross-session:

`log-file-on ( path -- )` · `log-file-off ( -- )` · `log-mq-on ( url codec -- )` ·
`log-mq-off ( -- )` · `log-collect! ( pattern -- )` · `log-status ( -- map )` ·
`log-collector-detach ( -- )`.

Validated on the live server; unit tests `LogCollectorFileSink` +
`LogCollectorCrossSession` (cross-session capture proven).

### Phase 4 — lifetime + RBAC ✅ (v2.19.0)

The plan said "confirm handler taps are `RouteOwner::Service`." That premise
was **false**: the ownership-cascade machinery was designed (the
`RouteOwnership` struct, the `routes_by_session_`/`routes_by_service_` reverse
indices, `routes_for_session`/`routes_for_service`) but nothing populated or
consumed it. Concretely:

- tap words never set `spec.owner` → every tap defaulted to immortal
  `RouteOwner::Process`;
- service dispatch installed no "current service" context;
- `<detach>` only flipped an unread `detached` bool;
- `<unregister>` reaped no routes (a leak); no session-end reaper existed.

So "logging as a service" only worked by accident — taps survived because
they were immortal, not because detach did anything. Phase 4 became the real
(contained) feature that wires the intended lifetime:

| Mechanism | Behavior |
|---|---|
| **Ownership stamping** | `ExecutionContext::route_owner_service_` + `derive_route_owner()` → routes/taps are **Service**-owned inside a handler, **Session**-owned inside a session, else **Process** |
| **Dispatch context** | `invoke_handler` stamps the service handle on ctx (RAII-restored; nested handler-calls-handler safe) |
| **`<unregister>`** | Cascade-reaps `routes_for_service(handle)` (skipped when detached) — **fixes the route leak** |
| **`<detach>`** | New `ChannelService::orphan_service_routes()` reparents routes to Process + drops both indices → survive unregister **and** the registrant session's end |
| **Session end** | `McpServer::reap_session_routes()` at all four teardown sites (destroy ×2, idle-cleanup, admin kick); via the dual index this also reaps a non-detached service's taps when its registrant ends |

**Op protocol** (`<call> log.collector { "op": … }` → `{ "ok": bool, … }`):

| op | args | effect |
|----|------|--------|
| `file-on` | `path` | tap `pattern` → file sink |
| `file-off` | — | remove file sink |
| `mq-on` | `url`, `codec` | tap `pattern` → NATS sink |
| `mq-off` | — | remove MQ sink |
| `collect` | `pattern` | set tapped pattern (re-arm required) |
| `status` | — | report `{pattern, file, mq}` |

**RBAC** (documented per Phase 4 requirement):

- **Registering session:** `services_enabled` + `services_register`;
  `channels_enabled` + `channels_route_admin` + a `Route`(+`Read`) grant on
  the tapped pattern (`etil.evolution.**`); `channels_network_sink` **only**
  for `mq-on` (enforced per audit **S4**); `services_detach` (or
  `services_admin`, owner-only) to `<detach>`.
- **Caller sessions:** a `services_call_grant` on `log.collector`. They need
  **no** channel grants — the tap runs under the registrant's perms.
- **System reaping:** cascades call `remove_route(h, nullptr)` (all-permitted)
  — the server cleaning its own bookkeeping, not a user action.

### Phase 5 — tests ✅ (v2.19.0)

| Level | Test | Proves |
|---|---|---|
| ChannelService | `OrphanServiceRoutesLeavesBothIndices` | detach orphan drops both indices, routes stay live, idempotent |
| ChannelService | `OrphanUnknownServiceHandleIsNoOp` | zero/unknown handle guarded |
| ServiceManager | `HandlerTapIsServiceOwned` | a handler-installed tap lands in the per-service index |
| ServiceManager | `UnregisterReapsServiceTaps` | `<unregister>` removes the tap and it stops delivering |
| ServiceManager | `DetachKeepsTapsPastUnregister` | detached tap survives detach-index-drop **and** `<unregister>`, still delivers |
| McpServer | `DestroySessionReapsSessionRoutes` | a session-owned route is gone after `destroy_session` |

Plus the pre-existing `LogCollectorFileSink` / `LogCollectorCrossSession`.
**Full suite: 1785 tests, 0 failures.** Deploy smoke test
(`initialize` → `interpret 42`) green on live **v2.19.0**.

## 3. Release map

| Version | Contents |
|---|---|
| **v2.18.0** | Evolution channels live; NATS re-enabled + folded into deps (`cnats` package gotcha); **S4** network-sink enforcement; `data/log-collector-service.til`; Phases 1–3 (merged via `20260702D`) |
| **v2.19.0** | Phases 4–5 — real route lifetime (Service-owned taps, unregister/detach cascade, session-end reaping); fixes the `<unregister>` route leak (merged via `20260703A`) |

## 4. Open items

1. **Live MQ collector e2e.** `mq-on` uses `channel-tap-nats`, which gets
   identical lifetime handling, so the unit path is covered — but an
   end-to-end capture through a *running* broker is still gated on broker
   availability. The deployed `nats` container is where the live MQ path
   should be exercised (register → `mq-on` → publish evolution event →
   confirm on the broker → `mq-off`). Not yet run.
2. **Load-at-startup hook.** Registration is still **ephemeral/in-memory** —
   it clears on server restart. A startup hook that loads
   `data/log-collector-service.til` (and optionally auto-`<detach>`es a
   fleet-wide collector) would make a standing collector survive restarts.
   Not built.
3. **Re-arm after registrant session ends (known limitation).** A handler
   dispatches under the registrant's `session_id`; if that session has
   ended, a *newly* installed tap is indexed under a session that will never
   end again — effectively immortal until `<unregister>`/`<detach>`. Clean
   paths today: `<detach>` (explicit persistence) or re-`<register>` from a
   live session. Keying service identity on `user_id` instead of the
   ephemeral `session_id` (deferred **SM3** / the SM7 reconnect-friction
   note) would remove this wrinkle.
4. **Broker-security re-verification (adjacent).** NATS is on again as of
   v2.18.0; the deferred broker audit findings **S13** (inbound broker RBAC
   bypass), **S15** (codec-decode DoS, no depth/size cap), **S26** (broker
   URL creds logged), **S31** (NATS source no-auth) should be re-verified
   before the MQ sink is relied on off-box. Tracked in the v2.17 security
   audit deferral list, not in this program's scope but a prerequisite for
   trusting item 1 in production.

## 5. Bottom line

The full "logging as a service" surface is live: a cross-session
`log.collector` with independently switchable file + MQ sinks, server-wide
capture, and — as of v2.19.0 — a correct route lifetime (taps clean up on
`<unregister>` and session end, or persist deliberately via `<detach>`),
which also closed a real route leak in the Service Manager. What remains is
operational hardening (live MQ validation, restart persistence) rather than
core capability.
