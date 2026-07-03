# log.collector Service — Implementation Plan

**Date:** 2026-07-02
**Status:** Plan (execution follows on branch off master @ v2.18.0)
**Prereqs shipped (v2.18.0):** evolution channels live (`etil.evolution.<cat>`),
NATS re-enabled + folded into deps, `data/log-collector.til` mechanism words,
S4 network-sink enforcement. Design context: `20260702C` §4.5.

---

## 1. Goal

Turn the `data/log-collector.til` *mechanism* words (direct channel taps to
file + MQ sinks) into a real **registered Service Manager service** named
`log.collector`, so logging can be turned on/off, re-pointed, and queried
**from any session**, with `<detach>` to keep a fleet-wide collector alive past
the session that started it. The two sinks (file + MQ) stay independently
enableable and driven by high-level TIL words.

## 2. Why a service (not per-session words)

The current mechanism words install taps on the **server-wide** ChannelService,
so they already collect from every session. But their handle *state* lives in
the caller session's `variable`s — when that session ends, the route persists
but the handle to turn it off is lost. Putting the state and control inside the
Service Manager's shared services-bundle fixes that: one shared collector,
controllable cross-session, detachable for lifetime. This is the "logging as a
service" architecture from `20260702C` §4.5.

## 3. Architecture

```
producers (evolution, …)  ──publish──▶  etil.evolution.**  (server-wide channels)
                                              │  (channel taps, RouteOwner::Service)
                                              ▼
                         ┌─ log.collector service (services-bundle) ─┐
   any session ──<call>──▶  op dispatch: file-on/off, mq-on/off,     │
                         │   collect!, status  → tap/untap sinks      │
                         │   handle state in services-bundle vars     │
                         └────────────────────────────────────────────┘
                                              │
                                     file sink / NATS sink
```

- **Transport:** `etil.evolution.**` (and later finer subtrees). Already live.
- **Service:** `log.collector`, handler compiled into the services bundle via
  `<evaluate>`, registered with `<register>`. Taps are `RouteOwner::Service`
  (cascade-clean on `<unregister>`; survive via `<detach>`).
- **Control:** callers `<call> log.collector {op, …}`; thin caller-side words
  wrap that. High-rate events flow over the taps, NOT through service calls.

## 4. Known blocker + resolution (Phase 1)

The services bundle bootstraps with **empty startup files**
(`service_manager.cpp:102`), so `builtins.til` is not loaded and self-hosted
words like **`variable`** (needed for handle state) are absent — only C++
primitives are available. `<evaluate>` is also **per-line**
(`interpreter.cpp:evaluate_string`), so every handler word must be single-line.

Resolution options (decide in Phase 1 by quick test):
- **(a) `<evaluate>` the defining words** — if `create`/`,`/`does>` are
  primitives available in the bundle, `s" : variable create 0 , ;" <evaluate>`
  defines `variable`, then the mechanism words. Zero C++ change; preferred.
- **(b) Load builtins into the services bundle** — pass `builtins.til` as a
  startup file when the ServiceManager builds its bundle. Broadly useful (gives
  every handler the full vocabulary) but a C++ change with wider blast radius;
  fallback if (a) fails.

## 5. Op protocol (service wire format — JSON maps)

`<call> log.collector { "op": <string>, … }` → result map `{ "ok": bool, … }`.

| op | extra args | effect | result |
|----|-----------|--------|--------|
| `file-on` | `path` | tap `pattern` → file sink at `path` | `{ok, handle}` |
| `file-off` | — | remove file sink | `{ok}` |
| `mq-on` | `url`, `codec` | tap `pattern` → NATS sink | `{ok, handle}` |
| `mq-off` | — | remove MQ sink | `{ok}` |
| `collect` | `pattern` | set tapped pattern | `{ok, pattern}` |
| `status` | — | report state | `{ok, pattern, file, mq}` |

Unknown op → `{ok:false, error:"unknown-op"}`. Missing required arg →
`{ok:false, error:"missing-arg", arg:<name>}`.

## 6. Phases

- **Phase 1 — bundle vocabulary.** Resolve §4: get `variable` usable in the
  services bundle (prefer option a). Validate with a throwaway `<evaluate>` of
  `variable` + a store/fetch.
- **Phase 2 — services-bundle mechanism + dispatcher.** `<evaluate>` (one
  single-line def each) the handle vars, the file/MQ on/off mechanism, and a
  `log-collector-handler` that reads `op` from the args-map, dispatches (string
  `s=` compare), and `<reply>`s a result map. Register as `log.collector`.
- **Phase 3 — caller-side high-level words.** In `data/log-collector.til` (or a
  companion), redefine the public words (`log-file-on` etc.) to build the args
  map and `<call> log.collector`, so the *service* is what runs — the same
  ergonomic surface, now cross-session. Keep the direct-tap words available
  under a `-local` suffix for single-session use / no-Service-Manager REPL.
- **Phase 4 — lifetime + RBAC.** `<detach>` support (a `detach`/`persist` op or
  a separate `<detach>` call); confirm handler taps are `RouteOwner::Service`;
  document the RBAC the controlling session needs (route-admin +
  `channels_network_sink` for MQ per S4; Read on `etil.evolution.**`).
- **Phase 5 — tests.** A `tests/til/` fixture: register, file-on, publish on
  `etil.evolution.*`, assert the file captured it, file-off, status; plus a
  unit test if the C++ path changes (option b). MQ tested against a local
  `nats-server` if available, else marked skip.

## 7. Validation

- REPL / TUI (`--exec`) e2e: `<call> log.collector {op:"file-on",path:…}` →
  publish evolution events → file captured → `{op:"file-off"}` → clean.
- Cross-session: register/turn-on from one session, verify a *second* session's
  evolution run is captured (server-wide taps).
- Re-run idempotency (each `-on` removes its prior tap first).
- MQ path fails gracefully with no broker; enforced by S4 when non-privileged.

## 8. Open questions

- Single global collector vs multiple named collectors (`log.collector.<name>`)?
  Start with one; name-scope later if needed.
- Should `collect` (pattern change) auto-re-arm active sinks, or require an
  explicit re-`on`? Plan: require re-arm (simpler, explicit).
- Retire the legacy `EvolveLogger` file path once this exists, or keep in
  parallel? Keep in parallel until the service surface is proven.

### Cross-references
- `20260702C-Evolution-Logging-Manifold-Reintegration.md` §4.5 (architecture).
- `20260502F-Service-Manager-Design.md` (services-bundle, RouteOwner, detach).
- `data/log-collector.til` (mechanism words, validated file sink).
