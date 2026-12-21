# Integration proofs (`tests/integration/`)

End-to-end proofs that drive the real `scry` CLI, `scryd`, `libscry_probe.dylib` and a world proxy against real AppKit binaries. Nothing here is mocked below the process boundary: every check reads a receipt that `scryd` produced for one action.

```sh
just test-integration              # build, then run.sh
just test-integration --verbose    # full receipts, matrix, artifact paths
tests/integration/run.sh --calibration-only --case view-churn
tests/integration/run.sh --russet-only --require-russet --russet-src /path/to/russet-menubar
```

`run.sh` runs `run_calibration.py` and then `run_russet_proof.py`. It always runs both selected suites, prints one summary line per suite by default, prints full diagnostics on failure and exits with the first non-zero status. Argument errors exit 2. Flags: `--verbose`, `--calibration-only`, `--russet-only`, `--case SLUG` (repeatable, calibration only), `--require-russet` and `--russet-src PATH`.

Both runners need a WindowServer (Aqua) session, so they are not part of `just check`.

## Seeded-defect calibration (`run_calibration.py`)

The runner replays each case in `tests/calibration/manifest.json` (`clean` plus 13 seeded defects) against `examples/seeded-app/build/seeded-app` at `stage=layout`. Each case gets its own state directory under `/tmp/scry-cal-*` and its own daemon. A strict upstream world socket serves `state.apply` and `poll.tick`, and the runner fails a case when that upstream never saw a method that the case depends on.

A defect earns credit only when one finding has the manifest's code, its `target_id` and an `action_id` produced by the manifest's causal step. `clean` must run all 51 lines, end with verdict `PASS` and produce none of the 31 forbidden codes. Every case also checks the text `scry verdict` receipt: at most 39 lines, a first line that agrees with the JSON verdict, and the 3-line Fidelity Ledger (`[stage=…]`, `verified=[…]`, `unverified=[…]`). The only accepted refusal is the disabled `cal.action.redo` click in `broken-undo`.

## Live `russet-menubar` proof (`run_russet_proof.py`)

The proof uses an external, read-only checkout of `russet-menubar`. It looks first at `--russet-src`, then at `SCRY_RUSSET_MENUBAR_SRC`, then at the nix-hosts worktree path in the script.

1. **Source inspection.** The runner reads `main.m`, `menubar_logic.c`, `menubar_logic.h` and `package.nix`. It fails when a fact the proof relies on has changed. Those facts include the socket path, the v1 envelope, `status`/`telemetry`/`memory.set`, the segment labels, the 2 s popover cadence, the 3 s read deadline, `runModal`, the strict `parse_reply` rules and the build flags.
2. **Out-of-tree build.** The runner compiles `menubar_logic.o`, `russet-menubar` and `test_menubar_logic` into `--build-dir` (default `.work/russet-menubar-build`) with the `package.nix` flags plus `-mmacosx-version-min=15.0`, then runs the logic tests. It uses `$CC`, which must find `jansson` as the flake dev shell does. It never writes to the source directory.
3. **Strict upstream.** The runner serves `russet-vmd`'s protocol on a short Unix socket under `/tmp/scry-rm-XXXXXX/`. Requests must be `{"v":1,"id":…,"method":…,"params":{…}}`. Success replies carry `ok:true` and `result` with no `error` member. Failure replies carry `ok:false` and `error.code`/`error.message` with no `result` member, because `menubar_logic.c` rejects `"error": null` and `"result": null`. Malformed or unexpected requests fail the proof.
4. **World mapping.** `SCRY_STATE_DIR` is `/tmp/scry-rm-XXXXXX/st`. That keeps `<CFFIXED_USER_HOME>/.local/state/russet/control.sock` under Darwin's 104-byte `sun_path`. `world.toml` maps `"~/.local/state/russet/control.sock"` to the upstream socket, and the daemon expands `~` against the session home.

The proof opens the popover through the status item and then proves four real defects. Each one rests on a single-turn human receipt, the same action's structured findings from `scry --json why <id>`, and the runner's own ground truth.

| Defect | Action | Required evidence |
| --- | --- | --- |
| a. Sibling overlaps | `scry look --annotate --out …` | At least 4 `SIBLING_OVERLAP` findings in that one receipt, shown in the human receipt, plus the annotated PNG |
| b. `Slim 6G` revert and shift | `scry world hold memory.set`, then `scry click "role=AXButton;title=Slim 6G;ivar=_modes"` | The click receipt has `STATE_REVERSAL` and `LAYOUT_THRASH`, both naming `Slim 6G`, and the thrash magnitude matches the observed shift within 1 pt. Ground truth from `see` shows Auto 14G re-selected and the segment pushed down by the busy notice. After `scry world release`, upstream receives exactly one `memory.set {"mode":"slim"}` and Slim 6G ends selected, enabled and back in place. |
| c. 2 s view churn | Baseline `scry see`, wait for one idle poll, then `scry see --diff` | The poll interval is close to 2 s, and the diff receipt reports `VIEW_CHURN` with its replaced-children count |
| d. `NSAlert` poll race | `scry world hold status`, wait until a poll is captured, then click `Open T3` and `scry world release` | The click receipt has `DENIED_EFFECT` for the workspace launch. The release trace shows `world.released`, then an upstream `world.reply ok=true`, then the client close. Upstream next sees `telemetry`, which russet sends only after it parsed the released `status` reply. The alert window is still modal, `modals` is verified, and the poll is held for less than russet's 3 s deadline. `scry modal accept` then dismisses the alert and polling resumes. |

The runner refuses findings that are attributed to the wrong element. For example, a `LAYOUT_THRASH` that names another segment does not prove the Slim 6G shift.

Evidence PNGs go to `--artifacts-dir` (default `.work/integration-artifacts/russet`): `russet-a-sibling-overlap-annotated.png`, `russet-b-slim-revert-shift.png`, `russet-b-slim-settled.png`, `russet-c-view-churn.png` and `russet-d-nsalert-modal.png`. On failure the session's logs are copied to `failed-state/` in the same directory. The daemon, target process, upstream socket and temporary directory are always cleaned up. If the target outlives `scry close`, the runner kills that recorded PID.

Defect d needs a T3 Code app registered for `com.t3tools.t3code`. Without it, russet shows "T3 Code is not installed." and no launch is attempted, so `DENIED_EFFECT` cannot be observed and the proof fails rather than skipping.

## Honesty rules

- **Absent checkout.** When the checkout directory does not exist, the proof prints `integration-russet: UNVERIFIED (…; 0/4 real defects proven)` and exits 0. With `--require-russet` it exits 1. A checkout that exists but is incomplete or has drifted is a failure, not a skip.
- **No relaxed checks.** Expected codes, targets and causal actions come from the manifest or from observed ground truth, never from hardcoded findings.
- **`stage=glass` is deferred to Slice 6.** Every run here is `stage=layout` (in-process input, layer capture, local host). Both runners end with `stage=glass UNVERIFIED (deferred to Slice 6)`. `composited_glass`, `live_backdrop`, `hid_routing`, `real_popover`, `statusbar` and `promotion_120hz` stay unverified until `scry-glassd` replays these sessions. The calibration cases whose manifest requires `glass` are listed by name in verbose output.
