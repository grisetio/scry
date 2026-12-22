flake := "git+file://" + justfile_directory()

default:
    @just --list

[doc("Build core library, probe libraries, daemon, and CLI")]
[positional-arguments]
build *args:
    #!/usr/bin/env bash
    set -euo pipefail
    root='{{justfile_directory()}}'
    verbose=0
    for arg in "$@"; do
        case "$arg" in
            --verbose) verbose=1 ;;
            *) printf 'usage: just build [--verbose]\n' >&2; exit 2 ;;
        esac
    done
    log=$(mktemp "${TMPDIR:-/tmp}/scry-build.XXXXXXXX")
    trap 'rm -f "$log"' EXIT
    run_step() {
        local label="$1"
        shift
        if [[ "$verbose" -eq 1 ]]; then
            "$@"
            return
        fi
        if "$@" >"$log" 2>&1; then
            :
        else
            local status=$?
            cat "$log" >&2
            printf 'build: FAIL (%s exited %d)\n' "$label" "$status" >&2
            exit "$status"
        fi
    }
    run_step "libscry_core" make -C "$root/src/core" lib
    run_step "libscry_probe" make -C "$root/src/probe" all verify-macho
    run_step "scry-glassd" make -C "$root/src/glass" all verify-macho
    run_step "scry-vmd" make -C "$root/src/vm" all verify-macho
    run_step "scryd and scry" make -C "$root/src/cli" all
    if [[ "$verbose" -eq 0 ]]; then
        printf 'build: ok (libscry_core.a, libscry_probe.dylib, libscry_probe.a, scry-glassd, scry-vmd, scryd, scry)\n'
    fi

[doc("Format Nix files")]
fmt:
    nix fmt '{{flake}}' -- .

[doc("Check that no tracked code files contain comments")]
no-comments *args:
    #!/usr/bin/env bash
    set -euo pipefail
    unit_flag=-q
    [[ " {{args}} " == *" --verbose "* ]] && unit_flag=-v
    PYTHONDONTWRITEBYTECODE=1 python3 -I -m unittest discover "$unit_flag" -s '{{justfile_directory()}}/checks/no-comments'
    PYTHONDONTWRITEBYTECODE=1 python3 -I '{{justfile_directory()}}/checks/no-comments/check_no_comments.py' --root '{{justfile_directory()}}' --tracked {{args}}

[doc("Run all flake checks")]
check *args:
    nix flake check {{args}} '{{flake}}'

[doc("Run pure Tier 1 core and DSP unit tests")]
[positional-arguments]
test-core *args:
    #!/usr/bin/env bash
    set -euo pipefail
    root='{{justfile_directory()}}'
    verbose=0
    for arg in "$@"; do
        case "$arg" in
            --verbose) verbose=1 ;;
            *) printf 'usage: just test-core [--verbose]\n' >&2; exit 2 ;;
        esac
    done
    if [[ "$verbose" -eq 1 ]]; then
        make -C "$root/src/core" test-verbose
        exit 0
    fi
    log=$(mktemp "${TMPDIR:-/tmp}/scry-test-core.XXXXXXXX")
    trap 'rm -f "$log"' EXIT
    if make -C "$root/src/core" all >"$log" 2>&1; then
        :
    else
        status=$?
        cat "$log" >&2
        exit "$status"
    fi
    make --no-print-directory -s -C "$root/src/core" test

[doc("Run probe tests (--unit, --aqua, --verbose)")]
[positional-arguments]
test-probe *args:
    #!/usr/bin/env bash
    set -euo pipefail
    exec '{{justfile_directory()}}/tests/probe/run_tests.sh' ${@+"$@"}

[doc("Run pure Tier 1 CLI, daemon, and world tests")]
[positional-arguments]
test-cli *args:
    #!/usr/bin/env bash
    set -euo pipefail
    root='{{justfile_directory()}}'
    verbose=0
    for arg in "$@"; do
        [[ "$arg" == "--verbose" ]] && verbose=1
    done
    if [[ "$verbose" -eq 1 ]]; then
        make -C "$root/src/cli" all
        make -C "$root/tests/cli" all
    else
        log=$(mktemp "${TMPDIR:-/tmp}/scry-test-cli.XXXXXXXX")
        trap 'rm -f "$log"' EXIT
        if (make -C "$root/src/cli" all && make -C "$root/tests/cli" all) >"$log" 2>&1; then
            :
        else
            status=$?
            cat "$log" >&2
            exit "$status"
        fi
    fi
    PYTHONDONTWRITEBYTECODE=1 SCRY_DOCTOR_NO_FRAMEWORKS=1 python3 -I "$root/tests/cli/run_tests.py" --build "$root/build" ${@+"$@"}

[doc("Run glass and VM driver tests (--unit, --host-check, --verbose)")]
[positional-arguments]
test-glass *args:
    #!/usr/bin/env bash
    set -euo pipefail
    exec '{{justfile_directory()}}/tests/glass/run_tests.sh' ${@+"$@"}

[doc("Run glass and VM host capability doctor")]
[positional-arguments]
glass-doctor *args:
    #!/usr/bin/env bash
    set -euo pipefail
    exec '{{justfile_directory()}}/tests/glass/run_tests.sh' --host-check ${@+"$@"}

[doc("Run calibration validation suite")]
[positional-arguments]
test-calibration *args:
    #!/usr/bin/env bash
    set -euo pipefail
    exec '{{justfile_directory()}}/tests/calibration/run.sh' ${@+"$@"}

[doc("Build all components and seeded-app, then run integration tests")]
[positional-arguments]
test-integration *args:
    #!/usr/bin/env bash
    set -euo pipefail
    root='{{justfile_directory()}}'
    verbose=0
    build_args=()
    for arg in "$@"; do
        if [[ "$arg" == "--verbose" ]]; then
            verbose=1
            build_args=(--verbose)
        fi
    done
    just --justfile '{{justfile()}}' build ${build_args[@]+"${build_args[@]}"}
    if [[ "$verbose" -eq 1 ]]; then
        make -C "$root/examples/seeded-app" all
    else
        log=$(mktemp "${TMPDIR:-/tmp}/scry-seeded-app.XXXXXXXX")
        trap 'rm -f "$log"' EXIT
        if make -C "$root/examples/seeded-app" all >"$log" 2>&1; then
            :
        else
            status=$?
            cat "$log" >&2
            exit "$status"
        fi
    fi
    exec "$root/tests/integration/run.sh" ${@+"$@"}

[doc("Build the SwiftUI TCC onboarding companion app and AppIcon")]
[positional-arguments]
app *args:
    #!/usr/bin/env bash
    set -euo pipefail
    root='{{justfile_directory()}}'
    make -C "$root/apps/ScryApp" all ARGS="$*"

[doc("Run SwiftUI companion app tests (--doctors, --ui, --verbose)")]
[positional-arguments]
test-app *args:
    #!/usr/bin/env bash
    set -euo pipefail
    root='{{justfile_directory()}}'
    run_ui=0
    forward=()
    for arg in "$@"; do
        case "$arg" in
            --ui) run_ui=1 ;;
            *) forward+=("$arg") ;;
        esac
    done
    if [[ "$run_ui" -eq 1 ]]; then
        make -C "$root/apps/ScryApp" test-ui ARGS="${forward[*]-}"
    else
        make -C "$root/apps/ScryApp" test ARGS="${forward[*]-}"
    fi

[doc("Package Scry.app, .dmg, and .pkg under dist/")]
[positional-arguments]
package-macos *args:
    #!/usr/bin/env bash
    set -euo pipefail
    exec '{{justfile_directory()}}/packaging/macos/package.sh' --mode all --dist '{{justfile_directory()}}/dist' ${@+"$@"}

[doc("Run macOS packaging verification suite")]
[positional-arguments]
test-packaging *args:
    #!/usr/bin/env bash
    set -euo pipefail
    exec '{{justfile_directory()}}/tests/packaging/run.sh' ${@+"$@"}

[doc("Verify an installed Scry.app (--app, --allow-adhoc, --check-path, --check-host, --json, --verbose)")]
[positional-arguments]
verify-macos-install *args:
    #!/usr/bin/env bash
    set -euo pipefail
    exec '{{justfile_directory()}}/packaging/macos/verify-install.sh' ${@+"$@"}

[doc("Opt-in local Glass proof against Scry.app (--phase mismatch|live|all, --allow-live-host-proof)")]
[positional-arguments]
test-glass-local-proof *args:
    #!/usr/bin/env bash
    set -euo pipefail
    exec '{{justfile_directory()}}/tests/glass/run_local_proof.sh' ${@+"$@"}

[doc("Run all pure Tier 1 test suites")]
[positional-arguments]
test *args:
    #!/usr/bin/env bash
    set -euo pipefail
    verbose_args=()
    for arg in "$@"; do
        case "$arg" in
            --verbose) verbose_args=(--verbose) ;;
            *) printf 'usage: just test [--verbose]\n' >&2; exit 2 ;;
        esac
    done
    just --justfile '{{justfile()}}' no-comments ${verbose_args[@]+"${verbose_args[@]}"}
    just --justfile '{{justfile()}}' test-core ${verbose_args[@]+"${verbose_args[@]}"}
    just --justfile '{{justfile()}}' test-probe --unit ${verbose_args[@]+"${verbose_args[@]}"}
    just --justfile '{{justfile()}}' test-cli ${verbose_args[@]+"${verbose_args[@]}"}
    just --justfile '{{justfile()}}' test-glass --unit ${verbose_args[@]+"${verbose_args[@]}"}
    just --justfile '{{justfile()}}' test-calibration --static-only ${verbose_args[@]+"${verbose_args[@]}"}
