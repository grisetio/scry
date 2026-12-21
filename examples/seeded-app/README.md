# Scry Calibration

This is a native macOS fixture for comparing the same window with and without seeded defects. Run these commands from the repository root:

```sh
make -C examples/seeded-app clean
make -C examples/seeded-app
/usr/bin/codesign -dvv examples/seeded-app/build/seeded-app
make -C examples/seeded-app test
PYTHONDONTWRITEBYTECODE=1 python3 -I checks/no-comments/check_no_comments.py --root . examples/seeded-app
```

The fixture targets macOS 15.0 on the build host's architecture. It requires Apple's Swift and Objective-C toolchains with a macOS SDK containing SwiftUI. The Nix `apple-sdk_15` package used by the C targets lacks the required Swift modules. The Makefile unsets `SDKROOT` and `DEVELOPER_DIR` only for Apple's compiler invocations. It signs the executable ad hoc, without hardened runtime, so the in-process probe can load through `DYLD_INSERT_LIBRARIES`. The generated object and executable stay in the ignored `build/` directory.

## Running

```sh
app=examples/seeded-app/build/seeded-app
"$app" --help
"$app" --list-defects
"$app" --self-check --all
"$app" --self-check --mode clean --backing-scale 1
"$app" --self-check --defect stale-async-reply --world-socket .run/world.sock
"$app" --defects subpixel-blur,low-contrast --offscreen --modal-timeout-ms 1000
```

The socket example needs a listening world server. The last command starts an interactive process, not a headless check. Drive it with the probe and close the window when done. Omit `--offscreen` for normal interactive use.

| Option | Behavior |
| --- | --- |
| `--mode clean` | Launch without defects, ignoring `SCRY_CALIBRATION_DEFECTS`. Cannot be combined with either defect flag. The only explicit mode is `clean`. |
| `--defect SLUG`, `--defects A,B` | Repeat or mix flags. Duplicates collapse and catalog order wins. Without a mode or defect flags, read the comma-separated `SCRY_CALIBRATION_DEFECTS` default. Empty or unknown slugs are errors. Launch defaults to clean. |
| `--world-socket PATH` | Overrides `SCRY_CALIBRATION_WORLD_SOCKET`. Use a Unix socket path of 1 to 103 UTF-8 bytes, leaving space for the terminating NUL. |
| `--backing-scale N` | Finite requested factor from 1 to 4, default 2. Headless checks model this scale. The live divider uses the window's read-only backing factor and tracks changes. Turn on Diagnostics to compare both values. |
| `--poll-interval-ms N` | Poll every 20 to 5000 ms, default 250. Refresh and Poll Now use the same path. A pending socket poll coalesces further ticks. |
| `--modal-timeout-ms N` | Default 0 waits for Confirm or Cancel. Values from 1 to 30000 schedule `abortModal()` in common and modal panel modes. Set a nonzero timeout for unattended runs. |
| `--offscreen` | Order transparent, inactive windows at `(-20000, -20000)`. Requires a graphical session. |
| `--list-defects` | Print the version 1 catalog with primary and secondary code values imported from the shared C contracts. |
| `--self-check`, `--all` | Without a selection, or with `--all`, check clean then each of the 13 defects. An explicit selection checks each selected case separately. A live launch combines the switches. |
| `--verbose`, `--help` | Send diagnostics to stderr, or print usage and exit. |

Successful commands exit 0. Failed checks exit 1 with evidence in `checks[].detail`. Invalid options exit 2 with diagnostics on stderr. The JSON commands write one document to stdout. Usage, catalog and self-check paths return before the application or any window is created.

## Fixture design

The 720 × 520 pt content view uses fixed AppKit frames, 16 pt outer margins and an 8 pt grid. A manual layout keeps the two-point overlap and half-pixel translation independent of Auto Layout. AppKit normally constrains titled windows so the title bar remains reachable. In offscreen mode the main window bypasses this constraint, and the alert drops its title bar after layout. Both use `orderFrontRegardless()`, not key-window activation.

The AppKit controls and SwiftUI Step share one action. It increments the counter and sets `item-N`. Committed text edits and actions register the complete previous value and count with the Foundation undo manager. Confirm applies the action, while Cancel and timeout leave it alone. The observable inspector mirrors the value, counter, status, mode, scales and applied reply. The main and cell accessibility identifiers are both set on controls. A probe may need one self-directed accessibility query to materialize SwiftUI children.

Periodic polls run in common modes. The state engine rejects both new polls and late poll results during a clean modal session. The three clean rows keep their identities and tooltips. Only the intentional worker mutation crosses into Objective-C to call AppKit off the main thread.

### Defect catalog

Numbers are the primary defect code followed by any secondary codes, not catalog IDs. `--list-defects` supplies the full symbols.

| ID | Slug | Codes | Target | Trigger and difference from clean |
| ---: | --- | --- | --- | --- |
| 1 | `subpixel-blur` | 13 | `cal.divider.hairline` | Translate by half a backing pixel, halve the 1 pt height and rasterize at half scale instead of aligning to backing pixels. |
| 2 | `one-frame-flash` | 7 | `cal.flash.surface` | Apply Action commits white and plays a discrete 54 ms teal, white (~18.4 ms), teal animation. A before-wait observer at order 2000002 restores teal after commit, with a 16 ms fallback. |
| 3 | `sibling-overlap` | 9 | `cal.action.secondary` | Shift Refresh from x=168 to 150, changing a 16 pt gap to 2 pt overlap. |
| 4 | `low-contrast` | 16 | `cal.contrast.label` | Use `#6C7D8F` instead of `#111827` on `#D8E2EC`. The WCAG ratios from the sRGB inputs are 3.2227:1 and 13.5240:1. |
| 5 | `clipped-descender` | 12, 10 | `cal.descender.label` | Tighten the mask from 28 to 14 pt at the fixed baseline of the gypqj probe. |
| 6 | `main-thread-stall` | 22 | `cal.action.primary` | Sleep synchronously for 25 ms before the action. |
| 7 | `view-leak` | 27 | `cal.poll.list` | Retain another view and layer on each accepted poll. This intentionally grows until the process exits. |
| 8 | `view-churn` | 19, 20 | `cal.poll.list` | Replace all three rows on each poll and omit tooltips. |
| 9 | `off-main-ui` | 29 | `cal.poll.list` | Set a row label and invalidate the list on a global queue. This intentionally violates AppKit thread confinement. |
| 10 | `color-only-status` | 17 | `cal.status.indicator` | Toggle between near-isoluminant red and green dots with identical text, instead of changing shape, icon and text. |
| 11 | `modal-tracking-race` | 4, 25, 6 | `cal.action.modal` | Open Modal moves Apply Action 24 pt right, renames it and rebuilds the list inside the modal loop. |
| 12 | `stale-async-reply` | 6 | `cal.async.status` | Request Slow then Request Fast. An older response can replace a newer one. |
| 13 | `broken-undo` | 1, 6 | `cal.action.undo` | Apply then Undo consumes the undo operation without restoring the previous value or registering redo. |

## World and verification boundary

Without a socket, the UI schedules slow replies after 180 ms and fast replies after 30 ms. The headless check supplies the out-of-order results directly without waiting. With a socket, both paths use POSIX `AF_UNIX` streams and newline-delimited JSON. The UI sends requests on workers and applies replies on the main thread. A configured server failure is reported, never replaced with local success.

Self-check pipelines these three requests on one connection before reading any reply:

```json
{"id":1,"method":"state.apply","params":{"seq":1,"value":"slow-1","kind":"slow"}}
{"id":2,"method":"state.apply","params":{"seq":2,"value":"fast-2","kind":"fast"}}
{"id":3,"method":"poll.tick","params":{"tick":1}}
```

Each reply has the corresponding `id` and a `result`. State results supply `seq` and `value`. Poll results supply `tick` and three ordered row objects with `id`, `label` and `tooltip`, for example `{"id":"cal.poll.row.0","label":"Row 0: tick 1","tooltip":"Row 0 telemetry"}`. Headless self-check exchanges use a two-second deadline; live UI socket exchanges use a 30-second deadline to accommodate `scry world hold` barriers, with a 64 KiB limit per line. Unexpected IDs, malformed data, incomplete responses and timeouts fail the check. Replies are replayed in wire order through the same `CalibrationStateEngine` used by the UI. Deliver ID 2 before ID 1 to witness the reversal: clean keeps `2 / fast-2`, while the stale case ends at `1 / slow-1`. In-order delivery cannot demonstrate the stale case and fails that check.

The report covers the model, undo manager, geometry, color math and configured mutation policies. `world_socket_tested` records whether a connection was attempted; inspect `passed` and each check's metrics for outcomes. `window_server_touched` and `runtime_oracles_verified` remain false. A passing result means the fixture has the expected configuration and state, **not** that a detector caught the defect. Live layout and glass probes still need to verify interaction, pixels, timing, leaks, thread violations and false positives. A stepped animation or an application commit alone does not establish a single frame on the physical display.
