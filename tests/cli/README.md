# `tests/cli/`: Tier 1 end-to-end tests for `scry`, `scryd` and the world proxy

These tests drive the real `build/scry` and `build/scryd` binaries against `build/mock_probe`. That mock is a C11 target that speaks `scry-probe` v1 over `SCRY_PROBE_SOCKET`. Tests that need a Scry.app host or the direct glass mock run `tests/cli/build/scry-test` and `scryd-test`, which are the same sources compiled with `-DSCRY_TEST_BUILD=1`. The tests use no AppKit, WindowServer, TCC prompt, LaunchServices or network beyond loopback, and never contact an installed Scry.app, so they qualify as Tier 1.

## Running

```sh
nix develop "git+file://$PWD" --command make -C src/cli test
nix develop "git+file://$PWD" --command make -C tests/cli test VERBOSE=1
nix develop "git+file://$PWD" --command make -C tests/cli test TESTS="world_hold stale_ref"
nix develop "git+file://$PWD" --command python3 -I tests/cli/run_tests.py --list
```

By default the runner prints one summary line on stdout. Each failing test gets a full diagnostic block on stderr: the traceback, every CLI invocation with its exit code, stdout and stderr, every control command and acknowledgement, `scryd.log`, each `target.log` and `build.log`, the mock's `ops.log`, and each mock environment report. `--verbose` (`VERBOSE=1`) prints a PASS/FAIL line and the same diagnostics for every test. The exit status is non-zero when any test fails.

## Files

- `mock_probe.c` builds to `build/mock_probe`, the scriptable probe target.
- `mock_inject.c` builds to `build/mock_inject.dylib`. Its constructor sets `SCRY_MOCK_INJECTED=1`, which proves that `--probe-dylib` reaches the target through `DYLD_INSERT_LIBRARIES`.
- `run_tests.py` is the runner. It uses only the Python standard library and runs with `python3 -I`.
- `Makefile` builds the mock, the injector and the test-build binaries (`build/obj-test/`, `build/scry-test`, `build/scryd-test`), rebuilds `src/cli` when needed, and runs the suite.

## Test builds and the mock Glass host

Two bypasses exist only in the test build: `SCRY_ALLOW_MOCK_GLASS_HOST=1` skips the Scry.app code-signature check on `glass-host.sock` (same-user and installation-path checks still run), and `SCRY_ALLOW_DIRECT_GLASS_MOCK=1` lets `glass/local` with `--probe-dylib none` use the layout probe path. `Env.use_test_build()` switches a test to the test binaries. `production_binaries_ignore_mock_glass_bypasses` proves the shipped binaries contain neither gate and refuse the mock host.

`MockGlassHost` in `run_tests.py` is an in-process implementation of the Scry.app side of the protocol in `.work/local-glass-owner/contract.md` §8: `host.status`, `auth.request|list|revoke`, `session.open`, `session.attach_target`, `session.begin_reload` and `host_terminated`. For grey-box sessions it binds a fresh `probe_socket`, checks that the connecting peer pid is the attached pid, rewrites the hello with `host_owner: "Scry.app"` and `sandbox_enforced`, relays probe traffic, and answers `film` itself with PNG frames written to the session evidence directory. For black-box sessions it synthesizes the hello and a small accessibility tree. Tests script it through `scenario()` (ready, TCC missing or revoked, display asleep, screen locked, version mismatch, caller untrusted, busy lease), `open_error`, `attach_error`, `reload_error` and `end_session("terminate"|"drop")`. Its log redacts `auth_token`.

`Env.fake_app()` creates `Scry.app/Contents/MacOS/ScryApp` as a symlink to the Python interpreter. `proc_pidpath` of the test process is that interpreter's real path, so the installation-path check genuinely matches the mock host. Pointing `ScryApp` elsewhere produces a real `HOST_INSTALLATION_MISMATCH`.

When `SCRY_PROBE_SOCKET` is unset and `SCRY_PROBE_DISABLE_OFFSCREEN=1` (a black-box host session), `mock_probe` stays alive and keeps serving its control directory instead of exiting.

## Mock probe

`mock_probe --ctl DIR [--elements N] [--caps MASK] [--diverge-glass] [--exit-before-hello CODE] [--no-hello] [--bad-hello]`

At startup the mock does the following, in order:

1. Writes `pid=<pid>` to `$CFFIXED_USER_HOME/mock_probe.marker`.
2. Parses `SCRY_WORLD_MAP` to find the bound Unix socket and the `http://127.0.0.1:<port>` origin.
3. Writes `DIR/env-<pid>.json`. The report records the environment it received: home, map, sandbox mode, stage, host, `DYLD_INSERT_LIBRARIES` and the injector flag.
4. Connects to the probe socket and sends a v1 hello. The hello's stage and host come from `SCRY_STAGE`/`SCRY_HOST`, and its `capabilities` field defaults to all 12 bits (4095).

Every daemon request is appended to `DIR/ops.log` as one JSON line with `pid`, `op`, `id`, `action_id`, `params` and `stage`. This log lets tests prove a negative, for example that a stale click never reached the target.

| Ref | Element | Behavior on `click`/`press` |
| --- | --- | --- |
| `@e1` | `AXButton "Stop"`, `ivar=stopButton`, `Controls.m:42`, frame `(10,20,80,24)` | Sets `@e2` to `clicked <title> #n`. With `--diverge-glass` in stage `glass`, sets `glass diverged #n` instead. |
| `@e2` | `AXStaticText "Status"`, value starts as `idle` | Status sink. A `drag` onto it sets `dropped <src> on Status`. |
| `@e3` | `AXButton "Toggle"` | Flips `@e1` between `Stop` and `Start`. |
| `@e4` | `AXButton "Fetch"`, `Network.m:18` | Sends a synchronous Unix RPC `get service.status` through the world and stores `fetch:<result>`, `fetch:error:<code>` or `fetch:dropped`. |
| `@e5` | `AXButton "Animate"`, `Motion.m:31` | Emits `ipc.dispatch`, `layout.pass`, `ca.commit` and a 12 ms `main.stall` event before replying. The daemon's oracle derives `MAIN_THREAD_STALL` (WARN). |
| `@e6` | `AXButton "Crash"` | Writes `CRASH-7731` to stderr and calls `abort()`. |
| `@e7` | `AXButton "Exit"` | Writes `EXIT-4410` to stderr and exits with code 7. |
| `@e8` | `AXButton "Share"`, `Share.m:12` | Emits `sandbox.denied`. The daemon's oracle derives `DENIED_EFFECT` (FAIL). |
| `@e9`… | `--elements N` rows `Row k` | Filler rows for the receipt-bound test. |

The other ops behave as follows:

- `down` records the point.
- `up` reports the element under the point at release time.
- `clock` acknowledges with the clock echoed back.
- `look` refuses, because the mock captures no pixels.
- `quit` exits 0.

Tests send out-of-band commands by atomically renaming `DIR/in/NNNN.json` into place. The mock polls every 15 ms, applies each command, and writes `DIR/in/NNNN.ack`. Commands:

- `{"op":"set","ref":"@e1","title":"Start"}` changes the UI without the daemon knowing, which bumps the generation.
- `{"op":"frames","frames":[...]}` writes unsolicited `event`, `finding` or `observation` frames.
- `{"op":"rpc","name":"A","method":"get","params":{...}}` and `{"op":"http","name":"B","method":"GET","path":"/..."}` run on a background thread. The result goes to `DIR/res-<name>.json` with `reply`/`status`/`body`, `dropped`, `elapsed_ms` and monotonic start and finish times. Held, delayed and frozen-clock requests can therefore stay pending while the probe keeps answering the daemon.
- `{"op":"abort"|"exit", ...}` terminates the mock while it is idle.

## Isolation and cleanup audit

Each test gets fresh temporary state: `SCRY_STATE_DIR`, the control directory, a working directory and a short `HOME` under `/tmp/scry-h-*`. `SCRY_*` variables inherited from the caller are removed, and `SCRY_DAEMON_BIN` points at `build/scryd`. `SCRY_APP_BUNDLE=""` with `SCRY_DISABLE_DEFAULT_APP_DISCOVERY=1` disables Scry.app discovery, and the short `HOME` keeps the default `glass-host.sock` path inside the test tree, so an installed or running Scry.app is never consulted. `SCRY_DOCTOR_NO_FRAMEWORKS=1` keeps `doctor` from querying a host unless a test sets `SCRY_GLASS_HOST_SOCKET`.

After every test, pass or fail, the runner does the following:

1. Sends `scry shutdown`.
2. Waits for the daemon PID and every mock PID it saw to exit.
3. Kills any survivor.
4. Removes the temporary trees.

The test fails if anything survived or remained: the daemon, any target, `scryd.pid`, `scryd.sock`, any `sessions/*/home-*` or `sessions/.replay-*` directory, or any short `/tmp/scry-*` socket directory it saw.

Every non-JSON CLI receipt from every test is also checked against the receipt contract:

- At most 39 lines.
- Line 1 matches `OK|FAIL … · <n>us · action #<id> · gen <g>`.
- The last three lines are the fidelity stamp, `verified=[…]` and `unverified=[…]`.
- The OK/FAIL status agrees with the exit code.

Every `--json` invocation must produce exactly one v1 envelope.

## Coverage

| Area | Tests |
| --- | --- |
| Auto-start, `ping`, `status`, `close`, `close --all`, `shutdown`, no-daemon `close` | `lifecycle_autostart_ping_status_close_shutdown` |
| Worktree-scoped default state dir and per-worktree daemons | `worktree_scoped_default_state_dir` |
| State dir over 110 bytes, short sockets plus symlink, cleanup | `deep_state_dir_short_socket_cleanup` |
| TTL reaping: child dead, home removed, `SESSION_REAPED` | `ttl_reaping_kills_child_and_removes_home` |
| `CFFIXED_USER_HOME` isolation, marker, removal on close | `home_isolation_marker_removed_on_close` |
| `--probe-dylib` injection | `probe_dylib_injected_via_dyld_insert_libraries` |
| Fail-closed open: missing dylib (no spawn), early exit, handshake timeout, invalid hello | `fail_closed_*` |
| Crash capture: `SIGABRT` mid-action, idle non-zero exit, `TARGET_CRASH` | `crash_capture_*` |
| `reload --build` failure keeps the target. Success respawns, replays, `redo`; plain `reload` starts fresh | `reload_*` |
| `SCRY_WORLD_MAP` Unix plus HTTP `PORT=0`, real RPC and HTTP through the proxy | `world_map_unix_rpc_and_http_through_proxy` |
| `world preset/show/reset/set/patch` | `world_preset_show_reset_set_patch` |
| Rules: `--error --once`, `--drop`, `--delay` | `world_rule_*` |
| `hold`/`release` barrier with concurrent Unix and HTTP traffic | `world_hold_release_barrier_is_non_blocking` |
| Ground truth vs cache, `stale_diffs`, `truth!=cache` receipt line, probe observations | `world_ground_truth_vs_cached_observation_staleness` |
| Read-only `world record` (0 bytes written) | `world_record_strictly_read_only` |
| `clock freeze/step/fire-next-timer/resume` with delayed replies | `virtual_clock_freeze_step_fire_resume` |
| `STALE @e1 · expected Stop, now Start` refused before dispatch | `stale_ref_refused_before_dispatch` |
| `--at X,Y` and stale `--rev` | `click_at_coordinates_and_stale_point` |
| `down` then `up --same-position` and `TARGET_MOVED_RACE` | `down_then_up_same_position_reports_moved_race` |
| `do -`, `do <file>`, stop-on-error, `--continue-on-error`, nested `do` refused | `do_batch_*` |
| `keep`/`promote` format, `verify`, `--stage glass` divergence | `keep_promote_verify_and_stage_divergence` |
| Cross-stage match passes, tampered check fails, invalid check refused | `verify_cross_stage_match_passes_and_tampered_check_fails` |
| `why`, `trace --filter`, oracle-derived findings, idle frames attributed to the last mutation | `why_and_trace_report_correlated_async_events` |
| Receipt bound with 98 elements, elision line, `--verbose` | `receipt_bounded_under_40_lines_with_many_elements` |
| `--json` on 10 verbs | `json_output_on_all_core_verbs` |
| `verdict`: 12 claims, no glass overclaim, advertised AND observed | `verdict_claim_table_never_overclaims_glass` |
| `doctor` host facts, honest skipped TCC, stage readiness, no auto-start | `doctor_reports_host_without_starting_scryd` |
| Isolation from an installed Scry.app: discovery disabled, default socket inside the test `HOME`, `HOST_APP_MISSING` | `c19_env_isolation_ignores_installed_scry_app` |
| `doctor` against the mock host: ready with `verified==[]`, TCC missing and revoked, display asleep, screen locked, version mismatch, caller untrusted, busy lease, host not running, app missing, wrong installation | `doctor_host_service_scenarios` |
| `host status/start/authorize/grants/revoke`, required token sink, `--token-out-fd`, `--print-token`, no `--auth-token` flag, `--version` | `host_subcommands_status_start_authorize_grants_revoke` |
| Token absent from the `scryd` and target environments (`ps eww`), the build command env, journal and state files, `.scry` checks and receipts; forwarded to the host | `token_scrubbed_from_daemon_target_build_journal_check_and_receipts` |
| Prelaunch refusals (`HOST_AUTH_DENIED`, `HOST_LEASE_BUSY`, `HOST_SESSION_LOCKED`, version mismatch) keep the layout session and spawn nothing | `glass_host_prelaunch_failures_preserve_layout_session` |
| Postlaunch `attach_target` failure terminates the new target | `glass_host_postlaunch_attach_failure_terminates_new_target` |
| Grey-box: relay, `film --live` after a click, `once`-grant reload refused cleanly, close leaves the host running | `glass_host_greybox_session_live_film_reload_close` |
| `--auth-token-fd`, timed-grant reload over the same connection with a fresh `probe_socket`, replay | `glass_host_timed_grant_reload_reuses_connection` |
| Black-box: no injection, `sandbox.enforced=false`, `see`, `film --live` | `glass_host_blackbox_session_reports_unenforced_sandbox` |
| `host_terminated` `HOST_AUTH_REVOKED` via `host revoke`, EOF classified `HOST_DISCONNECTED`, never `TARGET_CRASH` | `glass_host_termination_and_disconnect_are_not_target_crashes` |
| Shipped binaries contain no mock gates and refuse the mock host | `production_binaries_ignore_mock_glass_bypasses` |
| A `scryd` socket served by another program gets `DAEMON_SIGNATURE_MISMATCH` and zero bytes | `daemon_signature_mismatch_sends_nothing` |

## Unverified gaps

These are known and deliberate:

- TCC values come from the mock host. The suite proves `doctor` reports only what the host says and never the CLI's own TCC state. It does not prove what the real Scry.app reports.
- The Team-signed branches of both trust hops are not exercised, because every Tier 1 binary is ad-hoc signed. `HOST_CALLER_UNTRUSTED` from the daemon's hop-1 check is therefore not covered; the CLI's ad-hoc `DAEMON_SIGNATURE_MISMATCH` path and the hop-2 signature refusal in production builds are.
- `scry host start` is covered only when the host is already running or no app is installed. Launching an installed app goes through LaunchServices (`/usr/bin/open`), which falls outside Tier 1.
- The `glass` stage is simulated. The mock reports whatever stage `SCRY_STAGE` requests and the mock host fabricates its film frames, so the suite proves routing, protocol handling, failure classification and divergence detection, not real capture or HID input.
- The pixel verbs (`look`, `film`, `zoom`, `diff`, `matrix`, `measure`, `sweep`) and the `hunt` and `repro` verbs are not covered here.
