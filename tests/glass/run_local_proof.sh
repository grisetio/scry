#!/usr/bin/env bash
set -euo pipefail
umask 077

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
root=$(cd "$script_dir/../.." && pwd -P)
PLUTIL=/usr/bin/plutil
CODESIGN=/usr/bin/codesign

app=/Applications/Scry.app
scry=
fixture=
phase=mismatch
allow_live=0
token_fd=
ttl_ms=300000
verbose=0
keep=0
case "${SCRY_ALLOW_LIVE_HOST_PROOF:-0}" in
    1|true|yes) allow_live=1 ;;
esac

usage() {
    cat >&2 <<'USAGE'
usage: run_local_proof.sh [--app PATH] [--scry PATH] [--fixture PATH] [--phase mismatch|live|all]
                          [--allow-live-host-proof] [--auth-token-fd N] [--ttl-ms MS] [--keep] [--verbose]

  --app PATH                Scry.app that owns local Glass (default /Applications/Scry.app)
  --scry PATH               CLI to drive (default <app>/Contents/MacOS/scry)
  --fixture PATH            disposable target executable (default: build tests/probe/build/test_host_appkit)
  --phase mismatch          read-only checks and negative controls; posts no input and captures nothing (default)
  --phase live|all          live authorized session on the fixture; requires --allow-live-host-proof
  --allow-live-host-proof   opt in to real HID input and WindowServer capture of the fixture window
                            (same as SCRY_ALLOW_LIVE_HOST_PROOF=1)
  --auth-token-fd N         read a scoped grant token for --fixture from fd N instead of requesting consent
                            (SCRY_GLASS_AUTH_TOKEN is also accepted)
  --ttl-ms MS               grant TTL requested from Scry.app (default 300000)
  --keep                    keep the evidence directory even when every step passes
  --verbose                 print every receipt

exit status: 0 proof passed, 1 a step failed, 2 blocked (not opted in, host not ready, prerequisites missing), 64 usage
USAGE
}

need_value() {
    if [[ $# -lt 2 || -z "$2" ]]; then
        printf 'local-proof: %s requires a value\n' "$1" >&2
        usage
        exit 64
    fi
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --app) need_value "$@"; app=$2; shift 2 ;;
        --scry) need_value "$@"; scry=$2; shift 2 ;;
        --fixture) need_value "$@"; fixture=$2; shift 2 ;;
        --phase) need_value "$@"; phase=$2; shift 2 ;;
        --allow-live-host-proof) allow_live=1; shift ;;
        --auth-token-fd) need_value "$@"; token_fd=$2; shift 2 ;;
        --ttl-ms) need_value "$@"; ttl_ms=$2; shift 2 ;;
        --keep) keep=1; shift ;;
        --verbose) verbose=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) printf 'local-proof: unknown argument %s\n' "$1" >&2; usage; exit 64 ;;
    esac
done

case "$phase" in
    mismatch|live|all) ;;
    *) printf 'local-proof: --phase must be mismatch, live, or all, got %s\n' "$phase" >&2; exit 64 ;;
esac
[[ "$ttl_ms" =~ ^[0-9]+$ && "$ttl_ms" -gt 0 ]] || { printf 'local-proof: --ttl-ms must be a positive integer\n' >&2; exit 64; }
if [[ -n "$token_fd" && ! "$token_fd" =~ ^[0-9]+$ ]]; then
    printf 'local-proof: --auth-token-fd must be a file descriptor number\n' >&2
    exit 64
fi

if [[ "$phase" != mismatch && "$allow_live" -ne 1 ]]; then
    printf 'local-proof: BLOCKED (phase %s posts real HID events into and captures the disposable fixture window; re-run with --allow-live-host-proof or SCRY_ALLOW_LIVE_HOST_PROOF=1 once you accept that, or use --phase mismatch)\n' "$phase" >&2
    exit 2
fi

token=
if [[ -n "$token_fd" ]]; then
    IFS= read -r token <&"$token_fd" || true
    eval "exec $token_fd<&-"
    [[ -n "$token" ]] || { printf 'local-proof: fd %s produced no token\n' "$token_fd" >&2; exit 64; }
elif [[ -n "${SCRY_GLASS_AUTH_TOKEN:-}" ]]; then
    token=$SCRY_GLASS_AUTH_TOKEN
fi
unset SCRY_GLASS_AUTH_TOKEN
if [[ -n "$token" && -z "$fixture" ]]; then
    printf 'local-proof: a supplied token is scoped to one target; pass --fixture with the path it was authorized for\n' >&2
    exit 64
fi

if [[ ! -d "$app" ]]; then
    printf 'local-proof: BLOCKED (%s does not exist; install Scry.app or pass --app)\n' "$app" >&2
    exit 2
fi
app=$(cd "$app" && pwd -P)
scry=${scry:-$app/Contents/MacOS/scry}
if [[ ! -x "$scry" ]]; then
    printf 'local-proof: BLOCKED (%s is not executable)\n' "$scry" >&2
    exit 2
fi
scry=$(cd "$(dirname "$scry")" && pwd -P)/$(basename "$scry")

work=$(mktemp -d /tmp/scry-proof.XXXXXX)
mkdir -p "$work/r"
states=()
spawned=()
result=fail

cleanup() {
    local status=$?
    trap - EXIT INT TERM
    local s p
    for s in ${states[@]+"${states[@]}"}; do
        bounded 15 "$work/r/cleanup-shutdown" scry_env "$scry" --json --state-dir "$s" shutdown >/dev/null 2>&1 || true
    done
    for p in ${spawned[@]+"${spawned[@]}"}; do
        kill -TERM "$p" 2>/dev/null || true
    done
    token=
    if [[ "$keep" -eq 1 || "$result" != pass ]]; then
        printf 'local-proof: evidence kept in %s\n' "$work" >&2
    else
        rm -rf "$work"
    fi
    exit "$status"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

n_ok=0
n_fail=0
n_gap=0
step() {
    local status=$1 name=$2 detail=$3
    case "$status" in
        ok) n_ok=$((n_ok + 1)); printf 'ok   %s: %s\n' "$name" "$detail" ;;
        fail) n_fail=$((n_fail + 1)); printf 'FAIL %s: %s\n' "$name" "$detail" ;;
        gap) n_gap=$((n_gap + 1)); printf 'gap  %s: %s\n' "$name" "$detail" ;;
        info) printf 'info %s: %s\n' "$name" "$detail" ;;
    esac
}

bounded() {
    local secs=$1 out=$2
    shift 2
    "$@" >"$out" 2>"$out.err" &
    local pid=$! ticks=0 limit=$((secs * 10))
    while kill -0 "$pid" 2>/dev/null; do
        if [[ "$ticks" -ge "$limit" ]]; then
            kill -TERM "$pid" 2>/dev/null || true
            wait "$pid" 2>/dev/null || true
            return 124
        fi
        sleep 0.1
        ticks=$((ticks + 1))
    done
    wait "$pid"
}

scry_env() {
    exec /usr/bin/env -u SCRY_GLASS_AUTH_TOKEN -u SCRY_SESSION -u SCRY_STATE_DIR -u SCRY_SOCKET -u SCRY_DOCTOR_NO_FRAMEWORKS \
        -u SCRY_DISABLE_DEFAULT_APP_DISCOVERY -u SCRY_GLASS_HOST_SOCKET SCRY_APP_BUNDLE="$app" "$@"
}

rc=0
receipt() {
    local name=$1 secs=$2
    shift 2
    rc=0
    bounded "$secs" "$work/r/$name.json" scry_env "$@" || rc=$?
    if [[ "$verbose" -eq 1 ]]; then
        printf -- '--- %s (exit %d): %s\n' "$name" "$rc" "$*"
        cat "$work/r/$name.json"
        [[ -s "$work/r/$name.json.err" ]] && cat "$work/r/$name.json.err"
    fi
    return 0
}

receipt_token() {
    local name=$1 secs=$2
    shift 2
    rc=0
    bounded "$secs" "$work/r/$name.json" scry_env "$@" --auth-token-fd 3 3<<<"$token" || rc=$?
    if [[ "$verbose" -eq 1 ]]; then
        printf -- '--- %s (exit %d): %s --auth-token-fd 3\n' "$name" "$rc" "$*"
        cat "$work/r/$name.json"
        [[ -s "$work/r/$name.json.err" ]] && cat "$work/r/$name.json.err"
    fi
    return 0
}

R() { printf '%s' "$work/r/$1.json"; }
jraw() { "$PLUTIL" -extract "$2" raw -o - "$1" 2>/dev/null || true; }
jtype() { "$PLUTIL" -type "$2" "$1" 2>/dev/null || true; }
jtrue() { [[ "$(jtype "$1" "$2")" == bool && "$(jraw "$1" "$2")" == true ]]; }
jcount() {
    local t
    t=$(jtype "$1" "$2")
    if [[ "$t" == array || "$t" == dictionary ]]; then jraw "$1" "$2"; else printf 0; fi
}
jlist() {
    local i n
    n=$(jcount "$1" "$2")
    for ((i = 0; i < n; i++)); do
        printf '%s ' "$(jraw "$1" "$2.$i")"
    done
}
jhas() {
    local i n
    n=$(jcount "$1" "$2")
    for ((i = 0; i < n; i++)); do
        [[ "$(jraw "$1" "$2.$i")" == "$3" ]] && return 0
    done
    return 1
}
is_json() { [[ -s "$1" && "$(jtype "$1" result)" == dictionary ]]; }
receipt_ok() { [[ "$rc" -eq 0 || "$rc" -eq 1 ]] && is_json "$1" && jtrue "$1" ok; }
code_of() { jraw "$1" error.code; }
fail_closed_code() {
    case "$1" in
        HOST_*|DAEMON_SIGNATURE_MISMATCH|TCC_PREFLIGHT_DENIED) return 0 ;;
    esac
    return 1
}

pids_of() {
    /bin/ps -axo pid=,comm= | awk -v p="$1" '{ pid = $1; $1 = ""; sub(/^ +/, ""); if ($0 == p) print pid }' | sort -n
}

new_pids() {
    local before=$1 path=$2 p
    for p in $(pids_of "$path"); do
        [[ " $before " == *" $p "* ]] || printf '%s ' "$p"
    done
}

refused_without_launch() {
    local name=$1 path=$2 before=$3 expect=$4 mode=${5:-gap-ok} file
    file=$(R "$name")
    local code leaked
    code=$(code_of "$file")
    leaked=$(new_pids "$before" "$path")
    if [[ -n "$leaked" ]]; then
        for p in $leaked; do spawned+=("$p"); done
        step fail "$name" "left a running target process ($leaked) after the refused open"
    fi
    if [[ "$rc" -eq 0 ]] || jtrue "$file" ok; then
        step fail "$name" "open succeeded; expected a fail-closed refusal"
        return 1
    elif [[ -n "$expect" && "$code" == "$expect" ]]; then
        step ok "$name" "refused with $code; no target launched"
    elif [[ "$mode" == strict && -n "$expect" ]]; then
        step fail "$name" "refused with '${code:-none}', expected exact $expect"
        return 1
    elif fail_closed_code "$code"; then
        if [[ -n "$expect" ]]; then
            step gap "$name" "refused with $code before the $expect check could run; no target launched"
        else
            step ok "$name" "refused with $code; no target launched"
        fi
    else
        step fail "$name" "exited $rc with code '${code:-none}', not a fail-closed host code: $(head -c 300 "$file.err" | tr '\n' ' ')"
        return 1
    fi
}

new_state() {
    state=$work/$1
    mkdir -p "$state"
    states+=("$state")
}

print_readiness() {
    local f=$1 hs=result.data.host_service i n
    step info doctor.host_service "installed=$(jraw "$f" $hs.installed) app=$(jraw "$f" $hs.app_path) reachable=$(jraw "$f" $hs.reachable) peer_trusted=$(jraw "$f" $hs.peer_trusted) installation_match=$(jraw "$f" $hs.installation_match) version_compatible=$(jraw "$f" $hs.version_compatible) app_version=$(jraw "$f" $hs.app_version) launch_context=$(jraw "$f" $hs.launch_context)"
    step info doctor.signing "host mode=$(jraw "$f" $hs.signing.mode) identifier=$(jraw "$f" $hs.signing.identifier) team=$(jraw "$f" $hs.signing.team_id) hardened=$(jraw "$f" $hs.signing.hardened_runtime)"
    step info doctor.caller "identifier=$(jraw "$f" $hs.caller.identifier) mode=$(jraw "$f" $hs.caller.signing_mode) team=$(jraw "$f" $hs.caller.team_id) transport_authorized=$(jraw "$f" $hs.caller.transport_authorized) reject_reason=$(jraw "$f" $hs.caller.reject_reason)"
    step info doctor.tcc "mode=$(jraw "$f" result.data.tcc.mode) screen=$(jraw "$f" result.data.tcc.screen_capture) post=$(jraw "$f" result.data.tcc.post_event) listen=$(jraw "$f" result.data.tcc.listen_event) ax=$(jraw "$f" result.data.tcc.accessibility) missing=[$(jlist "$f" result.data.tcc.missing)]"
    step info doctor.display "online=$(jraw "$f" $hs.display.online) active=$(jraw "$f" $hs.display.active) asleep=$(jraw "$f" $hs.display.asleep) refresh_hz=$(jraw "$f" $hs.display.refresh_hz)"
    step info doctor.gui_session "on_console=$(jraw "$f" $hs.gui_session.on_console) login_done=$(jraw "$f" $hs.gui_session.login_done) screen_locked=$(jraw "$f" $hs.gui_session.screen_locked) lock_state_verified=$(jraw "$f" $hs.gui_session.lock_state_verified)"
    step info doctor.lease "state=$(jraw "$f" $hs.lease.state) busy=$(jraw "$f" $hs.lease.busy) tap_demonstrated=$(jraw "$f" $hs.lease.tap_demonstrated)"
    step info doctor.readiness "permissions_ready=$(jraw "$f" $hs.readiness.permissions_ready) availability_ready=$(jraw "$f" $hs.readiness.availability_ready) ready_for_session=$(jraw "$f" $hs.readiness.ready_for_session) stage glass/local=$(jraw "$f" 'result.data.stages.glass/local.status')"
    n=$(jcount "$f" $hs.readiness.blockers)
    for ((i = 0; i < n; i++)); do
        step info doctor.blocker "[$(jraw "$f" $hs.readiness.blockers.$i.code)] ($(jraw "$f" $hs.readiness.blockers.$i.dimension)) $(jraw "$f" $hs.readiness.blockers.$i.message)"
    done
    [[ -n "$(jraw "$f" $hs.blocker.code)" ]] && step info doctor.blocker "[$(jraw "$f" $hs.blocker.code)] $(jraw "$f" $hs.blocker.message)"
    [[ -n "$(jraw "$f" $hs.recovery)" ]] && step info doctor.recovery "$(jraw "$f" $hs.recovery)"
    [[ -n "$(jraw "$f" $hs.readiness.recovery)" ]] && step info doctor.recovery "$(jraw "$f" $hs.readiness.recovery)"
    return 0
}

plist_version=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' "$app/Contents/Info.plist" 2>/dev/null || true)
printf 'local-proof: phase=%s app=%s scry=%s evidence=%s\n' "$phase" "$app" "$scry" "$work"

if [[ -z "$fixture" ]]; then
    if bounded 600 "$work/r/fixture-build" make -C "$root/tests/probe" build/test_host_appkit; then
        fixture=$root/tests/probe/build/test_host_appkit
    else
        cat "$work/r/fixture-build" "$work/r/fixture-build.err" >&2
        printf 'local-proof: BLOCKED (cannot build the disposable fixture; run inside nix develop "git+file://%s")\n' "$root" >&2
        exit 2
    fi
fi
if [[ ! -f "$fixture" || ! -x "$fixture" ]]; then
    printf 'local-proof: BLOCKED (fixture %s is not an executable file)\n' "$fixture" >&2
    exit 2
fi
fixture=$(cd "$(dirname "$fixture")" && pwd -P)/$(basename "$fixture")
step info fixture "$fixture"

receipt cli-version 15 "$scry" --version
got=$(head -n 1 "$(R cli-version)")
stale=0
if [[ "$rc" -eq 0 && "$got" == "scry $plist_version" ]]; then
    step ok cli-version "'$got' matches Info.plist $plist_version"
else
    stale=1
    step fail cli-version "scry --version printed '${got:-$(head -c 200 "$(R cli-version).err" | tr '\n' ' ')}' (exit $rc); Info.plist says ${plist_version:-nothing}; this CLI predates the Scry.app host protocol or does not match the bundle"
    step info recovery "re-package and reinstall Scry.app from one build: just package-macos, then $root/packaging/macos/verify-install.sh --app $app"
fi

if [[ "$phase" != live ]]; then
    receipt direct-exec 15 "$app/Contents/MacOS/ScryApp" --list-permissions
    if [[ "$rc" -eq 0 ]]; then
        step ok direct-exec "ScryApp --list-permissions run directly (TCC attributed to this shell's responsible process, not LaunchServices Scry.app): $(tr '\n' ' ' <"$(R direct-exec)")"
    else
        step gap direct-exec "ScryApp --list-permissions exited $rc: $(head -c 300 "$(R direct-exec).err" | tr '\n' ' ')"
    fi

    new_state s0
    receipt doctor 60 "$scry" --json --state-dir "$state" doctor
    doctor=$(R doctor)
    host_reachable=0
    host_mode=
    if ! is_json "$doctor"; then
        step fail doctor "scry --json doctor did not print a JSON receipt (exit $rc): $(head -c 300 "$doctor.err" | tr '\n' ' ')"
    elif [[ "$(jtype "$doctor" result.data.host_service)" != dictionary ]]; then
        step fail doctor "receipt has no result.data.host_service; this scry predates the Scry.app host service"
    else
        print_readiness "$doctor"
        jtrue "$doctor" result.data.host_service.reachable && host_reachable=1
        host_mode=$(jraw "$doctor" result.data.host_service.signing.mode)
        step ok doctor "structured host_service, tcc, display, gui_session, caller, and readiness reported"
    fi
    if is_json "$doctor"; then
        if [[ "$(jtype "$doctor" result.fidelity.verified)" == array && "$(jcount "$doctor" result.fidelity.verified)" == 0 ]]; then
            step ok doctor.fidelity "verified=[] (preflight never claims a capability)"
        else
            step fail doctor.fidelity "fidelity.verified is '$(jlist "$doctor" result.fidelity.verified)'; doctor must report verified=[]"
        fi
    fi

    new_state s1
    open_state=$state
    if [[ "$stale" -eq 1 ]]; then
        step gap open-unauthorized "skipped: $scry does not speak the Scry.app host protocol, so an open could bypass it"
    else
        before=$(pids_of "$fixture" | tr '\n' ' ')
        receipt open-unauthorized 90 "$scry" --json --state-dir "$open_state" --session local-proof-unauth open "$fixture" --stage glass --host local --non-interactive
        refused_without_launch open-unauthorized "$fixture" "$before" "" || true
    fi

    adhoc_cli=$root/build/scry
    if [[ ! -x "$adhoc_cli" ]]; then
        step gap caller-mismatch "$adhoc_cli is absent; build it with just build to prove ad-hoc caller rejection"
    elif ! "$CODESIGN" -dv "$adhoc_cli" 2>&1 | grep -q '^Signature=adhoc'; then
        step gap caller-mismatch "$adhoc_cli is not ad-hoc signed; the ad-hoc caller rejection proof needs an ad-hoc CLI"
    elif [[ "$host_reachable" -ne 1 ]]; then
        step gap caller-mismatch "Scry.app host is not running; start it with \"$scry\" host start to prove HOST_CALLER_UNTRUSTED for $adhoc_cli"
    elif [[ "$host_mode" == ad-hoc || -z "$host_mode" ]]; then
        step gap caller-mismatch "the running Scry.app is ${host_mode:-of unknown signing}; caller rejection is only enforced by a Team-signed host"
    else
        new_state s2
        receipt doctor-adhoc 60 "$adhoc_cli" --json --state-dir "$state" doctor
        f=$(R doctor-adhoc)
        if is_json "$f" && ! jtrue "$f" result.data.host_service.transport_authorized; then
            step ok caller-mismatch "$adhoc_cli -> transport_authorized=false, blocker=$(jraw "$f" result.data.host_service.blocker.code), reason=$(jraw "$f" result.data.host_service.caller.reject_reason)"
        else
            step fail caller-mismatch "ad-hoc $adhoc_cli was not rejected by the Team-signed host (transport_authorized=$(jraw "$f" result.data.host_service.transport_authorized))"
        fi
    fi

    self_target=$app/Contents/MacOS/ScryApp
    if [[ "$stale" -eq 1 ]]; then
        step gap open-self "skipped: $scry does not speak the Scry.app host protocol"
    else
        before_self=$(pids_of "$self_target" | tr '\n' ' ')
        receipt open-self 90 "$scry" --json --state-dir "$open_state" --session local-proof-self open "$self_target" --stage glass --host local --non-interactive
        refused_without_launch open-self "$self_target" "$before_self" HOST_TARGET_FORBIDDEN || true
    fi
fi

if [[ "$phase" == mismatch ]]; then
    if [[ "$n_fail" -eq 0 ]]; then result=pass; fi
    printf 'local-proof: %s (phase mismatch; %d ok, %d failed, %d gaps; live phase not run, so no capability was exercised)\n' \
        "$([[ "$n_fail" -eq 0 ]] && printf PASS || printf FAIL)" "$n_ok" "$n_fail" "$n_gap"
    [[ "$n_fail" -eq 0 ]] || exit 1
    exit 0
fi

if [[ "$stale" -eq 1 ]]; then
    printf 'local-proof: BLOCKED (the CLI does not match the bundle version; fix cli-version first)\n' >&2
    exit 2
fi
new_state s3
receipt preflight 60 "$scry" --json --state-dir "$state" doctor
pre=$(R preflight)
if ! is_json "$pre" || ! jtrue "$pre" result.data.host_service.readiness.ready_for_session || ! jtrue "$pre" result.data.host_service.ready; then
    is_json "$pre" && print_readiness "$pre"
    printf 'local-proof: BLOCKED (Scry.app is not ready for a local Glass session; resolve every blocker above, then re-run; %d ok, %d failed, %d gaps so far)\n' "$n_ok" "$n_fail" "$n_gap" >&2
    exit 2
fi
step ok preflight "ready_for_session=true; capabilities remain unverified until exercised"

session=local-proof
grant_id=
if [[ -z "$token" ]]; then
    step info authorize "requesting a scoped grant for $fixture; approve it in Scry.app within 120 s"
    auth=$(R authorize)
    rc=0
    token=$(scry_env "$scry" --json --session "$session" host authorize --target "$fixture" --attach greybox \
        --sandbox deny-default --ttl-ms "$ttl_ms" --wait-ms 120000 --token-out-fd 3 3>&1 1>"$auth" 2>"$auth.err") || rc=$?
    if [[ "$rc" -ne 0 || -z "$token" ]]; then
        step fail authorize "no grant (exit $rc, code $(code_of "$auth")): $(jraw "$auth" error.message)"
        printf 'local-proof: BLOCKED (human consent was not granted)\n' >&2
        exit 2
    fi
    grant_id=$(jraw "$auth" result.data.grant_id)
    step ok authorize "grant $grant_id kind=$(jraw "$auth" result.data.kind) expires_in_ms=$(jraw "$auth" result.data.expires_in_ms)"
fi
[[ "$token" =~ ^[A-Za-z0-9._-]+$ ]] || { step fail authorize "token has an unexpected shape"; exit 1; }

new_state live1
s1=$state
before=$(pids_of "$fixture" | tr '\n' ' ')
receipt_token open 120 "$scry" --json --state-dir "$s1" --session "$session" open "$fixture" --stage glass --host local --non-interactive --sandbox deny-default
if ! receipt_ok "$(R open)" || ! jtrue "$(R open)" result.data.running; then
    step fail open "exit $rc, ok=$(jraw "$(R open)" ok), code $(code_of "$(R open)"): $(jraw "$(R open)" error.message)"
    exit 1
fi
open_grant_id=$(jraw "$(R open)" result.data.glass_host.grant_id)
if [[ -n "$open_grant_id" ]]; then grant_id=$open_grant_id; fi
for p in $(new_pids "$before" "$fixture"); do spawned+=("$p"); done
step ok open "local Glass session on $fixture (grant=${grant_id:-unknown}, target pids: ${spawned[*]:-unknown})"

see_ok() {
    receipt "$1" 60 "$scry" --json --state-dir "$s1" --session "$session" see
    receipt_ok "$(R "$1")"
}

if see_ok see; then
    f=$(R see)
    missing=
    for id in increment editor flag; do
        grep -q "\"$id\"" "$f" || missing+="$id "
    done
    caps=
    for c in geometry semantics; do jhas "$f" result.fidelity.verified "$c" || caps+="$c "; done
    if [[ -z "$missing" && -z "$caps" ]]; then
        step ok see "fixture identifiers increment, editor, flag found; verified=[$(jlist "$f" result.fidelity.verified)]"
    else
        step fail see "missing identifiers [${missing}] or unverified [${caps}]; verified=[$(jlist "$f" result.fidelity.verified)]"
    fi
else
    step fail see "exit $rc, code $(code_of "$(R see)")"
fi

marker=$work/r/film.marker
: >"$marker"
receipt film 60 "$scry" --json --state-dir "$s1" --session "$session" film --live --duration-ms 600
f=$(R film)
if ! receipt_ok "$f"; then
    step fail film "exit $rc, code $(code_of "$f"): $(jraw "$f" error.message)"
else
    frames=$(jcount "$f" result.data.frames)
    runs=$(jcount "$f" result.data.runs)
    manifest=$(jraw "$f" result.data.manifest_path)
    monotonic=1
    prev=-1
    for ((i = 0; i < frames; i++)); do
        t=$(jraw "$f" "result.data.frames.$i.display_time_ns")
        if [[ ! "$t" =~ ^[0-9]+$ || "$t" -le "$prev" ]]; then monotonic=0; fi
        prev=${t:-0}
    done
    problems=
    jtrue "$f" result.data.live_capture || problems+="live_capture!=true; "
    [[ "$frames" -ge 2 ]] || problems+="frames=$frames<2; "
    [[ "$monotonic" -eq 1 ]] || problems+="display_time_ns not strictly increasing; "
    [[ -n "$manifest" && -f "$manifest" && "$manifest" -nt "$marker" ]] || problems+="manifest '$manifest' missing or stale; "
    [[ "$runs" -ge 2 ]] || problems+="no pixel change across frames (runs=$runs); "
    detail="frames=$frames runs=$runs median_interval_ms=$(jraw "$f" result.data.median_interval_ms) dropped=$(jraw "$f" result.data.dropped_frames) gap_detected=$(jraw "$f" result.data.gap_detected) promotion_120hz_measured=$(jraw "$f" result.data.promotion_120hz_measured)"
    if [[ -z "$problems" ]]; then
        step ok film "live burst: $detail"
    else
        step fail film "${problems}$detail"
    fi
    if jhas "$f" result.fidelity.verified promotion_120hz; then
        step info film.promotion_120hz "verified on this display"
    else
        step gap film.promotion_120hz "not verified on this display; reported as unverified"
    fi
fi

receipt look 60 "$scry" --json --state-dir "$s1" --session "$session" look
f=$(R look)
if receipt_ok "$f"; then
    png=$(jraw "$f" result.data.frame.path)
    caps=
    for c in layer_pixels composited_glass; do jhas "$f" result.fidelity.verified "$c" || caps+="$c "; done
    if [[ -n "$png" && -f "$png" && "$(head -c 8 "$png" | od -An -tx1 | tr -d ' \n')" == 89504e470d0a1a0a ]] && [[ -z "$caps" ]]; then
        step ok look "WindowServer PNG $png; verified=[$(jlist "$f" result.fidelity.verified)]"
    else
        step fail look "png='$png' unverified [${caps}]; verified=[$(jlist "$f" result.fidelity.verified)]"
    fi
else
    step fail look "exit $rc, code $(code_of "$f")"
fi

act() {
    local name=$1 expect=$2
    shift 2
    receipt "$name" 60 "$scry" --json --state-dir "$s1" --session "$session" "$@"
    local f
    f=$(R "$name")
    if ! receipt_ok "$f"; then
        step fail "$name" "exit $rc, code $(code_of "$f"): $(jraw "$f" error.message)"
        return 0
    fi
    local hid=0
    jhas "$f" result.fidelity.verified hid_routing && hid=1
    if see_ok "$name-after" && grep -q -- "$expect" "$(R "$name-after")"; then
        if [[ "$hid" -eq 1 ]]; then
            step ok "$name" "HID event routed and fixture state shows '$expect'; deltas=$(jcount "$f" result.deltas)"
        else
            step fail "$name" "fixture state shows '$expect' but hid_routing is unverified"
        fi
    else
        step fail "$name" "fixture state never showed '$expect' (hid_routing verified=$hid)"
    fi
}
act click "Count 1" click id:increment
act type scry-local-proof type id:editor scry-local-proof

receipt verdict 60 "$scry" --json --state-dir "$s1" --session "$session" verdict
f=$(R verdict)
if receipt_ok "$f" && [[ "$(jcount "$f" result.fidelity.verified)" -gt 0 ]]; then
    step ok verdict "verified=[$(jlist "$f" result.fidelity.verified)]"
    step gap verdict.unverified "[$(jlist "$f" result.fidelity.unverified)]"
else
    step fail verdict "exit $rc, verified=[$(jlist "$f" result.fidelity.verified)]"
fi

new_state live2
s2=$state
before=$(pids_of "$fixture" | tr '\n' ' ')
receipt_token busy 90 "$scry" --json --state-dir "$s2" --session "$session" open "$fixture" --stage glass --host local --non-interactive --sandbox deny-default
refused_without_launch busy "$fixture" "$before" HOST_LEASE_BUSY strict || true
if see_ok busy-after; then
    step ok busy.session-intact "the first session still answers after the refused second open"
else
    step fail busy.session-intact "the first session stopped answering (code $(code_of "$(R busy-after)"))"
fi

other=$work/other/ScryProofFixture
mkdir -p "$(dirname "$other")"
cp -p "$fixture" "$other"
new_state live3
s3=$state
receipt_token scope 90 "$scry" --json --state-dir "$s3" --session "$session" open "$other" --stage glass --host local --non-interactive --sandbox deny-default
refused_without_launch scope "$other" "" HOST_AUTH_SCOPE_MISMATCH strict || true

if [[ -z "$grant_id" ]]; then
    step fail revoke "open receipt did not report glass_host.grant_id; refusing to revoke --all"
else
    receipt revoke 30 "$scry" --json --session "$session" host revoke "$grant_id"
    f=$(R revoke)
    if [[ "$rc" -eq 0 ]] && jtrue "$f" result.data.stopped_active_session; then
        step ok revoke "revoked grant $grant_id and stopped the active session"
    else
        step fail revoke "exit $rc, stopped_active_session=$(jraw "$f" result.data.stopped_active_session), code $(code_of "$f")"
    fi
fi
token=
receipt revoked-see 60 "$scry" --json --state-dir "$s1" --session "$session" see
code=$(code_of "$(R revoked-see)")
if [[ "$rc" -ne 0 ]] && ! jtrue "$(R revoked-see)" ok && [[ "$code" == HOST_AUTH_REVOKED ]]; then
    step ok revoked-see "refused with HOST_AUTH_REVOKED"
else
    step fail revoked-see "exit $rc, code '${code:-none}'; expected HOST_AUTH_REVOKED"
fi
receipt close 60 "$scry" --json --state-dir "$s1" --session "$session" close
if receipt_ok "$(R close)"; then step ok close "session closed"; else step gap close "close exited $rc (code $(code_of "$(R close)"))"; fi

released=0
for _ in 1 2 3 4 5 6 7 8 9 10; do
    receipt host-status 30 "$scry" --json host status
    f=$(R host-status)
    if jtrue "$f" result.data.reachable && [[ "$(jraw "$f" result.data.lease.state)" == released ]] && ! jtrue "$f" result.data.lease.busy; then
        released=1
        break
    fi
    sleep 0.3
done
if [[ "$released" -eq 1 ]]; then
    step ok restart "Scry.app still serves glass-host.sock with lease released and busy=false, ready for the next session"
else
    step fail restart "after revoke and close: reachable=$(jraw "$f" result.data.reachable) lease=$(jraw "$f" result.data.lease.state) busy=$(jraw "$f" result.data.lease.busy)"
fi

if [[ "$n_fail" -eq 0 ]]; then result=pass; fi
printf 'local-proof: %s (phase %s; %d ok, %d failed, %d gaps)\n' "$([[ "$n_fail" -eq 0 ]] && printf PASS || printf FAIL)" "$phase" "$n_ok" "$n_fail" "$n_gap"
[[ "$n_fail" -eq 0 ]]
