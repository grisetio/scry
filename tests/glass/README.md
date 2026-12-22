# tests/glass

Tests for the Slice 6 glass driver (`src/glass`) and VM runner (`src/vm`).

## Running

Run inside the dev shell, which provides jansson and the macOS 15 SDK:

```sh
nix develop "git+file://$PWD" -c ./tests/glass/run_tests.sh             # unit + auth + engine + daemon IPC + Mach-O checks
nix develop "git+file://$PWD" -c ./tests/glass/run_tests.sh --unit      # Tier 1 + auth
nix develop "git+file://$PWD" -c ./tests/glass/run_tests.sh --host-check
```

Add `--verbose` to any mode to see per-test timing, build logs, and IPC transcripts. By default, each binary prints one summary line. On failure, the runner prints full diagnostics: failing checks with file and line, the captured build log, and daemon logs. The exit status is preserved.

## Tier 1 unit binaries

These binaries have no WindowServer, TCC, VM image, or Apple framework dependency. `make verify-pure` runs as part of `make unit` and fails if any test binary links a `.framework` or references `CG`/`AX`/`NS`/`SC`/`CF`/`CV`/`CM`/`VZ`/`objc_` symbols.

| Binary | Links | Covers |
| --- | --- | --- |
| `test_glass_unit` | `libscry_glass_core.a`, jansson | NDJSON v1 parsing and reply encoding, probe frame normalization, dialect translation, TCC masks and messages (`resize` and `modal` need Accessibility), fidelity ledger, 120 Hz cadence measurement, the host-lease state machine (including cross-process `flock` contention, lock release on expiry, and grant clamping), film manifests, `openat` evidence writes that refuse symlinks, `MSG_PEEK` line reads, a live `glass_probe_bridge` round trip over a Unix socket, strict hello validation (explicit `offscreen`, sandbox and `posix_interpose` matching), cancel-fd aborts, and the pure host protocol helpers (forbidden targets, the 20-op embedded allowlist, readiness classification, runtime directory selection, probe directory creation and cleanup) |
| `test_fidelity_conformance` | `libscry_glass_core.a`, `src/core/fidelity.c`, jansson | 2.2M `ScryGlassFidelityInput` combinations checked against `scry_fidelity_is_consistent` and the honesty invariants |
| `test_vm_unit` | `libscry_vm_core.a`, jansson | config validation, the 2-VM slot limit (including a forked holder), APFS `clonefile` session storage and its ownership guard, warm metadata compatibility, and the vsock NDJSON bridge with PNG artifact materialization |

## Auth and engine binaries

These binaries link Apple frameworks, so they are outside `verify-pure` and have their own link checks.

| Binary | Tier | Links | Covers |
| --- | --- | --- | --- |
| `test_glass_auth` | `--unit` and default | `libscry_auth.a`, Security, CoreFoundation, libbsm | `scry_peer_inspect_self`. `scry_peer_inspect_fd` on a socketpair, where pid, euid, asid, path, start time, and signing id must match the process. A forked child that `connect()`s to a listener is identified as the child, and its identity is refused after it exits. Code-requirement checks, signed-identity matching (ad-hoc vs Team ID vs anchor), and app-bundle refusals. `make auth` fails if the binary links any framework other than Security and CoreFoundation, or references `CG`/`AX`/`NS`/`SC`/`CV`/`CM`/`VZ`/`objc_` symbols. |
| `test_glass_engine` | default only | `libscry_glass_engine.a`, the core and auth archives, jansson, the glass frameworks | The public `glass_engine.h` API without a live session. It covers config refusals, calls in the wrong state, readiness JSON shape and lock-state honesty, every `begin_session` refusal before the TCC gate, release of process session ownership after a failed begin, and first-wins termination codes. It contacts WindowServer for preflights, so it stays out of the `--unit` tier. |

Peer credentials on a Unix socket are captured at `socketpair()` or `connect()` time. A socketpair created before `fork()` reports the parent. The child test therefore connects through a real listener.

On a host where the test binary holds all four TCC grants, `test_glass_engine` also takes the success branch: a live session, `HOST_LEASE_BUSY` for a second engine, and `end_session`. Without the grants it asserts the observed refusal code and prints it with `--verbose`.

The conformance matrix is exhaustive over 2 modes, 2 attach modes, 2 time sources, 60 and 120 Hz, 16 TCC combinations, and 8192 evidence-flag combinations. A second sweep covers invalid time sources, refresh rates, backing scales, and attach modes. Every ledger must satisfy these invariants:

- The verified and unverified masks partition `SCRY_GLASS_CAP_ALL`.
- Every verified bit has its own evidence flag set.
- Black-box ledgers never verify `ca_commits` or `schedule`, and stay under the 60 Hz or 120 Hz ceiling.
- Virtual time never verifies composited glass, live backdrop, or 120 Hz.
- Pixel capabilities require Screen Recording, and HID routing requires PostEvent.

## Daemon IPC (`test_daemons_ipc.py`)

This test spawns the real `scry-glassd` and `scry-vmd` on sockets under a `mkdtemp` directory in `/tmp`.

For `scry-glassd`, it checks the following:

- `--mode vm-guest` is refused with `HOST_LEASE_REQUIRED` when `kern.hv_vmm_present=0`. Inside a VM, this check is reported as `UNVERIFIED`.
- `host-lease` without opt-in is refused, and so is `--lease-lock` without `SCRY_GLASS_ALLOW_TEST_LOCK=1`.
- `ping`, `doctor`, and `lease.status` work.
- Actuation fails closed. With TCC denied, the test expects `TCC_PREFLIGHT_DENIED` and a `lease.resume` refusal with `HOST_LEASE_PAUSED_HUMAN_INPUT`. With TCC granted, it releases the lease before sending `click`, so it never posts a real event.
- A second daemon on the same lockfile fails with `HOST_LEASE_BUSY`.
- A mock `libscry_probe` with an explicit `"offscreen": false` hello, attached over `--probe-socket`, turns the daemon grey-box. The test checks the clock dialect translation, async event, finding, and observation normalization with action attribution, and that `ca_commits` and `schedule` are promoted to verified only after probe evidence arrives.
- `quit` removes both sockets and keeps the truncated lockfile.

For `scry-vmd`, it checks `ping`, `doctor`, `vm.list`, and `vm.status`. It sends invalid `vm.start` requests that must fail with `VM_CONFIG_INVALID`, and a request with an absent golden directory that must fail with `VM_IMAGE_MISSING`, after which the slot must be released. It also checks protocol errors and `quit`. If the host lacks Virtualization support or the entitlement, `vm.start` gates on that first, and the test reports the config checks as `UNVERIFIED` instead of passing them.

## `--host-check`

This mode builds both daemons, runs `scry-glassd --doctor --json --mode host-lease` and `scry-vmd --doctor --json`, and validates both outputs as doctor JSON. The glass doctor exits 0 when ready and 1 when not ready, and both are valid. The report shows the observed TCC preflights, the VM-guest context, the display, Virtualization support, the entitlement, the APFS clone probe, the golden image, slot occupancy, and every unverified gap from both daemons.

`scry-vmd --doctor` uses the daemon's default state directory: `$SCRY_STATE_DIR/vm`, or `/tmp/scry-vm-<uid>` if that is unset. It may create that directory and a short-lived clone probe inside it.

| Exit | Meaning |
| --- | --- |
| 0 | Preflight ready. Capabilities are still unverified until exercised. |
| 1 | Probe succeeded, but the host is not ready. The reasons are listed. |
| 2 | A doctor output was missing or malformed. |

The doctors only run preflights. No HID event is posted, no frame is captured, and no VM is booted. A ready host therefore never counts as verified capture or actuation.

## Opt-in local Glass proof (`run_local_proof.sh`)

`run_local_proof.sh` is the repeatable end-to-end proof that the signed `Scry.app` owns local Glass. It is never part of `just test`, `nix flake check`, or `run_tests.sh`, because the live phase posts real HID events and captures real WindowServer pixels.

```sh
just test-glass-local-proof --phase mismatch --app /Applications/Scry.app
just test-glass-local-proof --phase live --allow-live-host-proof --app /Applications/Scry.app
just test-glass-local-proof --phase all --allow-live-host-proof --fixture /path/to/fixture --auth-token-fd 3 3<token-file
```

Flags: `--app PATH` (default `/Applications/Scry.app`), `--scry PATH` (default `<app>/Contents/MacOS/scry`), `--fixture PATH`, `--phase mismatch|live|all` (default `mismatch`), `--allow-live-host-proof`, `--auth-token-fd N`, `--ttl-ms MS` (default 300000), `--keep`, and `--verbose` (prints every receipt).

| Exit | Meaning |
| --- | --- |
| 0 | Every step passed. Gaps are printed and are not passes. |
| 1 | A step failed. The evidence directory is kept and its path is printed. |
| 2 | Blocked: live phase requested without opt-in, the host is not ready, the CLI does not match the bundle, the fixture cannot be built, or consent was not granted. |
| 64 | Usage error. |

### Safety model

- `--phase live` and `--phase all` exit 2 before doing anything unless `--allow-live-host-proof` or `SCRY_ALLOW_LIVE_HOST_PROOF=1` is set.
- The target is always a disposable Scry-owned fixture. By default the harness builds `tests/probe/build/test_host_appkit` (`make -C tests/probe build/test_host_appkit`), an AppKit window with `increment`, `editor`, and `flag` accessibility identifiers and an endlessly animated layer. Input goes only to that window through `scry click` and `scry type`. No other window is captured or driven.
- Every daemon runs in a private state directory under `/tmp/scry-proof.XXXXXX` and is stopped with `scry --state-dir <dir> shutdown` on exit. Target processes are tracked by diffing the PIDs of the fixture path before and after each open, and only those PIDs are signalled.
- Tokens never appear in argv, receipts, or output. They are read once from `--auth-token-fd` or `SCRY_GLASS_AUTH_TOKEN`, or obtained from `scry host authorize --token-out-fd`, and handed to each `scry open` on a fresh fd 3. A supplied token is scoped to one target path, so it requires `--fixture`.
- The harness never starts `Scry.app`, requests TCC permissions, or changes signing. A step it cannot exercise is reported as `gap` with the reason, never as `ok`.

### Phase 1: `mismatch` (read-only and negative controls)

1. `cli-version`: `scry --version` must print `scry <CFBundleShortVersionString>`. A CLI that predates the host protocol fails here, and the `open` controls below are skipped as gaps, because an unknown CLI could bypass the host.
2. `direct-exec`: `<app>/Contents/MacOS/ScryApp --list-permissions` run directly from the shell. TCC attributes a direct exec to the shell's responsible process, so this records the negative-control preflights, not the LaunchServices `Scry.app` grants.
3. `doctor`: `scry --json doctor` with `SCRY_APP_BUNDLE=<app>` prints `host_service`, signing, `caller`, `tcc`, `display`, `gui_session`, `lease`, `readiness`, every blocker, and recovery, and asserts `fidelity.verified == []`.
4. `open-unauthorized`: `scry open <fixture> --stage glass --host local --non-interactive` with no token must fail with a fail-closed code (`HOST_AUTH_REQUIRED`, `HOST_NOT_RUNNING`, `HOST_CALLER_UNTRUSTED`, `HOST_SESSION_LOCKED`, `HOST_DISPLAY_UNAVAILABLE`, any other `HOST_*`, `DAEMON_SIGNATURE_MISMATCH`, or `TCC_PREFLIGHT_DENIED`) and leave no new fixture process.
5. `caller-mismatch`: when `build/scry` is ad-hoc and a Team-signed `Scry.app` is running, `build/scry --json doctor` must report `transport_authorized=false` (`HOST_CALLER_UNTRUSTED`). Otherwise the step is a gap naming the missing precondition.
6. `open-self`: opening `<app>/Contents/MacOS/ScryApp` must be refused. `HOST_TARGET_FORBIDDEN` passes. An earlier fail-closed gate is reported as a gap, because the forbidden-target check itself was not reached.

### Phase 2: `live` (authorized session on the fixture)

1. `preflight`: `scry --json doctor` must report `host_service.ready` and `readiness.ready_for_session`. Otherwise the harness prints every blocker and recovery command and exits 2.
2. `authorize`: unless a token was supplied, `scry --session local-proof host authorize --target <fixture> --attach greybox --sandbox deny-default --ttl-ms <ttl> --token-out-fd 3` shows the consent card in `Scry.app` and waits up to 120 s for a human decision.
3. `open`: `scry open <fixture> --stage glass --host local --session local-proof --non-interactive --sandbox deny-default --auth-token-fd 3`.
4. `see`: the tree contains `increment`, `editor`, and `flag`, and `geometry` and `semantics` are verified.
5. `film`: `scry film --live --duration-ms 600` runs before any mutation. It requires `live_capture=true`, at least 2 frames, strictly increasing `display_time_ns`, a manifest written after the step started, and more than one run-length group (pixels changed on the animated layer). `promotion_120hz` is reported as observed or as a gap.
6. `look`: a real PNG with `layer_pixels` and `composited_glass` verified.
7. `click` and `type`: `click id:increment` and `type id:editor scry-local-proof` must verify `hid_routing`, and a following `see` must show `Count 1` and `scry-local-proof`.
8. `verdict`: prints the verified capabilities and reports the remaining `unverified` list as a gap.
9. `busy`: a second daemon (its own state directory) opening the same fixture with the same grant scope must fail with `HOST_LEASE_BUSY`, and the first session must still answer. The second open reuses the session name `local-proof` on purpose: `Scry.app` validates the grant scope before the lease (`AuthGrant.validate` in `apps/ScryApp/Sources/HostAuthorization.swift`), so a different session name would stop at `HOST_AUTH_SCOPE_MISMATCH` and never reach the lease check.
10. `scope`: the same token on a copy of the fixture at another path must fail with `HOST_AUTH_SCOPE_MISMATCH` and launch nothing.
11. `revoke`: `scry host revoke <grant-id>` revokes only the proof's own grant ID (captured from `open` / `authorize`, never `--all`) and must stop the active session. The next `see` must fail strictly with `HOST_AUTH_REVOKED`, and `scry close` then runs.
12. `restart`: `scry host status` must show `Scry.app` still reachable with `lease.state=released` and `busy=false`, ready for the next session.

Phase 1 (`mismatch`) steps report an earlier fail-closed code (for example `HOST_NOT_RUNNING` before `HOST_TARGET_FORBIDDEN`) as a `gap` with the observed code. Phase 2 (`live`) negative controls (`busy`, `scope`, `revoked-see`) are strict and fail unless the exact target code (`HOST_LEASE_BUSY`, `HOST_AUTH_SCOPE_MISMATCH`, `HOST_AUTH_REVOKED`) is returned.
