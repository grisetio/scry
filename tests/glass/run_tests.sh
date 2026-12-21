#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
verbose=()
tier=all
for arg in "$@"; do
    case "$arg" in
        --verbose) verbose=(--verbose) ;;
        --unit) tier=unit ;;
        --host-check) tier=host ;;
        *) printf 'usage: %s [--verbose] [--unit | --host-check]\n' "$0" >&2; exit 2 ;;
    esac
done
mkdir -p build
log=$(mktemp build/glass-test.XXXXXXXX)
trap 'rm -f "$log"' EXIT
quiet() {
    if [[ -n ${verbose[*]} ]]; then
        "$@"
    else
        "$@" >"$log" 2>&1 || { status=$?; cat "$log" >&2; exit "$status"; }
    fi
}
build_daemons() {
    quiet make -C ../../src/glass all
    quiet make -C ../../src/vm all
}
if [[ $tier == host ]]; then
    build_daemons
    exec python3 -I -u test_daemons_ipc.py --host-check "${verbose[@]}"
fi
quiet make unit auth
./build/test_glass_unit "${verbose[@]}"
./build/test_glass_auth "${verbose[@]}"
./build/test_fidelity_conformance "${verbose[@]}"
./build/test_vm_unit "${verbose[@]}"
if [[ $tier == all ]]; then
    build_daemons
    quiet make -C ../../src/glass verify-macho verify-core-pure
    quiet make -C ../../src/vm verify-macho
    quiet make engine glassd-test
    ./build/test_glass_engine "${verbose[@]}"
    printf 'mach-o: scry-glassd, libscry_glass_core.a, libscry_auth.a, libscry_glass_engine.a, scry-vmd, libscry_vm_core.a verified (minos/sdk >= 15, framework-free cores)\n'
    python3 -I -u test_daemons_ipc.py "${verbose[@]}"
fi
