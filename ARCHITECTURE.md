# scry Architecture Specification

This document is the locked-in, compaction-proof technical specification for `scry`. All implementation slices build against the contracts, verified platform facts, and boundaries recorded here.

## 1. Mission and Highest Seam

`scry` targets the **`NSWindow` / native macOS UI seam**: any AppKit or SwiftUI (`NSHostingView`) surface including menu bar status items, popovers, floating panels, sheets, resizable windows, split views, scroll views, virtualized tables, text editors, and multi-window applications.

`scry` is designed first for **AI coding and multimodal agents as primary operators**, and equally well for human engineers:
- **Live stateful session is the canonical model.** Batch regression runs replay promoted session journals through the exact same interpreter.
- **Every action returns a bounded causal receipt (< 40 lines on stdout)** with critical-path microsecond timing, semantic deltas, always-on anomaly findings with source locations, and an explicit Fidelity Ledger.
- **Text states measured claims; images provide native-pixel evidence.** Evidence sheets are never downsampled; temporal captures are deduplicated and run-length encoded (`x14`).
- **Fidelity over zero-TCC dogmatism.** `stage=layout` runs fast on the host with zero TCC permissions for inner-loop iteration; `stage=glass` runs full-fidelity `CGEventPost` + 60/120 Hz `ScreenCaptureKit` + `AXUIElement` + attached in-process probe inside a disposable first-party macOS VM (`Virtualization.framework` + `vsock`) or an authorized leased host, with zero reliance on third-party automation tools.

## 2. Verified Platform Facts (Apple Silicon, macOS 27.2.1, SDK 15)

The following behaviors were empirically probed on Apple Silicon macOS 27.2.1 with all four host TCC preflights `False` (Accessibility, Screen Recording, PostEvent, ListenEvent) and with the display asleep and session locked:

1. **Offscreen-ordered event delivery:** Unordered or hidden windows drop posted `NSEvent`s. An ordered-in window positioned offscreen at `(-20000, -20000)` with `alphaValue = 0` delivers synthesized `NSEvent`s to `NSButton` in ~0.97 ms, preserving `NSCell` drag-out cancellation and disabled-control rejection without stealing host focus.
2. **Mixed tracking loops:** `NSButton` tracks synchronously inside `NSEventTrackingRunLoopMode`; `NSSegmentedControl` tracks asynchronously (`mouseDown:` returns before `mouseUp` pumps). `NSAlert runModal` runs `NSModalPanelRunLoopMode`. Default-mode timers freeze inside modal loops, while `kCFRunLoopCommonModes` sources and main-queue blocks continue running. Therefore, the probe control channel MUST run on a dedicated background thread and schedule main-thread steps across `kCFRunLoopCommonModes`, `NSEventTrackingRunLoopMode`, and `NSModalPanelRunLoopMode`.
3. **Accessibility tree traps:** `NSButton` reports `AXUnknown` while its `NSButtonCell` child reports `AXButton`; `accessibilityIdentifier` assigned on the button does not propagate to the cell; `accessibilityPerformPress` can return `NO` even when it triggers the action. Always traverse cell children and judge outcomes strictly by observed state/trace effects, never API return booleans.
4. **SwiftUI lazy accessibility:** `NSHostingView` exposes only 1 accessibility node until the process executes one self-directed `AXUIElementCopyAttributeValue` query on its own PID (succeeds untrusted), after which all child accessibility nodes materialize. Casting SwiftUI `AccessibilityNode` to `NSAccessibility` in Swift crashes; Objective-C dynamic messaging works cleanly.
5. **CoreAnimation commit and virtual animation time:** CoreAnimation's commit observer runs at run-loop order `2000000`; registering an observer at order `2000001` observes post-commit state. Setting `speed = 0` and stepping `timeOffset` on a hosted root `CALayer` yields exact deterministic presentation values captured by `presentationLayer renderInContext:`.
6. **Capture realities:**
   - `cacheDisplayInRect:` misses raw `CALayer` sublayers, misses active animations, and renders raw macOS 27 Liquid Glass shader data on `NSPopover` chrome.
   - `CARenderer` detaches window-hosted layers and must not be used as the primary live-window renderer.
   - `SCShareableContent` restricted to the current process finds the process's own offscreen-ordered window, and a desktop-independent `SCStream` captures real composited mid-animation pixels with Screen Recording preflight `False` (~65 to 90 ms per restart cycle; useful for selected checkpoints).
   - Behind-window vibrancy (`NSVisualEffectBlendingModeBehindWindow` / Liquid Glass), active accent chrome, live `NSStatusBar` crowding, animated `NSPopover` transitions, and continuous 60/120 Hz scanout require `stage=glass`.
7. **Binary injection & home isolation:** `DYLD_INSERT_LIBRARIES` injects cleanly into unmodified ad-hoc signed Nix binaries with no hardened runtime. `NSHomeDirectory()` honors `CFFIXED_USER_HOME` (not `HOME`).
8. **Virtualization API:** macOS guests use `VZVirtualMachineConfiguration` + `VZMacPlatformConfiguration` + `VZMacOSBootLoader` + `VZMacGraphicsDeviceConfiguration` (there is no `VZMacOSConfiguration` class). Apple Silicon hosts allow at most 2 concurrent macOS VMs.
9. **Pure Nix checks:** Hosts with `sandbox = false` can accidentally reach WindowServer during `nix flake check`; Tier 1 tests MUST execute pure C11/CPU logic with zero `NSApplication` / WindowServer calls.

## 3. Core Architecture

```text
Agent (CLI / optional thin 3-tool MCP)
   │
   ▼
scry (stateless CLI, terse receipts, --json)
   │  private NDJSON IPC (scry-ipc v1, Unix socket)
   ▼
scryd (worktree-scoped stateful daemon)
   ├── Session Manager (PIDs, temp HOME, TTL leases, journal, crash capture)
   ├── World Proxy (AF_UNIX / HTTP mock & proxy, rules, barriers, ground truth vs cache, clock)
   ├── Causal Store (bounded ring buffer, indexed causal graph, action-scoped windows)
   ├── DSP & Oracle Engine (Accelerate vImage/vDSP, geometry, temporal, contrast, leaks, ddmin)
   ├── Evidence Composer (RLE filmstrips, 4x/8x loupes, 3-up diffs, matrix sheets)
   └── Execution Backends (one verb contract, explicit Fidelity Ledger)
        ├── stage=layout : libscry_probe.dylib (DYLD_INSERT_LIBRARIES or static link)
        └── stage=glass  : scry-glassd (CGEventPost + 60/120Hz SCStream + AX + attached probe)
             ├── VM backend (default): scry-vmd (Virtualization.framework + APFS clone + vsock)
             └── Local host backend (opt-in): signed Scry.app embeds the Glass engine (section 7)
```

### 3.1 Four Frozen Seams

1. **Probe (`libscry_probe.dylib` / `libscry_probe.a`, C11 ABI in `include/scry/contracts.h`):**
   - Works via `DYLD_INSERT_LIBRARIES` on unmodified ad-hoc binaries AND via direct linking for Hardened Runtime or SwiftUI host wrappers.
   - Default-deny effect sandbox: interposes `connect()` for mapped Unix sockets, `NSWorkspace` launches, `NSTask`, `launchctl`, `NSPasteboard`, and clock reads. Unmatched external effects are refused and recorded as `DENIED_EFFECT` in the receipt.
   - Records microsecond `mach_continuous_time` events across `kCFRunLoopCommonModes`, `NSEventTrackingRunLoopMode`, `NSModalPanelRunLoopMode`, `sendEvent:`, `hitTest:`, `sendAction:to:`, `layoutSubtreeIfNeeded`, CA commit (`2000001`), modal entry/exit, main-thread stall sampling (> 8 ms), `TASK_POWER_INFO` wakeups, `NSLayoutConstraint` errors, `hasAmbiguousLayout`, scalar ivar diffs, and weak-ref object lifetimes.
2. **World (`src/world/`):**
   - Process-boundary programmable mock/proxy for Unix JSON-line RPC sockets and loopback HTTP.
   - Supports presets, live JSON patches, per-method rules (`delay`, `error`, `drop`, `once`), explicit synchronization barriers (`hold` / `release`), virtual clock (`freeze`, `step`, `fire-next-timer`), read-only `world record` from a live daemon, and explicit separation of **ground truth** vs. **cached observations**.
3. **Addressing and Journal (`src/daemon/`):**
   - Hybrid addressing: ephemeral `@eN` aliases bound to `(session, gen, semantic_locator, owning_ivar)` plus `--at x,y` (bound to image revision and backing scale) for custom-drawn views.
   - Refuses silent mis-clicks when an element changes meaning (`STALE @e1 · expected Stop, now Start`), while exposing explicit `down` / `up --same-position` for deliberate race reproduction.
   - Every live session records a replayable verb journal. `scry keep <name>` / `scry promote` strips pure reads, rewrites `@eN` refs to stable semantic locators, freezes world rules and assertions, and emits a version-controlled `.scry` check.
4. **Stage and Fidelity Contract:**
   - Every receipt stamps `[stage=layout|glass | input=in-process|hid | capture=layer|scstream|display@60|display@120 | time=virtual|wall | host=local|vm]` plus `verified=[...]` and `unverified=[...]`.
   - `scry verdict` prints the authoritative claim-to-evidence table so agents cannot overclaim.
   - Escalating `stage=layout` to `stage=glass` replays the session journal identically and flags any cross-stage behavioral divergence as a finding.

## 4. Agent CLI Grammar (`scry`)

```text
Session & Lifecycle:
  scry open <binary> [--stage layout|glass] [--host vm|local] [--world scry.toml] [--session NAME]
  scry reload [--build "<cmd>"] [--replay]
  scry redo
  scry stage layout|glass [--host vm|local]
  scry status
  scry close [--all]
  scry doctor
  scry host status | start [--app PATH] | authorize --target BIN (--print-token | --token-out-fd N)
  scry host grants | revoke (<grant-id> | --all)

Perceive & Evidence:
  scry see [@REF] [-i] [--diff]
  scry look [@REF] [--annotate] [--raw] [--out PATH]
  scry film [ACTION_ID|last] [--stage layout|glass] [--world "..."] | scry film --live [--duration-ms MS]
  scry zoom @REF [--scale 4|8] [--grid]
  scry diff <imgA> <imgB>
  scry matrix --axes appearance,contrast,scale,motion,rtl [--presets ...]
  scry measure @REF [@REF2]
  scry why [ACTION_ID|last]
  scry trace [ACTION_ID|last] [--filter ipc,layout,ca,stalls,world]

Act (every command returns bounded causal receipt + semantic diff + anomalies + fidelity):
  scry click @REF [--at X,Y] [--modifiers opt,cmd,shift] [--film]
  scry down @REF | scry up [--same-position]
  scry hover @REF [--until tooltip] [--hold MS]
  scry press [@REF] KEY
  scry type [@REF] TEXT [--ime]
  scry drag @REF --to @REF|--by DX,DY [--cancel]
  scry scroll @REF --dy N [--momentum]
  scry resize --width W --height H [--sweep]
  scry modal accept|dismiss|click @mN
  scry do - <<'EOF'

World & Clock:
  scry world preset <name> | show | reset
  scry world set <path>=<val> | patch <endpoint> '<json>'
  scry world rule <target> [--delay MS] [--error '<json>'] [--drop] [--once]
  scry world hold <target> [--as ID] | release <ID>
  scry world record <socket> --read-only --out <preset.json>
  scry clock freeze | resume | step +DURATION | fire-next-timer

Autonomous Hunting & Regression:
  scry sweep [--axes visual,strings,interactions,races,keyboard,scroll,resize,leaks,energy,sanitizers] [--budget 30s]
  scry hunt <finding-id> --vary <axes>
  scry repro <finding-id>
  scry keep <name> [--out tests/<name>.scry]
  scry verify <tests/*.scry> [--stage layout|glass]
  scry verdict
```

## 5. Signal-Processing and Always-On Glitch Oracles

All image/signal checks run in C11 using Apple's `Accelerate` (`vImage`, `vDSP`) and `CoreGraphics`/`ImageIO`:

### Temporal and Motion
1. **3-Frame Flash / Impulse Detector:** $\min(\|F_t - F_{t-1}\|, \|F_t - F_{t+1}\|)$ per tile to expose single-frame blanks, strobes, and snap-backs (`A -> B -> A`).
2. **2D FFT Phase Correlation:** subpixel optical flow $(\Delta x_t, \Delta y_t)$ directly from pixels across consecutive frames (catches 1 px jitter, layout jumps, scroll stutter).
3. **Velocity, Acceleration, Jerk ($v_t, a_t, j_t$):** finite differences on presentation trajectories vs. `displayTime` (catches sign reversals, animation teleports, dropped vsyncs $> 1.5\times$ period).
4. **Frame-Change Energy $E(t)$ + RLE Deduplication:** semantic quiescence without sleeps, click-to-first-pixel latency, uncommanded redraw churn, and compact RLE filmstrips (`f2 x 18`).
5. **Separate Application vs. Presentation Timelines:** explicitly report application-state transient duration alongside WindowServer capture gap; never claim optical proof across a capture gap.

### Spatial, Perceptual, and Design Craft
6. **1D Edge Spread Function (ESF) Sharpness:** detects blurry half-pixel hairlines (`0.5 pt` at 1x), subpixel-misaligned edges, and wrong `rasterizationScale`.
7. **Morphological Ink Segmentation & Projection Profiles:** detects clipped ascenders/descenders, optical off-center icon/text placement inside bezels, and unlabeled visible ink (missing AX elements).
8. **OKLab $\Delta E$ and Local SSIM:** perceptual visual diffing robust to harmless font-smoothing variance.
9. **Eroded-Core WCAG 2.1 / APCA Contrast:** 1 px foreground erosion discards antialiased fringe pixels before measuring contrast against local background rings (including over composited Liquid Glass).
10. **Color-Vision Deficiency Simulation & Differentiate Without Color:** 3x3 LMS simulation (Deuteranopia, Protanopia, Tritanopia) plus macOS `Differentiate Without Color` and `Reduce Motion` toggles and VoiceOver utterance strings.
11. **Design-Craft Lint:** alignment-rail near-miss detection (e.g., sibling left edges at `12, 13, 14 pt`), spacing-grid rhythm checks, type-scale/corner-radius count, and 5-point (center + 4 corners) hit-target boundary probing + destructive-action proximity warnings.

### Behavioral, Concurrency, Full `NSWindow`, and Resource
12. **Live Schedule Exploration & `ddmin` Shrinking:** enumerates input/reply/timer orderings on the real process and delta-debugs any failure down to its minimal witness.
13. **Path Independence & Differential Actuation:** reaching state `S` by any path matches a fresh render of `S`; pointer, AX press, and keyboard converge on identical state.
14. **Full `NSWindow` Interactions:** continuous resize & split-view sweeps, scroll/cell-reuse consistency, IME marked-text composition (`setMarkedText:`), Undo/Redo round-trip symmetry, multi-window focus & sheet responder restoration, drag-and-drop + Escape cancel, out-of-order async replies, pseudolocalization/RTL, and cold-restart persistence.
15. **Energy, Leaks, and Sanitizers:** `TASK_POWER_INFO` idle wakeups and 0-commit-when-closed checks, Theil-Sen robust slope + Mann-Kendall trend test over repeated cycles (`NSView`, `CALayer`, `phys_footprint`, FDs, main-thread $p_{95}$), `hasAmbiguousLayout` + unsatisfiable constraint hooks, sleep/wake + DPI hot-plug notifications, and optional `libMainThreadChecker.dylib` + `NSZombieEnabled` sweep mode.

## 6. Repository Layout and Frozen Slice Ownership

```text
scry/
  ARCHITECTURE.md            # Locked-in spec (this file)
  README.md, AGENTS.md, LICENSE, CONTRIBUTING.md, CHANGELOG.md, SECURITY.md
  flake.nix, Justfile
  checks/no-comments/        # Enforced zero-comment check
  include/scry/
    contracts.h              # Frozen shared C11 types, constants, status/defect codes
  src/
    core/                    # Slice 1: causal graph, Accelerate DSP, oracles, evidence composer
    probe/                   # Slice 2: libscry_probe.dylib, event/modal driver, sandbox, capture
    world/                   # Slice 3: declarative socket/HTTP world proxy & clock
    daemon/                  # Slice 3: scryd session manager, journal, ring buffer
    cli/                     # Slice 3: scry CLI, receipt formatter, promote/verdict
    glass/                   # Slice 6: scry-glassd (CGEventPost, SCStream, AX, host lease)
    vm/                      # Slice 6: scry-vmd (Virtualization.framework macOS VM + vsock)
  tests/
    core/                    # Slice 1: pure Tier 1 unit tests (zero WindowServer)
    probe/                   # Slice 2: Aqua-session probe tests
    cli/                     # Slice 3: daemon/world/CLI/receipt tests
    calibration/             # Slice 4: seeded-defect calibration benchmark (100% catch, 0% FP)
    integration/             # Slice 5: end-to-end proofs including russet-menubar
  examples/
    seeded-app/              # Slice 4: AppKit + SwiftUI seeded-defect reference app
  skills/
    scry/SKILL.md            # Slice 5: shipped agent skill
```

### Parallel Execution Waves (Meta Full-Suite Plan)

- **Wave 1 (4 parallel top-level `full-suite` worktree threads, disjoint ownership):**
  - **Slice 1 (`slice/core-dsp`):** `src/core/`, `tests/core/`
  - **Slice 2 (`slice/probe`):** `src/probe/`, `tests/probe/`
  - **Slice 3 (`slice/daemon-cli`):** `src/world/`, `src/daemon/`, `src/cli/`, `tests/cli/`
  - **Slice 4 (`slice/calibration`):** `examples/seeded-app/`, `tests/calibration/`
- **Wave 2 (after Wave 1 integrates cleanly onto `main`):**
  - **Slice 5 (`slice/integration-e2e`):** Unified `flake.nix`, `Justfile`, pinned GitHub Actions CI, `tests/integration/`, `skills/scry/SKILL.md`, full seeded-defect calibration pass (100% catch, 0% FP), and live proof catching real defects on `russet-menubar`.
  - **Slice 6 (`slice/glass-driver`):** `src/glass/`, `src/vm/` — full-fidelity `stage=glass` WindowServer driver (`CGEventPost`, 60/120 Hz `ScreenCaptureKit`, `AXUIElement`, grey-box probe bridge) and first-party `Virtualization.framework` macOS VM runner + optional leased host mode.

## 7. Local Glass Permission Ownership (`Scry.app`)

`stage=glass --host local` posts HID events, reads Accessibility trees, captures with ScreenCaptureKit, and runs a listen-only event tap on the operator's own desktop. macOS grants those permissions to one responsible process, so exactly one process owns them: the signed, LaunchServices-launched `Scry.app` (`io.griset.scry`, executable `Contents/MacOS/ScryApp`). No helper is assumed to inherit its grants.

### 7.1 Components

| Component | Role |
| --- | --- |
| `Scry.app` (`apps/ScryApp/`) | Embeds `libscry_glass_engine.a` and runs `GlassHostService` on `glass-host.sock` under `$HOME/Library/Application Support/Scry` (or a short user-private fallback under `_CS_DARWIN_USER_TEMP_DIR`). It owns the ownership lock, the per-session probe socket, the event tap, the host lease, and the in-memory grant store. Its window and menu bar item show permissions, availability, consent requests, active grants, and the active session. |
| `libscry_glass_core.a` | Pure C11: TCC flag math, fidelity ledger, lease state machine, host protocol framing, forbidden-target and grant-scope helpers, readiness classification. No Apple frameworks (`verify-core-pure`). |
| `libscry_auth.a` | Peer identity: `LOCAL_PEERCRED`, `LOCAL_PEERPID`, `LOCAL_PEERTOKEN`, `proc_pidpath_audittoken`, and `SecCode` requirement checks. Security, CoreFoundation, and libbsm only (`verify-auth-pure`). |
| `libscry_glass_engine.a` | Objective-C engine with an opaque `ScryGlassEngine` instance, cancellable waits, the embedded operation allowlist, AX timeouts per element, and bounded teardown. Shared by `Scry.app` and `scry-glassd`. |
| `scry`, `scryd` | Link the host protocol and peer-auth objects. Shipped builds contain no mock-auth bypass; mock hosts exist only in `tests/cli` test builds compiled with `SCRY_TEST_BUILD`. |
| `scry-glassd` | Thin wrapper over the engine for `--mode vm-guest`, standalone `--doctor`, and IPC tests. It never serves local host sessions. |

Frozen headers: `include/scry/glass_host.h` (protocol version, `SCRY_APP_VERSION`, environment names, error codes, peer identity API) and `include/scry/glass_engine.h` (engine lifecycle). The wire schema is single-line NDJSON with the ops `host.status`, `auth.request`, `auth.list`, `auth.revoke`, `session.open`, `session.attach_target`, and `session.begin_reload`.

### 7.2 Mutual authentication

Every hop authenticates the peer from the kernel, never from a claimed identity:

- **`scry` to `scryd`.** Before forwarding a token or any Glass command, `scry` inspects the daemon with `LOCAL_PEERTOKEN`: same effective UID, same audit session, valid signature, and the canonical path of its own sibling `scryd`. A Team-signed `scry` also requires `identifier "<id>.scryd"` with its own Team ID and `anchor apple generic`, and fails with `DAEMON_SIGNATURE_MISMATCH` against a stale daemon. A Team-signed `scryd` requires `identifier "<id>.scry"` from the same team for every outer or nested command that selects or touches local Glass, and rejects other callers with `HOST_CALLER_UNTRUSTED`.
- **`scry` or `scryd` to `Scry.app`.** Both sides check the same UID and audit session. Clients require the host's signing identifier to be the bundle id, its executable path to equal the selected installation's `Contents/MacOS/ScryApp`, a matching protocol and app version, and, when the client is Team-signed, the same Team ID. A Team-signed host answers `host.status` for any same-session peer and reports `caller.transport_authorized` truthfully, accepts `auth.*` only from `<id>.scry` or `<id>.scryd` of its own team, and accepts `session.open` only from `<id>.scryd`. An ad-hoc host serves diagnostics only.

### 7.3 Scoped grants

Grants live only in `Scry.app` memory and vanish when it quits. Each grant has a random id, stores the SHA-256 of a 32-byte random token (compared in constant time), and binds the requester identity, the authorized daemon identity, the session name, the canonical target path, the attach mode, the sandbox mode, and an expiry. The target process is bound by PID and start time at attach. `once` grants cover one process; `timed` grants allow reuse and `scry reload` within the TTL. A missing, expired, revoked, or wrong-scope token fails closed (`HOST_AUTH_REQUIRED`, `HOST_AUTH_EXPIRED`, `HOST_AUTH_REVOKED`, `HOST_AUTH_SCOPE_MISMATCH`) and never triggers a broader prompt. Tokens travel only through `--auth-token-fd`, `--token-out-fd`, or `SCRY_GLASS_AUTH_TOKEN`, which `scry` unsets before spawning `scryd`; `scryd` strips them from options, journals, receipts, and target environments. The engine refuses `Scry.app` itself and other forbidden targets with `HOST_TARGET_FORBIDDEN`.

### 7.4 Unified readiness

`Scry.app`'s window, `ScryApp --doctor`, `scry doctor`, `scry host status`, and `scryd` session startup all read the same engine readiness query and the shared C classifier. Readiness has three dimensions that are never merged:

1. **Permissions** (`tcc`): live preflights inside the executing `Scry.app` process, with attribution (`pid`, executable path, launch context, signing).
2. **Availability**: installation and version match, caller authorization, display online, active, and awake, console session (`screen_locked` is `locked`, `unlocked`, or `unknown` with `lock_state_verified`), tap state, and lease state.
3. **Demonstrated capabilities** (`fidelity.verified`): always `[]` from doctor, status, and onboarding. A capability becomes verified only after it is exercised on a target in an authorized session.

`SCRY_DOCTOR_NO_FRAMEWORKS=1` keeps doctor deterministic for Tier 1 tests (no host contact, TCC reported as `skipped`). `SCRY_APP_BUNDLE` selects an installation and `SCRY_DISABLE_DEFAULT_APP_DISCOVERY=1` disables the `/Applications` default.

### 7.5 Session lifecycle

`scryd` sends `session.open` before it stops any existing layout session or launches a target, so a refusal leaves the previous session intact. After `session.ready`, `scryd` launches the target and sends `session.attach_target`; `Scry.app` verifies the live PID, start time, canonical path, and, for grey-box sessions, the probe hello (`offscreen=false`, sandbox mode, `posix_interpose`). Failure kills only the new target and releases the lease. Revocation, `[Stop Session]`, expiry, sleep, screen lock, user switch, and quit cancel the engine through a wake pipe, emit `host_terminated`, and release the lease within about one second. An EOF without `host_terminated` is `HOST_DISCONNECTED`, never `TARGET_CRASH`. `scry film --live` forces a live ScreenCaptureKit burst instead of replaying recorded action frames.

### 7.6 Independence of other stages

`stage=layout` needs no TCC permission and never contacts `Scry.app`. `stage=glass --host vm` stays on `scry-vmd` and `scry-glassd --mode vm-guest` inside the guest, with its own permissions. Neither depends on the local host service.

### 7.7 Installation and verification

TCC keys grants to the app's designated requirement, so they persist across upgrades only when every release is signed by the same Team ID with the same bundle id. Ad-hoc builds change their `cdhash` on every rebuild and lose their grants. `packaging/macos/package.sh` rejects version mismatches between `SCRY_VERSION` and the binaries, signs each component with its own identifier, and runs the bundled `Contents/share/scry/verify-install.sh`. After installation, `verify-install.sh --check-path --check-host` proves the signing authority per component, the `PATH` resolution of `scry` to the bundle CLI, and the structured host readiness. `tests/glass/run_local_proof.sh` is the opt-in end-to-end proof: a read-only mismatch phase, and a live phase gated on `--allow-live-host-proof` that drives only a disposable Scry-owned AppKit fixture. Pure Tier 1 checks (`just test`, `nix flake check`) never contact WindowServer, TCC, or `Scry.app`.
