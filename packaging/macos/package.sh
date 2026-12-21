#!/usr/bin/env bash
set -euo pipefail
umask 022

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
root=$(cd "$script_dir/../.." && pwd -P)

CODESIGN=/usr/bin/codesign
HDIUTIL=/usr/bin/hdiutil
PKGBUILD=/usr/bin/pkgbuild
PRODUCTBUILD=/usr/bin/productbuild
PKGUTIL=/usr/sbin/pkgutil
PLUTIL=/usr/bin/plutil
PLISTBUDDY=/usr/libexec/PlistBuddy
DITTO=/usr/bin/ditto
XATTR=/usr/bin/xattr
SHASUM=/usr/bin/shasum

min_os=15.0
mode=all
verbose=0
version=${SCRY_VERSION:-0.1.0}
bundle_id=${SCRY_BUNDLE_ID:-io.griset.scry}
identity=${SCRY_CODESIGN_IDENTITY:--}
installer_identity=${SCRY_INSTALLER_IDENTITY:-}
keychain=${SCRY_KEYCHAIN:-}
app_bin=${SCRY_APP_BIN:-}
app_icon=${SCRY_APP_ICON:-}
dist=$root/dist

case "${SCRY_SKIP_BUILD:-0}" in
    1|true|yes) skip_build=1 ;;
    0|false|no|'') skip_build=0 ;;
    *) printf 'package: SCRY_SKIP_BUILD must be 0 or 1, got %s\n' "$SCRY_SKIP_BUILD" >&2; exit 2 ;;
esac

usage() {
    cat >&2 <<'USAGE'
usage: package.sh [--mode app|all] [--skip-build] [--scry-app-bin PATH] [--app-icon PATH] [--dist DIR] [--verbose]

  --mode app        assemble and sign dist/Scry.app only
  --mode all        also build the .dmg, the .pkg, and SHA256SUMS.txt (default)
  --skip-build      package existing artifacts without running just build or the ScryApp build
  --scry-app-bin    GUI executable to install as Contents/MacOS/ScryApp (default apps/ScryApp/build/Scry)
  --app-icon        icon to install as Contents/Resources/AppIcon.icns (default apps/ScryApp/build/AppIcon.icns)
  --dist            output directory (default <repo>/dist)
  --verbose         stream every tool's output

environment: SCRY_VERSION, SCRY_BUNDLE_ID, SCRY_CODESIGN_IDENTITY, SCRY_INSTALLER_IDENTITY,
             SCRY_KEYCHAIN, SCRY_SKIP_BUILD, SCRY_APP_BIN, SCRY_APP_ICON
USAGE
}

need_value() {
    if [[ $# -lt 2 || -z "$2" ]]; then
        printf 'package: %s requires a value\n' "$1" >&2
        usage
        exit 2
    fi
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --mode) need_value "$@"; mode=$2; shift 2 ;;
        --mode=*) mode=${1#--mode=}; shift ;;
        --skip-build) skip_build=1; shift ;;
        --scry-app-bin) need_value "$@"; app_bin=$2; shift 2 ;;
        --app-icon) need_value "$@"; app_icon=$2; shift 2 ;;
        --dist) need_value "$@"; dist=$2; shift 2 ;;
        --verbose) verbose=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) printf 'package: unknown argument %s\n' "$1" >&2; usage; exit 2 ;;
    esac
done

die() {
    printf 'package: FAIL (%s)\n' "$*" >&2
    exit 1
}

case "$mode" in
    app|all) ;;
    *) printf 'package: --mode must be app or all, got %s\n' "$mode" >&2; exit 2 ;;
esac
[[ "$version" =~ ^[0-9]+(\.[0-9]+){0,2}$ ]] || die "SCRY_VERSION must look like 1, 1.2, or 1.2.3, got '$version'"
[[ "$bundle_id" =~ ^[A-Za-z0-9-]+(\.[A-Za-z0-9-]+)+$ ]] || die "SCRY_BUNDLE_ID must be a reverse-DNS identifier, got '$bundle_id'"
[[ -n "$identity" ]] || die "SCRY_CODESIGN_IDENTITY must be '-' for ad-hoc or a signing identity"
[[ "$(uname -s)" == Darwin ]] || die "macOS packaging requires Darwin"
for tool in "$CODESIGN" "$PLUTIL" "$PLISTBUDDY" "$DITTO" "$XATTR"; do
    [[ -x "$tool" ]] || die "required tool $tool is missing"
done
if [[ "$mode" == all ]]; then
    for tool in "$HDIUTIL" "$PKGBUILD" "$PRODUCTBUILD" "$PKGUTIL" "$SHASUM"; do
        [[ -x "$tool" ]] || die "required tool $tool is missing"
    done
fi
for tool in otool install_name_tool lipo; do
    command -v "$tool" >/dev/null 2>&1 || die "required tool $tool is not on PATH"
done

mkdir -p "$dist"
dist=$(cd "$dist" && pwd -P)
work=$(mktemp -d "$dist/.package.XXXXXXXX")
log="$work/step.log"

cleanup() {
    local status=$?
    trap - EXIT INT TERM
    rm -rf "$work"
    exit "$status"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

run() {
    local label=$1
    shift
    if [[ "$verbose" -eq 1 ]]; then
        printf '+ %s\n' "$*" >&2
        if "$@"; then
            return 0
        else
            local status=$?
            printf 'package: FAIL (%s exited %d)\n' "$label" "$status" >&2
            exit "$status"
        fi
    fi
    if "$@" >"$log" 2>&1; then
        return 0
    else
        local status=$?
        cat "$log" >&2
        printf 'package: FAIL (%s exited %d)\n' "$label" "$status" >&2
        exit "$status"
    fi
}

note() {
    if [[ "$verbose" -eq 1 ]]; then
        printf 'package: %s\n' "$*" >&2
    fi
}

if [[ "$skip_build" -eq 0 ]]; then
    command -v just >/dev/null 2>&1 || die "just is not on PATH; enter the dev shell or pass --skip-build"
    if [[ "$verbose" -eq 1 ]]; then
        run "just build" just --justfile "$root/Justfile" build --verbose
    else
        run "just build" just --justfile "$root/Justfile" build
    fi
    if [[ -z "$app_bin" && -f "$root/apps/ScryApp/Makefile" ]]; then
        run "ScryApp build" make -C "$root/apps/ScryApp"
    fi
fi

app_bin=${app_bin:-$root/apps/ScryApp/build/Scry}
app_icon=${app_icon:-$root/apps/ScryApp/build/AppIcon.icns}
src_scry=$root/build/scry
src_scryd=$root/build/scryd
src_glassd=$root/src/glass/build/scry-glassd
src_vmd=$root/src/vm/build/scry-vmd
src_probe_dylib=$root/src/probe/build/libscry_probe.dylib
src_probe_static=$root/src/probe/build/libscry_probe.a
src_entitlements=$root/src/vm/scry-vmd.entitlements
src_skill=$root/skills/scry/SKILL.md
src_plist=$script_dir/Info.plist.in
src_distribution=$script_dir/distribution.xml.in
src_postinstall=$script_dir/cli-postinstall.sh
src_verify=$script_dir/verify-install.sh

missing=()
for f in "$app_bin" "$src_scry" "$src_scryd" "$src_glassd" "$src_vmd" "$src_verify"; do
    [[ -f "$f" && -x "$f" ]] || missing+=("$f")
done
for f in "$app_icon" "$src_probe_dylib" "$src_probe_static" "$src_entitlements" "$src_skill" "$src_plist" "$src_distribution" "$src_postinstall"; do
    [[ -f "$f" && -r "$f" ]] || missing+=("$f")
done
if [[ ${#missing[@]} -gt 0 ]]; then
    printf 'package: missing required artifact: %s\n' "${missing[@]}" >&2
    die "${#missing[@]} required artifact(s) missing; run 'just build' and build apps/ScryApp, or pass --scry-app-bin/--app-icon"
fi

bounded_output() {
    local out=$1
    shift
    /usr/bin/env -i PATH=/usr/bin:/bin:/usr/sbin:/sbin HOME="$work/home" TMPDIR="$work" LANG=C "$@" >"$out" 2>&1 &
    local pid=$! ticks=0
    while kill -0 "$pid" 2>/dev/null; do
        if [[ "$ticks" -ge 100 ]]; then
            kill -TERM "$pid" 2>/dev/null || true
            wait "$pid" 2>/dev/null || true
            return 124
        fi
        sleep 0.1
        ticks=$((ticks + 1))
    done
    wait "$pid"
}

check_version() {
    local label=$1 want=$2
    shift 2
    local got status=0
    bounded_output "$work/version.out" "$@" || status=$?
    got=$(head -n 1 "$work/version.out")
    if [[ "$status" -ne 0 || "$got" != "$want" ]]; then
        cat "$work/version.out" >&2
        die "$label --version printed '$got' (exit $status), expected '$want'; SCRY_VERSION=$version must match SCRY_APP_VERSION compiled into the binaries (include/scry/glass_host.h)"
    fi
    note "$label --version: $got"
}

archs_of() {
    lipo -archs "$1" 2>/dev/null | tr ' ' '\n' | sed '/^$/d' | sort | tr '\n' ' ' | sed 's/ $//'
}

mkdir -p "$work/home"
check_version scry "scry $version" "$src_scry" --version
check_version ScryApp "$version" "$app_bin" --version

target_archs=$(archs_of "$src_scry")
[[ -n "$target_archs" ]] || die "$src_scry is not a Mach-O binary"
for f in "$app_bin" "$src_scryd" "$src_glassd" "$src_vmd" "$src_probe_dylib"; do
    a=$(archs_of "$f")
    [[ -n "$a" ]] || die "$f is not a Mach-O binary"
    [[ "$a" == "$target_archs" ]] || die "$f has architectures '$a' but scry has '$target_archs'"
done
if [[ "$target_archs" == *" "* ]]; then
    arch_label=universal
else
    arch_label=$target_archs
fi
host_archs=$(printf '%s' "$target_archs" | tr ' ' ',')

app="$work/Scry.app"
contents="$app/Contents"
mkdir -p "$contents/MacOS" "$contents/lib" "$contents/share/scry" "$contents/Resources/skills/scry"
install -m 0755 "$app_bin" "$contents/MacOS/ScryApp"
install -m 0755 "$src_scry" "$contents/MacOS/scry"
install -m 0755 "$src_scryd" "$contents/MacOS/scryd"
install -m 0755 "$src_glassd" "$contents/MacOS/scry-glassd"
install -m 0755 "$src_vmd" "$contents/MacOS/scry-vmd"
install -m 0755 "$src_probe_dylib" "$contents/lib/libscry_probe.dylib"
install -m 0644 "$src_probe_static" "$contents/lib/libscry_probe.a"
install -m 0644 "$src_entitlements" "$contents/share/scry/scry-vmd.entitlements"
install -m 0755 "$src_verify" "$contents/share/scry/verify-install.sh"
install -m 0644 "$app_icon" "$contents/Resources/AppIcon.icns"
install -m 0644 "$src_skill" "$contents/Resources/skills/scry/SKILL.md"
sed -e "s|@BUNDLE_ID@|$bundle_id|g" -e "s|@VERSION@|$version|g" -e "s|@MIN_OS@|$min_os|g" "$src_plist" >"$contents/Info.plist"
chmod 0644 "$contents/Info.plist"
printf 'APPL????' >"$contents/PkgInfo"
chmod 0644 "$contents/PkgInfo"
run "plutil -lint Info.plist" "$PLUTIL" -lint "$contents/Info.plist"

[[ "$(/usr/bin/stat -f %i "$contents/MacOS/ScryApp")" != "$(/usr/bin/stat -f %i "$contents/MacOS/scry")" ]] \
    || die "Contents/MacOS/ScryApp and Contents/MacOS/scry share an inode; the volume is case-insensitive and the names collide"

is_system_path() {
    case "$1" in
        /usr/lib/*|/System/*) return 0 ;;
    esac
    return 1
}

load_deps() {
    local own_ids
    own_ids=$(otool -D "$1" | awk 'NR > 1 && !/:$/ { print $1 }')
    otool -L "$1" | awk '/^\t/ { print $1 }' | sort -u | while IFS= read -r dep; do
        if [[ -n "$own_ids" ]] && grep -Fxq -- "$dep" <<<"$own_ids"; then
            continue
        fi
        printf '%s\n' "$dep"
    done
}

load_rpaths() {
    otool -l "$1" | awk '/cmd LC_RPATH/ { r = 1; next } r && $1 == "path" { print $2; r = 0 }' | sort -u
}

vendored=()
vendored_srcs=()
vendored_source() {
    local i
    for ((i = 0; i < ${#vendored[@]}; i++)); do
        if [[ "${vendored[$i]}" == "$1" ]]; then
            printf '%s' "${vendored_srcs[$i]}"
            return 0
        fi
    done
    return 0
}
queue=("$contents/MacOS/ScryApp" "$contents/MacOS/scry" "$contents/MacOS/scryd" "$contents/MacOS/scry-glassd" "$contents/MacOS/scry-vmd" "$contents/lib/libscry_probe.dylib")
while [[ ${#queue[@]} -gt 0 ]]; do
    f=${queue[0]}
    queue=("${queue[@]:1}")
    case "$f" in
        "$contents/MacOS/"*) prefix=@loader_path/../lib ;;
        "$contents/lib/"*) prefix=@loader_path ;;
        *) die "unexpected Mach-O location $f" ;;
    esac
    while IFS= read -r dep; do
        [[ -n "$dep" ]] || continue
        case "$dep" in
            @loader_path/*|@executable_path/*)
                continue
                ;;
            @rpath/*)
                die "$(basename "$f") loads $dep through @rpath; link it by absolute path so packaging can vendor it"
                ;;
        esac
        is_system_path "$dep" && continue
        [[ "$dep" == /* ]] || die "$(basename "$f") has unresolvable load path $dep"
        name=$(basename "$dep")
        local_copy="$contents/lib/$name"
        if [[ ! -e "$local_copy" ]]; then
            [[ -f "$dep" ]] || die "$(basename "$f") depends on $dep, which does not exist on this host"
            for a in $target_archs; do
                [[ " $(archs_of "$dep") " == *" $a "* ]] || die "$dep lacks architecture $a"
            done
            install -m 0755 "$dep" "$local_copy"
            run "install_name_tool -id $name" install_name_tool -id "@rpath/$name" "$local_copy"
            vendored+=("$name")
            vendored_srcs+=("$dep")
            queue+=("$local_copy")
            note "vendored $dep as Contents/lib/$name"
        elif [[ "$(vendored_source "$name")" != "$dep" ]]; then
            die "$dep collides with an existing Contents/lib/$name"
        fi
        run "install_name_tool -change $name" install_name_tool -change "$dep" "$prefix/$name" "$f"
    done < <(load_deps "$f")
    while IFS= read -r rp; do
        [[ -n "$rp" ]] || continue
        case "$rp" in
            @*) continue ;;
        esac
        is_system_path "$rp" && continue
        run "install_name_tool -delete_rpath" install_name_tool -delete_rpath "$rp" "$f"
    done < <(load_rpaths "$f")
done

for name in ${vendored[@]+"${vendored[@]}"}; do
    case "$name" in
        libjansson*.dylib)
            jansson_license="$script_dir/licenses/jansson-LICENSE.txt"
            [[ -f "$jansson_license" ]] || die "missing upstream license notice: $jansson_license"
            mkdir -p "$contents/Resources/licenses"
            chmod 0755 "$contents/Resources/licenses"
            install -m 0644 "$jansson_license" "$contents/Resources/licenses/jansson-LICENSE.txt"
            note "installed Jansson MIT license notice in Contents/Resources/licenses/jansson-LICENSE.txt"
            ;;
    esac
done

run "xattr -cr" "$XATTR" -cr "$app"

sign_flags=(--force --sign "$identity")
if [[ "$identity" == "-" ]]; then
    sign_flags+=(--timestamp=none)
    signature_label=ad-hoc
else
    sign_flags+=(--options runtime --timestamp)
    if [[ -n "$keychain" ]]; then
        sign_flags+=(--keychain "$keychain")
    fi
    signature_label="identity '$identity' (hardened runtime, timestamped)"
fi

for name in ${vendored[@]+"${vendored[@]}"}; do
    run "codesign $name" "$CODESIGN" "${sign_flags[@]}" "$contents/lib/$name"
done
run "codesign libscry_probe.dylib" "$CODESIGN" "${sign_flags[@]}" --identifier "$bundle_id.libscry_probe" "$contents/lib/libscry_probe.dylib"
for name in scry scryd scry-glassd; do
    run "codesign $name" "$CODESIGN" "${sign_flags[@]}" --identifier "$bundle_id.$name" "$contents/MacOS/$name"
done
run "codesign scry-vmd" "$CODESIGN" "${sign_flags[@]}" --identifier "$bundle_id.scry-vmd" --entitlements "$src_entitlements" "$contents/MacOS/scry-vmd"
run "codesign ScryApp" "$CODESIGN" "${sign_flags[@]}" --identifier "$bundle_id" "$contents/MacOS/ScryApp"
run "codesign Scry.app" "$CODESIGN" "${sign_flags[@]}" "$app"

run "codesign --verify Scry.app" "$CODESIGN" --verify --deep --strict --verbose=2 "$app"
"$CODESIGN" -d --entitlements - --xml "$contents/MacOS/scry-vmd" >"$work/scry-vmd.entitlements.plist" 2>"$log" \
    || { cat "$log" >&2; die "cannot read scry-vmd entitlements"; }
vz=$("$PLISTBUDDY" -c 'Print :com.apple.security.virtualization' "$work/scry-vmd.entitlements.plist" 2>/dev/null || true)
[[ "$vz" == true ]] || die "signed scry-vmd lacks com.apple.security.virtualization=true (got '${vz:-absent}')"
if [[ "$identity" == "-" ]]; then
    verify_flags=(--allow-adhoc)
else
    verify_flags=(--allow-development-identity)
fi
if [[ "$verbose" -eq 1 ]]; then
    verify_flags+=(--verbose)
fi
run "verify-install.sh" "$contents/share/scry/verify-install.sh" --app "$app" --bundle-id "$bundle_id" "${verify_flags[@]}"

rm -rf "$dist/Scry.app"
mv "$app" "$dist/Scry.app"
app="$dist/Scry.app"
produced=("$app")

if [[ "$mode" == all ]]; then
    dmg_name="Scry-$version-$arch_label.dmg"
    pkg_name="Scry-$version-$arch_label.pkg"

    mkdir -p "$work/dmg"
    run "ditto Scry.app into dmg staging" "$DITTO" "$app" "$work/dmg/Scry.app"
    ln -s /Applications "$work/dmg/Applications"
    run "hdiutil create" "$HDIUTIL" create -volname Scry -srcfolder "$work/dmg" -ov -format UDZO -o "$work/$dmg_name"
    if [[ "$identity" != "-" ]]; then
        dmg_sign_flags=(--force --sign "$identity" --timestamp)
        if [[ -n "$keychain" ]]; then
            dmg_sign_flags+=(--keychain "$keychain")
        fi
        run "codesign $dmg_name" "$CODESIGN" "${dmg_sign_flags[@]}" "$work/$dmg_name"
    fi
    run "hdiutil verify" "$HDIUTIL" verify "$work/$dmg_name"

    pkg_work="$work/pkg"
    mkdir -p "$pkg_work/app-root" "$pkg_work/cli-scripts" "$pkg_work/components"
    run "ditto Scry.app into pkg root" "$DITTO" "$app" "$pkg_work/app-root/Scry.app"
    run "pkgbuild --analyze" "$PKGBUILD" --analyze --root "$pkg_work/app-root" "$pkg_work/app-components.plist"
    count=0
    while "$PLISTBUDDY" -c "Print :$count:RootRelativeBundlePath" "$pkg_work/app-components.plist" >/dev/null 2>&1; do
        "$PLISTBUDDY" -c "Delete :$count:BundleIsRelocatable" "$pkg_work/app-components.plist" >/dev/null 2>&1 || true
        run "component plist" "$PLISTBUDDY" -c "Add :$count:BundleIsRelocatable bool false" "$pkg_work/app-components.plist"
        count=$((count + 1))
    done
    [[ "$count" -ge 1 ]] || die "pkgbuild --analyze found no bundles in Scry.app"
    run "pkgbuild app" "$PKGBUILD" --root "$pkg_work/app-root" --component-plist "$pkg_work/app-components.plist" \
        --identifier "$bundle_id.app" --version "$version" --install-location /Applications \
        "$pkg_work/components/Scry-app.pkg"
    install -m 0755 "$src_postinstall" "$pkg_work/cli-scripts/postinstall"
    run "pkgbuild cli" "$PKGBUILD" --nopayload --scripts "$pkg_work/cli-scripts" \
        --identifier "$bundle_id.cli" --version "$version" \
        "$pkg_work/components/Scry-cli.pkg"
    sed -e "s|@BUNDLE_ID@|$bundle_id|g" -e "s|@VERSION@|$version|g" -e "s|@MIN_OS@|$min_os|g" \
        -e "s|@HOST_ARCHS@|$host_archs|g" -e "s|@APP_PKG@|Scry-app.pkg|g" -e "s|@CLI_PKG@|Scry-cli.pkg|g" \
        "$src_distribution" >"$pkg_work/distribution.xml"
    product_flags=(--distribution "$pkg_work/distribution.xml" --package-path "$pkg_work/components")
    if [[ -n "$installer_identity" ]]; then
        product_flags+=(--sign "$installer_identity" --timestamp)
        if [[ -n "$keychain" ]]; then
            product_flags+=(--keychain "$keychain")
        fi
    fi
    run "productbuild" "$PRODUCTBUILD" "${product_flags[@]}" "$work/$pkg_name"
    if [[ -n "$installer_identity" ]]; then
        run "pkgutil --check-signature" "$PKGUTIL" --check-signature "$work/$pkg_name"
    fi
    run "pkgutil --expand-full" "$PKGUTIL" --expand-full "$work/$pkg_name" "$pkg_work/expanded"

    mv -f "$work/$dmg_name" "$dist/$dmg_name"
    mv -f "$work/$pkg_name" "$dist/$pkg_name"
    (cd "$dist" && "$SHASUM" -a 256 "$dmg_name" "$pkg_name") >"$work/SHA256SUMS.txt"
    mv -f "$work/SHA256SUMS.txt" "$dist/SHA256SUMS.txt"
    chmod 0644 "$dist/$dmg_name" "$dist/$pkg_name" "$dist/SHA256SUMS.txt"
    produced+=("$dist/$dmg_name" "$dist/$pkg_name" "$dist/SHA256SUMS.txt")
fi

if [[ -n "$installer_identity" || "$mode" == app ]]; then
    installer_label=
else
    installer_label="; pkg unsigned"
fi
if [[ "$identity" == "-" ]]; then
    gap_label="; not notarized"
else
    gap_label="; notarization not run"
fi
vendored_label=
if [[ ${#vendored[@]} -gt 0 ]]; then
    vendored_label="; vendored ${vendored[*]}"
fi
printf 'package: ok (%s; arch %s; signature %s%s%s%s)\n' "$(printf '%s ' "${produced[@]#"$root/"}" | sed 's/ $//')" "$arch_label" "$signature_label" "$vendored_label" "$installer_label" "$gap_label"
