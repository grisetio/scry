# macOS packaging

`package.sh` turns the built `scry` artifacts into a signed `Scry.app`, a `.dmg`, a `.pkg` installer, and `SHA256SUMS.txt`. `tests/packaging/run.sh` verifies all of them.

## Commands

```sh
make -C packaging/macos app                     # dist/Scry.app only (fast inner loop)
make -C packaging/macos all                     # Scry.app, .dmg, .pkg, SHA256SUMS.txt
make -C packaging/macos all SCRY_SKIP_BUILD=1   # package existing build outputs
make -C packaging/macos test                    # tests/packaging/run.sh
make -C packaging/macos clean                   # removes only packaging outputs from dist/
```

Pass `VERBOSE=1` for full tool output, `DIST=/path` for another output directory, and `ARGS="..."` for extra `package.sh` flags.

`package.sh` flags: `--mode app|all`, `--skip-build`, `--scry-app-bin PATH`, `--app-icon PATH`, `--dist DIR`, `--verbose`.

| Variable | Default | Effect |
| --- | --- | --- |
| `SCRY_VERSION` | `0.1.0` | `CFBundleShortVersionString`, `CFBundleVersion`, pkg versions, artifact names |
| `SCRY_BUNDLE_ID` | `io.griset.scry` | `CFBundleIdentifier`; pkg ids are `<id>.app` and `<id>.cli` |
| `SCRY_CODESIGN_IDENTITY` | `-` (ad-hoc) | Any other value signs with that identity plus `--options runtime --timestamp` |
| `SCRY_INSTALLER_IDENTITY` | unset | Signs the product archive with `productbuild --sign ... --timestamp` |
| `SCRY_KEYCHAIN` | unset | Dedicated keychain passed as `--keychain` to `codesign` and `productbuild` |
| `SCRY_SKIP_BUILD` | `0` | `1` is the same as `--skip-build` |
| `SCRY_APP_BIN`, `SCRY_APP_ICON` | `apps/ScryApp/build/Scry`, `apps/ScryApp/build/AppIcon.icns` | GUI executable and icon |

Without `--skip-build`, the script runs `just build` and, when `--scry-app-bin` is absent and `apps/ScryApp/Makefile` exists, `make -C apps/ScryApp`. It needs the dev shell (`nix develop git+file://$PWD`) so `jansson` and the SDK are on the search paths. With `--skip-build`, any missing input fails with one `missing required artifact: <path>` line per file and no output is changed.

Artifacts are named `Scry-<version>-<arch>.dmg` and `.pkg`, where `<arch>` comes from `lipo -archs build/scry` (`universal` for fat binaries). Every bundled Mach-O must have the same architecture set as `scry`, or packaging stops.

## Bundle layout

```text
Scry.app/Contents/
  Info.plist  PkgInfo  _CodeSignature/CodeResources
  MacOS/ScryApp  MacOS/scry  MacOS/scryd  MacOS/scry-glassd  MacOS/scry-vmd
  lib/libscry_probe.dylib  lib/libscry_probe.a  lib/libjansson.4.dylib
  share/scry/scry-vmd.entitlements
  Resources/AppIcon.icns  Resources/skills/scry/SKILL.md
```

- **`ScryApp`, not `Scry`.** APFS on macOS is case-insensitive by default, so `MacOS/Scry` and `MacOS/scry` would be the same file. The GUI executable is `ScryApp` (`CFBundleExecutable`), and `CFBundleName` and `CFBundleDisplayName` stay `Scry`. Packaging refuses to continue if the two files share an inode.
- **Sibling discovery.** `scry doctor` and `scryd` resolve themselves with `_NSGetExecutablePath` and `realpath()`, then look for siblings in the same directory and for `libscry_probe.dylib` in `../lib`. Because `realpath()` follows the `/usr/local/bin/scry` symlink into the bundle, discovery behaves the same whether the CLI is called directly or through the link.
- **Vendored dylibs.** Nix builds link `libjansson.4.dylib` from an absolute `/nix/store/...` path that does not exist on other Macs. `package.sh` walks the load commands of every bundled Mach-O. It copies each dependency outside `/usr/lib` and `/System` into `Contents/lib`, rewrites the reference to `@loader_path/../lib/<name>` for executables or `@loader_path/<name>` for dylibs, and deletes absolute non-system `LC_RPATH` entries. `@loader_path` is used instead of `@executable_path` because `libscry_probe.dylib` is injected into other apps through `DYLD_INSERT_LIBRARIES`, where the executable path belongs to the target app. Dependencies loaded through `@rpath` stop packaging, because their origin cannot be resolved.
- **Modes.** Executables and dylibs are `0755`. Data files and directories are `0644` and `0755`. `umask 022` is forced so a restrictive user umask cannot leak into the bundle.

## Signing

Signing runs inside out with `/usr/bin/codesign --force`:

1. vendored dylibs in `Contents/lib`
2. `lib/libscry_probe.dylib`
3. `MacOS/scry`, `MacOS/scryd`, `MacOS/scry-glassd`
4. `MacOS/scry-vmd` with `--entitlements src/vm/scry-vmd.entitlements`
5. `MacOS/ScryApp`
6. `Scry.app` (without `--deep`)

Each loose executable gets `--identifier <bundle-id>.<name>`. Step 6 omits `--deep`, so it only seals the bundle and re-signs the main executable. It never re-signs `scry-vmd`, whose `com.apple.security.virtualization` entitlement would otherwise be dropped. After signing, the script runs `codesign --verify --deep --strict --verbose=2` and reads back the `scry-vmd` entitlements. Packaging fails unless `com.apple.security.virtualization` is `true`.

Ad-hoc signing (`-`) uses `--timestamp=none` and no hardened runtime. That keeps `DYLD_INSERT_LIBRARIES` and `DYLD_PRINT_LIBRARIES` usable for local development. A Developer ID identity adds `--options runtime --timestamp` to every signature. Library validation accepts the bundled `libjansson` because the same team signs it. That path has not been exercised on this host, because no Developer ID identity was available. The DMG is signed with the same identity when it is not ad-hoc.

## DMG

A temporary staging folder gets a `ditto` copy of `Scry.app` and an `Applications -> /Applications` symlink. It is imaged with `hdiutil create -volname Scry -srcfolder ... -ov -format UDZO` and checked with `hdiutil verify`. Packaging never mounts the image.

## PKG

The product archive has two components:

- `<id>.app` installs `Scry.app` to `/Applications`. The component plist from `pkgbuild --analyze` gets `BundleIsRelocatable=false`, so an upgrade always replaces `/Applications/Scry.app` and is never redirected to a copy the user moved elsewhere. Current `pkgbuild` already defaults to non-relocatable, but older versions do not, so the key is set explicitly. The test suite checks that `<relocate/>` in `PackageInfo` is empty.
- `<id>.cli` has no payload. Its `postinstall` script (`cli-postinstall.sh`) creates `/usr/local/bin` as `0755` only when missing, accepts an existing symlink that already targets `/Applications/Scry.app/Contents/MacOS/scry`, preserves any existing unrelated file, symlink, or directory without replacing or deleting it, and otherwise creates `/usr/local/bin/scry -> /Applications/Scry.app/Contents/MacOS/scry`. A payload is not used because pkgbuild components carry `overwrite-permissions="true"`. Installing a payload that contains `/usr/local/bin` can reset the ownership of an existing user-owned directory, such as an Intel Homebrew prefix. The trade-off is that `pkgutil --files` does not list the link.

`distribution.xml.in` limits installation to the boot volume, nests `<allowed-os-versions><os-version min="15.0"/></allowed-os-versions>` under `<volume-check>`, sets `hostArchitectures` from the build, makes the app choice mandatory, and makes the CLI link an optional choice that is selected by default.

Uninstall:

```sh
if [ -L /usr/local/bin/scry ] && [ "$(/usr/bin/readlink /usr/local/bin/scry)" = "/Applications/Scry.app/Contents/MacOS/scry" ]; then
    sudo rm /usr/local/bin/scry
fi
sudo rm -rf /Applications/Scry.app
sudo pkgutil --forget io.griset.scry.app
sudo pkgutil --forget io.griset.scry.cli
```

## Notarization

These steps are not automated or tested here because they need Apple credentials:

```sh
SCRY_CODESIGN_IDENTITY="Developer ID Application: NAME (TEAMID)" \
SCRY_INSTALLER_IDENTITY="Developer ID Installer: NAME (TEAMID)" \
  make -C packaging/macos all
xcrun notarytool submit dist/Scry-0.1.0-arm64.pkg --keychain-profile scry-notary --wait
xcrun notarytool submit dist/Scry-0.1.0-arm64.dmg --keychain-profile scry-notary --wait
xcrun stapler staple dist/Scry-0.1.0-arm64.pkg
xcrun stapler staple dist/Scry-0.1.0-arm64.dmg
make -C packaging/macos test ARGS="--dist dist"
```

Notarizing the DMG and PKG also notarizes the app inside them, but the ticket is stapled only to the containers. A `Scry.app` copied out of the DMG passes Gatekeeper through the online ticket lookup and fails on its first launch offline. Re-run `shasum -a 256` after stapling, because stapling changes the files listed in `SHA256SUMS.txt`.

## TCC usage strings

`Info.plist` carries `NSScreenCaptureUsageDescription` (ScreenCaptureKit capture in `scry-glassd` and the probe) and `NSAccessibilityUsageDescription` (`AXUIElement` reads and `CGEventPost` in `scry-glassd`). No app under `/System/Applications` or `/System/Library/CoreServices` on the build host uses either key. The Screen Recording and Accessibility prompts are expected to show system text, so treat these strings as a statement of intent for reviewers, not as prompt copy. That expectation has not been checked against a live TCC prompt. Input Monitoring (`CGPreflightListenEventAccess`) has no Info.plist key. `NSAppleEventsUsageDescription` is deliberately absent because scry sends no Apple Events, and the tests check that it stays absent.

## Verification suite

```sh
tests/packaging/run.sh                       # package into a temp dir with --skip-build, then verify
tests/packaging/run.sh --build               # run just build first
tests/packaging/run.sh --stub-app            # use a generated stub GUI binary and icon
tests/packaging/run.sh --dist dist           # verify existing artifacts without packaging
tests/packaging/run.sh --verbose --keep      # stream output and keep the temp dir
```

By default, the suite packages the prebuilt `apps/ScryApp/build/Scry` and `AppIcon.icns`, and fails if they are absent rather than silently substituting a stub. Pass `--build` to build the real binaries and GUI from scratch (clearing `SCRY_APP_BIN`, `SCRY_APP_ICON`, and `SCRY_SKIP_BUILD`), or `--stub-app` to explicitly exercise packaging with a generated stub GUI binary and icon (reported as an unverified gap). The suite checks:

- the plist lint, keys, and PkgInfo
- the exact file set and every mode, and that `ScryApp` and `scry` have distinct inodes
- `codesign --verify --deep --strict` on the bundle and on each nested binary
- the `scry-vmd` entitlements and `scry-vmd --doctor --json`
- `LC_BUILD_VERSION` `minos` (first-party code must equal 15.0, and vendored code must be at most `LSMinimumSystemVersion`)
- architecture parity
- load commands that stay inside the bundle
- runtime library origin through `DYLD_PRINT_LIBRARIES`, when dyld honors it
- `scry --json doctor` called directly and through a symlink, with a scrubbed environment and working directory, resolving all five artifacts inside `Scry.app`
- `hdiutil verify`, plus a read-only mount that compares contents and is always detached
- `pkgutil --expand-full`, checking the distribution, the `PackageInfo` relocation, a payload identical to `Scry.app`, and the `postinstall` script run against a temporary target volume
- `SHA256SUMS.txt`
- `package.sh` failure cleanup and idempotent rebuilds

Each run prints the gaps it did not verify, such as ad-hoc signing or an unsigned pkg.
