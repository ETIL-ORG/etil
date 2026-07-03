# log.collector — Route Lifetime & RBAC (Phases 4–5, as built)

**Date:** 2026-07-03
**Status:** Implemented (v2.19.0, branch `20260703A-log-collector-lifetime`)
**Follows:** `20260702D-Log-Collector-Service-Implementation-Plan.md` (Phases 1–3)

---

## 1. What Phase 4 turned out to be

The Phase 4 plan said "confirm handler taps are `RouteOwner::Service`." On
investigation that premise was false: the route-ownership *cascade* machinery
was designed (the `RouteOwnership` struct, the `routes_by_session_` /
`routes_by_service_` reverse indices, and `routes_for_session` /
`routes_for_service` on `DefaultChannelService`) but **nothing populated or
consumed it**:

- `channel-tap-file` / `channel-tap-nats` / `channel-tap-amqp` /
  `channel-route-add` never set `spec.owner`, so every tap defaulted to
  `RouteOwner::Process` — immortal, un-indexed, never reaped.
- Service dispatch installed no "current service" context, so a tap created
  inside a handler could not know it was Service-owned.
- `<detach>` only flipped a `ServiceEntry::detached` bool that no cleanup path
  ever read.
- `<unregister>` dropped the registry entry but reaped **no** routes (a leak);
  no session-end path reaped Session-owned routes either.

So "logging as a service" only worked by accident: taps survived their
registrant because they were immortal Process routes, not because detach did
anything. Phase 4 therefore became a real (small, contained) core feature:
wire the lifetime the ownership model always intended.

## 2. As-built design

### 2.1 Stamping ownership (who owns a TIL-installed route)

`ExecutionContext` gains `route_owner_service_` (a `uint64_t` service handle,
0 = none). The route-installing primitives call a single helper
`derive_route_owner(ctx)`:

| Context when the route/tap word runs | Owner stamped |
|---|---|
| Inside a service handler dispatch (`route_owner_service() != 0`) | `Service` (handle + registrant session_id) |
| Inside a session (`session_id()` non-empty) | `Session` (session_id) |
| Standalone REPL / C++ bootstrap (no session) | `Process` (immortal, default) |

`ServiceManager::invoke_handler` sets `route_owner_service_ = entry.handle`
inside its RAII `CtxStateGuard` (alongside the existing perms + session_id
swap), and restores the previous value on unwind — so a handler-calls-handler
chain re-parents correctly.

### 2.2 Cascade points

- **`<unregister>` (non-detached):** `unregister_handler` captures the
  `detached` flag under `services_mu_`, then — outside the lock — reaps
  `channels_->routes_for_service(handle)` via `remove_route(h, nullptr)`
  (system principal = all-permitted). Detached services skip the reap.
- **Session end:** `McpServer::reap_session_routes(session_id)` loops
  `channels_->routes_for_session(session_id)` → `remove_route`. Called at
  every session-teardown site (`destroy_session` ×2 build variants,
  `cleanup_idle_sessions`, and the admin kick-session tool) while holding
  `sessions_mutex_`, before the `sessions_.erase`. Because `add_route`
  dual-indexes a Service-owned route under its registrant session too, a
  **non-detached** service's taps are reaped when that session ends — the
  "cascades on session destruction unless detached" contract.
- **`<detach>`:** `set_detached` flips the flag *and* calls
  `channels_->orphan_service_routes(handle)`, which reparents every route
  owned by that handle to `Process` and drops it from **both** reverse
  indices. The routes keep delivering but are now immortal — they survive
  both a later `<unregister>` and the registrant session's end. This is the
  fleet-wide-collector contract.

### 2.3 New ChannelService method

`orphan_service_routes(uint64_t service_handle)` (pure virtual on
`ChannelService`, implemented on `DefaultChannelService`): snapshot the
service's route handles, clear the service index, and for each route drop it
from the session index and set `owner = {Process, "", 0}`. Idempotent; no-op
for handle 0 or unknown.

## 3. RBAC (Phase 4 requirement: document it)

**Registering session** (installs the taps; handler runs under the
registrant's captured permissions snapshot):

- `services_enabled` + `services_register` — to `<register>` the handler.
- `channels_enabled` + `channels_route_admin` — taps are a `Route` action.
- A channel grant carrying `Route` (and `Read`) on the tapped pattern
  (default `etil.evolution.**`).
- `channels_network_sink` — **only** for the MQ (`mq-on`) sink; enforced per
  audit **S4**. The file sink does not require it.
- `services_detach` (or `services_admin`) — to `<detach>` for fleet-wide
  persistence. Owners-or-`services_admin` only (mirrors `<unregister>`).

**Caller sessions** (turn sinks on/off via `<call>`): a
`services_call_grant` matching `log.collector`. They do **not** need channel
grants — the tap runs under the registrant's perms, not the caller's.

**System reaping** (`<unregister>` / session-end cascades) calls
`remove_route(h, nullptr)` — standalone/all-permitted, since it is the server
cleaning up its own bookkeeping, not a user action.

## 4. Tests (Phase 5)

- `test_route_ownership.cpp`: `OrphanServiceRoutesLeavesBothIndices`,
  `OrphanUnknownServiceHandleIsNoOp` — the new ChannelService method.
- `test_service_til.cpp`: `HandlerTapIsServiceOwned` (handler tap lands in the
  per-service index), `UnregisterReapsServiceTaps` (tap removed + stops
  delivering after `<unregister>`), `DetachKeepsTapsPastUnregister` (detached
  tap survives detach-index-drop *and* `<unregister>`, still delivers).
- `test_mcp_server.cpp`: `DestroySessionReapsSessionRoutes` (session-owned
  route gone after `destroy_session`).

**MQ e2e:** `mq-on` uses `channel-tap-nats`, which is stamped identically, so
the lifetime applies to MQ taps unchanged. A live-broker collector e2e stays
gated on broker availability (as with the pre-existing `NatsSinkLive` skip);
the deployed server (with its `nats` container) is where the live MQ path is
exercised.

## 5. Known limitation (documented, not fixed here)

Re-arming a service whose registrant session already ended: the handler still
dispatches under the dead registrant's session_id, so a *newly* installed tap
is indexed under a session that will never end again — effectively immortal
until `<unregister>`/`<detach>`. The clean paths are `<detach>` (explicit
persistence) or re-`<register>` from a live session. Owner-keying service
identity on `user_id` rather than the ephemeral `session_id` (see the deferred
**SM3** / SM7 note) would remove this wrinkle; out of scope for Phase 4.
