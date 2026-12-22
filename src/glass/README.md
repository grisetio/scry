# `src/glass`: `scry-glassd`, the glass engine, and the host libraries

`scry-glassd` is the `stage=glass` backend. It drives a real macOS WindowServer session with `CGEventPost` HID input, captures composited display pixels through `ScreenCaptureKit` at 60 or 120 Hz, reads the target's `AXUIElement` tree, and can attach an in-process `libscry_probe` for grey-box evidence. It speaks the same `scry-probe` v1 NDJSON dialect as `libscry_probe`, so `scryd` drives it through the existing probe client without a new code path.

The frozen contract is [`include/scry/glass.h`](../../include/scry/glass.h). This directory implements every `scry_glass_*` declaration. The `scry_vm_*` declarations, including `scry_vm_state_name`, belong to `src/vm/` and are deliberately not defined here, so both archives can be linked into one test binary without duplicate symbols.

## Files

| File | Language | Links | Role |
| --- | --- | --- | --- |
| `glass_internal.h` | C11 | | Shared daemon state, bridge, and module interfaces |
| `glass_core.c` | C11 | jansson | Names, TCC math, fidelity ledger, ProMotion measurement, host-lease state machine, dialect translation, NDJSON codec, probe-frame normalization, film manifest, `openat`-relative evidence writes |
| `glass_probe_bridge.c` | C11 | jansson | Unix-socket bridge to an attached `libscry_probe`, peer credential checks, strict hello validation, cancellable NDJSON line framing, `MSG_PEEK` line reads |
| `glass_host_proto.c` | C11 | | Pure Scry.app host protocol helpers: readiness classification, forbidden targets, runtime and probe directory rules, sandbox hello matching, the embedded op allowlist |
| `glass_peer_auth.c` | C11 | Security, CoreFoundation, libbsm, libproc | Peer identity from `LOCAL_PEERTOKEN` audit tokens, code-signature inspection, app-bundle verification |
| `glass_engine.m` | ObjC ARC | AppKit | The engine: hello, doctor, request dispatch, lease ops, grey-box attach, the standalone serve loop, and the embedded session lifecycle |
| `glass_hid.m` | ObjC ARC | CoreGraphics, ApplicationServices | Tagged `CGEventSource`, gestures, the listen-only session tap with a verified event mask, TCC preflights |
| `glass_capture.m` | ObjC ARC | ScreenCaptureKit, CoreMedia, CoreVideo, ImageIO, AppKit | Display metadata, readiness signals, capture region, `look`, `film` |
| `glass_ax.m` | ObjC ARC | ApplicationServices, AppKit | Target resolution, bound-identity checks, AX traversal with per-element timeouts, `resize`, modal lookup |
| `glass_main.m` | ObjC ARC | AppKit | The `scry-glassd` CLI: flags, transports, startup errors, and exit codes |

The build produces three archives and one executable:

| Output | Objects | Purity rule |
| --- | --- | --- |
| `build/libscry_glass_core.a` | `glass_core.o`, `glass_probe_bridge.o`, `glass_host_proto.o` | `verify-core-pure` fails on any `CG`, `AX`, `NS`, `SC`, `CF`, `CV`, `CM`, `Sec`, or `objc_` reference. |
| `build/libscry_auth.a` | `glass_peer_auth.o` | `verify-auth-pure` fails on any `CG`, `AX`, `NS`, `SC`, `CV`, `CM`, or `objc_` reference. It may use only Security, CoreFoundation, libbsm, libproc, and POSIX, so `scryd` and the CLI can authenticate peers without a WindowServer connection. |
| `build/libscry_glass_engine.a` | `glass_engine.o`, `glass_hid.o`, `glass_capture.o`, `glass_ax.o` | None. Scry.app links it with the two archives above and the Apple frameworks. |
| `build/scry-glassd` | `glass_main.o` plus the three archives | `verify-macho` |

Tier 1 tests link `libscry_glass_core.a -ljansson` and never touch WindowServer. `all` runs both purity checks.

## Build

```sh
nix develop "git+file://$PWD" -c make -C src/glass clean
nix develop "git+file://$PWD" -c make -C src/glass all verify-macho
```

The Makefile follows the `src/probe` pattern:
- `SDK_PATH := $(or $(SDKROOT_FOR_BUILD),$(SDKROOT),/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk)`.
- `MACOSX_DEPLOYMENT_TARGET=15.0`.
- C11 with `-Wall -Wextra -Werror`, plus `-fobjc-arc` for `.m` files.
- `sdk-check` requires a macOS 15 SDK.

`verify-macho` checks that `LC_BUILD_VERSION` has `minos >= 15` and `sdk >= 15` for the daemon and for every object in the three archives. The daemon links `-ljansson -lbsm` and the frameworks listed above plus `Security` and `CoreFoundation`.

Targets: `core`, `auth`, `engine`, `daemon`, `all`, `verify-core-pure`, `verify-auth-pure`, `verify-macho`, `clean`.

## Modes and consent

### `--mode vm-guest` (the default)

At startup, `sysctlbyname("kern.hv_vmm_present")` feeds `scry_glass_validate_guest_context()`. The result depends only on `hv_vmm_present`. A vsock or socket flag never substitutes for it, so a bare-metal host cannot impersonate a guest to skip host-lease consent. On a host, the daemon exits with code 3 and the error `HOST_LEASE_REQUIRED`. In this mode, every captured PNG is transferred to the host so that `scry-vmd` can materialize it (see "Artifact transfer" below). A transfer failure fails the op with `CAPTURE_FAILED`; the daemon never succeeds with a guest-only path.

### `--mode host-lease`

Host-lease mode follows these rules:
- `--opt-in-host-lease` is required, or the daemon exits 3 with `HOST_LEASE_REQUIRED`. The lease is acquired at startup for `--lease-owner` (default `scry-glassd-<pid>`) with a TTL from `--lease-ttl-ms` (default 300000).
- The lock file is `/tmp/scry-host-lease-<euid>.lock`. It is opened with `O_NOFOLLOW | O_CLOEXEC` at mode `0600`. The daemon rejects it unless it is a regular file owned by the caller with no group or other bits.
- The lock is a non-blocking `flock(LOCK_EX)`. A second daemon gets `HOST_LEASE_BUSY`.
- The lock file is never unlinked, because unlinking a shared lock lets two holders lock different inodes. Release truncates the owner metadata and unlocks.
- `--lease-lock PATH` is honored only when `SCRY_GLASS_ALLOW_TEST_LOCK=1`.

The human-input guard has two layers:
- If Input Monitoring (`ListenEvent`) is granted, a `kCGEventTapOptionListenOnly` session tap at `kCGHeadInsertEventTap` runs on its own `CFRunLoop` thread. It watches mouse move, down, up, drag, and scroll events, plus `keyDown`, `keyUp`, and `flagsChanged`.
- The lease state machine fails closed when the tap is not running or lacks keyboard coverage. The check runs at every actuation gate, so host actuation without a working tap is refused with `HOST_LEASE_PAUSED_HUMAN_INPUT`.

Every synthetic event comes from one `CGEventSource` created with `kCGEventSourceStateHIDSystemState`. That source carries `SCRY_GLASS_EVENT_SOURCE_MAGIC` in `kCGEventSourceUserData`, and each event is also stamped individually. Local-event suppression is disabled, so human input is never swallowed while synthetic events are being posted. An event counts as synthetic only when the magic matches and the poster pid is 0 or this process. Any other HID event:
1. Moves the lease to `paused-human-input` under the lease mutex.
2. Sets the gesture-cancel flag. Multi-step gestures (`drag`, `type`, `scroll`, `hover`, and so on) re-check the flag and the lease between steps.
3. Releases held synthetic buttons and modifiers through `scry_glass_hid_release_held()`.
4. Emits a `lease.paused` event to the client.

`kCGEventTapDisabledByTimeout` and `kCGEventTapDisabledByUserInput` pause the lease the same way, and the tap is then re-enabled. The HID mutex is never held across sleeps, so the tap callback cannot stall long enough to be disabled by timeout.

The lease follows these rules:
- `lease.resume` checks expiry first, then the owner, then that the tap is running with keyboard coverage.
- Expiry is enforced while active and while paused. A periodic tick also expires the lease, cancels any gesture, and emits `lease.expired`.
- TTL arithmetic is checked for `uint64` overflow.

## Fidelity ledger

`scry_glass_compute_fidelity()` sets these fields:
- `stage` is `glass_vm` in `vm-guest` mode and `glass_host` in `host-lease` mode.
- `input_path` is always `hid`.
- `time_source` is the input value when it is valid, and `wall` otherwise.
- `backing_scale` is the input value when it is finite and positive, and `1.0` otherwise.
- `nominal_hz` is the input value when it is positive, and `60` otherwise.
- `capture_path` is `display@120` when `nominal_hz >= 120`, and `display@60` otherwise.

`unverified_mask` is `SCRY_GLASS_CAP_ALL & ~verified_mask`. Every ledger passes `scry_fidelity_is_consistent()`; the scratch harness checked all 18.9M combinations of mode, attach mode, time source, refresh rate, TCC state, and the 13 evidence flags.

| Bit | Verified only when | Evidence the daemon records |
| --- | --- | --- |
| `geometry` | `ax_geometry_observed` | `see` returned an element with a positive frame, from AX or from the probe |
| `semantics` | `ax_semantics_observed` | `see` returned an element with a role |
| `modals` | `modals_observed` | AX found an `AXSheet`, `AXDialog`, `AXSystemDialog`, or `AXModal` element, or the attached probe emitted a `modal*` event |
| `hid_routing` | `hid_routing_observed && post_event` | The daemon's own session tap observed a tagged synthetic event after a post. Posting alone does not count. Without a tap, routing stays unverified. |
| `layer_pixels` | `observed && screen_recording` | A complete `SCStream` frame was written as PNG |
| `composited_glass`, `live_backdrop` | `observed && screen_recording && wall` | Same capture, and only when `SCShareableContent` listed an on-screen window of the target pid at capture time (`target_window_listed`). The filter is a display filter (`initWithDisplay:excludingWindows:@[]` with `sourceRect`), so pixels are WindowServer-composited, including behind-window vibrancy and Liquid Glass. This is path-level evidence, the same semantics as `scry_fidelity_default_for_stage`. |
| `real_popover` | `observed && screen_recording` | Immediately after a successful capture, `scry_glass_check_capture_surfaces()` found a live, visible `AXPopover` owned by the target whose frame intersects the capture region. A popover seen only by an earlier `see` does not count. |
| `statusbar` | `observed && screen_recording` | Immediately after a successful capture, a live `AXMenuBarItem` under the target's `AXExtrasMenuBar`, or a `kCGStatusWindowLevel` window owned by the target, intersects the capture region |
| `promotion_120hz` | `measured && screen_recording && wall && nominal_hz >= 120` | `film` measured a median `SCStreamFrameInfoDisplayTime` interval of 10.5 ms or less over at least two strictly increasing complete frames |
| `ca_commits` | grey-box, probe connected, observed | The probe emitted `ca_commit` or `ca.commit`, or reported `ca_commits > 0` in `metrics` |
| `schedule` | grey-box, probe connected, observed | The probe emitted a `clock*`, `timer*`, `main_thread_stall*`, or `layout*` event, or acknowledged a forwarded `clock` |

`ca_commits` and `schedule` are always 0 in black-box mode.

`scry_glass_advertised_caps()` is the honest upper bound:
- `geometry`, `semantics`, and `modals` need Accessibility or grey-box.
- `hid_routing` needs `post_event`, and in `host-lease` mode also `listen_event`, because actuation is refused without it.
- The pixel capabilities need Screen Recording.
- `promotion_120hz` additionally needs `nominal_hz >= 120`.
- `ca_commits` and `schedule` are advertised only in grey-box mode.

`film` records for exactly `duration_ms` after `startCapture` succeeds, and `look` waits at most 2000 ms for its first complete frame. An `SCStream` `didStopWithError:` always fails the op with `CAPTURE_FAILED` (`SCStream stopped with error after N frames`), even when frames were already collected. A failed or timed-out `stopCapture` is reported as `stream_stop_error` and clears `continuous`. `continuous` is true only when no frame was dropped, at least two frames were written, the stream stopped cleanly, and no gap was detected. With `idle_frames == 0` (content changed throughout), a gap is any consecutive `display_time_ns` interval above `max(3 * 1000 / nominal_hz, 100)` ms, or a frame span shorter than half of `duration_ms` when fewer than `max_frames` frames arrived. `film` reports `gap_detected`, `max_gap_ms`, `gap_limit_ms`, and `span_ms`.

`ProMotion` is never inferred from nominal refresh or from a single frame. `SCStream` delivers `Complete` frames only when pixels change, so a static scene yields idle frames and an unmeasured cadence. That result is honest, not a defect. `film` reports `idle_frames` separately.

## Coordinates

All element frames and all `x,y` request parameters use capture-relative points with a top-left origin (`coordinate_origin: "capture_top_left"`). The capture region is the union of the target pid's on-screen windows from `CGWindowListCopyWindowInfo`, clipped to the display that holds the largest window. `see` returns the origin as `capture_origin`, and each `look` frame returns it as `region_screen_pt`. For HID, the daemon adds the origin back to produce global display points, which are the same space as AX `kAXPositionAttribute` and `CGEventCreateMouseEvent`. Points that fall on no display are rejected.

## Accessibility traversal

The traversal is bounded to depth `SCRY_GLASS_MAX_DEPTH` (48) and `SCRY_GLASS_MAX_ELEMENTS` (4096) nodes, and each AX query has a 1 s messaging timeout. The roots are `kAXWindowsAttribute` (sheets and popovers are reached as children) and `kAXExtrasMenuBarAttribute`. With `params.menubar: true`, the daemon also reads top-level `kAXMenuBarAttribute` items.

Two traversal rules handle known AppKit traps:
- **NSButton/NSButtonCell (ARCHITECTURE.md §2.3).** An `AXUnknown` node whose only child is a control role is not emitted. Its child is emitted instead, inheriting the wrapper's identifier and title when the child has none.
- **Title fallback.** The title comes from `AXTitle`, then `AXDescription`, then the value or title of `AXTitleUIElement`.

Each element carries these fields:
- `semantic_locator` uses the exact `scryd` format, `role=..;id=..;title=..;ivar=..`, with empty parts omitted and no window numbers.
- `occluded` means another process owns the frontmost on-screen window at the element's center.
- In grey-box mode, `owning_ivar` and `source_loc` are merged from the probe's `see`. The match uses role plus identifier, or role plus title when the identifier is empty, and only when exactly one probe element matches.

Without Accessibility but with a probe attached, the daemon translates the probe's window-relative elements into capture coordinates.

## Protocol

### Hello

`scry-glassd` sends a hello first on every client connection:

```json
{"v":1,"type":"hello","protocol":"scry-probe","pid":<target pid>,"bundle_id":"...","stage":"glass","host":"vm|local","backing_scale":2.0,"nominal_hz":120,"capabilities":<advertised mask>,"stages":["glass"],"abi_version":1,"mode":"...","attach_mode":"...","glass_pid":<pid>,"tcc":{...},"fidelity":{...},"lease":{...}}
```

The hello `pid` is the target's pid, because `scryd`'s `probe_hello` requires `pid == child pid`. If no target resolves within the handshake timeout, `pid` is 0, and `scryd` fails closed with `INVALID_HELLO`.

### Requests and replies

Requests use the form `{"v":1,"id":N,"op":"...","action_id":A,"params":{...}}`. Replies are `{"v":1,"type":"reply","id":N,"action_id":A,"ok":true,"error":null,"data":{...}}`, or `ok:false` with `"error":{"code":..,"message":..}`.

Before dispatch, the daemon re-runs the TCC preflights on every request and returns `TCC_PREFLIGHT_DENIED` with the missing permissions named. `scry_glass_required_tcc_for_op()` sets the requirements:
- In `host-lease` mode, the actuation ops need `POST_EVENT | LISTEN_EVENT`.
- In `vm-guest` mode, the actuation ops need `POST_EVENT`.
- `see` needs `ACCESSIBILITY` in black-box mode and nothing in grey-box mode.
- `look` and `film` need `SCREEN_RECORDING`.
- All other ops need nothing.

`resize`, `modal`, and black-box `see` also check Accessibility at the point of use.

### Input ownership

Synthetic input never targets an unrelated application. The checks run at the point of posting and fail closed:
- **Pointer.** Before `click`, `down`, `hover`, `scroll` (at the point, or at the cursor when no point is given), the `drag` source, and every focus click, `scry_glass_verify_point_owner()` reads `CGWindowListCopyWindowInfo` front to back and takes the topmost on-screen window with `alpha > 0` and a non-empty frame that contains the point. If no window contains it, or its owner pid is not the target, the op fails with `STALE_TARGET` (`pointer destination (x,y) is owned by pid P, not target pid T`). `up` is never blocked, so held buttons can always be released.
- **Keyboard.** `scry_glass_verify_keyboard_focus()` reads the focused application from `AXUIElementCreateSystemWide()` `kAXFocusedApplicationAttribute`, falling back to `NSWorkspace.frontmostApplication`. A mismatch fails with `HID_INPUT_FAILED` (`keyboard focus is owned by pid P, not target pid T`). `type` and `press` without a `ref` activate the target when it is not already focused, wait up to 250 ms, then verify. With a `ref`, the focus click is ownership-checked, followed by a 30 ms hold, then the keyboard check. The `modal` key fallback and the Escape of `drag cancel:true` are checked the same way.

| Op | Params | Data |
| --- | --- | --- |
| `ping` | | `status`, `pid`, `glass_pid`, `monotonic_ns`, `mode`, `attach_mode` |
| `doctor` | | Same document as `--doctor --json` |
| `see` | `menubar` | `generation`, `image_rev`, `backing_scale`, `capture_origin`, `elements[]`, `source` (`ax`, `ax+probe`, or `probe`), `popover_present`, `statusbar_present`, `modal_present`, `element_limit_hit`, `fidelity` |
| `look` | `include_base64`; `matrix` is rejected with `UNSUPPORTED_OPERATION` | `frame{path,format:"png",width,height,stride_bytes,backing_scale,capture_ns,display_time_ns,image_rev,nominal_hz,capture,region_screen_pt,png_bytes}` plus `png_base64` or `artifact_id` when transfer applies, `target_window_listed`, `idle_frames`, `surfaces{popover_in_rect,statusbar_in_rect}`, optional `stream_stop_error`, `fidelity` |
| `film` | `duration_ms` (max 10000), `max_frames` (max 240), `include_base64` | `manifest_path`, `frame_count`, `dropped_frames`, `idle_frames`, `continuous`, `gap_detected`, `max_gap_ms`, `gap_limit_ms`, `span_ms`, `duration_ms`, `promotion_120hz_measured`, `median_interval_ms`, `frames[]` (each with `png_bytes`, and `artifact_id` when `artifact_transfer` is true), `surfaces`, optional `stream_stop_error`, `fidelity` |
| `click` | `ref`, or `x,y` / `at{x,y}`; `modifiers`, `button`, `count`, `double` | `at`, `click_count`, `routing_observed` |
| `down`, `up`, `hover` | `ref` or point; `hover` also takes `hold_ms` and `until` | `until_verified:false` for `until` |
| `press` | `key` (also accepts `cmd+shift+k`), `modifiers`, optional `ref` to focus first | `key`, `keycode`, `modifier_flags` |
| `type` | `text`, optional `ref`; `ime:true` is rejected as unsupported | `typed_characters` |
| `drag` | `ref` or point; then `to_ref`, `to{x,y}`, or `by{dx,dy}`; `steps`, `step_ms`, `cancel` (presses Escape before release) | `from`, `to`, `steps_completed`, `cancelled_with_escape` |
| `scroll` | `dx`, `dy` in pixels, `momentum`, optional `ref` or point | `momentum_events` |
| `resize` | `width`, `height`, `sweep`, `screen_origin{x,y}` | `before_screen`, `after_screen`, `applied_exactly`, `steps[]` |
| `modal` | `action` (`accept`, `dismiss`, or `click`), `ref` | `via` (`button` uses `AXDefaultButton` or `AXCancelButton`; `key` uses Return or Escape) |
| `clock`, `metrics` | Forwarded to the probe; the clock action goes through `scry_glass_translate_clock_action` | Probe data plus bridge status. In black-box mode, `clock` fails `UNSUPPORTED_OPERATION` and `metrics` returns `checked:false`. |
| `lease.status`, `lease.acquire`, `lease.resume`, `lease.release` | `owner` (must equal `--lease-owner`), `ttl_ms`, `extend_ttl_ms` | Lease snapshot |
| `attach` | `pid`, `bundle_id`, `probe_socket`, `probe_mode` (`listen` or `connect`), `timeout_ms` | `attach_mode`, `retargeted`, `generation`, and bridge status. When the resolved target changes, the old probe bridge is closed before any new attach, refs, capture region, `see` flags, and all observed evidence are cleared, `generation` increments, a `target.changed` event is emitted, and the startup `--probe-socket` is re-bound when no new `probe_socket` is given. In connect mode the probe hello pid must equal the new target pid. |
| `quit` | | `status:"bye"`, then the daemon exits |

Every successful HID op waits `settle_ms` (default 40) before it measures routing evidence.

The daemon also emits these async frames: `event` with kinds `hid.<op>`, `modal.<action>`, `lease.paused`, `lease.expired`, `lease.<op>`, `target.changed`, `probe.attached`, `probe.detached`, and `probe.rejected`, plus every normalized probe frame and `artifact_chunk` frames.

### Artifact transfer

Transfer applies in `vm-guest` mode, with `include_base64:true`, or when the daemon was started with base64 enabled. A `look` PNG of at most `SCRY_GLASS_BASE64_PNG_LIMIT` bytes is inlined as `frame.png_base64`. A larger `look` PNG (up to `SCRY_GLASS_MAX_ARTIFACT_BYTES`, 32 MiB) and every `film` frame are sent as `artifact_chunk` frames before the reply, so the reply line stays small even for 240 frames:

```json
{"v":1,"type":"artifact_chunk","artifact_id":"art-<N>","seq":<0..K-1>,"total_chunks":<K>,"total_bytes":<len>,"data_base64":"<b64>"}
```

Each chunk carries at most 256 KiB of raw bytes (about 349 KiB of base64), well under the 4 MiB line limit. Chunks of one artifact are written in order and are never interleaved with another artifact. The frame object then carries `artifact_id`. If any chunk write fails, the op fails with `CAPTURE_FAILED`.

### Probe normalization

`scry_glass_normalize_probe_frame()` converts `libscry_probe` frames as follows:
- **Events.** Flat `event` frames become `{"v":1,"type":"event","action_id","generation","event":{kind,seq,parent_seq,monotonic_ns,virtual_ns,target_id,detail,source_loc,duration_us}}`. An `action_id` of 0 is attributed to the active action. `ca_commit` is renamed `ca.commit`, which is the kind `scryd` counts, and the original name is kept in `probe_kind`.
- **Findings.** Flat `finding` frames move under `"finding":{...}`. `code_name` becomes `code`. A numeric severity of 0, 1, or 2 becomes `info`, `warn`, or `fail`.
- **Replies.** `result` becomes `data`, and a string `error` becomes `{"code":"PROBE_ERROR","message":...}`.
- **Observations.** `key` and `value` are kept unchanged.

### Bridge to `libscry_probe`

- **Listen mode** (`--probe-socket` or `attach{probe_mode:"listen"}`). The daemon binds a `0600` socket under `umask 077`. It refuses to replace any path that is not a socket owned by the caller. `libscry_probe` connects in through `SCRY_PROBE_SOCKET`.
- **Connect mode** (`attach{probe_mode:"connect"}`). The daemon connects out to a probe listener.

Both modes require `LOCAL_PEERCRED` uid == euid and a readable `LOCAL_PEERPID` greater than 0. The hello pid must equal that peer pid and the target pid when one is known. The hello must carry an explicit JSON boolean `offscreen`:
- A missing or non-boolean value is rejected (`probe hello lacks an explicit offscreen=false; ...`). An older probe that never reported the field could still be parking windows offscreen.
- `"offscreen":true` is rejected (`probe reports offscreen=true; launch target with SCRY_PROBE_DISABLE_OFFSCREEN=1 for stage=glass`), because an offscreen-parked, zero-alpha window cannot be captured or clicked through WindowServer.

When the session requested a sandbox (`scry_glass_bridge_expect_sandbox`), the hello must also match it. `deny-default` requires `"sandbox":"deny"` and `"posix_interpose":true`. `observe` requires `"sandbox":"record"` and `"posix_interpose":true`. Anything else is rejected with `probe sandbox mismatch: ...`. `none` imposes no requirement. The verified mode is reported as `sandbox`, `expected_sandbox`, `sandbox_enforced`, and `posix_interpose` in `probe` status and in the hello.

Every blocking bridge wait (`service`, `call`, line reads) also polls an optional `cancel_wake_fd`. A readable cancel fd ends the wait at once with `-ECANCELED`, or `SESSION_CANCELLED` from `call`. Replies are correlated by request id. Stale replies are counted, not delivered. Rejected frames, frames that could not be forwarded, and the probe's own `dropped_frames` are reported in `probe` status, so no drop is silent.

## Embedded host engine (`include/scry/glass_engine.h`)

Scry.app owns the TCC grants on a developer Mac, so the glass machinery runs inside it as an opaque `ScryGlassEngine`. `scry-glassd` is a thin CLI over the same engine (`embedded_host=false`), so both paths share one dispatcher, one lease state machine, and one evidence writer.

### Lifecycle

1. `scry_glass_engine_create` with `embedded_host=true` requires `mode=host-lease`. It creates an internal non-blocking self-pipe used for cancellation.
2. `scry_glass_engine_begin_session` validates in this order and rolls everything back on the first failure:
   1. No other session in this process. A second engine or a second begin gets `HOST_LEASE_BUSY`.
   2. A non-empty owner.
   3. `grant_expires_ns > now`, otherwise `HOST_AUTH_EXPIRED`.
   4. `attach_mode` is `greybox` or `blackbox`.
   5. `sandbox_mode` is `deny-default`, `observe`, or `none`. A sandbox other than `none` requires `greybox`, because only a probe hello can prove it.
   6. The target binary canonicalizes to an existing regular file that is not forbidden.
   7. All four TCC grants are present (`TCC_PREFLIGHT_DENIED`), and the availability gate passes.
   8. The evidence directory opens as a directory owned by the caller.
   9. HID initializes.
   10. The lease is acquired with a TTL clamped to `min(requested or default, 30 min, grant remainder)`.
   11. A listen-only tap is running and its verified mask covers the keyboard. Otherwise the call fails with `HOST_LEASE_PAUSED_HUMAN_INPUT`.
   12. For `greybox`, the engine listens on the given probe path, or on `<runtime>/s/<12 hex>/p.sock`, which it owns and removes.
3. `scry_glass_engine_attach_target` binds one pid. That pid's canonical executable must equal the authorized binary (`HOST_AUTH_SCOPE_MISMATCH`). The pid and its bundle id must not be forbidden (`HOST_TARGET_FORBIDDEN`). The engine records the pid and its start time (`pbi_start_tvsec`, `pbi_start_tvusec`). A grey-box attach then waits for a verified probe hello from exactly that pid, in 50 ms slices that poll both the caller's cancel fd and the internal pipe. Every later AX or HID resolution re-checks the start time and path, so a recycled pid is never driven. Embedded sessions never fall back to a bundle-id search.
4. `scry_glass_engine_hello_json_alloc` returns the hello without a trailing newline. It adds `host_owner` (`Scry.app` or `scry-glassd`), `host_protocol_version`, `sandbox_mode`, `sandbox_enforced`, `posix_interpose`, and `offscreen:false`.
5. `scry_glass_engine_serve_session_fd` serves one client fd until something ends the session. It never closes the fd.
6. `scry_glass_engine_end_session` is idempotent. If a serve loop is running, it cancels the session and waits up to 2 s for the loop to return. It then releases held input, stops the tap, closes the bridge, removes an engine-owned probe directory, closes the evidence fd, force-releases the lease, and clears the termination state.

`scry_glass_engine_begin_reload` keeps the lease and the grant, rechecks TCC, availability, and the tap, replaces the probe listener, and clears the target binding. Scry.app then relaunches the target and calls `attach_target` again.

### Serve loop and control frames

The loop reads client lines with `MSG_PEEK`. A line whose `op` or `type` starts with `session.` is left unread in the socket, and the call returns `SCRY_GLASS_SERVE_CONTROL_PENDING` (1). `*reload_requested_out` is true only for `session.begin_reload`. Swift then reads that frame itself. Partial lines back off for 5 ms instead of spinning on `POLLIN`.

| Return | Meaning |
| --- | --- |
| `SCRY_GLASS_SERVE_CONTROL_PENDING` (1) | A `session.*` frame is waiting, unconsumed. |
| `SCRY_GLASS_SERVE_CLOSED` (0) | The client sent `quit` or closed the socket. |
| `SCRY_GLASS_SERVE_TERMINATED` (-1) | The engine ended the session and sent `{"v":1,"type":"host_terminated","reason_code":...,"message":...}`. |
| `SCRY_GLASS_SERVE_IO_ERROR` (-2) | Invalid state, a socket error, or a line over the size limit. |

Only these 20 ops reach the dispatcher in an embedded session: `ping`, `see`, `look`, `film`, `click`, `down`, `up`, `hover`, `press`, `type`, `drag`, `scroll`, `resize`, `modal`, `clock`, `metrics`, `lease.status`, `lease.resume`, `lease.release`, `quit`. Every other op, including `attach`, `doctor`, and `lease.acquire`, gets `UNSUPPORTED_OPERATION`. The allowlist lives in `scry_glass_embedded_op_allowed` so the pure test suite covers it.

### Termination

The first reason recorded wins. Later cancels keep it.

| Cause | `reason_code` |
| --- | --- |
| `scry_glass_engine_cancel(code, msg)` | the given code, or `SESSION_CANCELLED` |
| The caller's `cancel_wake_fd` became readable with no code recorded | `HOST_DISCONNECTED` |
| `guard_fn` returned false | its code, or `HOST_AUTH_REVOKED` |
| The grant expired | `HOST_AUTH_EXPIRED` |
| The lease TTL elapsed | `HOST_LEASE_EXPIRED` |
| The grey-box probe disconnected | `PROBE_BRIDGE_ERROR`. A grey-box session never downgrades to black-box. |

`guard_fn` runs before every op and at least every 250 ms. It may return a new `grant_expires_ns`. The engine stores it and clamps the lease expiry to it. `lease.resume` is clamped the same way.

Cancellation reaches blocking work through `d->cancelled` and the self-pipe. These include bridge waits, `ScreenCaptureKit` semaphore waits (10 ms slices, with no CFRunLoop on worker threads), AX traversal, gesture holds, and the settle sleep. A cancelled `film` drains the sample queue with `dispatch_sync` after `removeStreamOutput`, so no frame callback outlives the session.

### Clock domain

Every engine deadline, including `grant_expires_ns` and lease expiry, uses `scry_glass_engine_now_ns()`, which is `CLOCK_MONOTONIC_RAW`. Swift must compute grant deadlines with that function, not with wall time or `DispatchTime`.

### Readiness

`scry_glass_engine_query_readiness` collects these signals:
- TCC preflights.
- `CGDisplayIsOnline`, `CGDisplayIsActive`, and `CGDisplayIsAsleep` for the main display.
- From `CGSessionCopyCurrentDictionary`: `kCGSessionOnConsoleKey`, `kCGSessionLoginDoneKey`, `kCGSessionUserIDKey`, and the undocumented `CGSSessionScreenIsLocked`.

`scry_glass_readiness_classify` (pure, in `glass_host_proto.c`) maps permission blockers to `TCC_PREFLIGHT_DENIED`, display blockers to `HOST_DISPLAY_UNAVAILABLE`, and session, console, login, uid, and lock blockers to `HOST_SESSION_LOCKED`. macOS adds `CGSSessionScreenIsLocked` only while the screen is locked, so a missing key reads as `screen_locked:"unknown"`. That state is not a blocker. It sets `lock_state_verified:false` and adds an unverified gap, because unlocked is not proven. HID, `look`, and `film` run the same availability gate before touching WindowServer.

### Forbidden targets

`scry_glass_target_forbidden_reason` refuses these targets:
- pid <= 1, and the host's own pid.
- A non-canonical path, and the host's own executable.
- The host bundle id and any `<host bundle id>.*` component.
- `loginwindow`, `SecurityAgent`, `UserNotificationCenter`, System Settings, Control Center, Dock, and WindowServer, matched by bundle id and by `/System/` executable name.

### Host runtime directory

`scry_glass_host_select_dir` uses `$HOME/Library/Application Support/Scry` only when `strlen(dir) + 24 < 104`, so `<dir>/s/<12 hex>/p.sock` fits `sockaddr_un.sun_path`. Otherwise it uses `confstr(_CS_DARWIN_USER_TEMP_DIR)/scry-host`. `scry_glass_host_ensure_private_dir` creates each level at 0700, then `lstat`s it. It refuses symlinks and directories owned by another uid, and tightens the mode to 0700.

### Evidence writes

`look` and `film` write through the session's `evidence_dir_fd`. That fd is opened `O_DIRECTORY | O_NOFOLLOW` and `fstat`-checked for the caller's uid. Writes use `openat` with `O_EXCL | O_NOFOLLOW` at 0600, then `fsync`, then `renameat`. Film frames go into a per-film subdirectory opened the same way, so a symlink planted inside the evidence tree cannot redirect a write.

### AX timeouts

Every queried or returned `AXUIElement` gets a 0.5 s messaging timeout (`scry_glass_ax_set_timeout`), so a hung target cannot stall the engine. The system-wide element is only used for `kAXFocusedApplicationAttribute` and never gets a timeout, because setting one there changes it for every element in the process.

### Event tap

The tap runs on its own thread with its own CFRunLoop, in 0.25 s slices, until it is told to stop. Startup is serialized. The caller waits up to 2 s for the thread to report READY, which it does only after the source is in its run loop and the tap is enabled. On any failure the thread is joined. `tap_keyboard_verified` comes from `CGGetEventTapList`, using the actual `eventsOfInterest` of the enabled listen-only tap owned by this pid, not the mask that was requested.

## Wiring contract for `scryd`, `flake.nix`, and `Justfile`

These are the integration points the Slice 5 owner needs to add. This slice does not edit those files.

**Local host glass (`Scry.app`) vs test-only standalone `scry-glassd-test`:**
Production `scry-glassd` serves `--mode vm-guest` and diagnostic `--doctor` only; local `stage=glass --host local` sessions are served in-process by signed, LaunchServices-launched `Scry.app` via `libscry_glass_engine.a`. Standalone `--mode host-lease` serving is compiled only into the test binary `tests/glass/build/scry-glassd-test` (`-DSCRY_GLASS_ALLOW_STANDALONE_HOST_LEASE=1`). When `tests/glass/test_daemons_ipc.py` exercises `scry-glassd-test`, it follows this start order:
1. Start `scry-glassd-test` first with `--mode host-lease --opt-in-host-lease --socket <sock> --probe-socket <glass probe socket> --evidence-dir <dir> --lease-owner <id>`. It binds `--probe-socket` before resolving the target, so the socket already exists when the target starts.
2. Launch the target with `SCRY_PROBE_SOCKET=<glass probe socket>` and `SCRY_PROBE_DISABLE_OFFSCREEN=1` for grey-box mode, or with neither for black-box mode. `SCRY_PROBE_DISABLE_OFFSCREEN=1` is mandatory for `stage=glass`; a probe hello with `offscreen:true` is rejected.
3. Translate the session's sandbox and world map for the probe environment before launch: `scry_glass_translate_sandbox_mode()` maps the daemon mode (`deny-default`/`deny`, `observe`/`record`, `off`) to the probe's `SCRY_SANDBOX_MODE` value, and `scry_glass_translate_world_map_json()` turns the JSON world map into the probe's `SCRY_WORLD_MAP` list (`orig_path=proxy_path,...`). It counts `http(s)://` entries in `unsupported_http_count_out`, which the probe cannot honor; report that count as an unverified gap rather than dropping it silently.
4. The probe hello pid must equal the bound target pid. In standalone mode, `attach{pid:<child pid>}` binds an exact pid; embedded `Scry.app` sessions forbid `attach` retargeting and bind the target once via `session.attach_target`.

`scry-glassd` waits up to `SCRY_DEFAULT_HANDSHAKE_TIMEOUT_MS` for the target (by `--bundle-id`) and then for the probe before it connects to `scryd` and sends its hello, so the advertised mask includes grey-box capabilities. `scryd`'s existing `probe_hello`, `probe_call`, and `probe_drain` then work unchanged. `stage=glass` with `host=local` maps to `SCRY_STAGE_GLASS_HOST`.

**VM guest:** inside the guest, run `scry-glassd --mode vm-guest --vsock-port 55100 (--target-pid <guest pid> | --bundle-id <bundle id>) [--probe-socket <guest probe socket>]`, with the same start-before-target order and `SCRY_PROBE_DISABLE_OFFSCREEN=1` for a grey-box target. `scry-vmd` must remap the hello `pid` to the host-visible session pid before forwarding. It must materialize each inline `png_base64` and each reassembled `artifact_chunk` stream (by `artifact_id`, ordered by `seq`, checked against `total_chunks` and `total_bytes`) into a host path that it substitutes into `frame.path`, and it must not forward `artifact_chunk` frames to `scryd`.

**`flake.nix`:** add a package derivation that runs `make -C src/glass all verify-macho` with `pkgs.apple-sdk_15`, `pkgs.jansson`, and `darwinMinVersionHook "15.0"`. It installs `build/scry-glassd` into `bin` and `build/libscry_glass_core.a` into `lib`. Scry.app additionally links `build/libscry_glass_engine.a` and `build/libscry_auth.a` with `-ljansson -lbsm`. Tier 1 `checks.*` may link only `libscry_glass_core.a -ljansson`.

**`Justfile`:**
- `glass-build: nix develop '{{flake}}' -c make -C src/glass all verify-macho`
- `glass-doctor *args: src/glass/build/scry-glassd --doctor {{args}}`

## Host requirements

- macOS 15 or later on Apple Silicon, with a logged-in Aqua session and an awake display. `--doctor` reports `asleep`.
- TCC grants for the `scry-glassd` binary or its responsible parent: Accessibility, Screen Recording, Post Event, and, for `host-lease`, Input Monitoring. The daemon never prompts and never bypasses TCC. It only preflights and reports.
- `--doctor` exits 0 only when every grant required by the mode is present and the context is valid: a VM guest for `vm-guest`, or any host for `host-lease`.

## Known gaps

These are stated, not hidden:
- IME marked-text composition is unavailable through HID (`ime:true` is rejected).
- `hover --until tooltip` holds for the requested time but reports `until_verified:false`.
- Appearance-matrix `look` variants are rejected.
- `resize` activates and raises the target, which changes host focus inside the leased session.
- vsock connections have no peer credentials. The trust boundary is the VM host that owns the virtio socket device.
- The capability mask in the hello is fixed when the hello is sent. A probe that attaches later is reflected in each reply's `fidelity`, not in `scryd`'s advertised mask.
- `lease.resume` is accepted from the uid-verified client. Consent comes from launching with `--opt-in-host-lease`, and a human-input pause always requires an explicit resume.
- `screen_locked:"unknown"` is reported, not resolved. `CGSSessionScreenIsLocked` is undocumented and absent while unlocked, so an unlocked screen is never verified.
- The embedded engine's success path past the TCC gate (a live session, tap, attach, and serve) needs a host process holding all four grants. The automated suites run without them and exercise only the refusals before that gate, plus the standalone daemon.
- `resize` still sleeps 30 to 60 ms between steps without polling cancellation. The session gate is rechecked before every step.
