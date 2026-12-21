# `src/vm/` — `scry-vmd` & `libscry_vm_core.a`

First-party Apple `Virtualization.framework` macOS VM supervisor and pure C11 VM core library for `scry` `stage=glass` (`host=vm`).

## Architecture & Module Split

- `vm_internal.h` — internal declarations shared across `vm_core.c`, `vm_vsock.c`, `vm_vz.m`, and `vm_main.m`.
- `vm_core.c` — pure C11 (zero `Virtualization.framework`, `AppKit`, or WindowServer dependencies). Linked into `build/libscry_vm_core.a` for Tier 1 unit tests:
  - `scry_vm_state_name`, `scry_vm_validate_config` (session ID sanitization, host CPU/RAM bounds, 1 MiB memory alignment, display bounds, vsock port validation).
  - Cross-process 2-VM slot enforcement (`scry_vm_slots_*`) backed by two kernel advisory `flock(LOCK_EX | LOCK_NB)` lockfiles (`<state_dir>/slots/slot-0.lock`, `slot-1.lock`) that are never unlinked while in use.
  - Ephemeral APFS copy-on-write cloning (`scry_vm_clone_session_storage`, `scry_vm_cleanup_session_storage`) using `fclonefileat()` on `O_NOFOLLOW`-verified regular files, refusing `EXDEV`/`ENOTSUP` instead of performing a multi-GB full copy, and guarding deletion with an ownership marker (`.scry-vm-owned`).
  - Atomic warm-state metadata persistence and strict compatibility verification (`scry_vm_warm_meta_*`) across `host_uuid`, `macos_build`, `hardware_model_sha256`, `machine_id_sha256`, CPU, memory, and display parameters.
- `vm_vsock.c` — pure C11 (zero `Virtualization.framework` dependencies). Linked into `build/libscry_vm_core.a` and `build/scry-vmd`:
  - Non-blocking `poll()` bidirectional NDJSON bridge (`scry_vsock_bridge_run_ex` and `scry_vsock_bridge_run`) with partial I/O handling, backpressure high-water throttling, clean half-close propagation, and `*stop_flag` shutdown.
  - Hello PID remapping: intercepts guest `type == "hello"` frames, preserves the original guest `pid` in `guest_pid` when `remap_hello_pid > 0`, rewrites `pid` to the host-visible session PID, and normalizes `stage: "glass"`, `host: "vm"`, and `protocol: "scry-probe"` for `scryd` `probe_hello` validation.
  - Chunked artifact assembly & host materialization: buffers guest `type == "artifact_chunk"` frames (never forwarded to `host_fd`) under strict bounds (`total_bytes <= SCRY_GLASS_MAX_ARTIFACT_BYTES`, `seq == expected_seq`, max 256 pending artifacts, max 64 MiB total buffered bytes, freed on exit). On guest `type == "reply"` with `ok: true` and `evidence_dir != NULL`:
    - `data.frame` (`look`): materializes from `artifact_id` or `png_base64`, verifies the 8-byte PNG signature, atomically writes `<evidence_dir>/frame-<counter>.png` (`0600`), rewrites `frame.path` to the canonical host path, and removes `artifact_id` / `png_base64`.
    - `data.frames` (`film`): creates `<evidence_dir>/film-<counter>` (`0700`), materializes every frame element to `frame-%04zu.png`, atomically writes a host-side `<evidence_dir>/film-<counter>/manifest.json` referencing the host frame paths, and rewrites `data.manifest_path` and `data.dir` to the host paths.
    - Fail-closed rejection: if any frame lacks transferred bytes (for example `png_base64_omitted` or an unreachable guest-only path) or fails validation/write, partial outputs are removed, `stats->artifact_errors` is incremented, and the reply is replaced with a canonical `scry-probe` v1 error reply (`ok: false`, `error.code: "VM_ARTIFACT_INVALID"`).
- `vm_vz.m` — Objective-C ARC `Virtualization.framework` + `Security.framework` + `Foundation.framework` lifecycle manager:
  - Probes `VZVirtualMachine.isSupported`, `com.apple.security.virtualization` via `SecTaskCopyValueForEntitlement`, host CPU/memory limits, `kern.uuid`, and `kern.osversion`.
  - Configures macOS guests using `VZVirtualMachineConfiguration` + `VZMacPlatformConfiguration` (`VZMacHardwareModel`, `VZMacMachineIdentifier`, `VZMacAuxiliaryStorage`) + `VZMacOSBootLoader` + `VZMacGraphicsDeviceConfiguration` + `VZVirtioBlockDeviceConfiguration` + `VZVirtioSocketDeviceConfiguration` + `VZMacKeyboardConfiguration` + `VZMacTrackpadConfiguration` + `VZUSBScreenCoordinatePointingDeviceConfiguration` + `VZVirtioEntropyDeviceConfiguration`.
  - Serializes all VM operations on a dedicated serial `dispatch_queue_t` per VM and strongly retains `VZVirtualMachineDelegate` and `VZVirtioSocketConnection`.
  - Cold boot always creates a fresh `VZMacMachineIdentifier`. Warm restore loads `machine_id.bin` only after verifying `scry_vm_warm_meta_is_compatible` and confirming no other active VM holds that `machine_id_sha256`; any incompatibility or restore failure falls back cleanly to cold boot with explicit `boot_mode` and `fallback_reason`.
  - `vm.start` accepts optional positive integer `host_session_pid` (defaulting to `scry-vmd`'s own PID) and passes it to `scry_vsock_bridge_run_ex`.
  - Non-clobbering `glass_socket`: checks `lstat()` before binding the bridge Unix socket or creating a long-path symlink, refuses pre-existing paths with `EEXIST` instead of unlinking them, and tracks per-instance ownership flags so cleanup only unlinks paths created by that instance.
  - `vm.save_state` pauses a running VM, saves state to a staging directory outside the disposable session clone, clones coherent `disk.img`/`aux.img`/`hardware_model.bin`/`machine_id.bin`, writes `warm_meta.json` and a `.scry-vm-snapshot` ownership marker regular file, verifies the destination is either absent or an existing directory containing regular file `.scry-vm-snapshot` (refusing unmanaged destinations or symlinks with `VM_STATE_ERROR`), swaps atomically with `renamex_np(..., RENAME_SWAP)` (or `RENAME_EXCL` for new destinations), cleans up only the replaced staging tree, and resumes the VM.
  - `vm.stop` keeps the session tracked until `VZVirtualMachine.state` is verified terminal (`VZVirtualMachineStateStopped` or `VZVirtualMachineStateError`) after graceful/forced stop; if forced stop fails or times out, the VM object, slot lock, and CoW storage remain intact so the caller can inspect or retry.
  - Automatic TTL and terminal session reaping (`scry_vm_manager_reap`): tracks monotonic `createdNs` and `lastActivityNs` (refreshed on `vm.status`, `vm.save_state`, and active vsock bridge frame traffic), reaping idle sessions past `ttl_ms` and terminal stopped/crashed sessions periodically from the `vm_main.m` poll loop (every 250 ms) and on `vm.start`, `vm.list`, and `vm.status`.
- `vm_main.m` — Objective-C ARC daemon and CLI entry point (`--doctor [--json]`, `--socket`, `--state-dir`, `--golden-dir`) with `LOCAL_PEERCRED` UID enforcement, periodic TTL/terminal reaping, and `scry-vm` v1 NDJSON dispatch (`ping`, `doctor`, `vm.list`, `vm.start`, `vm.save_state`, `vm.stop`, `vm.status`, `quit`).

## Golden Image Provisioning Layout

Point `--golden-dir` or `SCRY_VM_IMAGE_DIR` at an APFS directory on the same volume as `--state-dir`:

```text
<golden_dir>/
  disk.img             # Required: macOS guest root disk image (regular file)
  aux.img              # Required: VZMacAuxiliaryStorage image (regular file)
  hardware_model.bin   # Required: VZMacHardwareModel.dataRepresentation (regular file)
  machine_id.bin       # Optional (required for warm restore): VZMacMachineIdentifier.dataRepresentation
  warm_state.vzsave    # Optional (required for warm restore): saveMachineStateToURL output
  warm_meta.json       # Optional (required for warm restore): ScryVmWarmMeta JSON
```

Every source file must be a regular file (symlinks are rejected with `O_NOFOLLOW` + `S_ISREG`).

## Signing & Entitlements

`Virtualization.framework` requires the `com.apple.security.virtualization` boolean entitlement (`src/vm/scry-vmd.entitlements`). `src/vm/Makefile` ad-hoc signs `build/scry-vmd` with:

```sh
codesign --force --sign - --entitlements scry-vmd.entitlements build/scry-vmd
```

Run `build/scry-vmd --doctor --json` to verify `host.entitlement_virtualization == true` at runtime via `SecTaskCopyValueForEntitlement`.

## Wiring Contract for `scryd`, `flake.nix`, and `Justfile`

- **Build targets (`src/vm/Makefile`):**
  - `make -C src/vm all` produces `src/vm/build/libscry_vm_core.a` (pure C11, linkable in Tier 1 checks with `-ljansson` and zero Apple GUI/Virtualization frameworks) and `src/vm/build/scry-vmd`.
  - `make -C src/vm verify-macho` verifies `LC_BUILD_VERSION minos >= 15` and `sdk >= 15` on `build/scry-vmd` and confirms `build/libscry_vm_core.a` has zero `Virtualization`/`AppKit`/WindowServer symbols.
- **Daemon IPC (`scry-vm` v1 over `SCRY_VM_SOCKET`):**
  - Request: `{"v":1,"id":1,"op":"vm.start","params":{"session_id":"s1","golden_dir":"/path/to/golden","prefer_warm_restore":true,"vsock_port":55100,"host_session_pid":12345,"ttl_ms":1800000}}`
  - Reply: `{"v":1,"protocol":"scry-vm","id":1,"ok":true,"data":{"session_id":"s1","state":"running","boot_mode":"warm_restore","glass_socket":"/path/to/glass.sock","evidence_dir":"/path/to/evidence","host_session_pid":12345,"ttl_ms":1800000,...}}`
  - `scryd` connects directly to the returned `data.glass_socket` Unix socket to speak `scry-probe` / `scry-glass` v1 NDJSON to guest `scry-glassd` over `vsock`, receiving remapped hello PIDs, host-materialized PNG paths in `data.frame.path` / `data.frames[i].path`, and host-rewritten `data.manifest_path` / `data.dir` for `film` bursts.
