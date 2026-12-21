#!/usr/bin/env bash
set -uo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
usage() {
    printf 'usage: run.sh [--verbose] [--calibration-only | --russet-only] [--case SLUG]... [--require-russet] [--russet-src PATH]\n' >&2
    exit 2
}

verbose_args=()
calibration=1
russet=1
cal_args=()
russet_args=()
while [[ -n "${1+set}" ]]; do
    case "$1" in
        --verbose) verbose_args=(--verbose) ;;
        --calibration-only) russet=0 ;;
        --russet-only) calibration=0 ;;
        --require-russet) russet_args+=(--require-russet) ;;
        --russet-src)
            [[ -n "${2+set}" ]] || usage
            russet_args+=(--russet-src "$2")
            shift
            ;;
        --russet-src=*) russet_args+=(--russet-src "${1#--russet-src=}") ;;
        --case)
            [[ -n "${2+set}" ]] || usage
            cal_args+=(--case "$2")
            shift
            ;;
        --case=*) cal_args+=(--case "${1#--case=}") ;;
        *) usage ;;
    esac
    shift
done
if [[ "$calibration" -eq 0 && "$russet" -eq 0 ]]; then
    printf 'run.sh: --calibration-only and --russet-only are mutually exclusive\n' >&2
    exit 2
fi

export PYTHONDONTWRITEBYTECODE=1
status=0
if [[ "$calibration" -eq 1 ]]; then
    python3 -I "$here/run_calibration.py" ${cal_args[@]+"${cal_args[@]}"} ${verbose_args[@]+"${verbose_args[@]}"}
    rc=$?
    [[ "$status" -eq 0 && "$rc" -ne 0 ]] && status=$rc
fi
if [[ "$russet" -eq 1 ]]; then
    python3 -I "$here/run_russet_proof.py" ${russet_args[@]+"${russet_args[@]}"} ${verbose_args[@]+"${verbose_args[@]}"}
    rc=$?
    [[ "$status" -eq 0 && "$rc" -ne 0 ]] && status=$rc
fi
exit "$status"
