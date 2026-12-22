---
name: scry
description: Use when testing, debugging, visually inspecting, or reproducing bugs in native macOS AppKit or SwiftUI applications, menu bar apps, popovers, modals, or async UI state using the scry CLI.
---

# Driving Native macOS UI with `scry`

`scry` drives native macOS `NSWindow` apps (AppKit and SwiftUI `NSHostingView`) through a live stateful daemon (`scryd`). Every command returns a bounded causal receipt (at most 39 lines on stdout) with microsecond timing, semantic deltas, anomaly findings, and a Fidelity Ledger.

## Session Lifecycle and Receipts

1. Open a session against a built binary:
   ```sh
   export SCRY_SESSION=debug
   scry open ./build/MyApp --world ./scry.toml
   ```
   `scry` auto-starts `scryd`, creates an isolated temporary `HOME` and `CFFIXED_USER_HOME`, starts the per-session world proxy, and enforces a default-deny effect sandbox (`--sandbox deny-default|observe`).
2. Inspect and act in a tight loop (`see`, `click`, `type`, `press`, `drag`, `scroll`, `resize`, `modal`, `look`, `why`, `trace`).
3. After editing code, rebuild and replay the current session journal in one command:
   ```sh
   scry reload --build "make -j" --replay
   ```
   If the build fails, the previous target stays running. Use `scry redo` to repeat only the last mutation.
4. Promote a clean session into a version-controlled check with `scry keep <name>`, inspect claim coverage with `scry verdict`, and clean up with `scry close` (or `scry close --all`).

### Exit Codes and Structured Output

- `0`: command succeeded (`ok: true`) with zero `FAIL`-severity findings.
- `1`: daemon refusal (`ok: false`), IPC or startup failure, or any `FAIL`-severity finding.
- `2`: CLI argument or `scry do` script parse error.

Global flags work before or after the subcommand (before `--` for target arguments):

- `--json`: emit one JSON object on stdout with no surrounding prose. Prefer this when parsing fields programmatically.
- `--session NAME`: select a named session (default `default`).
- `--state-dir PATH`: override state directory (default `SCRY_STATE_DIR` or `<worktree>/.run/scry`).
- `--socket PATH`: override the daemon Unix socket path.
- `--verbose`: print untruncated receipt body lines.

Every human receipt has line 1 (`OK|FAIL <summary> · <duration_us>us · action #<id> · gen <gen>`), up to 35 body lines (deltas, `truth!=cache` warnings, findings, command data), and a 3-line Fidelity Ledger footer (`stamp`, `verified=[...]`, `unverified=[...]`).

### Host Readiness and Permissions

Check local host readiness anytime with `scry doctor` (or `scry --json doctor`). `stage=layout` needs zero TCC permissions and never contacts `Scry.app`. `stage=glass --host vm` runs in a disposable macOS VM with its own permissions.

`stage=glass --host local` is owned by the signed `Scry.app`. It holds the Accessibility, Screen Recording, Post Event, and Input Monitoring grants and runs the Glass engine itself, so the CLI never needs those permissions. Use it like this:

1. Use the CLI inside the signed bundle (`/Applications/Scry.app/Contents/MacOS/scry`, or a `/usr/local/bin/scry` link to it). An ad-hoc or Nix-built `scry` is rejected with `HOST_CALLER_UNTRUSTED`, and a stale `scryd` with `DAEMON_SIGNATURE_MISMATCH` (run `scry shutdown`, then retry). `/Applications/Scry.app/Contents/share/scry/verify-install.sh --check-path --check-host` checks the install, the `PATH`, and host readiness in one step.
2. `scry host status` (or `scry --json doctor`) reports `host_service`, the host's `tcc`, display and lock state, `caller.transport_authorized`, and `readiness` with every blocker and its recovery. `scry host start` launches `Scry.app` in the background when it is not running. Doctor never claims capabilities: `fidelity.verified` is always `[]` until a session exercises them.
3. Every local Glass session needs a human-approved, scoped grant. Run `scry open <binary> --stage glass --host local` interactively and approve the card in `Scry.app`, or pre-authorize with `scry --session NAME host authorize --target <binary> --ttl-ms 300000 --token-out-fd 3` and pass the token with `--auth-token-fd 3` (or `SCRY_GLASS_AUTH_TOKEN`). Add `--non-interactive` in automation so a missing grant fails with `HOST_AUTH_REQUIRED` instead of waiting. Never put a token on the command line or in logs.
4. Grants bind the session name, target path, attach mode, and sandbox mode. Another target fails with `HOST_AUTH_SCOPE_MISMATCH`, a second concurrent session with `HOST_LEASE_BUSY`, a revoked grant with `HOST_AUTH_REVOKED`, and `Scry.app` itself with `HOST_TARGET_FORBIDDEN`. `scry reload` in a local Glass session requires a timed grant (`Allow timed` or `scry host authorize`), not a one-shot grant. `scry host grants` lists grants and `scry host revoke <grant-id>|--all` ends them and any session using them.
5. Local Glass installs a listen-only event tap as a human-input safety guard. Any physical mouse, trackpad, or keyboard input during an active session pauses synthetic HID actuation with `HOST_LEASE_PAUSED_HUMAN_INPUT`. After the user approves the consent card in `Scry.app`, remind them to leave the trackpad, mouse, and keyboard idle until HID commands finish.
6. Report every `HOST_*` code and the recovery text verbatim. Never fall back to another stage or host silently, and never claim a capability that `scry verdict` lists as unverified.

## Hybrid Addressing and Race Safety

`scry` supports three targeting forms:

- **Ephemeral `@eN` refs:** bound to `(session, gen, semantic_locator, owning_ivar)` by the initial tree and explicit `scry see` calls. Use `scry see -i` to list enabled visible controls, or `scry see --diff` to show changes since the last `see`.
- **Stable locators:** `id:<accessibility_id>` (for example `id:stop_button`) or full semantic locators (`role=AXButton;id=stop;title=Stop`) survive layout shifts and are emitted automatically into `.scry` checks.
- **Image-bound coordinates:** `--at X,Y` (optionally pinned with `--rev N --scale S`) targets custom-drawn views without accessibility nodes. Coordinates are in points and reject stale revisions or backing-scale changes.

### Why `STALE @eN` Refuses Mis-Clicks

Before dispatching input, `scryd` refreshes the live tree and checks that `@eN` still has the same role, title, identifier, owning ivar, and locator. If a button changed meaning (for example `Stop` flipped to `Start`), `scry` refuses the action before clicking and returns `STALE @e1 · expected Stop, now Start` (`STALE_TARGET`, exit `1`). Run `scry see` to rebind refs after intentional state changes.

### Intentional Race Reproduction (`down` and `up`)

To test whether a target moves or mutates under a held pointer, split the click:

```sh
scry down @e1
scry clock step +250ms
scry up --same-position
```

`down` acknowledges immediately without blocking on `NSEventTrackingRunLoopMode`. `up --same-position` releases at the stored down coordinates without retargeting and records a `TARGET_MOVED_RACE` warning if a different control slid underneath.

## World Proxy and Virtual Clock

`scryd` runs a process-boundary mock and proxy for Unix JSON-line RPC sockets and loopback HTTP endpoints, exported to the target in `SCRY_WORLD_MAP`. Configure endpoints, initial ground truth, and rules in `scry.toml`:

```toml
preset = "default"

[unix]
"/run/app/daemon.sock" = ""

[http]
"http://127.0.0.1:8080" = ""

[ground_truth.service]
status = "running"
healthy = true

[[rules]]
target = "status"
delay_ms = 50
```

Pass an empty string `""` for a pure mock endpoint, or a socket path / loopback URL to proxy upstream.

### World Verbs

- `scry world preset <name>`: load a built-in preset (`default`, `empty`, `degraded`, `offline`, `slow`) or a JSON/TOML preset file.
- `scry world show` / `scry world reset`: inspect or reset world state, rules, holds, and clock.
- `scry world set <path>=<val>`: mutate ground truth at a dot or slash path (for example `service.status=degraded`).
- `scry world patch <endpoint> '<json>'`: apply an RFC 7396 merge patch to an endpoint override.
- `scry world rule <target> [--delay MS] [--error '<json>'] [--drop] [--once]`: inject latency, structured errors, or connection drops on matching methods, HTTP paths, or `*`.
- `scry world hold <target> [--as ID]` and `scry world release <ID>`: park future matching requests at a named barrier without blocking other connections, then release them in any order (`release *` frees all).
- `scry world record <socket> --read-only --out <preset.json>`: passively record frames from a live Unix daemon without sending mutating bytes.

### Virtual Clock and Staleness Detection

- `scry clock freeze` / `scry clock resume`: pause or resume virtual time across the world proxy and attached probe (`NSDate` and tracked `NSTimer` schedules).
- `scry clock step +50ms`: advance virtual time and flush all due timers and delayed world replies before returning.
- `scry clock fire-next-timer`: jump directly to the earliest armed timer or delayed reply.

`scry` tracks backend `ground_truth` separately from `cached_observations` (what the target last read or reported). Whenever they diverge, receipts emit `WARN world truth!=cache: <key> truth=... cache=...` and populate `data.stale_diffs`, exposing stale UI states deterministically.

## Visual and Causal Debugging

- `scry look [@REF] [--annotate] [--raw] [--out PATH]`: capture a native-resolution PNG out of band and return its path, dimensions, backing scale, and `image_rev`. Open the returned PNG directly when inspecting pixels.
- `scry film [ACTION_ID|last] [--stage layout|glass] [--world "..."]`: capture and run-length encode native checkpoints for an action.
- `scry film --live [--duration-ms MS]`: in a Glass session, capture a fresh live ScreenCaptureKit burst instead of replaying recorded action frames. The receipt reports `live_capture`, the frames with `display_time_ns`, the manifest, dropped frames, and whether 120 Hz was measured.
- `scry zoom @REF --scale 4 --grid` (or `--scale 8`): integer-replicated loupe with pixel grid for inspecting clipping, alignment, and subpixel blur.
- `scry diff <imgA> <imgB>`: pixel and perceptual (`local_ssim`, `oklab_delta_e`, `flash_score`) diff between two captures.
- `scry matrix --axes appearance,contrast,scale,motion,rtl [--presets p1,p2]`: capture across appearance, accessibility, and locale variants.
- `scry measure @REF [@REF2]`: measure element geometry or point distance (`dx`, `dy`, `dist`) between two controls.
- `scry why [ACTION_ID|last]`: show the causal chain for an action (defaults to the last mutation, not the last read).
- `scry trace [ACTION_ID|last] [--filter ipc,layout,ca,stalls,world]`: inspect microsecond event traces filtered by subsystem.
- `scry sweep [--axes visual,strings,interactions,races,keyboard,scroll,resize,leaks,energy,sanitizers] [--budget 30s]`: run automated defect sweeps within a time budget.
- `scry hunt <finding-id> --vary <axes>`: replay up to a finding while varying schedules, delays, clock steps, resize widths, scroll momentum, keyboard activation, or drag cancellation.
- `scry repro <finding-id>`: replay the session journal up to the failing action to confirm reproducibility.

Use `scry do - <<'EOF'` (or `scry do <file> [--continue-on-error]`) to run a multi-step script in one IPC round trip.

## Promoting Sessions to Regression Checks

When a live session proves a behavior or reproduces a fixed bug, save it as a `.scry` check:

```sh
scry keep stop-button-flow --out tests/stop-button-flow.scry
```

`scry keep` (alias `promote`) strips pure reads, exports the pre-mutation `initial_world`, preserves ordered `world.*` and `clock.*` steps, rewrites `@eN` refs (including `drag --to` and expected deltas) into stable semantic locators, and writes sorted JSON atomically.

Replay one or more checks through the same daemon interpreter:

```sh
scry verify tests/stop-button-flow.scry
scry verify tests/stop-button-flow.scry --stage glass
```

`verify` launches a fresh target and world per check, refuses missing or ambiguous locators, and compares deltas and finding codes. Any behavioral mismatch across stages emits `STAGE_DIVERGENCE`.

## Fidelity Ledger and `scry verdict`

Every receipt stamps its execution path and lists observed capabilities:

```text
[stage=layout | input=in-process | capture=layer | time=virtual | host=local]
verified=[geometry,semantics,ca_commits,schedule,layer_pixels]
unverified=[composited_glass,live_backdrop,hid_routing,real_popover,statusbar,promotion_120hz,modals]
```

Always run `scry verdict` before reporting pass or coverage claims. A capability is marked `VERIFIED` only when both advertised by the backend and observed during the session.

| Stage | Execution Path | Verified Capabilities | Explicit Gaps |
| --- | --- | --- | --- |
| `stage=layout` | Local host, zero TCC, offscreen `(-20000,-20000)` window, in-process `NSEvent`, `layer` or self-PID `scstream` capture, virtual clock | `geometry`, `semantics`, `ca_commits`, `schedule`, `layer_pixels`, `modals` | `composited_glass`, `live_backdrop`, `hid_routing`, `real_popover`, `statusbar`, `promotion_120hz` |
| `stage=glass` | Disposable macOS VM (`--host vm`, default) or leased host (`--host local`), `CGEventPost` HID input, 60/120 Hz `SCStream` display scanout, live WindowServer compositing | All 12 capabilities when exercised and observed | Any capability not exercised in the session (for example `promotion_120hz` on a 60 Hz display) |

Escalate from `stage=layout` to `stage=glass` (`scry stage glass --host vm`, `scry stage glass --host local`, or `scry verify tests/<name>.scry --stage glass [--host local]`) whenever a change touches behind-window vibrancy or Liquid Glass, active window accent chrome, `NSStatusBar` crowding, `NSPopover` window attachment and animations, physical HID focus routing, or continuous 60/120 Hz scanout. Never claim an `UNVERIFIED` capability passed; report the gap from `scry verdict` verbatim.

## Recipes

### 1. Inner-Loop UI Bug Fix

```sh
scry open ./build/MyApp --world ./scry.toml
scry see -i
scry click @e2 --film
scry why
scry trace --filter ipc,layout,ca,stalls
scry look --annotate --out /tmp/before.png
```

After editing the source code to fix the defect, rebuild and replay the journal in place:

```sh
scry reload --build "make -j" --replay
scry look --annotate --out /tmp/after.png
scry diff /tmp/before.png /tmp/after.png
scry keep fix-button-state --out tests/fix-button-state.scry
scry verdict
scry close
```

### 2. Async Out-of-Order Race (`world hold` and `release`)

Hold an older request while a newer request completes, then release the stale reply last to verify the UI does not overwrite newer state:

```sh
scry open ./build/MyApp --world ./scry.toml
scry see -i
scry world hold status --as req1
scry click @e1
scry world set service.status=stopped
scry click @e2
scry world release req1
scry see --diff
scry why
scry close
```

Inspect the receipt for `WARN world truth!=cache` and `STATE_REVERSAL` findings.

### 3. Modal and Timer Race (`down`, `click`, `clock step`, `modal`, `up --same-position`)

Freeze virtual time, press down on a control, trigger a modal or advance a timer that opens one (`click` returns `modal_pending` when `runModal` starts), dismiss or click a modal button inside `NSModalPanelRunLoopMode`, and release at the original pointer position:

```sh
scry open ./build/MyApp --world ./scry.toml
scry clock freeze
scry see -i
scry down @e1
scry click @e2
scry clock step +500ms
scry see --diff
scry modal dismiss
scry up --same-position
scry why
scry close
```

Check for `MODAL_DEADLOCK`, `TARGET_MOVED_RACE`, or `STALE_TARGET` findings.

### 4. Menu Bar and `NSPopover` Testing

Darwin limits Unix domain socket `sun_path` to 104 bytes. In deep worktrees, set a short `SCRY_STATE_DIR` (or `--state-dir /tmp/scry-mb`) so daemon, probe, and world sockets stay well under 104 bytes:

```sh
export SCRY_STATE_DIR=/tmp/scry-mb
export SCRY_SESSION=menubar
scry open ./build/MenuBarApp --world ./scry.toml
scry see -i
scry click id:toggle_service
scry world set service.status=degraded
scry clock step +1s
scry see --diff
scry look --out /tmp/popover-layout.png
scry keep menubar-degraded --out tests/menubar-degraded.scry
scry verdict
scry close
```

Use `stage=layout` for fast iteration on popover controls, world state transitions, and layout geometry. When `scry verdict` reports `statusbar`, `real_popover`, `composited_glass`, or `live_backdrop` as `UNVERIFIED`, replay the promoted check in glass mode before claiming visual or status-bar sign-off:

```sh
scry verify tests/menubar-degraded.scry --stage glass
```
