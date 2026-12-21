#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
export PYTHONDONTWRITEBYTECODE=1

verbose=0
build=1
for arg in "$@"; do
  case "$arg" in
    --verbose) verbose=1 ;;
    --static-only | --binary | --binary=*) build=0 ;;
  esac
done

run_step() {
  local label="$1"
  shift
  if [[ "$verbose" -eq 1 ]]; then
    "$@"
    return
  fi
  local output status
  set +e
  output="$("$@" 2>&1)"
  status=$?
  set -e
  if [[ "$status" -ne 0 ]]; then
    printf '%s\n' "$output" >&2
    printf 'calibration: FAIL (%s exited %d)\n' "$label" "$status" >&2
    exit "$status"
  fi
}

unit_flag=-q
[[ "$verbose" -eq 1 ]] && unit_flag=-v
run_step "validator self-tests" python3 -I -B -m unittest discover "$unit_flag" -s "$SCRIPT_DIR/selftest"

if [[ "$build" -eq 1 ]]; then
  run_step "make -C examples/seeded-app" make -C "$REPO_ROOT/examples/seeded-app"
fi

exec python3 -I "$SCRIPT_DIR/validate_calibration.py" "$@"
