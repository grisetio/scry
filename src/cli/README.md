# `scry` CLI (`src/cli/`)

`scry` is the stateless C11 command-line client for `scryd`. It speaks `scry-ipc` v1 (NDJSON over a worktree-scoped Unix domain socket), formats bounded causal receipts, and runs local host diagnostics (`scry doctor`) without linking AppKit or WindowServer.

## Module Layout

- `cli.h`: shared parsed-command struct (`ScryCliCommand`) and internal interfaces across parser, receipt formatter, doctor, and entrypoint.
- `cli_parse.c`: global-flag extractor, full verb grammar parser matching `ARCHITECTURE.md` §4 and `.work/slice3/contract-spec.md`, and line-oriented tokenizer/parser for `scry do`.
- `main.c`: state-dir and socket resolution, `scryd` auto-start with detached session (`setsid()`) and bounded backoff (3000 ms), NDJSON RPC transport, and exit status mapping.
- `receipt.c`: bounded causal receipt formatter enforcing `<= SCRY_MAX_RECEIPT_LINES` (39 lines, `< 40` lines) on default stdout, `--json` passthrough, and the 12-capability `scry verdict` claim-to-evidence table.
- `doctor.c`: local host readiness check (macOS version/arch, `jansson` version, binary/dylib discovery, non-intrusive `dlopen` TCC preflights gated by `SCRY_DOCTOR_NO_FRAMEWORKS=1`, and non-mutating `scryd` ping).
- `Makefile`: C11 build rules for `build/libscry_ipc.a`, `build/libscry_world.a`, `build/scryd`, and `build/scry`.

## Global Flags & Exit Codes

Global flags are accepted anywhere before or after the subcommand (stopping at `--` so target arguments passed to `open ... -- <args>` are never consumed):

- `--json`: emit a single valid JSON object on stdout with zero surrounding prose.
- `--session NAME`: target session name (default `default`).
- `--state-dir PATH`: override state directory (otherwise `SCRY_STATE_DIR` or `<worktree>/.run/scry`).
- `--socket PATH`: override Unix socket path (otherwise `SCRY_SOCKET` or resolved `scryd.sock`).
- `--verbose`: print untruncated receipt body lines.
- `-h`, `--help`: print CLI usage and exit `0`.

Exit codes:

- `0`: command succeeded (`ok: true`) with zero `FAIL`-severity findings.
- `1`: daemon error, rejected action (`ok: false`), IPC/startup failure, or any `FAIL`-severity finding.
- `2`: CLI argument or script parse error.

## Auto-Start Semantics

For daemon verbs, `scry` first attempts `scry_ipc_connect_unix(sock_path, 500)`. If no daemon is listening:

- `doctor` runs purely locally and never spawns `scryd`.
- `close` and `shutdown` report that no daemon is running and exit `0` without spawning `scryd`.
- All other daemon verbs locate `scryd` via `SCRY_DAEMON_BIN`, sibling directory of the running `scry` executable (`_NSGetExecutablePath`), or `PATH`, spawn `scryd --state-dir <state_dir> [--socket <sock>] --foreground` detached with logs redirected to `<state_dir>/scryd.log`, and poll with bounded backoff up to 3000 ms.

## Bounded Causal Receipt Invariant

Every default human-readable receipt reserves:

1. Line 1: `<OK|FAIL> <summary> · <duration_us>us · action #<id> · gen <gen>`
2. Middle lines (up to 35 lines): errors, semantic deltas, world `truth!=cache` warnings, findings with source locations, and verb-specific concise details (`see`, `status`, `why`, `trace`, `world show`, `verify`, `verdict`). If middle lines exceed the budget, line 35 prints `... (+N more lines; use scry trace or --json)`.
3. Bottom 3 lines: Fidelity Ledger (`stamp`, `verified=[...]`, `unverified=[...]`).

Total output never exceeds 39 lines (`SCRY_MAX_RECEIPT_LINES`).

## Build

From the repository root or `src/cli/` inside `nix develop "git+file://$PWD"`:

```sh
make -C src/cli scry
make -C src/cli all
```
