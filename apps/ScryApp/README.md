# Scry for macOS

This SwiftUI companion checks the installation and helps the user grant permissions for local Glass sessions. Layout needs no permissions. The window does not launch a target, start a Glass session or boot a VM.

## Build and test

From the repository root on macOS 15 or later with Apple Swift 6:

```sh
make -C apps/ScryApp all
make -C apps/ScryApp test
just no-comments apps/ScryApp tests/app
```

The build produces an ad-hoc signed `apps/ScryApp/build/Scry` and `apps/ScryApp/build/AppIcon.icns`. The icon generator draws a rounded tile, eye and lens in Core Graphics. It writes all ten standard 1× and 2× PNGs, then `iconutil` compiles the icon. Generated files stay in the ignored build directory.

`test` runs the executable's self-check and live read-only preflights. It also checks all 16 grant combinations, preview isolation, valid and invalid doctor reports, a stalled helper, tool discovery, shell quoting, palette contrast, signing, deployment target and icon sizes. It expects no particular host grants. Use `make -C apps/ScryApp test ARGS=--verbose` for individual checks. Only `--self-check` is intended for use without WindowServer or TCC access.

For the optional integration tests, first run `just build` in the project development environment. The UI test requires an Aqua session.

```sh
make -C apps/ScryApp test ARGS=--doctors
make -C apps/ScryApp test-ui
```

The first command also checks reports from the two repository helpers, using an empty temporary VM state directory and no golden image. The second runs the three previews through the repository CLI in an isolated Layout session, checks accessibility identifiers and values, requests appearance and contrast captures, reads VM details and exercises simulated requests and reset. Add `ARGS=--verbose` to `test-ui` for receipts. This is in-process evidence, not proof of system prompts, composited display capture, reduced motion settings, VoiceOver speech or VM launch.

## Entry points

- With no flags, launch the companion. The app reads Accessibility, Screen Recording, Post Event and Input Monitoring via the four Apple preflights. Only **Allow** calls a request API, and it calls only the one for that row. Request return values never establish a grant. **Settings** opens the corresponding Privacy & Security pane. Post Event and Accessibility share the Accessibility pane, but their preflights remain distinct.
- `--self-check` tests versioned doctor fixtures, permission transitions, polling eligibility and Settings URLs before creating an application or calling any preflight. It exits nonzero on failure.
- `--list-permissions` prints one JSON object with boolean keys `accessibility`, `screen_recording`, `post_event`, `listen_event` and `probed`, matching the Glass doctor's TCC object. This checks the current launch context, not another app or helper. A denied grant is data, not a process error.
- `--preview-state all-denied|partial|all-granted` displays labeled, simulated data. Partial grants Accessibility and Post Event. The preview never preflights, prompts, executes a doctor, opens Settings, relaunches or alters the clipboard. **Allow** simulates a grant and **Recheck** restores the starting state. Its CLI path and VM results are fixtures. Preview flags cannot be combined with a live report.

## What the status means

**Layout** checks for executable `scry` and `scryd` and a readable `libscry_probe.dylib`. It checks file availability, not whether a session succeeds. The development build falls back to repository artifacts relative to its own executable, not the current directory. The footer copies a shell-quoted PATH export for the current terminal session. It does not install a link or change a shell profile. Missing tools and paths that cannot safely form a PATH entry do not produce a copy command.

**Glass, Host** counts the app's four current preflights. These are not evidence of HID routing, display capture, a valid input lease or another process's grants. macOS attributes access to the responsible app. Grants for Scry.app do not authorize a separate terminal running `scry open … --stage glass --host local`. A VM has separate guest permissions.

The app refreshes on activation and explicit recheck. An additional two-second check with 200 ms tolerance runs only while the window is visible and some permissions are missing. It never launches a VM doctor. Occlusion, closure or the last grant cancels the repeating task. A Screen Recording request leaves a relaunch reminder, even if the latest preflight has not changed.

**Glass, macOS VM** runs only a sibling `scry-vmd --doctor --json`, off the main thread. The app limits reports to 64 KiB, gives the helper five seconds and rejects failed or malformed results. Select that row for virtualization support, the checked entitlement, APFS cloning, cold-boot image requirements and free slots. Checks pass only if those requirements and the doctor's cold-boot flag agree. Warm restore is optional. The result is not proof of a guest boot or an available guest target launcher.

The window and VM popover use explicit `NSHostingView` roots so the Layout probe can walk SwiftUI accessibility children rather than internal focus proxies. Each state uses a symbol and text. The palette uses opaque surfaces, independent light and dark colors, and stronger borders with increased contrast. The primary button draws its own fill so inactive windows retain label contrast. There are no custom animations.

## Packaging

Install the GUI as `Scry.app/Contents/MacOS/ScryApp` and set `CFBundleExecutable` to `ScryApp`. Keep the display name `Scry`. The build name `Scry` would collide with the CLI `scry` on a case-insensitive volume. Discovery rejects files with the GUI's file identity.

Put `scry`, `scryd`, `scry-glassd` and `scry-vmd` in `Contents/MacOS`, the probe in `Contents/lib` or beside the executables, and `AppIcon.icns` in `Contents/Resources` with `CFBundleIconFile=AppIcon`. Preserve the VM helper's virtualization entitlement when signing. Use a stable bundle identifier and signing identity for repeatable TCC attribution. The standalone development executable and the installed app are not interchangeable for permission verification.
