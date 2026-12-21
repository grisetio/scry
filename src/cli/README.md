# `scry` CLI (`src/cli/`)

`scry` is the stateless C11 command-line client for `scryd`. It speaks `scry-ipc` v1 (NDJSON over a worktree-scoped Unix domain socket), formats bounded causal receipts, and runs local host diagnostics (`scry doctor`) without linking AppKit or WindowServer.

## Module Layout

- `cli.h`: shared parsed-command struct (`ScryCliCommand`) and internal interfaces across parser, receipt formatter, doctor, and entrypoint.
- `cli_parse.c`: global-flag extractor, full verb grammar parser matching `ARCHITECTURE.md` §4 and `.work/slice3/contract-spec.md`, and line-oriented tokenizer/parser for `scry do`.
- `main.c`: state-dir and socket resolution, `scryd` auto-start with detached session (`setsid()`) and bounded backoff (3000 ms), NDJSON RPC transport, and exit status mapping.
- `receipt.c`: bounded causal receipt formatter enforcing `<= SCRY_MAX_RECEIPT_LINES` (39 lines, `< 40` lines) on default stdout, `--json` passthrough, and the 12-capability `scry verdict` claim-to-evidence table.
- `doctor.c`: local host readiness check (macOS version/arch, `jansson` version, binary/dylib discovery, the Scry.app host service report, and a non-mutating `scryd` ping).
- `host.c`: `scry host status|start|authorize|grants|revoke`, the shared Scry.app host report used by `doctor`, and the local receipt emitter for verbs that never reach `scryd`.
- `Makefile`: C11 build rules for `build/libscry_ipc.a`, `build/libscry_world.a`, `build/scryd`, and `build/scry`. It compiles `src/glass/glass_host_proto.c` and `src/glass/glass_peer_auth.c` straight into `$(OBJ)/glass/` so it never touches `src/glass/build/`. `OBJ`, `LIB_IPC`, `LIB_WORLD`, `BIN_SCRY`, `BIN_SCRYD` and `VARIANT_DEFS` are overridable, which is how `tests/cli/Makefile` builds the `-DSCRY_TEST_BUILD=1` variants without touching the shipped binaries.

## Global Flags & Exit Codes

Global flags are accepted anywhere before or after the subcommand (stopping at `--` so target arguments passed to `open ... -- <args>` are never consumed):

- `--json`: emit a single valid JSON object on stdout with zero surrounding prose.
- `--session NAME`: target session name (default `default`).
- `--state-dir PATH`: override state directory (otherwise `SCRY_STATE_DIR` or `<worktree>/.run/scry`).
- `--socket PATH`: override Unix socket path (otherwise `SCRY_SOCKET` or resolved `scryd.sock`).
- `--verbose`: print untruncated receipt body lines.
- `-h`, `--help`: print CLI usage and exit `0`.
- `--version`: print `scry 0.1.0` and exit `0`.

Exit codes:

- `0`: command succeeded (`ok: true`) with zero `FAIL`-severity findings.
- `1`: daemon error, rejected action (`ok: false`), IPC/startup failure, or any `FAIL`-severity finding.
- `2`: CLI argument or script parse error.

## Auto-Start Semantics

For daemon verbs, `scry` first attempts `scry_ipc_connect_unix(sock_path, 500)`. If no daemon is listening:

- `doctor` and `host ...` run purely locally and never spawn `scryd`.
- `close` and `shutdown` report that no daemon is running and exit `0` without spawning `scryd`.
- All other daemon verbs locate `scryd` via `scry_cli_resolve_daemon` (strictly the canonical sibling `scryd` beside `_NSGetExecutablePath` for a Team-signed `scry`, ignoring `SCRY_DAEMON_BIN` and `PATH`; `SCRY_DAEMON_BIN`, sibling directory, or `PATH` for ad-hoc development builds), spawn `scryd --state-dir <state_dir> [--socket <sock>] --foreground` detached with logs redirected to `<state_dir>/scryd.log`, and poll with bounded backoff up to 3000 ms. `scry doctor` uses the same resolver (matching auto-start strictly for Team-signed builds, while ad-hoc builds also check `./build/scryd`).

## Scry.app host service

Local Glass runs inside the signed Scry.app, which owns the TCC grants. The CLI talks to it directly only for local diagnostics and grant management. Sessions always go through `scryd`.

- `scry doctor` reports `data.host_service` from Scry.app's `host.status`, never from the CLI's own TCC state. `tcc.mode` is `host-service` (values from Scry.app), `host-not-running`, `app-missing`, `host-untrusted` or `skipped`. `stages["glass/host"]` and `stages["glass/local"]` carry `status`, `reason`, `code` and `recovery`. Blockers are reported in this order: installation and trust, missing installation, version, caller authorization, permissions, availability. `SCRY_DOCTOR_NO_FRAMEWORKS=1` skips the host query unless `SCRY_GLASS_HOST_SOCKET` is set. `fidelity.verified` is always empty.
- `scry host status` prints the same report and exits `0` when the host is reachable, trusted and version-compatible.
- `scry host start [--app PATH] [--wait-ms MS]` launches the selected installation with `/usr/bin/open -g -j -a <app> --args --background` and waits for a trusted `host.status`. It does nothing if the host is already running.
- `scry host authorize --target BIN [--attach greybox|blackbox] [--sandbox MODE] [--ttl-ms MS] [--wait-ms MS] (--token-out-fd N | --print-token)` asks Scry.app for a `timed` grant. One token sink is required so a token is never minted without a destination. `--token-out-fd` writes one line and closes the fd. The token is never shown in receipts unless `--print-token` is given.
- `scry host grants` and `scry host revoke <id>|--all` list and revoke grants. Tokens are stripped from the output.

### Tokens and daemon verification

- There is deliberately no `--auth-token` flag, because arguments are visible to every local process. Use `--auth-token-fd N` or `SCRY_GLASS_AUTH_TOKEN`. On startup `main.c` copies the env token, overwrites the value in `environ` and unsets it, so neither the auto-started `scryd` nor any other child inherits it. The token is spliced into the request JSON only on the wire, and both buffers are zeroed afterwards.
- Before every daemon RPC in `main.c` (except `shutdown`, which stays available to recover from a mismatched daemon; `scry doctor`'s non-sensitive `ping` reachability check also bypasses peer verification), the CLI inspects the process behind the `scryd` socket. It must share the CLI's euid and audit session, carry a valid code signature, and match the canonical `scryd` path from `scry_cli_resolve_daemon`. A Team-signed `scry` additionally requires `<bundle>.scryd` from the same team and restricts the expected path to its own sibling `scryd`. Otherwise the CLI exits `1` with `DAEMON_SIGNATURE_MISMATCH` without writing a byte.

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
