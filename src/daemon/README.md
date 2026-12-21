# The worktree daemon (`scryd`)

`scryd` owns the target processes, per-session worlds, evidence and journals. The CLI has no copy of that state. The daemon uses C11, POSIX threads and Jansson. It neither links AppKit nor contacts WindowServer.

## CLI socket: scry-ipc v1

The CLI opens an AF_UNIX stream for one request and one reply. Each line is a UTF-8 JSON object followed by a newline. The limit is 4 MiB excluding the newline. Duplicate keys, malformed envelopes and invalid versions are rejected. The client supplies an integer correlation ID, a command, an optional session (default `default`) and an argument object.

```json
{"v":1,"id":27,"session":"editor","cmd":"click","args":{"ref":"@e1","film":true}}
```

The reply echoes `v` and `id`. It includes `ok`, `error` (null or a `{code,message}` object), and `result`, even on refusal. The result contains `cmd`, `session`, `action_id`, `generation`, `duration_us`, `summary`, `deltas`, `findings`, `fidelity` and verb-specific `data`. An accepted action can still have FAIL findings. The CLI treats either a refusal or a FAIL finding as unsuccessful. Oversize replies return `RECEIPT_TOO_LARGE`, not a truncated success. A mutation may already have run, so inspect status and history before repeating it.

`do` takes `commands:[{cmd,args},…]` and optional `continue_on_error`. Each entry uses the same interpreter as a single command, with its own receipt. A failure remains visible on the enclosing receipt even when execution continues. Nested batches are not allowed.

## Ownership and lifecycle

`--state-dir` overrides `SCRY_STATE_DIR`, then the default is `.run/scry` under the nearest worktree. The daemon locks `scryd.pid` and serves `scryd.sock` unless `--socket` or `SCRY_SOCKET` overrides it. The shared resolver returns a short socket and a convenience link for deep paths. The daemon creates that link, refuses to replace active sockets or unrelated files, and cleans up the paths returned by the resolver.

An open validates the executable, the probe library and launch options. The daemon creates `sessions/<safe-name>/home-XXXXXX` and `sessions/<safe-name>/evidence` (mode 0700, outside the disposable home), starts a dedicated world, and listens for the probe **before** spawning the target. The target receives:

- `HOME` and `CFFIXED_USER_HOME` pointing to the new home, and `SCRY_PROBE_SOCKET` pointing to its own listener.
- `SCRY_PROBE_EVIDENCE_DIR`, the evidence directory. Every `look` and `--film` capture is written there by path, so pixels never cross the NDJSON stream and survive reloads.
- `SCRY_WORLD_MAP`, a flat map of logical addresses to bound Unix sockets or ephemeral loopback HTTP origins. With no configured endpoints the logical defaults are `/scry/world.sock` and `http://127.0.0.1:0`. `~/` and `$HOME/` Unix keys are expanded against the session home.
- `SCRY_SANDBOX_MODE`, translated from the CLI vocabulary to the probe's: `deny-default` becomes `deny`, `observe` becomes `record`. Also `SCRY_STAGE`, `SCRY_HOST` and `DYLD_INSERT_LIBRARIES` unless injection is disabled. The probe, not the home override, enforces the effect sandbox. Launch only trusted programs and checks.
- Each repeatable `open --env NAME=VALUE`. Names the daemon owns (`SCRY_PROBE_SOCKET`, `SCRY_PROBE_EVIDENCE_DIR`, `SCRY_WORLD_MAP`, `SCRY_SANDBOX_MODE`, `DYLD_INSERT_LIBRARIES`, `HOME`, `CFFIXED_USER_HOME`, `SCRY_GLASS_AUTH_TOKEN`) are refused with `RESERVED_ENV` before anything is created, because overriding them would silently detach the probe, world or isolation from what the receipt claims.

The probe library resolves in this order: `--probe-dylib PATH`, then `SCRY_PROBE_DYLIB` (the CLI forwards the caller's value, the daemon's own environment is the fallback), then `libscry_probe.dylib` beside `scryd`, in `../lib`, or in the nearest ancestor's `src/probe/build`. `none` at either of the first two levels launches without injection; that is the only way to get an uninstrumented target, and it is recorded in the session options so reload and replay keep it. Finding no library fails closed with `PROBE_DYLIB_MISSING` before spawn, because a silently uninstrumented launch would report an empty-but-clean session.

`--stage glass --host local` is owned by the signed Scry.app host service. The daemon never spawns `scry-glassd` for it. See "Local Glass through Scry.app" below. `--stage glass --host vm` still fails with `STAGE_UNAVAILABLE` until a guest backend exists.

The target's output goes to `target.log`. The hello deadline defaults to 5 seconds. An invalid hello, early exit or timeout closes the probe, terminates the child if necessary (TERM, 200 ms grace, KILL), reaps it with `waitpid`, stops the world and removes the private home. Unexpected exits retain signal, exit status, log tail and a crash finding. A failed reload build leaves the original target running. A successful reload creates a fresh home. Without `--replay` it starts a new journal from the current frozen world.

The server checks idle sessions about every 100 ms and services other sessions while awaiting probe replies. The default lease is 30 minutes. Override it with `SCRY_SESSION_TTL_MS`, `--ttl-ms` or an open's `ttl_ms`. In-flight commands are protected from expiry. Ping does not renew the lease. A reaped or crashed session retains diagnostic metadata until close or reopen. A fresh open clears old findings. Close, shutdown, SIGINT and SIGTERM clean up owned children, worlds, homes and sockets. Logs, explicitly saved evidence and checks are not part of the disposable home. Live history and unpromoted journals are memory-only.

## Target socket: scry-probe v1

The probe makes a persistent connection. The first object identifies the child PID and backend. Here is a hello, followed by one daemon request and its probe reply:

```json
{"v":1,"type":"hello","protocol":"scry-probe","pid":4321,"bundle_id":"example.editor","stage":"layout","host":"local","backing_scale":2,"nominal_hz":60,"capabilities":1055}
{"v":1,"id":8,"op":"see","action_id":16,"params":{}}
{"v":1,"type":"reply","id":8,"action_id":16,"ok":true,"error":null,"data":{"generation":3,"image_rev":7,"backing_scale":2,"elements":[{"ref":"@e1","role":"AXButton","title":"Stop","identifier":"stop","owning_ivar":"stopButton","frame":{"x":10,"y":20,"w":80,"h":24},"visible":true,"enabled":true}]}}
```

One action can issue several operations. The request ID correlates each reply, not the CLI request or action ID. Reply `type` can be omitted. An echoed `action_id` must match. Invalid correlation or a timeout invalidates the connection. A negative reply carries `error:{code,message}` rather than usable data.

While idle or waiting, the daemon accepts unsolicited v1 frames:

- `type:event` carries `event:{kind,target_id,detail,source_loc,monotonic_ns,virtual_ns,parent_seq,duration_us}`.
- `type:finding` carries `finding:{code,severity,summary,target_id,source_loc,…}`.
- `type:observation` carries top-level `key` and `value`. These update the world's cache, never its ground truth. Differences appear in `data.stale_diffs` and semantic deltas.

Events and findings use the frame's `action_id` or the active action. World callbacks append events under the same ring lock and sample atomic action and generation IDs. The daemon assigns monotonically increasing sequence numbers, retains 4,096 events and 512 findings per session, and reports evictions. `why` and `trace` default to the last mutation, not the last read. A trace duration sum is not a measurement of wall time for overlapping events.

## Addressing and checks

The initial tree and explicit `see` calls bind aliases. Internal refreshes update a separate live tree. A new generation can keep the same meaning. A changed role, title, identifier, owning ivar or locator cannot. The daemon rechecks both drag endpoints and refuses stale input before sending the operation. Coordinates are in points. A supplied revision or backing scale must match the refreshed tree. Recorded points retain the revision and scale they used.

Every verb that takes a target accepts `@eN`, `id:<accessibilityIdentifier>` or a full semantic locator (`role=…;id=…;title=…;ivar=…`) through one lookup. Identifier and locator queries resolve against the refreshed live tree, must be unique, and are journaled verbatim so a kept check stays portable. Probe text fields longer than the snapshot limits are truncated at UTF-8 boundaries rather than rejected.

`down` records the acknowledged coordinates and original identity. The probe must acknowledge immediately after dispatch rather than wait for tracking to finish. `up --same-position` requires an active down and sends the stored point without retargeting. Before the release the daemon refreshes the tree and finds the held element again by identifier, owning ivar, locator or ref. If it moved by more than 1 pt or changed title or identifier, the action records `TARGET_MOVED_RACE` against the element identifier, without suppressing the release. Checking before release matters because the release itself may legitimately change the target. `up @REF` sends the target's centre.

User-input verbs refresh immediately after the probe acknowledges (the synchronous window). Activations (`click`, `press`, `type`, `modal`) whose synchronous window shows no change besides the target's own enabled or focus state, or that caused world traffic, keep polling the tree every 25 ms for up to 200 ms. If changes arrive only in that later window and no world request began within 100 ms of the acknowledgement, the daemon watches another 300 ms with no input and marks every element that keeps changing as ambient. This control window is what separates an app's own periodic activity (timers, polling) from the effect of the click, so `NO_EFFECT` neither misses a dead button in a busy app nor flags a working one.

Activations and `up` capture a frame before dispatch and after settling when the probe supports `look`, and are skipped silently when it does not. `--film` asks the probe for `film:true` with `out_dir` in the evidence directory and is refused with `FILM_UNAVAILABLE` before dispatch when the probe has already refused `look`. The returned `frames[]` are stored per action for `film` and passed to `analyze_action`.

`keep` (CLI alias `promote`) writes sorted, versioned JSON via a temporary file and rename. The default path is `tests/<name>.scry`. A check includes `format:"scry-check"`, `v:1`, `name`, `baseline_stage`, `binary`, `argv`, `initial_world` and ordered `steps`. The initial snapshot predates mutations. World and clock edits, including once-only rules, remain ordered steps. Presets retain their snapshot. Pure reads and transient action IDs do not enter the file. For example:

```json
{"cmd":"drag","locator":"role=AXButton;id=src;title=Source","to_locator":"role=AXButton;id=dst;title=Dest","args":{"cancel":false},"expect":{"ok":true,"max_severity":"info","deltas":[{"locator":"role=AXButton;id=dst;title=Dest","field":"value","after":"dropped"}],"finding_codes":[]}}
```

`redo` repeats the last mutation. Reload with replay and stage changes replay the existing journal without appending duplicates. `verify` launches a separate target and world for each check, imports the baseline and resolves each locator against the current tree. Missing or ambiguous locators are refused. Outcome comparisons preserve duplicate deltas and finding codes but ignore their arrival order. A mismatch fails the check. With a different stage it also emits `SCRY_DEFECT_STAGE_DIVERGENCE`. A probe reporting a different backend than requested is not a successful stage switch. Matching a baseline that reproduces a FAIL finding still fails verification.

`repro` replays the journal through the finding's action. `hunt` repeats that prefix with one applicable variation per axis: rule delay, clock step, resize width, scroll momentum, keyboard activation or drag cancellation. This is bounded variation, not exhaustive schedule exploration. Missing witnesses and unsupported axes are errors. After the first reproducing run, both verbs shrink the prefix with `scry_ddmin_shrink`: the causal step is always kept, earlier steps are dropped by delta debugging, expectations are stripped from trial steps, and each trial must reproduce the same finding code. Trials that fail for other reasons count as unresolved rather than as passes. Shrinking stops after 32 trials and reports `data.shrink` (counts, evaluations, one-minimality) and `data.minimal_steps`. `--no-shrink` (`args.no_shrink`) skips it.

## Pixels and fidelity

`look` sends `out_path` inside the evidence directory and returns `data.frame` with absolute `path`, `format`, `width`, `height`, `stride_bytes`, `backing_scale`, `image_rev`, `capture_ns`, `display_time_ns` and the captured `window_number`. No pixels travel inline. The built-in reader handles RGBA8 and non-interlaced 8-bit grayscale, RGB and alpha PNGs, not indexed or higher-depth PNGs. The file and decoded RGBA limits are 128 MiB each. Unsupported or corrupt frames fail an explicit `look`; implicit captures around actions record an `evidence_gaps` entry instead. Film loads every recorded frame, run-length-encodes identical neighbours and composes a filmstrip through the core; it claims nothing about frames the probe did not capture.

`open` captures an initial frame when the probe supports `look` and runs `analyze_frame` on it, so static layout and pixel defects are reported without any further verb. Without pixels the geometry-only part still runs and `layer_pixels` stays unverified. Static findings are keyed by code and target; implicit re-analysis (after-action frames, zoom, matrix variants) reports a key only once per session, while explicit `look` and `sweep visual` report every finding in the frame. Pixel oracles only examine elements of the captured window.

`scryd` links `libscry_core.a` and registers `core_hooks.c` at startup:

- `analyze_frame`: `OCCLUDED_TARGET`; design lint over visible elements grouped by `parent_ref` and window (containers are parents, never siblings; `ANCESTOR_CLIP` only for text in a clipping parent; `SIBLING_OVERLAP` only for overlaps over 1 pt in both axes, blamed on the later-painted sibling); `SUBPIXEL_BLUR` when a hairline edge is physically off the pixel grid or a layer rasterizes below backing scale, and the ESF finds the edge; `LOW_CONTRAST` from the eroded glyph core against its ring (4.5:1, or 3:1 at 18 pt and above) with at least 4 core and 4 ring pixels; `CLIPPED_GLYPH` when text overflows its clip and the ink analysis shows ink at that clip edge.
- `analyze_action`: probe events (`main.stall`, `sandbox.denied`, `thread.violation`, `layout.ambiguous`) become findings unless the probe already reported that code for the action. `TRANSIENT_FLASH` runs the 3-frame impulse detector over every film triple with the clicked control's own region masked, and blames the innermost element under the worst tile. `COLOR_ONLY_SIGNAL` needs a localized pixel change inside one element whose group (the element if it is a container, else its parent) shows no title, value, tooltip, selection or presence change, and whose change vanishes under CVD simulation without a shape change. `VIEW_CHURN` needs at least two children of one parent replaced by new objects with unchanged count and roles. `TOOLTIP_DROP` fires when a hover target with a tooltip is removed, replaced or loses the tooltip. `NO_EFFECT` needs an enabled click or press target with no world request in the prompt window, no modal or sandbox event, no element change outside the target's enabled/focus state and the ambient set, and no pixel change outside the target, focus rings and ambient elements.
- `diff_frames`: OKLab and SSIM from the perceptual diff and translation from phase correlation, each with its own validity flag; an invalid flow is listed as unverified instead of reported as zero.
- `compose_evidence`: `film`, `loupe:<scale>[:grid]`, `diff3` (before, after, heat map) and `matrix:<rows>x<cols>` PNGs in the evidence directory.

`STATE_REVERSAL` is tracked by the daemon across actions because it needs history. Every refresh appends each element's displayed value (value, or title for text) to a short per-element history. A finding is recorded when a `world.*` or `clock.*` action shows a value whose leading sequence number regresses (`seq=2` to `seq=1` with the same prefix), or when a non-input action restores the value that a user input had just replaced. Undo is an input action, so intentional reversal is never flagged.

Matrix variants require the probe to echo the requested `matrix:{axis,preset}`. Each axis has default presets (`appearance` light/dark, `contrast` normal/high, `scale` 1x/2x, `rtl` rtl, others `default`). Every variant is analysed except `rtl`, whose pixels are mirrored relative to the tree; that gap is listed in `data.unverified`. The variants are composed into one sheet.

`sweep` reports `observed` axes and `unverified` gaps and fails with `SWEEP_INCOMPLETE` if any gap remains. `visual` captures and analyses a frame. `strings` runs the unlabeled-ink detector with every visible element (except full-window containers) masked, and reports `UNLABELED_INK` only when that detector finds ink. `leaks` takes at least six `metrics` samples about 300 ms apart and adds them to the samples taken after each mutation, then runs the Mann-Kendall/Theil-Sen leak test (alpha 0.05, slope at least 0.8 per sample) on `detached_views`, then `live_views`; a leak is attributed to the last mutation and to the probe's `leak_owner_id`. `energy` captures six frames 100 ms apart and reports uncommanded churn. `sanitizers` compares the probe's `main_thread_violations` counter with the violations already attributed. Other axes require a `metrics` reply with the matching `axis` and `checked:true`.

Each receipt includes the stage, host, input, capture, time source, scale, nominal refresh rate, a stamp, verified and unverified masks and names, and per-claim evidence or gaps. A capability must be both advertised and observed. A probe advertising a stage simulator cannot prove HID routing, composited glass, backdrop, system popovers, status bar behavior or 120 Hz scanout. A verdict applies only to the observed capabilities. Lost finding history prevents a clean PASS.

## Local Glass through Scry.app

Scry.app holds the TCC grants (Screen Recording, Accessibility, event posting) for local Glass, so Glass capture and HID input run in its process, not in `scryd`. `scryd` connects to Scry.app's `glass-host.sock` (`SCRY_GLASS_HOST_SOCKET`, else `$HOME/Library/Application Support/Scry/glass-host.sock`, with a per-user temp fallback for long homes) and speaks the NDJSON protocol in `.work/local-glass-owner/contract.md` §8. `glass_host_client.c` is shared with the CLI through `libscry_ipc.a`. `host_session.c` owns the session protocol.

### Trust chain

- Hop 1 (`scry` to `scryd`): `main.c` inspects every accepted client with `LOCAL_PEERTOKEN` (`scry_peer_inspect_fd`). A Glass-scoped request (an auth token, `stage == glass`, any command on a host-owned session, or `shutdown`/`close --all` while one is active) is refused with `HOST_CALLER_UNTRUSTED` unless the caller has the daemon's euid and audit session. If `scryd` is Team-signed, the caller must also be signed as `<bundle>.scry` by the same team. The CLI performs the mirror check before it sends anything (`DAEMON_SIGNATURE_MISMATCH`).
- Hop 2 (`scryd` to Scry.app): the peer must share euid and audit session, carry a valid signature whose identifier is the selected bundle ID (and the daemon's team when the daemon is Team-signed), run the executable of the selected installation (`realpath(<app>/Contents/MacOS/ScryApp)`), report `pid` equal to the socket peer, and report `protocol_version == 1` and `app_version == 0.1.0` in `host.status`. Every trust failure is `HOST_INSTALLATION_MISMATCH` with a specific message. The daemon re-checks that the `session.open` connection is served by the same pid and start time that answered `host.status`.
- Installation discovery order: `SCRY_APP_BUNDLE`, the enclosing `.app` when `scry`/`scryd` ship inside one, then `/Applications/Scry.app` and `~/Applications/Scry.app`. `SCRY_DISABLE_DEFAULT_APP_DISCOVERY=1` with an empty `SCRY_APP_BUNDLE` disables all defaults, which keeps tests away from a locally installed app.

### Session lifecycle

- Prelaunch (contract C6): `session.open` runs on a fresh connection before the existing session is touched. Any refusal (`HOST_AUTH_*`, `HOST_LEASE_BUSY`, `HOST_SESSION_LOCKED`, version or trust failures) returns with the previous session, its target and its journal intact. No target is spawned until `session.ready` names the `probe_socket` (grey-box) or an empty one (black-box, `--probe-dylib none`).
- Postlaunch: the old session is stopped, the ready connection becomes the session's probe link (one persistent `Line` buffer, contract C8), the target is spawned with `SCRY_PROBE_SOCKET` set to the host-owned socket and `SCRY_PROBE_DISABLE_OFFSCREEN=1`, and `session.attach_target` must return `attached` for that pid followed by a hello with `host_owner: "Scry.app"`. A failure stops the new target and closes the host connection.
- Reload reuses the live connection: `session.begin_reload` must answer `reload_ready` with a new `probe_socket` before the old target is stopped. A refusal (for example `HOST_AUTH_REQUIRED` for a `once` grant) leaves the running session untouched.
- Termination (contract C9): a `host_terminated` frame records `reason_code` and `message` on the session. An EOF or a send failure on the host link without that frame records `HOST_DISCONNECTED`, even if the target exits at the same moment. Later commands, the crash finding and `status.glass_host.termination_code` report that code, never `TARGET_CRASH`. A target crash while the host link stays open is still `TARGET_CRASH`.
- `probe_optional` suppresses only explicit unsupported-operation codes (`UNSUPPORTED_OPERATION`, `NOT_SUPPORTED`, `UNSUPPORTED`, `UNKNOWN_OP`). TCC, lease and `HOST_*` errors always surface.
- Fidelity: receipts on host-owned sessions add `fidelity.sandbox`. Black-box sessions report `enforced: false` because no probe is injected. Grey-box sessions report the `sandbox_enforced` value Scry.app verified at attach, or `null` when it was not reported.
- `film --live` forces a fresh burst from the Glass host and fails with `FILM_UNAVAILABLE` on layout sessions instead of silently replaying cached frames.

### Authorization tokens

A token selects a pre-approved `timed` grant; without one Scry.app asks the user for a `once` approval. The CLI reads it from `--auth-token-fd N` or `SCRY_GLASS_AUTH_TOKEN` and never accepts it as an argument. The daemon unsets `SCRY_GLASS_AUTH_TOKEN` at startup, strips `auth_token` from request arguments before journaling or option storage, never passes it to targets or build commands (it is a reserved name), splices it into the `session.open` frame only on the wire, and zeroes every buffer that held it.

### Test-only bypasses

`SCRY_ALLOW_MOCK_GLASS_HOST=1` (skip the hop-2 signature check, keep the same-user and installation-path checks) and `SCRY_ALLOW_DIRECT_GLASS_MOCK=1` (run a layout-style probe for `glass/local` with `--probe-dylib none`) are compiled only under `-DSCRY_TEST_BUILD=1`. `tests/cli/Makefile` builds that variant as `tests/cli/build/scry-test` and `scryd-test`. The shipped `build/scry` and `build/scryd` contain neither string, and a Tier 1 test asserts it.

### Unverified gaps

- The Team-signed branch of both hops (identifier and team matching) is not exercised in Tier 1 because every test binary is ad-hoc signed. Only the ad-hoc branch (same user, same audit session, path match) runs.
- The real Scry.app side of the protocol is replaced by the Python mock host in Tier 1.

## Module Layout

- `ipc_common.c`: Shared zero-dependency C11 implementation of `include/scry/ipc.h` (`libscry_ipc.a`), linked by both `scryd` and `scry`. Provides Darwin-safe `< 104`-byte Unix socket resolution/cleanup, `MSG_PEEK`-bounded NDJSON line framing (`SCRY_MAX_LINE_BYTES` = 4 MiB), Fidelity Ledger formatters, semantic locator builders, and built-in standalone `ScryOracleHooks`.
- `daemon.h`, `main.c`: Worktree-scoped `scryd` server loop (`poll()`), PID file management, graceful `SIGINT`/`SIGTERM` and `shutdown` cleanup, and periodic TTL reaping + crash polling ticks.
- `session.c`, `process.c`: Multi-session lifecycle (`open`, `reload`, `stage`, `status`, `close`), isolated `mkdtemp` `CFFIXED_USER_HOME` creation/removal, child spawning with `SCRY_PROBE_SOCKET`, `SCRY_WORLD_MAP`, `SCRY_SANDBOX_MODE`, `CFFIXED_USER_HOME`, and optional `DYLD_INSERT_LIBRARIES`, bounded probe handshake with fail-closed termination/reaping, and crash/signal capture (`waitpid` status + signal name + `target.log` tail).
- `probe_client.c`: `scry-probe` v1 client over `SCRY_PROBE_SOCKET` supporting all 16 probe ops (`ping`, `see`, `look`, `click`, `down`, `up`, `hover`, `press`, `type`, `drag`, `scroll`, `resize`, `modal`, `clock`, `metrics`, `quit`) and draining unsolicited async `event`, `finding`, and `observation` frames correlated by `action_id` and `generation`.
- `addressing.c`: Hybrid addressing engine binding `@eN` to `(session, gen, semantic_locator, role, title, identifier, owning_ivar, frame_pt)` and `--at X,Y` to `(image_rev, backing_scale)`. Refuses stale-meaning actions before dispatch (`STALE @e1 · expected Stop, now Start`, `SCRY_DEFECT_STALE_TARGET`, `ok: false`) while preserving `down` coordinates for intentional `up --same-position` race reproduction (`SCRY_DEFECT_TARGET_MOVED_RACE`).
- `journal.c`: Replayable session journal, `keep` / `promote` `.scry` check generation (stripping pure reads, exporting `initial_world`, preserving ordered `world.*`/`clock.*` steps, rewriting all `@eN` references including `drag --to` and expected deltas into stable semantic locators), `verify` replay through the exact same verb interpreter, `redo`, `hunt`, `repro`, and cross-stage `SCRY_DEFECT_STAGE_DIVERGENCE` detection.
- `history.c`: Action-scoped bounded ring buffers (`ScryEvent` cap 4096, `ScryFinding` cap 512), `why`, `trace` category filtering (`ipc`, `layout`, `ca`, `stalls`, `world`), and `ScryOracleHooks` invocation, static-finding deduplication, per-element value history for `STATE_REVERSAL`, and metrics samples for leak trends.
- `core_hooks.c`: The `libscry_core.a`-backed `ScryOracleHooks` (frame, action, diff and evidence composition) registered by `main.c`.
- `world_commands.c`: Bridges `world.*` and `clock.*` verbs into `ScryWorld` (`src/world/world.h`), mirrors clock commands to the attached probe, and propagates `truth_vs_cache` discrepancies into receipt deltas and `data.stale_diffs`.
- `perceive.c`, `artifact.c`, `png.c`: Out-of-band frame capture metadata (`look`, `film`, `zoom`, `diff`, `matrix`, `measure`, `sweep`) and minimal RGBA/PNG file decoding so native pixels stay out of the 4 MiB NDJSON stream.
- `glass_host_client.c`, `glass_host_client.h`: Scry.app discovery, `glass-host.sock` connection hardening, hop-2 peer trust evaluation, the `host.status` version check, request framing with secret splicing, and token zeroing. Archived into `libscry_ipc.a` for both binaries.
- `host_session.c`: `session.open`, `session.attach_target`, `session.begin_reload` and `host_terminated` handling for host-owned Glass sessions, plus the sandbox fidelity report.
- `dispatch.c`: `scry-ipc` v1 envelope routing, hop-1 caller checks for Glass-scoped requests, token extraction, `do` batch execution, and honest Fidelity Ledger calculation (capabilities are marked `verified` only when actually observed in the running session, never merely advertised).

## Wave 2 Integration Notes

- **Slice 1 (`libscry_core.a`):** Linked into `scryd` (not the `scry` CLI) with Accelerate, CoreGraphics, ImageIO and CoreFoundation. `core_hooks.c` registers the hooks at startup. The daemon passes action context to `analyze_action` as synthetic events that never enter history: `scry.target` (target ref, verb, dispatch time), `scry.prompt` (end of the prompt window), `scry.effect` (the probe reported an effect, deltas or an error) and `scry.ambient` (elements that changed with no input).
- **Slice 2 (`libscry_probe.dylib` / `libscry_probe.a`):** Connect to `SCRY_PROBE_SOCKET`, emit `{"v":1,"type":"hello",...}`, handle the 16 `op` values in `include/scry/ipc.h`, acknowledge `down` immediately without blocking on `NSEventTrackingRunLoopMode`, and write native `look` captures to files returning metadata paths.
- **Slice 6 (`scry-vmd`):** Local Glass now goes through Scry.app (see above). The VM host still needs a guest backend; until then `--host vm` returns `STAGE_UNAVAILABLE`. Require backend evidence for each physical input or capture claim before enabling its ledger bit. A connected probe can explicitly advertise `stage_switch:true` or `stages:["layout","glass"]` for replay tests. A simulator can demonstrate `SCRY_DEFECT_STAGE_DIVERGENCE`, not physical display fidelity.
