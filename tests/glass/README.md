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
