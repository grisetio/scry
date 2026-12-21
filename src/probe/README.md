# scry Probe (`libscry_probe.dylib` / `libscry_probe.a`)

In-process macOS UI driver, effect sandbox, microsecond causal tracer, and dual zero-TCC pixel capture library for `scry` (`stage=layout`).

## 1. Dual Entry Modes and Lifecycle

The probe builds as both a dynamic library (`src/probe/build/libscry_probe.dylib`) and a static archive (`src/probe/build/libscry_probe.a`) against C11, Objective-C ARC, `apple-sdk_15` (`-mmacosx-version-min=15.0`), `jansson`, and Apple system frameworks.

- **Injection (`DYLD_INSERT_LIBRARIES`):** `__attribute__((constructor))` activates automatically when `SCRY_PROBE_SOCKET`, `SCRY_SANDBOX_MODE`, or `SCRY_PROBE_AUTOSTART=1` is set in the target environment. The constructor never touches `NSApp` or `NSWindow`; it configures pure C11 state (owned config copies, sandbox policy, virtual clock, causal ring) and defers AppKit swizzling, run-loop observer installation, and IPC connection until launch readiness (`NSApplicationDidFinishLaunchingNotification` with a 250 ms main-queue fallback for already-launched or headless targets).
- **Direct link (`include/scry/probe.h`):** Callers link against `libscry_probe.a` or `libscry_probe.dylib`, call `scry_probe_link_anchor()` (or `scry_probe_start()`), and pass an explicit `ScryProbeConfig` (or `NULL` for defaults).
- **Config ownership and idempotence:** `scry_probe_start()` copies all configuration strings into owned storage. Calling `scry_probe_start()` again while active returns `0` when all config fields match and `-EALREADY` when any field conflicts.
- **Environment variables:**
  - `SCRY_PROBE_SOCKET`: Unix domain socket path for `scry-probe` v1 (must be `< 104` bytes on Darwin; longer paths fail with `-ENAMETOOLONG`). After copying the launch config the constructor removes this variable and the probe entry in `DYLD_INSERT_LIBRARIES`, preserving unrelated libraries.
  - `SCRY_PROBE_AUTH_TOKEN`: optional shared token included in `hello`.
  - `SCRY_PROBE_EVIDENCE_DIR`: directory required before `look` permits writing `out_path` files.
  - `SCRY_PROBE_AUTOSTART`: `1` starts the probe without a socket.
  - `SCRY_PROBE_DISABLE_OFFSCREEN`: `1` keeps target windows onscreen instead of offscreen at `(-20000, -20000)`.
  - `SCRY_SANDBOX_MODE`: `deny` (default, alias `deny-default`), `record` (alias `observe`), or `off`. Unknown values abort startup.
  - `SCRY_SANDBOX_ALLOW_OBJC_ONLY`: `1` opts in to `SCRY_SANDBOX_FLAG_ALLOW_OBJC_ONLY` when statically linked without POSIX `__DATA,__interpose`.
  - `SCRY_WORLD_MAP`: a JSON object of Unix socket redirects and loopback HTTP proxy URLs. Only mapped TCP ports at `127.0.0.1` and `::1` are admitted. Comma- or semicolon-separated `orig_path=proxy_path` rules remain available for Unix sockets.

## 2. Public C11 ABI (`include/scry/probe.h`)

Zero-initialized `ScryProbeConfig` defaults to `SCRY_SANDBOX_DENY` (`0`), offscreen placement enabled (`disable_offscreen = false`), and `SCRY_PROBE_DEFAULT_STALL_MS` (`8` ms).

Key entrypoints:
- Lifecycle: `scry_probe_link_anchor`, `scry_probe_abi_version`, `scry_probe_config_default`, `scry_probe_start`, `scry_probe_stop`, `scry_probe_is_active`, `scry_probe_has_posix_interpose`.
- Clocks & timers: `scry_probe_now_ns`, `scry_probe_virtual_ns`, `scry_probe_virtual_clock_active`, `scry_probe_clock_freeze`, `scry_probe_clock_resume`, `scry_probe_clock_step_ns`, `scry_probe_timer_schedule`, `scry_probe_timer_cancel`, `scry_probe_clock_fire_next_timer`.
- Causality & fidelity: `scry_probe_next_action_id`, `scry_probe_record_event`, `scry_probe_record_finding`, `scry_probe_fidelity_ledger`.

## 3. `scry-probe` v1 NDJSON Wire Protocol

The probe connects over `AF_UNIX` `SOCK_STREAM` to `SCRY_PROBE_SOCKET` on a dedicated background thread using non-blocking I/O, `SO_NOSIGPIPE`, and a self-pipe wakeup channel. Immediately after `connect()`, the probe verifies peer identity via `getsockopt(..., SOL_LOCAL, LOCAL_PEERCRED, ...)` and closes the socket with `-EACCES` if `cr_uid != geteuid()`.

Frames are newline-delimited UTF-8 JSON objects. Inbound requests are capped at `SCRY_PROBE_MAX_FRAME_BYTES` (4 MiB); an oversized inbound line produces an id-0 error response and closes the connection. Outbound event frames are queued up to 32 MiB (dropping excess events and incrementing `dropped_ipc_frames`), while responses allow up to 64 MiB so replies survive an event flood. Jansson integer fields use signed 64-bit integers (`<= INT64_MAX`); fixed-width C buffers in `ScryEvent` and `ScryFinding` truncate on valid UTF-8 code-point boundaries.

### Outbound Frames
- **Handshake**: `{"v":1,"type":"hello","protocol":"scry-probe","pid":123,"bundle_id":"example.app","stage":"layout","host":"local","backing_scale":2.0,"nominal_hz":60,"capabilities":1055,"offscreen":true,"sandbox":"deny","posix_interpose":true,"abi_version":1}`. The scale and refresh rate reflect the current display when available. Capabilities describe supported operations, not evidence that they ran.
- **Replies**: `{"v":1,"type":"reply","id":8,"action_id":16,"ok":true,"error":null,"data":{}}`. A failure carries `ok:false` and an error object with `code` and `message`. Failed actions retain their receipts in `data`.
- **Telemetry**: `{"v":1,"type":"event","action_id":16,"generation":2,"event":{...}}` or the equivalent envelope with `type:"finding"` and `finding:{...}`. A ticket queue preserves event sequence order outside the ring lock. Event kinds are dotted, for example `ca.commit`. Findings use uppercase code names and severity `info`, `warn`, or `fail`.

### Control Operations

Send `{"v":1,"id":8,"op":"see","action_id":16,"params":{}}`. A nonzero action ID correlates the reply and telemetry. Direct callers may omit it or send zero to allocate a local ID. Mouse and keyboard modifiers accept an array of names, a comma-separated string, or a bit mask.

| Op | Parameters | Behavior & Result |
| --- | --- | --- |
| `ping` | `{}` | Immediate IPC-thread reply `{status:"pong", pid, monotonic_ns}`. |
| `see` | `{}` | Returns `{generation, image_rev, backing_scale, coordinate_origin:"content_top_left", windows, elements, ax_warmed, ax_warmup_result?, fidelity}`. |
| `look` | `{mode?, window_number?, window_index?, out_path?, matrix?, virtual_time_offset?, freeze_animations?, keep_frozen?, capture_alpha?, preserve_zero_alpha?}` | Returns `{mode, frame, latency_us, window_number, fidelity}`. The frame describes the PNG path, size, stride, scale, revision, capture and display timestamps. Without `out_path` the response includes `png_base64`. Never silently falls back from `scstream` to `layer`. |
| `click` | `{ref\|target\|x,y, window_number\|window_index?, modifiers?, film?, out_dir?, expected_generation?, expected_image_rev?, expected_title?, expected_role?, expected_identifier?, expected_semantic_locator?}` | Revalidates target, delivers down+up across sync (`NSButton`) and async (`NSSegmentedControl`) tracking loops, flushes CA commit. Returns `status:"modal_pending"` if the click enters `runModal`. |
| `down` | Same targeting params as `click` | Starts split gesture, records `gesture_id` and coordinates, replies `status:"dispatched"` before nested tracking blocks. |
| `up` | `{same_position?:bool, x?, y?, gesture_id?}` | Completes split gesture in `NSEventTrackingRunLoopMode` (preserving original down position when `same_position:true`). |
| `hover` | Target, `until:"tooltip"`, `hold_ms` | Dispatches a mouse move and returns the view tooltip after a bounded wait. |
| `drag` | `{ref\|x,y, to_ref?, by:{dx,dy}?, to?, dx?, dy?, cancel?:bool, modifiers?}` | Drags to destination or off-control (`cancel:true`) before mouseUp so `NSCell` drag-out cancellation fires naturally. |
| `press` | `{ref?, key, modifiers?}` | Delivers keyDown and keyUp events. |
| `type` | `{ref?, text, ime?:bool, commit?:bool}` | Inserts text or composes IME marked text via `NSTextInputClient` `setMarkedText:selectedRange:replacementRange:`. |
| `scroll` | `{ref\|x,y, dx?, dy, momentum?:bool}` | Synthesizes `CGEventCreateScrollWheelEvent` converted to `NSEvent`. |
| `resize` | `{width, height, window_number\|window_index?}` | Resizes content area and keeps offscreen origin parked. |
| `modal` | `{action:"accept"\|"dismiss"\|"click", ref?}` | Executes inside `NSModalPanelRunLoopMode` against active `NSApp.modalWindow` / `NSAlert`. |
| `clock` | `{action:"status"\|"freeze"\|"resume"\|"step"\|"fire-next-timer", time_ns?, delta_ns?}` | Controls virtual clock and fires tracked virtual timers deterministically. |
| `metrics` | `{axis?, reset_deltas?:bool}` | Returns `task_power_info` (`TASK_POWER_INFO`), `task_vm_info` (`TASK_VM_INFO`), `ambiguous_layout`, `unsatisfiable_constraints`, view lifetime/churn counters, `watchdog_available`, `stalls_count`, `max_stall_us`, `denied_effects`, `main_thread_violations`, `ca_commits`, drop counters, and `fidelity` (including `host`, `stage_name`, `verified`, and `unverified`). |
| `quit` | `{}` | Replies `{status:"quitting", fidelity}`, allows 30 ms for IPC flush, stops probe, and terminates `NSApp`. |

Every mutating action returns a bounded causal receipt containing `action_id`, `status`, `start_seq`, `end_seq`, `generation`, `image_rev`, `dropped_events`, `dropped_findings`, `dropped_ipc_frames`, `findings`, `ivar_diffs`, and `fidelity`.

## 4. Architecture Rationale and Invariants

### Non-Blocking Common-Mode Driver
The IPC reader thread never blocks waiting for main-thread execution. UI work is queued onto a custom `CFRunLoopSource0` registered on `kCFRunLoopCommonModes`, `NSEventTrackingRunLoopMode`, and `NSModalPanelRunLoopMode`. When an action enters `runModal` synchronously inside `sendEvent:` or `down` enters `NSButtonCell` tracking, the probe emits `modal_pending` or `dispatched` immediately and clears the queue lock so subsequent `modal` or `up` requests arrive and execute inside the nested run loop without deadlocking.

### Offscreen Positioning and Addressing
Status bar windows stay in place. The driver excludes unpositioned status items and their replicas. Active modal windows take priority, followed by ordered content windows and then status items. The probe makes offscreen popovers application-defined and nonanimated so deactivation does not dismiss them. Explicit close actions still work. If the framework cancels an offscreen split button gesture, a same-position release can perform the click only when the original enabled button is still under the pointer and has not already fired. Its receipt records this dispatch path. For other windows, when offscreen mode is enabled, swizzled `NSWindow` ordering and frame-constraining hooks keep windows ordered-in at `(-20000, -20000)` with `alphaValue = 0` so synthesized `NSEvent` delivery preserves `NSCell` tracking, disabled-control rejection, and zero host focus stealing.

Element discovery merges each button and its cell into one `AXButton`, and reports segments directly beneath their control. Both element and clipping rectangles are relative to the content view, not the title bar. The probe reports structural paths and leaves semantic locator construction to the daemon. When any `NSHostingView` is present, `see` executes one untrusted self-PID `AXUIElementCopyAttributeValue` query and walks SwiftUI accessibility nodes via Objective-C dynamic messaging (`respondsToSelector:` / `objc_msgSend`). Before dispatching targeted input, the driver revalidates the live view, semantic locator, owning ivar, generation, image revision, and caller expectations; mismatches refuse input and emit `SCRY_DEFECT_STALE_TARGET`.

### Default-Deny Effect Sandbox
- **`libscry_probe.dylib`** installs Mach-O `__DATA,__interpose` tables for `connect`, `posix_spawn`, `posix_spawnp`, and `execve`, plus Objective-C method swizzles on `NSWorkspace`, `NSTask`, and `NSPasteboard`. Unmapped sockets, external network connections, subprocess spawns, workspace launches, and general pasteboard writes are blocked (`EACCES` / `NO` / error) in `deny` mode and recorded as `SCRY_DEFECT_DENIED_EFFECT`. Sockets matching `SCRY_WORLD_MAP` are redirected transparently; the probe's own control socket and minimal macOS logging sockets remain allowed.
- **`libscry_probe.a`** installs the Objective-C swizzles but cannot install Mach-O `__DATA,__interpose` across the host executable. To prevent silent downgrades of the deny guarantee, `scry_probe_start()` fails closed with `-ENOTSUP` when `sandbox_mode == SCRY_SANDBOX_DENY` without POSIX interposition unless the caller explicitly sets `SCRY_SANDBOX_FLAG_ALLOW_OBJC_ONLY` (or selects `record` / `off`). `hello` exposes `posix_interpose: false` so callers know the exact enforcement boundary.
- **`out_path` containment:** `look` rejects `out_path` unless `SCRY_PROBE_EVIDENCE_DIR` is configured, rejects `..` traversal and symlinks (`O_NOFOLLOW_ANY`), and writes atomically via `openat` + `renameat`.

### Microsecond Causality and Virtual Clock
All causal timestamps (`monotonic_ns`), stall watchdog measurements (> 8 ms threshold on a background thread), and capture latencies run on real `mach_continuous_time()`. CoreAnimation commits are observed via a `CFRunLoopObserver` registered at run-loop order `2000001`.

Virtual time is separated from monotonic telemetry. When frozen or stepped, swizzled `+[NSDate date]` / `+[NSDate timeIntervalSinceReferenceDate]` reflect virtual time, and `NSTimer` schedules created while frozen register in the virtual timer queue with repeat and `invalidate` cancellation semantics. `SCRY_CAP_SCHEDULE` is marked verified only when virtual clock control is active.

The driver drains due virtual timers after stepping time or firing the next timer, then runs the default and modal modes briefly. Common-mode sources run in these concrete modes. Common modes is a registration set, not a runnable mode.

The probe times action dispatch separately from run-loop responsiveness. Worker-thread mutation hooks use a locked pointer-to-identifier table that loses entries when views die. No accessibility query is needed on the worker. Metrics count weakly tracked views, layers reachable from those views, and detached views allocated after the first populated tree. The leak owner is inferred from identified containers updated during the allocation tick, not a verified ownership graph.

### Dual Zero-TCC Capture
- **`mode="layer"`** renders `CALayer.presentationLayer` via `renderInContext:` into an sRGB `CGBitmapContext` at native `backingScaleFactor`, optionally stepping `speed = 0` and `timeOffset` and restoring prior layer timing afterward. It never calls `cacheDisplayInRect:` or detaches `CARenderer`.
- **`mode="scstream"`** queries `[SCShareableContent getCurrentProcessShareableContentWithCompletionHandler:]`, matches the window by `CGWindowID`, builds a desktop-independent `SCContentFilter`, captures a `SCFrameStatusComplete` BGRA frame via `SCStream`, and converts `SCStreamFrameInfoDisplayTime` Mach ticks to nanoseconds.
- **Empirical offscreen alpha finding (macOS 27.2.1, Apple Silicon, Screen Recording TCC `False`):** Capturing an offscreen window at `(-20000, -20000)` with `alphaValue = 0` produces a valid transparent `SCStream` frame (`0` colored pixels, ~142 ms), whereas temporarily raising `alphaValue = 1` while parked offscreen produces full composited pixels (`64,000` colored pixels on a `200x160 @2x` test layer, ~83 ms) without appearing onscreen. The `scstream` path therefore raises offscreen opacity during capture and restores it immediately unless `preserve_zero_alpha: true` or an explicit `capture_alpha` is passed.

### Evidence variants and action films

File captures validate their destination and write atomically without constructing inline base64. Only inline captures are subject to the NDJSON size limit. A layer frame uses `display_time_ns:0` because it is not a scanout measurement.

Matrix captures echo `{axis,preset}` and report `matrix_applied`. Scale changes the bitmap resolution. Light, dark and right-to-left captures temporarily change window or content-view state and restore it after sampling. AppKit documents high-contrast appearance names as match-only. The probe requests the name, checks the effective appearance, and scopes the increase-contrast query override to the main thread during capture. If native matching fails, the response names the effective appearance, sets `matrix_applied:false`, and explains the gap. Motion records current pixels without changing system preferences.

For a filmed click the probe captures before dispatch, at observer order 2000001 before restoration, optionally at the midpoint of active layer animations, and after a short settling interval. It restores layer speeds and time offsets. These samples represent model and presentation state, not display scanout. A modal interruption before settlement returns a failure with the partial film.

## 5. Build, Tests, and Wave 2 Integration Notes

Build and test from `src/probe/` (or via `tests/probe/run_tests.sh`):

```sh
just -f src/probe/Justfile build verify-macho test
just -f src/probe/Justfile test --verbose
```

- `src/probe/Makefile` requires a macOS SDK >= 15.0 (resolving `SDKROOT_FOR_BUILD`, then `SDKROOT`, then CLT SDK, failing loudly if `SCRecordingOutput.h` is absent) and verifies `LC_BUILD_VERSION` (`minos >= 15.0`, `sdk >= 15.0`) via `otool -l`.
- Tier 1 unit tests (`tests/probe/test_probe_unit.c`) compile only the pure C11 modules (`probe_clock.c`, `probe_sandbox_policy.c`, `probe_ring.c`, `probe_ipc.c`) with zero AppKit or WindowServer dependencies.
- Live Aqua tests (`tests/probe/test_probe_aqua.py`) exercise injected AppKit (`DYLD_INSERT_LIBRARIES`), statically linked AppKit (`libscry_probe.a`), and injected SwiftUI (`NSHostingView`) binaries.
- **Wave 2 integration notes for `scryd` and top-level `flake.nix` / `Justfile`:**
  - Keep session control socket paths under 104 bytes (for example `/tmp/scry-<sid>/p.sock` rather than deep `.run/` paths inside nested worktrees).
  - Pass `SCRY_PROBE_EVIDENCE_DIR` if requesting `look` with `out_path`, or decode inline `png_base64` so `scryd` owns file layout.
  - Because `scry-probe` has no explicit shutdown-drain ack yet, `quit` allows 30 ms before stopping IPC and terminating `NSApp`; `scryd` should wait for process exit after receiving `{status:"quitting"}`.
  - Add `src/probe/Makefile` and `tests/probe/run_tests.sh --unit` (Tier 1) / `--aqua` (Tier 2) recipes into the root `flake.nix` and `Justfile` during Slice 5 integration.
