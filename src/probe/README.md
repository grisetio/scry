# scry Probe (`libscry_probe.dylib` / `libscry_probe.a`)

In-process macOS UI driver, effect sandbox, microsecond causal tracer, and dual zero-TCC pixel capture library for `scry` (`stage=layout`).

## 1. Dual Entry Modes and Lifecycle

The probe builds as both a dynamic library (`src/probe/build/libscry_probe.dylib`) and a static archive (`src/probe/build/libscry_probe.a`) against C11, Objective-C ARC, `apple-sdk_15` (`-mmacosx-version-min=15.0`), `jansson`, and Apple system frameworks.

- **Injection (`DYLD_INSERT_LIBRARIES`):** `__attribute__((constructor))` activates automatically when `SCRY_PROBE_SOCKET`, `SCRY_SANDBOX_MODE`, or `SCRY_PROBE_AUTOSTART=1` is set in the target environment. The constructor never touches `NSApp` or `NSWindow`; it configures pure C11 state (owned config copies, sandbox policy, virtual clock, causal ring) and defers AppKit swizzling, run-loop observer installation, and IPC connection until main-loop readiness (`NSApplicationWillFinishLaunchingNotification` and a `kCFRunLoopCommonModes` block).
- **Direct link (`include/scry/probe.h`):** Callers link against `libscry_probe.a` or `libscry_probe.dylib`, call `scry_probe_link_anchor()` (or `scry_probe_start()`), and pass an explicit `ScryProbeConfig` (or `NULL` for defaults).
- **Config ownership and idempotence:** `scry_probe_start()` copies all configuration strings into owned storage. Calling `scry_probe_start()` again while active returns `0` when all config fields match and `-EALREADY` when any field conflicts.
- **Environment variables:**
  - `SCRY_PROBE_SOCKET`: Unix domain socket path for `scry-ipc` v1 (must be `< 104` bytes on Darwin; longer paths fail with `-ENAMETOOLONG`).
  - `SCRY_PROBE_AUTH_TOKEN`: optional shared token included in `hello`.
  - `SCRY_PROBE_EVIDENCE_DIR`: directory required before `look` permits writing `out_path` files.
  - `SCRY_PROBE_AUTOSTART`: `1` starts the probe without a socket.
  - `SCRY_PROBE_DISABLE_OFFSCREEN`: `1` keeps target windows onscreen instead of offscreen at `(-20000, -20000)`.
  - `SCRY_SANDBOX_MODE`: `deny` (default), `record`, or `off`. Unknown values abort startup.
  - `SCRY_SANDBOX_ALLOW_OBJC_ONLY`: `1` opts in to `SCRY_SANDBOX_FLAG_ALLOW_OBJC_ONLY` when statically linked without POSIX `__DATA,__interpose`.
  - `SCRY_WORLD_MAP`: comma- or semicolon-separated `orig_path=proxy_path` Unix socket redirection rules.

## 2. Public C11 ABI (`include/scry/probe.h`)

Zero-initialized `ScryProbeConfig` defaults to `SCRY_SANDBOX_DENY` (`0`), offscreen placement enabled (`disable_offscreen = false`), and `SCRY_PROBE_DEFAULT_STALL_MS` (`8` ms).

Key entrypoints:
- Lifecycle: `scry_probe_link_anchor`, `scry_probe_abi_version`, `scry_probe_config_default`, `scry_probe_start`, `scry_probe_stop`, `scry_probe_is_active`, `scry_probe_has_posix_interpose`.
- Clocks & timers: `scry_probe_now_ns`, `scry_probe_virtual_ns`, `scry_probe_virtual_clock_active`, `scry_probe_clock_freeze`, `scry_probe_clock_resume`, `scry_probe_clock_step_ns`, `scry_probe_timer_schedule`, `scry_probe_timer_cancel`, `scry_probe_clock_fire_next_timer`.
- Causality & fidelity: `scry_probe_next_action_id`, `scry_probe_record_event`, `scry_probe_record_finding`, `scry_probe_fidelity_ledger`.

## 3. `scry-ipc` v1 NDJSON Wire Protocol

The probe connects over `AF_UNIX` `SOCK_STREAM` to `SCRY_PROBE_SOCKET` on a dedicated background thread using non-blocking I/O, `SO_NOSIGPIPE`, and a self-pipe wakeup channel. Immediately after `connect()`, the probe verifies peer identity via `getsockopt(..., SOL_LOCAL, LOCAL_PEERCRED, ...)` and closes the socket with `-EACCES` if `cr_uid != geteuid()`.

Frames are newline-delimited UTF-8 JSON objects. Inbound requests are capped at `SCRY_PROBE_MAX_FRAME_BYTES` (4 MiB); an oversized inbound line produces an id-0 error response and closes the connection. Outbound event frames are queued up to 32 MiB (dropping excess events and incrementing `dropped_ipc_frames`), while responses allow up to 64 MiB so replies survive an event flood. Jansson integer fields use signed 64-bit integers (`<= INT64_MAX`); fixed-width C buffers in `ScryEvent` and `ScryFinding` truncate on valid UTF-8 code-point boundaries.

### Outbound Frames
- **Handshake (`hello`):** sent immediately on connect:
  `{"v":1,"type":"hello","pid":N,"bundle_id":"...","stage":"layout","backing_scale":2.0,"offscreen":true,"sandbox":"deny","posix_interpose":true,"abi_version":1}` (includes `"auth_token"` when configured).
- **Async events (`event`):** mirrors `ScryEvent` fields (`v`, `type`, `seq`, `action_id`, `parent_seq`, `monotonic_ns`, `virtual_ns`, `generation`, `kind`, `target_id`, `detail`, `source_loc`), delivered in `seq` order via a ticket queue outside the ring lock.
- **Async findings (`finding`):** mirrors `ScryFinding` fields (`v`, `type`, `code`, `code_name`, `severity`, `severity_name`, `action_id`, `start_seq`, `end_seq`, `region_pt`, `measured_value`, `threshold_value`, `target_id`, `ivar_name`, `source_loc`, `summary`, `evidence_path`).
- **Responses:** `{"v":1,"id":N,"ok":true,"result":{...}}` or `{"v":1,"id":N,"ok":false,"error":"...","result":{...}}` (action errors still attach the causal receipt so findings and sequence boundaries remain visible).

### Control Operations (`{"v":1,"id":N,"op":"...","params":{...}}`)
| Op | Parameters | Behavior & Result |
| --- | --- | --- |
| `ping` | `{}` | Immediate IPC-thread reply `{status:"pong", pid, monotonic_ns}`. |
| `see` | `{}` | Bumps `generation`, performs automatic SwiftUI self-PID AX warmup when `NSHostingView` is present, returns `{generation, image_revision, coordinate_origin:"window_top_left", windows, elements, ax_warmed, ax_warmup_result?, fidelity}`. |
| `look` | `{mode?:"layer"\|"scstream", window_number?, window_index?, out_path?, virtual_time_offset?, freeze_animations?, keep_frozen?, capture_alpha?, preserve_zero_alpha?}` | Zero-TCC PNG capture returning `{mode, width, height, backing_scale, latency_us, capture_ns, display_time_ns?, capture_alpha?, png_base64, path?, image_revision, window_number, fidelity}`. Never silently falls back from `scstream` to `layer`. |
| `click` | `{ref\|target\|x,y, window_number\|window_index?, modifiers?, expected_generation?, expected_image_revision?, expected_title?, expected_role?, expected_identifier?, expected_semantic_locator?}` | Revalidates target, delivers down+up across sync (`NSButton`) and async (`NSSegmentedControl`) tracking loops, flushes CA commit. Returns `status:"modal_pending"` if the click enters `runModal`. |
| `down` | Same targeting params as `click` | Starts split gesture, records `gesture_id` and coordinates, replies `status:"dispatched"` before nested tracking blocks. |
| `up` | `{same_position?:bool, x?, y?, gesture_id?}` | Completes split gesture in `NSEventTrackingRunLoopMode` (preserving original down position when `same_position:true`). |
| `hover` | Same targeting params as `click` | Delivers `NSEventTypeMouseMoved`. |
| `drag` | `{ref\|x,y, to?, dx?, dy?, cancel?:bool, modifiers?}` | Drags to destination or off-control (`cancel:true`) before mouseUp so `NSCell` drag-out cancellation fires naturally. |
| `press` | `{ref?, key, modifiers?}` | Delivers keyDown and keyUp events. |
| `type` | `{ref?, text, ime?:bool, commit?:bool}` | Inserts text or composes IME marked text via `NSTextInputClient` `setMarkedText:selectedRange:replacementRange:`. |
| `scroll` | `{ref\|x,y, dx?, dy, momentum?:bool}` | Synthesizes `CGEventCreateScrollWheelEvent` converted to `NSEvent`. |
| `resize` | `{width, height, window_number\|window_index?}` | Resizes content area and keeps offscreen origin parked. |
| `modal` | `{action:"accept"\|"dismiss"\|"click", ref?}` | Executes inside `NSModalPanelRunLoopMode` against active `NSApp.modalWindow` / `NSAlert`. |
| `clock` | `{action:"status"\|"freeze"\|"resume"\|"step"\|"fire-next-timer", time_ns?, delta_ns?}` | Controls virtual clock and fires tracked virtual timers deterministically. |
| `metrics` | `{reset_deltas?:bool}` | Returns `task_power_info` (`TASK_POWER_INFO`), `task_vm_info` (`TASK_VM_INFO`), `ambiguous_layout`, `unsatisfiable_constraints`, view lifetime/churn counters, `watchdog_available`, `stalls_count`, `max_stall_us`, `denied_effects`, `main_thread_violations`, `ca_commits`, drop counters, and `fidelity` (including `host`, `stage_name`, `verified`, and `unverified`). |
| `quit` | `{}` | Replies `{status:"quitting", fidelity}`, allows 30 ms for IPC flush, stops probe, and terminates `NSApp`. |

Every mutating action returns a bounded causal receipt containing `action_id`, `status`, `start_seq`, `end_seq`, `generation`, `image_revision`, `dropped_events`, `dropped_findings`, `dropped_ipc_frames`, `findings`, `ivar_diffs`, and `fidelity`.

## 4. Architecture Rationale and Invariants

### Non-Blocking Common-Mode Driver
The IPC reader thread never blocks waiting for main-thread execution. UI work is queued onto a custom `CFRunLoopSource0` registered on `kCFRunLoopCommonModes`, `NSEventTrackingRunLoopMode`, and `NSModalPanelRunLoopMode`. When an action enters `runModal` synchronously inside `sendEvent:` or `down` enters `NSButtonCell` tracking, the probe emits `modal_pending` or `dispatched` immediately and clears the queue lock so subsequent `modal` or `up` requests arrive and execute inside the nested run loop without deadlocking.

### Offscreen Positioning and Addressing
When offscreen mode is enabled, swizzled `NSWindow` ordering and frame-constraining hooks keep windows ordered-in at `(-20000, -20000)` with `alphaValue = 0` so synthesized `NSEvent` delivery preserves `NSCell` tracking, disabled-control rejection, and zero host focus stealing.

Element discovery traverses `NSButton` -> `NSButtonCell` and `NSSegmentedControl` -> per-segment children so controls are addressable despite `NSButton`'s `AXUnknown` wrapper role. When any `NSHostingView` is present, `see` executes one untrusted self-PID `AXUIElementCopyAttributeValue` query and walks SwiftUI accessibility nodes via Objective-C dynamic messaging (`respondsToSelector:` / `objc_msgSend`). Before dispatching targeted input, the driver revalidates the live view, semantic locator, owning ivar, generation, image revision, and caller expectations; mismatches refuse input and emit `SCRY_DEFECT_STALE_TARGET`.

### Default-Deny Effect Sandbox
- **`libscry_probe.dylib`** installs Mach-O `__DATA,__interpose` tables for `connect`, `posix_spawn`, `posix_spawnp`, and `execve`, plus Objective-C method swizzles on `NSWorkspace`, `NSTask`, and `NSPasteboard`. Unmapped sockets, external network connections, subprocess spawns, workspace launches, and general pasteboard writes are blocked (`EACCES` / `NO` / error) in `deny` mode and recorded as `SCRY_DEFECT_DENIED_EFFECT`. Sockets matching `SCRY_WORLD_MAP` are redirected transparently; the probe's own control socket and minimal macOS logging sockets remain allowed.
- **`libscry_probe.a`** installs the Objective-C swizzles but cannot install Mach-O `__DATA,__interpose` across the host executable. To prevent silent downgrades of the deny guarantee, `scry_probe_start()` fails closed with `-ENOTSUP` when `sandbox_mode == SCRY_SANDBOX_DENY` without POSIX interposition unless the caller explicitly sets `SCRY_SANDBOX_FLAG_ALLOW_OBJC_ONLY` (or selects `record` / `off`). `hello` exposes `posix_interpose: false` so callers know the exact enforcement boundary.
- **`out_path` containment:** `look` rejects `out_path` unless `SCRY_PROBE_EVIDENCE_DIR` is configured, rejects `..` traversal and symlinks (`O_NOFOLLOW_ANY`), and writes atomically via `openat` + `renameat`.

### Microsecond Causality and Virtual Clock
All causal timestamps (`monotonic_ns`), stall watchdog measurements (> 8 ms threshold on a background thread), and capture latencies run on real `mach_continuous_time()`. CoreAnimation commits are observed via a `CFRunLoopObserver` registered at run-loop order `2000001`.

Virtual time is separated from monotonic telemetry. When frozen or stepped, swizzled `+[NSDate date]` / `+[NSDate timeIntervalSinceReferenceDate]` reflect virtual time, and `NSTimer` schedules created while frozen register in the virtual timer queue with repeat and `invalidate` cancellation semantics. `SCRY_CAP_SCHEDULE` is marked verified only when virtual clock control is active.

### Dual Zero-TCC Capture
- **`mode="layer"`** renders `CALayer.presentationLayer` via `renderInContext:` into an sRGB `CGBitmapContext` at native `backingScaleFactor`, optionally stepping `speed = 0` and `timeOffset` and restoring prior layer timing afterward. It never calls `cacheDisplayInRect:` or detaches `CARenderer`.
- **`mode="scstream"`** queries `[SCShareableContent getCurrentProcessShareableContentWithCompletionHandler:]`, matches the window by `CGWindowID`, builds a desktop-independent `SCContentFilter`, captures a `SCFrameStatusComplete` BGRA frame via `SCStream`, and converts `SCStreamFrameInfoDisplayTime` Mach ticks to nanoseconds.
- **Empirical offscreen alpha finding (macOS 27.2.1, Apple Silicon, Screen Recording TCC `False`):** Capturing an offscreen window at `(-20000, -20000)` with `alphaValue = 0` produces a valid transparent `SCStream` frame (`0` colored pixels, ~142 ms), whereas temporarily raising `alphaValue = 1` while parked offscreen produces full composited pixels (`64,000` colored pixels on a `200x160 @2x` test layer, ~83 ms) without appearing onscreen. The `scstream` path therefore raises offscreen opacity during capture and restores it immediately unless `preserve_zero_alpha: true` or an explicit `capture_alpha` is passed.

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
  - Because `scry-ipc` has no explicit shutdown-drain ack yet, `quit` allows 30 ms before stopping IPC and terminating `NSApp`; `scryd` should wait for process exit after receiving `{status:"quitting"}`.
  - Add `src/probe/Makefile` and `tests/probe/run_tests.sh --unit` (Tier 1) / `--aqua` (Tier 2) recipes into the root `flake.nix` and `Justfile` during Slice 5 integration.
