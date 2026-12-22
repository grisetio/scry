#!/bin/bash
set -euo pipefail
umask 077

CODESIGN=/usr/bin/codesign
PLISTBUDDY=/usr/libexec/PlistBuddy
PLUTIL=/usr/bin/plutil
REALPATH=/bin/realpath
STAT=/usr/bin/stat

min_os=15.0
devid_ca_oid=1.2.840.113635.100.6.2.6
devid_leaf_oid=1.2.840.113635.100.6.1.13

self_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
case "$self_dir" in
    */Contents/share/scry) default_app=${self_dir%/Contents/share/scry} ;;
    *) default_app=/Applications/Scry.app ;;
esac

app=$default_app
bundle_id=io.griset.scry
expected_team=
allow_adhoc=0
allow_dev_identity=0
allow_version_mismatch=0
check_path=0
check_host=0
json=0
verbose=0

usage() {
    cat >&2 <<'USAGE'
usage: verify-install.sh [--app PATH] [--bundle-id ID] [--expected-team TEAMID] [--allow-adhoc]
                         [--allow-development-identity] [--allow-version-mismatch]
                         [--check-path] [--check-host] [--json] [--verbose]

  --app PATH                    Scry.app to verify (default: the bundle containing this script, else /Applications/Scry.app)
  --bundle-id ID                expected CFBundleIdentifier and signing identifier prefix (default io.griset.scry)
  --expected-team TEAMID        require this Team ID on every signed component
  --allow-adhoc                 accept an all ad-hoc bundle and report the TCC persistence gap
  --allow-development-identity  accept a Team-signed bundle that is not signed by a Developer ID Application certificate
  --allow-version-mismatch      report Info.plist, scry, and ScryApp version differences as gaps instead of failures
  --check-path                  require `command -v scry` to resolve to <app>/Contents/MacOS/scry
  --check-host                  require `scry --json doctor` to report a reachable, matching, authorized, ready host
  --json                        print one JSON object instead of text
  --verbose                     print passing checks too

exit status: 0 verified, 1 a check failed, 2 usage error
USAGE
}

need_value() {
    if [[ $# -lt 2 || -z "$2" ]]; then
        printf 'verify-install: %s requires a value\n' "$1" >&2
        usage
        exit 2
    fi
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --app) need_value "$@"; app=$2; shift 2 ;;
        --app=*) app=${1#--app=}; shift ;;
        --bundle-id) need_value "$@"; bundle_id=$2; shift 2 ;;
        --bundle-id=*) bundle_id=${1#--bundle-id=}; shift ;;
        --expected-team) need_value "$@"; expected_team=$2; shift 2 ;;
        --expected-team=*) expected_team=${1#--expected-team=}; shift ;;
        --allow-adhoc) allow_adhoc=1; shift ;;
        --allow-development-identity) allow_dev_identity=1; shift ;;
        --allow-version-mismatch) allow_version_mismatch=1; shift ;;
        --check-path) check_path=1; shift ;;
        --check-host) check_host=1; shift ;;
        --json) json=1; shift ;;
        --verbose) verbose=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) printf 'verify-install: unknown argument %s\n' "$1" >&2; usage; exit 2 ;;
    esac
done

[[ "$bundle_id" =~ ^[A-Za-z0-9-]+(\.[A-Za-z0-9-]+)+$ ]] || { printf 'verify-install: --bundle-id must be reverse-DNS, got %s\n' "$bundle_id" >&2; exit 2; }
if [[ -n "$expected_team" && ! "$expected_team" =~ ^[A-Z0-9]{10}$ ]]; then
    printf 'verify-install: --expected-team must be a 10-character Team ID, got %s\n' "$expected_team" >&2
    exit 2
fi

tmp=$(mktemp -d "${TMPDIR:-/tmp}/scry-verify-install.XXXXXXXX")
mkdir -p "$tmp/home"
cleanup() {
    local status=$?
    trap - EXIT INT TERM
    rm -rf "$tmp"
    exit "$status"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

rec_status=()
rec_name=()
rec_detail=()
recovery=()
failures=0
gaps=0

record() {
    rec_status+=("$1")
    rec_name+=("$2")
    rec_detail+=("$3")
    case "$1" in
        fail) failures=$((failures + 1)) ;;
        gap) gaps=$((gaps + 1)) ;;
    esac
}
ok() { record ok "$1" "$2"; }
fail() { record fail "$1" "$2"; }
gap() { record gap "$1" "$2"; }
recover() {
    local r
    for r in ${recovery[@]+"${recovery[@]}"}; do
        [[ "$r" == "$1" ]] && return 0
    done
    recovery+=("$1")
}

json_str() {
    local s
    s=$(printf '%s' "$1" | LC_ALL=C tr -d '\000-\010\013\014\016-\037')
    s=${s//\\/\\\\}
    s=${s//\"/\\\"}
    s=${s//$'\n'/\\n}
    s=${s//$'\r'/\\r}
    s=${s//$'\t'/\\t}
    printf '"%s"' "$s"
}

bounded() {
    local secs=$1 out=$2
    shift 2
    "$@" >"$out" 2>"$out.err" &
    local pid=$! ticks=0 limit=$((secs * 10)) status
    while kill -0 "$pid" 2>/dev/null; do
        if [[ "$ticks" -ge "$limit" ]]; then
            kill -TERM "$pid" 2>/dev/null || true
            wait "$pid" 2>/dev/null || true
            return 124
        fi
        sleep 0.1
        ticks=$((ticks + 1))
    done
    if wait "$pid"; then
        return 0
    else
        status=$?
        return "$status"
    fi
}

clean_run() {
    local secs=$1 out=$2
    shift 2
    bounded "$secs" "$out" /usr/bin/env -i PATH=/usr/bin:/bin:/usr/sbin:/sbin HOME="$tmp/home" TMPDIR="$tmp" LANG=C "$@"
}

ver_norm() {
    local IFS=.
    local parts=($1) out=() i
    for i in 0 1 2; do
        out+=("${parts[$i]:-0}")
    done
    printf '%d.%d.%d' "${out[0]}" "${out[1]}" "${out[2]}"
}

ver_cmp() {
    local a b IFS=.
    a=($(ver_norm "$1"))
    b=($(ver_norm "$2"))
    local i
    for i in 0 1 2; do
        if [[ "${a[$i]}" -lt "${b[$i]}" ]]; then printf -- '-1'; return; fi
        if [[ "${a[$i]}" -gt "${b[$i]}" ]]; then printf '1'; return; fi
    done
    printf '0'
}

mode_of() {
    "$STAT" -f %Lp "$1" 2>/dev/null || printf 'missing'
}

plist_value() {
    "$PLISTBUDDY" -c "Print :$2" "$1" 2>/dev/null || true
}

jraw() {
    "$PLUTIL" -extract "$2" raw -o - "$1" 2>/dev/null || true
}

jtype() {
    "$PLUTIL" -type "$2" "$1" 2>/dev/null || true
}

jtrue() {
    [[ "$(jtype "$1" "$2")" == bool && "$(jraw "$1" "$2")" == true ]]
}

emit() {
    local i signature=$1 team=$2
    if [[ "$json" -eq 1 ]]; then
        printf '{"ok":%s,"app":%s,"bundle_id":%s,"signature":{"mode":%s,"team_id":%s},"failures":%d,"gaps":%d,"checks":[' \
            "$([[ "$failures" -eq 0 ]] && printf true || printf false)" "$(json_str "$app")" "$(json_str "$bundle_id")" \
            "$(json_str "$signature")" "$(json_str "$team")" "$failures" "$gaps"
        for ((i = 0; i < ${#rec_name[@]}; i++)); do
            [[ "$i" -gt 0 ]] && printf ','
            printf '{"name":%s,"status":%s,"detail":%s}' "$(json_str "${rec_name[$i]}")" "$(json_str "${rec_status[$i]}")" "$(json_str "${rec_detail[$i]}")"
        done
        printf '],"recovery":['
        for ((i = 0; i < ${#recovery[@]}; i++)); do
            [[ "$i" -gt 0 ]] && printf ','
            json_str "${recovery[$i]}"
        done
        printf ']}\n'
    else
        for ((i = 0; i < ${#rec_name[@]}; i++)); do
            if [[ "$verbose" -eq 1 || "${rec_status[$i]}" != ok ]]; then
                printf '%s: %s: %s\n' "${rec_status[$i]}" "${rec_name[$i]}" "${rec_detail[$i]}"
            fi
        done
        for ((i = 0; i < ${#recovery[@]}; i++)); do
            printf 'recovery: %s\n' "${recovery[$i]}"
        done
        if [[ "$failures" -eq 0 ]]; then
            printf 'verify-install: PASS (%d checks, %d gaps; %s; signature %s%s)\n' "${#rec_name[@]}" "$gaps" "$app" "$signature" "${team:+ team $team}"
        else
            printf 'verify-install: FAIL (%d of %d checks failed, %d gaps; %s)\n' "$failures" "${#rec_name[@]}" "$gaps" "$app"
        fi
    fi
    [[ "$failures" -eq 0 ]]
}

if [[ ! -d "$app" ]]; then
    fail bundle "$app does not exist or is not a directory"
    recover "install Scry.app (open the Scry .dmg or .pkg) or pass --app /path/to/Scry.app"
    emit unknown "" || exit 1
fi
app=$(cd "$app" && pwd -P)
contents=$app/Contents
plist=$contents/Info.plist
repackage="re-package and reinstall Scry.app: SCRY_KEYCHAIN=<keychain> SCRY_CODESIGN_IDENTITY='Developer ID Application: <NAME> (<TEAMID>)' just package-macos"

if [[ -f "$plist" ]] && "$PLUTIL" -lint "$plist" >/dev/null 2>&1; then
    ok info-plist "Info.plist lints"
else
    fail info-plist "Contents/Info.plist is missing or does not lint"
fi
plist_id=$(plist_value "$plist" CFBundleIdentifier)
plist_exec=$(plist_value "$plist" CFBundleExecutable)
plist_version=$(plist_value "$plist" CFBundleShortVersionString)
plist_min=$(plist_value "$plist" LSMinimumSystemVersion)
if [[ "$plist_id" == "$bundle_id" ]]; then
    ok bundle-id "CFBundleIdentifier=$plist_id"
else
    fail bundle-id "CFBundleIdentifier is '${plist_id:-absent}', expected $bundle_id"
fi
if [[ "$plist_exec" == ScryApp ]]; then
    ok bundle-executable "CFBundleExecutable=ScryApp"
else
    fail bundle-executable "CFBundleExecutable is '${plist_exec:-absent}', expected ScryApp"
fi

executables=(Contents/MacOS/ScryApp Contents/MacOS/scry Contents/MacOS/scryd Contents/MacOS/scry-glassd Contents/MacOS/scry-vmd Contents/lib/libscry_probe.dylib Contents/share/scry/verify-install.sh)
for rel in "${executables[@]}"; do
    path=$app/$rel
    if [[ -L "$path" ]]; then
        fail "layout:$rel" "is a symlink; the bundle must contain the file itself"
    elif [[ ! -f "$path" ]]; then
        fail "layout:$rel" "missing"
    elif [[ "$(mode_of "$path")" != 755 ]]; then
        fail "layout:$rel" "mode is $(mode_of "$path"), expected 755"
    else
        ok "layout:$rel" "present, mode 755"
    fi
done
if [[ -f "$contents/share/scry/scry-vmd.entitlements" ]]; then
    ok "layout:Contents/share/scry/scry-vmd.entitlements" "present"
else
    fail "layout:Contents/share/scry/scry-vmd.entitlements" "missing"
fi
if [[ -e "$contents/MacOS/ScryApp" && -e "$contents/MacOS/scry" ]] \
    && [[ "$("$STAT" -f %d:%i "$contents/MacOS/ScryApp")" == "$("$STAT" -f %d:%i "$contents/MacOS/scry")" ]]; then
    fail layout:inodes "Contents/MacOS/ScryApp and Contents/MacOS/scry are the same file"
fi

vendored=()
if [[ -d "$contents/lib" ]]; then
    for path in "$contents/lib"/*.dylib; do
        [[ -e "$path" ]] || continue
        name=${path##*/}
        [[ "$name" == libscry_probe.dylib ]] && continue
        vendored+=("Contents/lib/$name")
        if [[ "$(mode_of "$path")" == 755 && ! -L "$path" ]]; then
            ok "layout:Contents/lib/$name" "vendored dylib present, mode 755"
        else
            fail "layout:Contents/lib/$name" "vendored dylib mode is $(mode_of "$path") or is a symlink, expected a 755 file"
        fi
    done
fi

if "$CODESIGN" --verify --deep --strict --verbose=2 "$app" >"$tmp/deep.log" 2>&1; then
    ok codesign-deep "codesign --verify --deep --strict passes"
else
    fail codesign-deep "codesign --verify --deep --strict failed: $(tr '\n' ' ' <"$tmp/deep.log")"
    recover "$repackage"
fi

components=(".|$bundle_id" "Contents/MacOS/ScryApp|$bundle_id" "Contents/MacOS/scry|$bundle_id.scry" "Contents/MacOS/scryd|$bundle_id.scryd" "Contents/MacOS/scry-glassd|$bundle_id.scry-glassd" "Contents/MacOS/scry-vmd|$bundle_id.scry-vmd" "Contents/lib/libscry_probe.dylib|$bundle_id.libscry_probe")
for rel in ${vendored[@]+"${vendored[@]}"}; do
    components+=("$rel|")
done

adhoc_count=0
team_count=0
unsigned_count=0
teams=()
comp_team=()
comp_rel=()
comp_id=()
for entry in "${components[@]}"; do
    rel=${entry%%|*}
    want=${entry#*|}
    if [[ "$rel" == . ]]; then
        path=$app
        label=Scry.app
    else
        path=$app/$rel
        label=$rel
    fi
    [[ -e "$path" ]] || continue
    if ! "$CODESIGN" -dv --verbose=4 "$path" >"$tmp/sig.log" 2>&1; then
        fail "signature:$label" "unsigned or unreadable signature: $(tr '\n' ' ' <"$tmp/sig.log")"
        unsigned_count=$((unsigned_count + 1))
        recover "$repackage"
        continue
    fi
    ident=$(sed -n 's/^Identifier=//p' "$tmp/sig.log" | head -n 1)
    team=$(sed -n 's/^TeamIdentifier=//p' "$tmp/sig.log" | head -n 1)
    flags=$(sed -n 's/^CodeDirectory .*flags=\(0x[0-9a-fA-F]*([^)]*)\).*/\1/p' "$tmp/sig.log" | head -n 1)
    if grep -q '^Signature=adhoc' "$tmp/sig.log"; then
        adhoc_count=$((adhoc_count + 1))
        team=
        kind=ad-hoc
    elif [[ -n "$team" && "$team" != "not set" ]]; then
        team_count=$((team_count + 1))
        kind=team
    else
        unsigned_count=$((unsigned_count + 1))
        fail "signature:$label" "signature has no Team ID and is not ad-hoc"
        continue
    fi
    if "$CODESIGN" --verify --strict --verbose=2 "$path" >"$tmp/verify.log" 2>&1; then
        :
    else
        fail "signature:$label" "codesign --verify --strict failed: $(tr '\n' ' ' <"$tmp/verify.log")"
        recover "$repackage"
        continue
    fi
    if [[ -n "$want" && "$ident" != "$want" ]]; then
        fail "signature:$label" "identifier is '$ident', expected '$want'"
        recover "$repackage"
        continue
    fi
    if [[ "$kind" == team ]]; then
        if [[ "$flags" != *runtime* ]]; then
            fail "signature:$label" "Team-signed without the hardened runtime (flags ${flags:-none})"
            recover "$repackage"
            continue
        fi
        found=0
        for t in ${teams[@]+"${teams[@]}"}; do
            [[ "$t" == "$team" ]] && found=1
        done
        [[ "$found" -eq 1 ]] || teams+=("$team")
    fi
    comp_rel+=("$path")
    comp_id+=("$ident")
    comp_team+=("$team")
    ok "signature:$label" "identifier=$ident ${kind}${team:+ team=$team} flags=${flags:-none}"
done

signature_mode=unknown
team_id=
if [[ "$unsigned_count" -gt 0 ]]; then
    signature_mode=unsigned
elif [[ "$adhoc_count" -gt 0 && "$team_count" -gt 0 ]]; then
    signature_mode=mixed
    fail signing-authority "mixed signing: $adhoc_count ad-hoc and $team_count Team-signed components; every component must share one signing authority"
    recover "$repackage"
elif [[ "$adhoc_count" -gt 0 ]]; then
    signature_mode=ad-hoc
    if [[ "$allow_adhoc" -eq 1 ]]; then
        gap signing-authority "ad-hoc signature does not preserve TCC grants across rebuilds; Scry.app refuses auth.* and session.open from ad-hoc builds"
    else
        fail signing-authority "all $adhoc_count components are ad-hoc signed; local Glass needs a stable Team-signed identity so TCC grants survive upgrades (pass --allow-adhoc for development bundles)"
        recover "$repackage"
    fi
elif [[ "$team_count" -gt 0 ]]; then
    signature_mode=team
    if [[ "${#teams[@]}" -ne 1 ]]; then
        fail signing-authority "components are signed by different Team IDs: ${teams[*]}"
        recover "$repackage"
    else
        team_id=${teams[0]}
        if [[ -n "$expected_team" && "$team_id" != "$expected_team" ]]; then
            fail signing-authority "Team ID is $team_id, expected $expected_team"
            recover "$repackage"
        else
            ok signing-authority "all $team_count components share Team ID $team_id with the hardened runtime"
        fi
        devid_missing=()
        anchor_failed=0
        for ((i = 0; i < ${#comp_rel[@]}; i++)); do
            path=${comp_rel[$i]}
            ident=${comp_id[$i]}
            base="anchor apple generic and certificate leaf[subject.OU] = \"$team_id\""
            if [[ -n "$ident" ]]; then
                base="identifier \"$ident\" and $base"
            fi
            if ! "$CODESIGN" --verify --strict -R "=$base" "$path" >"$tmp/req.log" 2>&1; then
                fail "anchor:${path#$app/}" "does not satisfy '$base': $(tr '\n' ' ' <"$tmp/req.log")"
                recover "$repackage"
                anchor_failed=1
                continue
            fi
            if ! "$CODESIGN" --verify --strict -R "=$base and certificate 1[field.$devid_ca_oid] and certificate leaf[field.$devid_leaf_oid]" "$path" >/dev/null 2>&1; then
                devid_missing+=("${path#$app/}")
            fi
        done
        if [[ "$anchor_failed" -eq 1 ]]; then
            :
        elif [[ "${#devid_missing[@]}" -eq 0 ]]; then
            ok anchor "every component satisfies anchor apple generic, subject.OU=$team_id, and the Developer ID Application certificate markers"
        elif [[ "$allow_dev_identity" -eq 1 ]]; then
            gap anchor "not signed with a Developer ID Application certificate: ${devid_missing[*]}; Gatekeeper and notarization are not covered"
        else
            fail anchor "not signed with a Developer ID Application certificate: ${devid_missing[*]} (pass --allow-development-identity for Apple Development signing)"
            recover "$repackage"
        fi
        if "$CODESIGN" -d -r- "$app" >"$tmp/dr.log" 2>&1; then
            dr=$(sed -n 's/^designated => //p' "$tmp/dr.log")
            if [[ "$dr" == *"identifier \"$bundle_id\""* ]] && [[ "$dr" =~ leaf\[subject\.OU\][[:space:]]*=[[:space:]]*\"?$team_id\"? ]]; then
                ok designated-requirement "Scry.app requirement anchors identifier \"$bundle_id\" and subject.OU=$team_id"
            else
                fail designated-requirement "Scry.app designated requirement does not anchor identifier \"$bundle_id\" and subject.OU=$team_id: $dr"
                recover "$repackage"
            fi
        else
            fail designated-requirement "cannot read the designated requirement: $(tr '\n' ' ' <"$tmp/dr.log")"
        fi
    fi
fi

vmd=$contents/MacOS/scry-vmd
if [[ -f "$vmd" ]]; then
    if "$CODESIGN" -d --entitlements - --xml "$vmd" >"$tmp/vmd.plist" 2>/dev/null \
        && [[ "$("$PLISTBUDDY" -c 'Print :com.apple.security.virtualization' "$tmp/vmd.plist" 2>/dev/null)" == true ]]; then
        ok entitlement:scry-vmd "com.apple.security.virtualization=true"
    else
        fail entitlement:scry-vmd "signed scry-vmd lacks com.apple.security.virtualization=true"
        recover "$repackage"
    fi
fi

otool_bin=$(command -v otool 2>/dev/null || true)
if [[ -n "$otool_bin" && -f "$contents/MacOS/scry" ]] && "$otool_bin" -h "$contents/MacOS/scry" >/dev/null 2>&1; then
    machos=()
    for rel in "${executables[@]}"; do
        [[ "$rel" == *.sh ]] && continue
        [[ -f "$app/$rel" ]] && machos+=("$rel")
    done
    for rel in ${vendored[@]+"${vendored[@]}"}; do
        machos+=("$rel")
    done
    for rel in "${machos[@]}"; do
        path=$app/$rel
        first_party=1
        for v in ${vendored[@]+"${vendored[@]}"}; do
            [[ "$v" == "$rel" ]] && first_party=0
        done
        "$otool_bin" -l "$path" >"$tmp/l.log" 2>&1 || { fail "macho:$rel" "otool -l failed"; continue; }
        minos=$(awk '$1 == "cmd" { m = ($2 == "LC_BUILD_VERSION"); v = ($2 == "LC_VERSION_MIN_MACOSX"); next } m && $1 == "minos" { print $2; m = 0 } v && $1 == "version" { print $2; v = 0 }' "$tmp/l.log" | sort -u)
        problems=()
        if [[ -z "$minos" ]]; then
            problems+=("no LC_BUILD_VERSION")
        fi
        for m in $minos; do
            if [[ "$first_party" -eq 1 && "$(ver_cmp "$m" "$min_os")" != 0 ]]; then
                problems+=("minos $m, expected $min_os")
            elif [[ "$first_party" -eq 0 && "$(ver_cmp "$m" "${plist_min:-$min_os}")" == 1 ]]; then
                problems+=("minos $m exceeds LSMinimumSystemVersion ${plist_min:-$min_os}")
            fi
        done
        own_ids=$("$otool_bin" -D "$path" 2>/dev/null | awk 'NR > 1 && !/:$/ { print $1 }')
        deps=$("$otool_bin" -L "$path" 2>/dev/null | awk '/^\t/ { print $1 }' | sort -u)
        for dep in $deps; do
            if [[ -n "$own_ids" ]] && grep -Fxq -- "$dep" <<<"$own_ids"; then
                continue
            fi
            case "$dep" in
                /usr/lib/*|/System/*) ;;
                /nix/store/*) problems+=("loads $dep from the Nix store") ;;
                @rpath/*) problems+=("loads $dep through @rpath") ;;
                @loader_path/*)
                    target="${path%/*}/${dep#@loader_path/}"
                    resolved=$("$REALPATH" "$target" 2>/dev/null || true)
                    if [[ -z "$resolved" || ! -f "$resolved" ]]; then
                        problems+=("$dep does not resolve")
                    elif [[ "$resolved" != "$contents/lib/"* ]]; then
                        problems+=("$dep resolves outside Contents/lib ($resolved)")
                    fi
                    ;;
                *) problems+=("loads $dep outside the bundle") ;;
            esac
        done
        rpaths=$(awk '$1 == "cmd" { r = ($2 == "LC_RPATH"); next } r && $1 == "path" { print $2; r = 0 }' "$tmp/l.log" | sort -u)
        for rp in $rpaths; do
            case "$rp" in
                @*|/usr/lib/*|/System/*) ;;
                *) problems+=("absolute LC_RPATH $rp") ;;
            esac
        done
        if [[ "${#problems[@]}" -eq 0 ]]; then
            ok "macho:$rel" "minos $(printf '%s' "$minos" | tr '\n' ' ' | sed 's/ $//'); load commands stay inside the bundle"
        else
            fail "macho:$rel" "$(printf '%s; ' "${problems[@]}" | sed 's/; $//')"
            recover "$repackage"
        fi
    done
else
    gap macho "otool is unavailable (install the Xcode Command Line Tools); LC_BUILD_VERSION and load commands were not inspected"
fi

version_issue() {
    if [[ "$allow_version_mismatch" -eq 1 ]]; then
        gap "$1" "$2"
    else
        fail "$1" "$2"
        recover "install matching builds: re-package Scry.app from one build so Info.plist, scry, and ScryApp report the same version"
    fi
}

if [[ -z "$plist_version" ]]; then
    version_issue version:info-plist "CFBundleShortVersionString is absent"
else
    if [[ -x "$contents/MacOS/scry" ]]; then
        if clean_run 10 "$tmp/scry-version" "$contents/MacOS/scry" --version; then
            got=$(head -n 1 "$tmp/scry-version")
            if [[ "$got" == "scry $plist_version" ]]; then
                ok version:scry "scry --version prints '$got'"
            else
                version_issue version:scry "scry --version prints '$got', Info.plist says $plist_version"
            fi
        else
            version_issue version:scry "scry --version exited $? ($(head -c 200 "$tmp/scry-version.err" | tr '\n' ' ')); cannot prove parity with Info.plist $plist_version"
        fi
    fi
    if [[ -x "$contents/MacOS/ScryApp" ]]; then
        if clean_run 10 "$tmp/app-version" "$contents/MacOS/ScryApp" --version; then
            got=$(head -n 1 "$tmp/app-version")
            if [[ "$got" == "$plist_version" ]]; then
                ok version:ScryApp "ScryApp --version prints '$got'"
            else
                version_issue version:ScryApp "ScryApp --version prints '$got', Info.plist says $plist_version"
            fi
        else
            version_issue version:ScryApp "ScryApp --version exited $? ($(head -c 200 "$tmp/app-version.err" | tr '\n' ' ')); cannot prove parity with Info.plist $plist_version"
        fi
    fi
fi

if [[ "$check_path" -eq 1 ]]; then
    want=$("$REALPATH" "$contents/MacOS/scry" 2>/dev/null || printf '%s' "$contents/MacOS/scry")
    found=$(command -v scry 2>/dev/null || true)
    link_dir=$HOME/.local/bin
    path_fix="mkdir -p \"$link_dir\" && ln -sfn \"$contents/MacOS/scry\" \"$link_dir/scry\" && export PATH=\"$link_dir:\$PATH\" && hash -r"
    if [[ -z "$found" ]]; then
        fail path "scry is not on PATH; expected it to resolve to $want"
        recover "$path_fix"
    else
        real=$("$REALPATH" "$found" 2>/dev/null || printf '%s' "$found")
        if [[ "$real" == "$want" ]]; then
            ok path "command -v scry -> $found -> $real"
        else
            what=unsigned
            if "$CODESIGN" -dv "$real" >"$tmp/path-sig.log" 2>&1; then
                if grep -q '^Signature=adhoc' "$tmp/path-sig.log"; then
                    what=ad-hoc
                else
                    what="Team $(sed -n 's/^TeamIdentifier=//p' "$tmp/path-sig.log" | head -n 1)"
                fi
            fi
            origin=other
            case "$real" in
                /nix/store/*) origin=Nix ;;
            esac
            fail path "command -v scry -> $found -> $real ($origin, $what signature) shadows the signed bundle CLI $want; Scry.app rejects that caller with HOST_CALLER_UNTRUSTED"
            recover "$path_fix"
            if [[ "$origin" == Nix ]]; then
                recover "in nix-hosts, drop the scry package from the user profile (or wrap it to exec $want) so the signed bundle CLI wins on PATH"
            fi
        fi
    fi
fi

if [[ "$check_host" -eq 1 ]]; then
    doc=$tmp/doctor.json
    if ! bounded 60 "$doc" /usr/bin/env -u SCRY_DOCTOR_NO_FRAMEWORKS -u SCRY_DISABLE_DEFAULT_APP_DISCOVERY -u SCRY_GLASS_AUTH_TOKEN SCRY_APP_BUNDLE="$app" "$contents/MacOS/scry" --json doctor; then
        fail host "scry --json doctor exited non-zero: $(head -c 400 "$doc.err" | tr '\n' ' ')"
        recover "$contents/MacOS/scry doctor"
    elif [[ "$(jtype "$doc" result.data.host_service)" != dictionary ]]; then
        fail host "scry --json doctor output has no result.data.host_service object; this scry predates the Scry.app host service"
        recover "$repackage"
    else
        hs=result.data.host_service
        for key in reachable installation_match version_compatible caller.transport_authorized readiness.permissions_ready readiness.availability_ready; do
            if jtrue "$doc" "$hs.$key"; then
                ok "host:$key" "true"
            else
                v=$(jraw "$doc" "$hs.$key")
                fail "host:$key" "is ${v:-absent} (expected true)"
            fi
        done
        if jtrue "$doc" "$hs.readiness.ready_for_session"; then
            ok host:ready_for_session "true"
        elif jtrue "$doc" "$hs.reachable"; then
            v=$(jraw "$doc" "$hs.readiness.ready_for_session")
            gap host:ready_for_session "Scry.app reports ready_for_session=${v:-absent}"
        fi
        if [[ "$(jtype "$doc" result.fidelity.verified)" == array && "$(jraw "$doc" result.fidelity.verified)" == 0 ]]; then
            ok host:fidelity "doctor reports verified=[]; capabilities stay unverified until exercised in a session"
        else
            fail host:fidelity "doctor reports a non-empty or missing fidelity.verified; preflight must never claim verified capabilities"
        fi
        n=$(jraw "$doc" "$hs.readiness.blockers")
        for ((i = 0; i < ${n:-0}; i++)); do
            fail "host:blocker" "[$(jraw "$doc" "$hs.readiness.blockers.$i.code")] ($(jraw "$doc" "$hs.readiness.blockers.$i.dimension")) $(jraw "$doc" "$hs.readiness.blockers.$i.message")"
        done
        code=$(jraw "$doc" "$hs.blocker.code")
        if [[ -n "$code" ]]; then
            fail "host:blocker" "[$code] $(jraw "$doc" "$hs.blocker.message")"
        fi
        for key in "$hs.recovery" "$hs.readiness.recovery"; do
            r=$(jraw "$doc" "$key")
            [[ -n "$r" ]] && recover "$r"
        done
        if ! jtrue "$doc" "$hs.reachable"; then
            recover "\"$contents/MacOS/scry\" host start"
        fi
        if [[ "$failures" -gt 0 ]]; then
            recover "SCRY_APP_BUNDLE=\"$app\" \"$contents/MacOS/scry\" doctor"
        fi
    fi
fi

emit "$signature_mode" "$team_id" || exit 1
