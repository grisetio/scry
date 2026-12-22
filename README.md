# scry

`scry` is an instrumented macOS native UI environment for agents and engineers. It fuses in-process AppKit and SwiftUI (`NSHostingView`) causality with real 60/120 Hz WindowServer pixel capture, digital signal-processing glitch oracles, deterministic world and clock control, and a live stateful CLI that promotes exploratory sessions into permanent regression tests.

## Why scry

Existing macOS UI tools split the problem into incompatible halves:
- External desktop drivers (`XCUITest`, Accessibility/screenshot tools) operate black-box over wall-clock time, cannot see internal commits or main-thread stalls, and lack deterministic backend/schedule control.
- In-process snapshot or introspection libraries (`ViewInspector`, `swift-snapshot-testing`, iOS-only `Hammer`) miss real WindowServer compositing, Liquid Glass vibrancy, modal tracking loops, and temporal transitions.

`scry` combines both into one grey-box causal environment across the full `NSWindow` seam (menu bars, popovers, panels, sheets, resizable desktop windows, tables, editors, AppKit, and SwiftUI):

- **Stateful live sessions (`scryd` + `scry`):** open an app once, inspect semantic refs (`@e1`), act (`click`, `hover`, `type`, `drag`, `scroll`, `resize`), receive a compact causal receipt in stdout, edit code, run `scry redo` to rebuild and replay to the exact same state, and freeze working flows into permanent tests via `scry keep`.
- **Millisecond causality without log grepping:** every action returns its critical path (`input -> action -> IPC/world -> layout -> CoreAnimation commit -> presentation`) alongside triggered anomalies, ivar diffs, and symbolicated `file:line` origins.
- **Always-on DSP and design-craft oracles (`Accelerate`):** 3-frame flash/flicker detection, 2D FFT subpixel optical flow, velocity/acceleration/jerk animation analysis, 1D Edge Spread Function blur checks, eroded-core WCAG/APCA contrast over composited glass, color-vision deficiency simulation, alignment-rail and spacing-rhythm lint, `TASK_POWER_INFO` idle-wakeup checks, Theil-Sen leak detection, and `ddmin` schedule shrinking.
- **Default-deny effect sandbox and declarative world control:** intercepts Unix sockets, app launches, subprocesses, `launchctl`, pasteboard, and clocks so testing a live workstation utility never mutates the host machine.
- **Explicit Fidelity Ledger:** seamlessly escalate any session from fast offscreen `stage=layout` to full-fidelity `stage=glass` (inside a disposable first-party `Virtualization.framework` macOS VM or an authorized leased host) with tool-authored `scry verdict` reporting what was verified and what was not.

## Quick start

```sh
just check
just no-comments
just fmt
```

See [ARCHITECTURE.md](ARCHITECTURE.md) for the complete system specification, verified macOS platform findings, frozen contracts, and implementation slice plan.

## Local Glass on your own desktop

`stage=glass --host local` runs inside the signed `Scry.app`, which owns the macOS permissions and asks before each session. Install a Team-signed `Scry.app` (see [packaging/macos/README.md](packaging/macos/README.md)), open it once to grant permissions, and drive it with the bundle CLI:

```sh
/Applications/Scry.app/Contents/share/scry/verify-install.sh --check-path --check-host
scry doctor
scry host status
scry host start
scry open ./build/MyApp --stage glass --host local
scry host grants
scry host revoke --all
```

`just test-glass-local-proof --phase mismatch` runs the read-only proof checks. The live phase drives a disposable fixture window and runs only with `--allow-live-host-proof`.

## License

MIT. See [LICENSE](LICENSE).
