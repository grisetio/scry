# Scry for macOS

Launch the installed, signed Scry.app in Finder. It owns local Glass permissions, runs the Glass engine in its own process and asks before a session can use the display and input. Closing the window keeps the service available. Open Scry from its menu bar item or Dock icon to inspect the host, stop a session or revoke access. **Quit Scry** ends the session and forgets all grants.

Layout needs no permissions and never contacts the host. Glass in a macOS VM uses a separate guest and separate permissions.

## Readiness

- **Host permissions** shows four live preflights in the executing process: Accessibility, Screen Recording, Post Event and Input Monitoring. Only **Allow** calls a request API. It does not trust the return value as a grant. **Settings** opens the correct Privacy & Security pane. Post Event and Accessibility share a pane, not a preflight. Screen Recording may require relaunch. The visible window rechecks after activation and periodically, even after the last permission is granted, to notice revocations.
- **Host service & availability** covers the listener, signing, display, console session, screen lock and host lease. Launch context is a diagnostic hint, not proof of permission attribution. When macOS omits the lock key, **Unknown** does not mean unlocked. The host still requires an active, awake display and a matching logged-in console user. A known lock blocks the session.
- **Local session authorizations** are independent of macOS permissions. Check the caller identifier and path, target, session, attach mode, sandbox and time limit. The caller label is supplied by the caller, not an identity. **Allow once** covers a single process. **Allow timed** permits reuse and reload within the approved scope and deadline. **Stop session** releases the host without revoking a reusable grant. **Revoke** also cancels a session that uses the grant.

The window and doctor use the engine's readiness query and the shared C classifier. A successful preflight never verifies live capabilities. The status report always has an empty `fidelity.verified` list. Authorization, verified probe attachment, a running keyboard-capable tap, actual capture and observed input routing are distinct checks.

The Layout card checks for executable `scry` and `scryd` and a readable `libscry_probe.dylib`. **Copy PATH command** copies a quoted shell export, without installing links or editing profiles. The VM popover reads only a sibling `scry-vmd --doctor --json`, off the main thread, with a five-second timeout and a 64 KiB limit. It shows cold-boot prerequisites, not proof of a guest boot.

## Entry points

- With no flags the app starts the service and opens the window. `--background` keeps the window closed when permissions are complete, unless service startup failed.
- `--takeover` retries the ownership lock for up to 1.5 seconds. Relaunch first cancels and drains the current session, stops the listener and releases ownership. The replacement launches through NSWorkspace with this flag. If launch fails the old process starts the service again. A secondary copy never replaces the owner's socket.
- `--version` prints the shared version. `--self-check` exercises fixtures and policy without live preflights, sockets or a window.
- `--list-permissions` reports the executing process's four booleans and `probed`. `--doctor --json` emits the same report shape as `host.status` for the diagnostic process. It does not start a listener or claim to be a running host. Use `scry host status` for the installed running instance and its assessment of the CLI peer.
- `--preview-state all-denied|partial|all-granted|consent-pending|session-active` uses simulated permissions, availability, sessions, CLI paths and VM results. It never creates the live host, contacts its socket, starts a helper, changes the clipboard, opens Settings or requests permissions. **Recheck** restores the fixture. The preview quits with its window.

## Trust and lifetime

The runtime directory comes from the shared host resolver. It lives under Application Support or a private short path for long home directories. An explicit `SCRY_GLASS_HOST_SOCKET` must point into a dedicated user-private directory. The listener holds an exclusive lock, records the socket inode and unlinks only that inode while holding the lock. The atomic 0600 metadata file records startup diagnostics, not credentials or liveness. After a crash the next owner can replace the stale socket under the lock.

Every connection is checked against the host's effective user and audit session. Read-only diagnostics report the caller's eligibility separately. Control requires a matching Team ID, Apple anchor and the bundle-specific scry or scryd identifier. Only scryd may open a session. An ad-hoc host serves diagnostics only unless explicitly launched with `--dev-allow-adhoc-peer-dir /absolute/directory`. This development option requires valid signed executables named scry or scryd within the canonical directory. Use a private, trusted build directory. Team-signed hosts reject this flag. Relaunch does not carry the option forward.

The listener delegates each connection to a bounded set of independent workers. A waiting consent request or a dedicated session worker cannot serialize other control calls behind it. The store protects the queue, grants and single active claim with a lock, and delivers updates to the main actor after unlocking. A grant records the requester and the separately authorized daemon. It stores a SHA-256 digest of 32 random bytes, not the bearer token. Token checks use a constant-time digest comparison. Missing, invalid, expired, revoked or mismatched credentials never trigger an implicit retry with broader scope. Only an interactive open with no supplied token can ask inline.

Grant deadlines use the engine's monotonic clock. The worker rechecks scope, availability and permissions after approval. The engine owns the generation-specific probe socket, evidence directory, target attestation, event tap and lease. The Swift host consumes exactly one control line at a time, leaving subsequent frames for the engine. A timed reload retains the lease, obtains a new probe listener and binds the replacement process before emitting its new hello. Revocation, expiry, stop, sleep, lock, user switching and quit signal both the engine and a session-specific wake pipe. Termination is read before engine teardown. A once grant closes on disconnect. An unexpired timed grant returns to approved unless revoked.

## Build and verification

Run from the repository root with Apple Swift 6 and the project development shell:

```sh
nix develop "git+file://$PWD"
just app
just test-app --verbose
just no-comments
just build
just test-app --host --verbose
just test-app --ui --verbose
just test-app --doctors --verbose
```

The build links the shared engine, core and peer-auth archives. It resolves Jansson from `JANSSON_DYLIB`, pkg-config or the Nix linker paths, and rejects runtime-search-path dependencies before ad-hoc signing. The packaging step installs the GUI as `Scry.app/Contents/MacOS/ScryApp` to avoid colliding with `scry` on case-insensitive volumes. Install the CLI and helpers beside it, the probe in Contents/lib and AppIcon.icns in Contents/Resources. Keep the VM helper's entitlement and sign the components with the expected identifiers and common Team ID.

The default tests cover pure policy, all 16 permission combinations, expiry, dual-principal scope, reload, doctor fixtures, tool lookup, contrast, signing, deployment and icon sizes. Live preflights are opt-in. The host test uses a separate ad-hoc test executable, a private temporary socket and the built CLI. It exercises ownership, concurrent diagnostics, consent, version and scope failures, listing and revocation without launching a target. The UI test builds a local probe under the app build directory and drives five Layout previews using short temporary socket paths. It checks accessibility values, appearance and contrast variants, VM details, simulated permission and consent actions, stop and revoke. The doctors test also queries the repository helpers.

Layout does not prove live TCC dialogs, VoiceOver speech, menu bar placement, WindowServer compositing, a signed installation, session capture, HID routing or guest boot. Use an explicitly authorized live proof for those claims.
