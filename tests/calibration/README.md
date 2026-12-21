# Seeded-Defect Calibration Benchmark (Slice 4)

This directory holds the calibration benchmark for `scry`. The benchmark pairs the seeded-defect reference app in [`examples/seeded-app/`](../../examples/seeded-app) with one `.scry` case per seeded defect plus a full-load `clean` control. Wave 2 uses the benchmark to certify a 100% catch rate on the 13 seeded defects and a 0% false-positive rate on `clean`.

## Verification boundary

Wave 1 does **not** run any live `scry` oracle. No `scry` daemon, probe, or glass driver exists yet. The Wave 1 validator checks only these four things, which match `verification_boundary.wave1_scope` in `manifest.json`:

| Scope key | What Wave 1 checks |
| --- | --- |
| `contract_consistency` | Every `ScryDefectCode` in `manifest.json` matches `include/scry/contracts.h` by symbol and value. `seeded-app --list-defects` matches the manifest entry for entry. |
| `scry_case_grammar` | Every `.scry` line parses as an `ARCHITECTURE.md` section 4 command with valid flags and frozen `id:cal.*` locators. No line carries a `--` passthrough. Each case agrees with its manifest entry. |
| `headless_fixture_invariants` | `seeded-app --self-check` passes for all, clean, and per-defect modes at 1x and 2x, with `window_server_touched == false` and `runtime_oracles_verified == false`. Each defect is also selected through `SCRY_CALIBRATION_DEFECTS` alone. Invalid arguments exit 2. |
| `unix_world_rpc_ordering` | A Python `AF_UNIX` mock world receives the frozen JSON-line requests and replies fast-first. Clean mode keeps `fast-2`, and `stale-async-reply` regresses to `slow-1`. |

Wave 2 (`verification_boundary.wave2_scope`) runs every case live under `stage=layout`, and also under `stage=glass` where `required_stages` lists it. It then certifies catch and false-positive rates. A Wave 1 `PASS` says nothing about whether `scry` oracles detect anything. Every validator summary line repeats this gap.

## Files

| Path | Role |
| --- | --- |
| `manifest.json` | Machine-readable catalog and the single owner of the defect table, locator set, oracle catalog, and world protocol. |
| `cases/*.scry` | 14 case scripts: `clean.scry` plus one `<slug>.scry` per defect. |
| `validate_calibration.py` | Stdlib-only validator. It runs static checks, binary checks, and the mock world. |
| `run.sh` | Entry point. It runs the validator self-tests, builds the app, then runs the validator. |
| `selftest/test_validator.py` | Black-box tests showing that each validator check fails on a broken input. |
| `selftest/fake_seeded_app.py` | Conforming stand-in for `seeded-app`. It injects faults through `SCRY_FAKE_FAULT`. |

## Commands

```sh
tests/calibration/run.sh
tests/calibration/run.sh --verbose
tests/calibration/run.sh --static-only
PYTHONDONTWRITEBYTECODE=1 python3 -I tests/calibration/validate_calibration.py --static-only --verbose
PYTHONDONTWRITEBYTECODE=1 python3 -I tests/calibration/validate_calibration.py --binary path/to/seeded-app
python3 -I -B -m unittest discover -s tests/calibration/selftest
```

`run.sh` passes every argument through to the validator. It builds with `make -C examples/seeded-app` unless `--static-only` or `--binary` is given. Without `--verbose`, it captures make and unit-test output and prints it only on failure, so the exit status is preserved. With `--verbose`, everything streams and the validator lists every check.

The default output is one line, either `calibration: PASS (...)` or a list of `FAIL [group] name` entries with full diagnostics, followed by `calibration: FAIL (...)`. Diagnostics include the exact command, its exit status, stdout, and stderr, and for world checks the mock transcript. The exit status is 0 on pass and 1 on any failure.

## Defect catalog

Codes come from `ScryDefectCode` in `include/scry/contracts.h`. Secondary codes are expected side findings. They never count toward primary credit.

Primary-oracle credit requires all three predicates in `primary_oracle_credit_requires`. Each predicate names the manifest field that a Wave 2 finding is compared against:

- `code_match` compares the finding code with `primary_code`.
- `target_or_region_match` compares the finding target with `expected_finding_target_id`.
- `causal_action_match` compares the finding's causal action with `causal_step`.

Each defect carries two target fields, because the control that triggers a defect is not always the control it corrupts:

- `target_id` is the catalog target that `seeded-app --list-defects` reports. The validator requires it to equal the binary's value and to be a frozen `accessibility_ids` entry.
- `expected_finding_target_id` is the element a correct oracle must blame. It must be a frozen `accessibility_ids` entry, the case must reference it, and so must `clean.scry`. It equals `target_id` for every defect except `modal-tracking-race`. There, Open Modal (`cal.action.modal`) starts the modal loop, and `moveTarget` in `examples/seeded-app/Sources/CalibrationController.swift` moves Apply Action (`cal.action.primary`) while the alert is up. The case presses `cal.action.primary` with `scry down` before the modal opens, and `scry up --same-position` releases at the original point after that button has moved. The moved press target is `cal.action.primary`, so crediting `TARGET_MOVED_RACE` on `cal.action.modal` would credit the wrong element. The validator pins this exception in `FINDING_TARGET_OVERRIDES` and requires every other defect to keep the two fields equal.

| # | Slug | Primary code | Secondary codes | Catalog `target_id` | `expected_finding_target_id` | Causal step | Stages | Required oracles |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1 | `subpixel-blur` | `SUBPIXEL_BLUR` (13) | none | `cal.divider.hairline` | same | launch render at 1x | layout | esf_sharpness |
| 2 | `one-frame-flash` | `TRANSIENT_FLASH` (7) | none | `cal.flash.surface` | same | `click id:cal.action.primary --film` | layout, glass | flash_impulse, frame_change_energy, causal_trace |
| 3 | `sibling-overlap` | `SIBLING_OVERLAP` (9) | none | `cal.action.secondary` | same | launch render | layout | geometry_overlap, design_craft_lint |
| 4 | `low-contrast` | `LOW_CONTRAST` (16) | none | `cal.contrast.label` | same | launch render | layout | eroded_core_contrast |
| 5 | `clipped-descender` | `CLIPPED_GLYPH` (12) | `ANCESTOR_CLIP` (10) | `cal.descender.label` | same | launch render | layout | ink_segmentation, geometry_overlap |
| 6 | `main-thread-stall` | `MAIN_THREAD_STALL` (22) | none | `cal.action.primary` | same | `click id:cal.action.primary --film` | layout | main_thread_stall_sampling, causal_trace |
| 7 | `view-leak` | `RESOURCE_LEAK` (27) | none | `cal.poll.list` | same | `click id:cal.action.poll` (x3) | layout | leak_trend, causal_trace |
| 8 | `view-churn` | `VIEW_CHURN` (19) | `TOOLTIP_DROP` (20) | `cal.poll.list` | same | `click id:cal.action.poll` | layout | frame_change_energy, nswindow_interactions, causal_trace |
| 9 | `off-main-ui` | `MAIN_THREAD_VIOLATION` (29) | none | `cal.poll.list` | same | `click id:cal.action.poll` | layout | main_thread_checker, causal_trace |
| 10 | `color-only-status` | `COLOR_ONLY_SIGNAL` (17) | none | `cal.status.indicator` | same | `click id:cal.status.toggle` | layout | cvd_without_color, oklab_ssim |
| 11 | `modal-tracking-race` | `TARGET_MOVED_RACE` (4) | `MODAL_DEADLOCK` (25), `STATE_REVERSAL` (6) | `cal.action.modal` | `cal.action.primary` | `up --same-position` | layout, glass | nswindow_interactions, path_independence, causal_trace |
| 12 | `stale-async-reply` | `STATE_REVERSAL` (6) | none | `cal.async.status` | same | `world release slow1` | layout | schedule_exploration, path_independence, causal_trace |
| 13 | `broken-undo` | `NO_EFFECT` (1) | `STATE_REVERSAL` (6) | `cal.action.undo` | same | `click id:cal.action.undo` | layout | path_independence, nswindow_interactions, causal_trace |
| ctl | `clean` | none expected | all 31 non-zero codes forbidden | every target above | every target above | every path above | layout, glass | all 16 oracles |

The trigger controls follow the current `examples/seeded-app` sources. Apply Action (`cal.action.primary`) drives the flash, the stall, and the undo path. Poll Now (`cal.action.poll`) drives the leak, churn, and off-main paths. `subpixel-blur` runs at `--backing-scale 1`, because a 0.5 pt hairline is crisp at 2x and only blurs at 1x. The clean control runs at 2x and covers 1x through `scry matrix --axes ...,scale,...`.

### Clean control

`clean` is a full-load control, not an idle launch. The validator enforces all of the following:

- `clean.reproduction_steps` contains every defect's reproduction steps, counting repeats. For example, all three Poll Now clicks from `view-leak` appear.
- `clean.scry` references every defect `target_id` and `expected_finding_target_id`.
- `clean.required_oracles` equals the full oracle catalog.
- `clean.required_stages` covers every defect stage.
- `clean.world_rules` covers every defect world rule.
- `clean.forbidden_codes` lists exactly the non-zero `ScryDefectCode`s parsed from `contracts.h`, in value order. Today that is 31 codes. If the header grows, the manifest must grow with it.

Any Wave 2 finding on `clean` counts as a false positive.

## Oracle catalog

`manifest.json` `oracles` maps each oracle name to its `ARCHITECTURE.md` section and to a list of evidence alternatives. Each alternative has the form `{verb, sub?, flag?, includes?, target?}`. A case satisfies a required oracle when at least one of its commands matches at least one alternative. For example, `leak_trend` needs `scry sweep --axes ...leaks...`, and `main_thread_stall_sampling` needs `scry trace --filter ...stalls...`. This check proves that each case drives the evidence the oracle needs. It does not prove that the oracle fires. That is Wave 2.

## `.scry` grammar conventions

- Each non-empty line is exactly one `scry` command that parses with `shlex.split`. `scry do -` heredocs are not used in calibration cases.
- Comments are not allowed. A line containing `#`, `//`, or `/*` anywhere fails. The repository `no-comments` checker does not know the `.scry` extension, so the validator enforces this rule itself. Files use LF line endings, end with a final newline, and contain no trailing whitespace or tabs.
- Verbs, subcommands, flags, and enumerated values follow `ARCHITECTURE.md` section 4 exactly. Examples of enumerated values are `--scale 4|8`, `matrix --axes`, `sweep --axes`, `trace --filter`, `clock step +DURATION`, and `hover --until tooltip`. Flags take values as `--flag VALUE`, never `--flag=VALUE`, and duplicate flags are rejected.
- Line 1 is the only `open`, and it must be exactly `scry open examples/seeded-app/build/seeded-app --stage layout --session cal-<slug>`. This is the section 4 form `scry open <binary> [--stage layout|glass] [--host vm|local] [--world scry.toml] [--session NAME]` with nothing added. The validator rejects a `--` argument passthrough on every verb, including `open`. Seeded-app launch flags and environment variables live only in `manifest.json` (`cli_flags_by_stage` and `env`), never in a `.scry` script.
- The last two lines are `scry verdict` and `scry close`.
- Elements are addressed only by the stable semantic locators `id:cal.*`, drawn from the 33 frozen `accessibility_ids`. Ephemeral aliases (`@eN`, `@mN`) are rejected everywhere, because they are only valid inside one live session generation.
- Every `scry world hold <target> --as ID` needs a later `scry world release ID`. Every world mutation in a case must appear in that entry's `world_rules`, and every rule must appear in the case.
- `reproduction_steps` are verbatim case lines, listed in case order. `causal_step` is either one of those lines or `null`. `null` means the defect is present from the launch render, so the `open` action is causal.

## Manifest fields Wave 2 consumes

- `cli_flags_by_stage` is the single owner of seeded-app launch arguments. Its keys equal `required_stages`, in the same order. The `layout` flags include `--offscreen`, so the headless stage never shows a window. The `glass` flags never include `--offscreen`. An offscreen window sits at `(-20000, -20000)` with `alphaValue = 0`, where `display@60`/`display@120` capture and HID cannot reach it, so the glass stage must run on-display. Apart from `--offscreen`, every stage variant is identical. Every variant selects exactly `--mode clean` (for `clean`) or exactly `--defect <slug>`, and agrees with `backing_scale`. Without `--backing-scale`, the scale is the 2.0 default.
- `env` is exactly `{"SCRY_CALIBRATION_DEFECTS": <slug>, "SCRY_CALIBRATION_WORLD_SOCKET": "{world_socket}"}`. For `clean`, `SCRY_CALIBRATION_DEFECTS` is the empty string, which the app treats as no defects, so an inherited defect list cannot leak into the control. The env selector duplicates the `--defect` flag on purpose: if the Session Manager can inject environment variables but not binary arguments, the right defect still loads. The binary checks prove this for every defect. The Wave 2 runner replaces `{world_socket}` with the session World Proxy's `AF_UNIX` path, which must be at most 103 UTF-8 bytes. Every entry carries this placeholder, so all cases exercise the same world wiring and the app's periodic `poll.tick` traffic always has a server.
- `world_protocol` holds the frozen JSON-line transcript, made up of the requests, the byte-exact responses, the `held_reply_order` `[2, 1]`, the poll row templates, and `expected_final_state`. The validator regenerates the responses from the requests and fails if they differ from the manifest by even one byte.
- `required_stages` always starts with `layout`, because the `open` line uses `--stage layout`. Wave 2 replays glass stages with `scry verify cases/<slug>.scry --stage glass` and launches the app with `cli_flags_by_stage["glass"]`.
- `ARCHITECTURE.md` section 4 has no `scry open` syntax for binary arguments or environment variables. The Session Manager must read `cli_flags_by_stage[<stage>]` and `env` from this manifest when it launches a calibration case. This is an open Slice 3 integration item. Environment injection alone selects the right defect, but `--offscreen` and `--backing-scale 1` (for `subpixel-blur`) exist only as arguments.

## Binary checks

The validator removes `SCRY_CALIBRATION_DEFECTS` and `SCRY_CALIBRATION_WORLD_SOCKET` from the environment of every child process, and sets them again only where a check needs them. Every JSON-producing run must print exactly one JSON object. A parse error, or a valid non-object document such as `null`, `[]`, `0`, `""`, or `false`, is recorded as a `stdout is one JSON object` failure, so no downstream comparison can be skipped silently. It then runs:

1. `--list-defects`. The top-level keys and the keys of each defect must match exactly, and every value must match the manifest and `contracts.h`. Each `summary` must be non-empty.
2. Self-check runs: `--self-check --all`, `--self-check --mode clean`, and `--self-check --all --backing-scale 1|2`, plus `--self-check --defect <slug>` for all 13 slugs. Each slug runs a second time as `--self-check` with only the manifest's `SCRY_CALIBRATION_DEFECTS` value in the environment, and must still report `mode: defect` for that slug. The `subpixel-blur` runs add `--backing-scale 1`. Each run must exit 0, print one JSON document with exactly the frozen keys, and report `passed: true`, `window_server_touched: false`, `runtime_oracles_verified: false`, the expected `mode`, `requested_backing_scale`, and `world_socket_tested`. Every `checks[]` entry must pass. A case counts as covered when its `case` equals the slug or contains it as a token delimited by characters outside `[a-z0-9-]`.
3. Negative runs. Four invalid argument sets must each exit 2 with a diagnostic: an unknown defect, `--mode clean --defect view-leak`, `--backing-scale 0`, and a 115-byte socket path. Each set runs twice, once after `--self-check` (always headless) and once on the launch path with `--offscreen`. The launch-path run would only reach WindowServer if the app wrongly accepted the arguments. A 10 s timeout kills it and reports that cause.
4. World RPC. A mock server binds `/tmp/scry-XXXXXXXX/w.sock`, which stays under the 104-byte `sun_path` limit and is removed in `finally`. It holds the `state.apply` replies until ids 1 and 2 are both in flight, then sends id 2 first and id 1 second, and answers `poll.tick` immediately. If the client sends requests one at a time instead of pipelining them, a 3 s watchdog releases the held replies and records a failure. The validator compares the received requests to the frozen requests as parsed JSON, so key order and whitespace do not matter. It requires slow-before-fast send order and fast-first delivery. Final `applied_seq` and `applied_value` are read from the top-level document or from any `checks[].metrics` that reports them. Every reporter must agree with `world_protocol.expected_final_state`, which is `2`/`fast-2` for clean and `1`/`slow-1` for `stale-async-reply`.

## Self-tests

`selftest/test_validator.py` runs the validator as a subprocess:

- The repository and a copied repository pass the static checks.
- 25 mutations of copied files each fail with the expected message:
  - Case scripts: a comment marker, an `@e3` alias, an unknown locator, an unknown flag, an unknown verb, a `--` passthrough on `open`, a drifted `open` session name, a case that stops referencing its `expected_finding_target_id`, a missing `close`, clean dropping a path, a dangling hold, a header that grows to 32 codes, and an orphan case.
  - Manifest: drift in a secondary code value, clean losing a reproduction step, an unknown `target_id`, `--offscreen` in a defect's and in clean's `glass` flags, a `layout` stage without `--offscreen`, a missing `glass` stage, stage variants that differ beyond `--offscreen`, an `env` without the defect selector, `modal-tracking-race` crediting `cal.action.modal`, a drifted `expected_finding_target_id`, and a credit rule that loses its field binding.
- A conforming fake app passes the full run. Its requests use reordered JSON keys, which is how JSON encoders without stable key order behave in practice. Like the real app, it reads `SCRY_CALIBRATION_DEFECTS` when no mode or defect flag is given.
- Seven injected faults each fail with a specific message: a wrong primary code, a missing stale-reply guard, serial RPC, `window_server_touched`, an accepted bad scale, a dropped self-check case, and an ignored `SCRY_CALIBRATION_DEFECTS`. A fake that prints JSON `null` must fail the `--list-defects`, self-check, and world RPC object checks. A missing binary also fails.

## Integration notes and open assumptions

- The `.scry` cases encode Slice 3 command semantics that are not built yet. Examples are `world hold state.apply` holding only the next matching reply, and `clock step` working without an explicit `freeze`. Wave 2 must confirm each of these or adjust the cases. The grammar check here covers syntax only.
- The Session Manager does not yet read `cli_flags_by_stage` or `env`. Until Slice 3 wires that in, no live `scry open` can launch a calibration case with its intended flags.
- The on-display `glass` variants are checked only as manifest data here. Wave 1 never launches a visible window, so it does not prove that `display@60`/`display@120` capture or HID reach the glass-stage window.
- The validator does not compare requests byte for byte, because frozen request semantics do not depend on key order. Responses from the mock are byte-exact compact JSON in frozen key order.
