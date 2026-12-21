#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
verbose=()
tier=all
for arg in "$@"; do
    case "$arg" in
        --verbose) verbose=(--verbose) ;;
        --unit) tier=unit ;;
        --aqua) tier=aqua ;;
        *) printf 'usage: %s [--verbose] [--unit | --aqua]\n' "$0" >&2; exit 2 ;;
    esac
done
mkdir -p build
log=$(mktemp build/probe-test.XXXXXXXX)
trap 'rm -f "$log"' EXIT
build_target() {
    if [[ -n ${verbose[*]} ]]; then
        make "$@"
    else
        make "$@" >"$log" 2>&1 || { status=$?; cat "$log" >&2; exit "$status"; }
    fi
}
if [[ $tier != aqua ]]; then
    build_target unit
    ./build/test_probe_unit "${verbose[@]}"
fi
if [[ $tier != unit ]]; then
    build_target hosts
    build_target -C ../../src/probe verify-macho
    python3 -I -u test_probe_aqua.py "${verbose[@]}"
fi
