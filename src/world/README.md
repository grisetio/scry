# `src/world/` — Declarative World Proxy & Virtual Clock

`src/world/` implements `libscry_world.a`, a process-boundary programmable mock and proxy for Unix JSON-line RPC sockets and loopback HTTP endpoints, coupled with a deterministic virtual clock and explicit separation between backend ground truth and client-cached observations.

## Public API & File Layout

- `world.h`: Frozen C11 + `jansson` header consumed by `src/daemon/`.
- `world_internal.h`: Internal connection state machine, endpoint, hold barrier, and mutex-protected world structures.
- `world_core.c`: Lifecycle (`scry_world_create`, `destroy`, `start`, `stop`), endpoint registration (`AF_UNIX` + loopback HTTP `PORT=0`), `SCRY_WORLD_MAP` builder, hold/release barriers, virtual clock (`freeze`, `resume`, `step`, `fire-next-timer`), `show`, and event callback dispatch.
- `world_proxy.c`: Non-blocking `poll()` event loop on a dedicated background thread with self-pipe wakeup, independent per-connection state machines for Unix JSON-line RPC and HTTP/1.1, optional upstream forwarding, per-method/path rules (`delay`, `error`, `drop`, `once`), and barrier/timer scheduling.
- `world_state.c`: Built-in presets (`default`, `empty`, `degraded`, `offline`, `slow`), JSON and TOML (`scry.toml`) config loader, dot/slash path setting (`world set`), RFC 7396 JSON Merge Patch (`world patch`), ground truth vs. cached observation diffing, and initial/frozen snapshots for `.scry` replay.
- `world_record.c`: Passive read-only live Unix socket capture (`scry_world_record_socket`), emitting structured `scry-world-preset` JSON without transmitting mutating bytes.

## Key Invariants

1. **Non-blocking barrier isolation:** Every accepted Unix or HTTP client runs as an independent state machine in the `poll()` loop. Holding a request matching `hold_id` suspends only that connection's reply; other Unix/HTTP clients, `scry_world_release()`, clock steps, and `scry_world_stop()` proceed immediately without deadlock.
2. **Ephemeral & short-path binding:** HTTP endpoints bind `127.0.0.1` with `PORT=0` and report their assigned ephemeral port into `SCRY_WORLD_MAP`. Unix endpoints resolve paths through `scry_ipc_resolve_socket_path()` to stay strictly under Darwin's 104-byte `sun_path` limit and unlink only owned sockets on teardown.
3. **Ground truth vs. cached observations:** `ground_truth` stores authoritative state modified by presets, `world set`, `world patch`, and mutating requests. `cached_observations` records what the target last read over Unix/HTTP or reported via probe `observation` frames. `scry_world_diff_truth_vs_cache()` compares the two so stale-UI discrepancies surface deterministically.
4. **Virtual clock & delayed rules:** When the clock is frozen, delayed rules enqueue responses against `virtual_ns + delay_ms * 1e6`; `clock step` and `clock fire-next-timer` advance virtual time and immediately flush due responses. On `scry_world_stop()`, all held and delayed connections are cancelled and closed cleanly.
5. **Initial vs. frozen snapshots:** `scry_world_export_initial()` preserves the pre-mutation baseline (captured at creation, preset load, or reset) so `scry keep` can freeze initial world state separately from ordered journal mutations (including consumed `--once` rules).

## Semantics Reference

### Locking and event delivery

- One mutex, `mu`, guards all world state. The loop thread holds it while it processes `poll()`
  results and releases it only around `poll()` and event delivery. Every socket is non-blocking.
- Public API calls change connection state in memory only and then call `world_wake()`. Only the loop
  thread opens upstream sockets, closes client sockets, or frees connections. A file descriptor in an
  active `poll()` set is therefore never closed or reused underneath it.
- Events queue under `mu`. `world_flush_events()` delivers them without `mu` and under `cb_mu`, which
  preserves their order. The lock order is `cb_mu` before `mu`. Nested flushes from inside a callback
  are no-ops, and the outer flush delivers their events. Callbacks must not call `scry_world_stop()`
  or `scry_world_destroy()`. Events emitted before a callback is registered are discarded.
- A fatal `poll()` error stops the loop, closes every connection, and sets `loop_error` in
  `world show`.
- Listeners stay bound after `stop` until `destroy`. `destroy` closes them and unlinks each socket and
  its state-dir symlink.

### Request pipeline

A request goes through these steps in order:

1. Parse the request and emit `world.request`.
2. Check holds. If one matches, the connection parks with `hold_id` set and nothing is sent upstream.
3. Evaluate rules, either at arrival or at release. Rules are scanned newest first and the first
   match wins. A matching `once` rule is removed. A positive `delay_ms` arms a virtual-clock deadline.
4. Proceed:
   - `drop` closes the client connection without a reply.
   - `error` replies with the rule's error.
   - A proxy endpoint without an override forwards upstream.
   - Anything else gets a mock reply.

Replies are computed when the request proceeds, so a held request sees the ground truth current at
release time.

A `target` matches a request when any of these is true:

- It is `*`.
- It `fnmatch()`es the method, or `METHOD /path`, or the path alone.
- It equals the endpoint's name or logical address.
- It has the form `<endpoint>:<pattern>`.

### Holds

- A hold captures only future requests, and only one of them. The first matching request parks and
  marks the hold as captured; later matches proceed normally, so an app's concurrent or periodic
  traffic cannot pile up behind a barrier meant for one in-flight reply. Release still frees the
  captured connection. Imported (frozen) holds start uncaptured.
- Repeating the same id with the same target is a no-op, so retries are safe. Reusing an id with a
  different target fails with `EEXIST`. The id `*` is reserved.
- `release <id>` removes the barrier and reports how many connections it let go. `release *` frees
  everything. Releasing an unknown id that holds nothing fails with `ENOENT`.
- `reset` and `import` release all holds.

### Virtual clock

- `now` is `virtual_ns` while frozen. Otherwise it is `virtual_ns + (monotonic - anchor)`.
- `step` advances virtual time and fires every due timer under `mu` before it returns.
- `fire-next-timer` jumps to the earliest deadline, or stays put when no timer is armed.
- Upstream timeouts (30 s) use the monotonic clock, so a frozen clock never wedges a proxied request.

### Mock resolution

Unix JSON-line RPC requests are resolved in this order:

1. `endpoints[<method>]`.
2. `get`/`read`/`world.get`/`state.get`, using `params.path` (or `key`). With no path, the whole
   ground truth is returned.
3. `set`/`write`/`world.set`/`state.set`, which write `params.value` at `params.path`.
4. A non-root ground-truth path equal to the method.
5. Otherwise `-32601`.

Replies echo `id`, and also `jsonrpc` when the request had it. A success carries `result` and no
`error` member; a failure carries `error` and no `result` member, as JSON-RPC 2.0 requires. Clients
that test `error != null` or the presence of `result` therefore agree. When the request carried `v`,
the reply also adds `v` and `ok`.

### Logical Unix paths under the target home

A `[unix]` logical key that starts with `~/` or `$HOME/` names a path inside the target's private home,
because the target resolves `~` against `CFFIXED_USER_HOME`. `scry_world_set_home()` records that home
(the daemon calls it before loading the config), and `SCRY_WORLD_MAP` publishes the expanded absolute
key so the probe's `connect()` redirect matches the path the app really uses. The endpoint keeps its
unexpanded logical name for rules, holds and `show`.

HTTP requests are resolved in this order:

1. `endpoints["METHOD /path"]`, then `endpoints["/path"]`.
2. `GET`/`HEAD` of a ground-truth path, where `/` returns the whole tree.
3. `PUT`, `PATCH` (merge patch), or `DELETE` on non-root paths.
4. Otherwise `404` or `405`.

HTTP replies always carry `Connection: close`. Chunked request bodies get `501`. Headers are limited
to 64 KiB and bodies to 4 MiB.

### Proxy mode

- Only overrides shadow upstream. Ground truth never does, because preset sample data would otherwise
  mask the real service.
- A Unix proxy keeps one upstream connection per client and relays one line per request.
- An HTTP proxy accepts only loopback upstreams. Other hosts fail with `EADDRNOTAVAIL`. It rewrites the
  request to `<prefix><path>?<query>` with `Host` and `Connection: close`, and relays the bytes until
  EOF.
- Failures reply `502`/`504` or `-32603`, and emit `world.upstream_error`.

### Cache rules

- Only values served from ground truth are cached. A root read caches every top-level key.
- Override and upstream replies are not cached, because caching them would report false staleness.

### `world record`

The recorder connects and never writes. It listens until EOF or the timeout and writes the preset
atomically, together with the raw frames and how recording ended. It never probes with requests,
because it cannot know that a request is free of side effects. A silent daemon yields an honest
`frames: 0`.

### Limits

At most 1024 concurrent clients. Extra connections are accepted, closed, and reported with
`world.reject`.
