#!/usr/bin/env python3
from __future__ import annotations

import argparse
import hashlib
import io
import json
import os
from pathlib import Path
import plistlib
import shutil
import signal
import stat
import struct
import subprocess
import sys
import tempfile
import unittest
import xml.etree.ElementTree as ET
import zlib

ROOT = Path(__file__).resolve().parents[2]
PACKAGE_SH = ROOT / "packaging" / "macos" / "package.sh"
VERIFY_SH = ROOT / "packaging" / "macos" / "verify-install.sh"
VERIFY_REL = "Contents/share/scry/verify-install.sh"
ADHOC_GAP = "ad-hoc signature does not preserve TCC grants across rebuilds"
CODESIGN = "/usr/bin/codesign"
HDIUTIL = "/usr/bin/hdiutil"
PKGUTIL = "/usr/sbin/pkgutil"
PLUTIL = "/usr/bin/plutil"
ICONUTIL = "/usr/bin/iconutil"
MIN_OS = (15, 0)
CLI_LINK_TARGET = "/Applications/Scry.app/Contents/MacOS/scry"
SYSTEM_PREFIXES = ("/usr/lib/", "/System/")
MACHO_MAGICS = {
    b"\xcf\xfa\xed\xfe",
    b"\xfe\xed\xfa\xcf",
    b"\xce\xfa\xed\xfe",
    b"\xfe\xed\xfa\xce",
    b"\xca\xfe\xba\xbe",
    b"\xca\xfe\xba\xbf",
}
EXECUTABLES = (
    "Contents/MacOS/ScryApp",
    "Contents/MacOS/scry",
    "Contents/MacOS/scryd",
    "Contents/MacOS/scry-glassd",
    "Contents/MacOS/scry-vmd",
)
FIRST_PARTY_DYLIBS = ("Contents/lib/libscry_probe.dylib",)
SCRIPTS = (VERIFY_REL,)
DATA_FILES = (
    "Contents/Info.plist",
    "Contents/PkgInfo",
    "Contents/lib/libscry_probe.a",
    "Contents/share/scry/scry-vmd.entitlements",
    "Contents/Resources/AppIcon.icns",
    "Contents/Resources/skills/scry/SKILL.md",
    "Contents/_CodeSignature/CodeResources",
)
DOCTOR_ARTIFACTS = ("scry", "scryd", "libscry_probe.dylib", "scry-glassd", "scry-vmd")
TCC_KEYS = ("NSScreenCaptureUsageDescription", "NSAccessibilityUsageDescription")


class Ctx:
    dist: Path
    work: Path
    app: Path
    version: str
    bundle_id: str
    identity: str
    installer_identity: str
    app_source: str
    built_here: bool
    package_args: list[str]
    verbose: bool
    gaps: list[str] = []


def run(cmd: list[str], *, check: bool = True, env: dict[str, str] | None = None, cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
    proc = subprocess.run(
        [str(c) for c in cmd],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        env=env,
        cwd=str(cwd) if cwd else None,
    )
    if check and proc.returncode != 0:
        raise AssertionError(
            f"command failed ({proc.returncode}): {' '.join(str(c) for c in cmd)}\n"
            f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}"
        )
    return proc


def parse_version(text: str) -> tuple[int, ...]:
    parts = tuple(int(p) for p in text.strip().split("."))
    return parts + (0,) * (3 - len(parts))


def is_macho(path: Path) -> bool:
    if not path.is_file() or path.is_symlink():
        return False
    with path.open("rb") as fh:
        head = fh.read(8)
    if head[:4] in {b"\xca\xfe\xba\xbe", b"\xca\xfe\xba\xbf"}:
        nfat = struct.unpack(">I", head[4:8])[0]
        return 0 < nfat < 32
    return head[:4] in MACHO_MAGICS


def archs_of(path: Path) -> set[str]:
    return set(run(["lipo", "-archs", path]).stdout.split())


def build_minos(path: Path) -> list[tuple[int, ...]]:
    out = run(["otool", "-l", path]).stdout.splitlines()
    found: list[tuple[int, ...]] = []
    mode = None
    for line in out:
        fields = line.split()
        if not fields:
            continue
        if fields[0] == "cmd":
            mode = fields[1] if len(fields) > 1 else None
            continue
        if mode == "LC_BUILD_VERSION" and fields[0] == "minos":
            found.append(parse_version(fields[1]))
            mode = None
        elif mode == "LC_VERSION_MIN_MACOSX" and fields[0] == "version":
            found.append(parse_version(fields[1]))
            mode = None
    return found


def load_commands(path: Path) -> tuple[list[str], list[str], list[str]]:
    ids = [ln.strip() for ln in run(["otool", "-D", path]).stdout.splitlines()[1:] if ln.strip() and not ln.endswith(":")]
    deps = []
    for ln in run(["otool", "-L", path]).stdout.splitlines():
        if ln.startswith("\t"):
            dep = ln.strip().split(" (compatibility")[0]
            if dep not in ids and dep not in deps:
                deps.append(dep)
    rpaths = []
    mode = None
    for ln in run(["otool", "-l", path]).stdout.splitlines():
        fields = ln.split()
        if fields[:1] == ["cmd"]:
            mode = fields[1] if len(fields) > 1 else None
        elif mode == "LC_RPATH" and fields[:1] == ["path"]:
            rpaths.append(fields[1])
            mode = None
    return ids, deps, rpaths


def plist_of(path: Path) -> dict:
    data = run([PLUTIL, "-convert", "json", "-o", "-", path]).stdout
    return json.loads(data)


def signature_flags(path: Path) -> str:
    return run([CODESIGN, "-dv", "--verbose=2", path]).stderr


def clean_env(**extra: str) -> dict[str, str]:
    env = {
        "PATH": "/usr/bin:/bin:/usr/sbin:/sbin",
        "HOME": str(Ctx.work / "home"),
        "TMPDIR": os.environ.get("TMPDIR", "/tmp"),
        "LANG": "C",
    }
    env.update(extra)
    return env


def inside_app(path: str) -> bool:
    real = os.path.realpath(path)
    app = os.path.realpath(Ctx.app)
    return real.startswith(app + "/Contents/")


def bundle_files(app: Path) -> dict[str, Path]:
    return {p.relative_to(app).as_posix(): p for p in sorted(app.rglob("*")) if p.is_file() or p.is_symlink()}


def file_digest(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def vendored_dylibs() -> list[str]:
    lib = Ctx.app / "Contents" / "lib"
    return sorted(
        f"Contents/lib/{p.name}"
        for p in lib.iterdir()
        if p.suffix == ".dylib" and f"Contents/lib/{p.name}" not in FIRST_PARTY_DYLIBS
    )


def assert_bundled_loads(tc: unittest.TestCase, dyld_log: str, label: str) -> None:
    loaded = [ln.split()[-1] for ln in dyld_log.splitlines() if ln.startswith("dyld[")]
    if not loaded:
        Ctx.gaps.append(f"{label}: dyld ignored DYLD_PRINT_LIBRARIES, so runtime library origin was checked only through otool")
        return
    for name in (Path(v).name for v in vendored_dylibs()):
        hits = [p for p in loaded if Path(p).name == name]
        tc.assertTrue(hits, f"{name} never loaded")
        for p in hits:
            tc.assertTrue(inside_app(p), f"{name} loaded from {p}")


class InfoPlistTests(unittest.TestCase):
    def test_plist_lints(self) -> None:
        run([PLUTIL, "-lint", Ctx.app / "Contents" / "Info.plist"])

    def test_required_keys(self) -> None:
        info = plist_of(Ctx.app / "Contents" / "Info.plist")
        self.assertEqual(info.get("CFBundleIdentifier"), Ctx.bundle_id)
        self.assertEqual(info.get("CFBundleExecutable"), "ScryApp")
        self.assertEqual(info.get("CFBundleName"), "Scry")
        self.assertEqual(info.get("CFBundleDisplayName"), "Scry")
        self.assertEqual(info.get("CFBundlePackageType"), "APPL")
        self.assertEqual(info.get("CFBundleIconFile"), "AppIcon")
        self.assertEqual(info.get("CFBundleShortVersionString"), Ctx.version)
        self.assertEqual(info.get("CFBundleVersion"), Ctx.version)
        self.assertIs(info.get("NSHighResolutionCapable"), True)
        self.assertIs(info.get("NSSupportsAutomaticGraphicsSwitching"), True)
        self.assertGreaterEqual(parse_version(info["LSMinimumSystemVersion"]), MIN_OS + (0,))
        self.assertEqual((Ctx.app / "Contents" / "PkgInfo").read_bytes(), b"APPL????")

    def test_tcc_usage_descriptions(self) -> None:
        info = plist_of(Ctx.app / "Contents" / "Info.plist")
        for key in TCC_KEYS:
            with self.subTest(key=key):
                text = info.get(key, "")
                self.assertIsInstance(text, str)
                self.assertGreaterEqual(len(text.strip()), 40, f"{key} must explain the use")
                self.assertIn("Scry", text)
        self.assertNotIn("NSAppleEventsUsageDescription", info, "scry sends no Apple Events; do not request Automation")


class LayoutTests(unittest.TestCase):
    def test_exact_file_set_and_modes(self) -> None:
        files = bundle_files(Ctx.app)
        vendored = vendored_dylibs()
        expected_exec = set(EXECUTABLES) | set(FIRST_PARTY_DYLIBS) | set(SCRIPTS) | set(vendored)
        expected_data = set(DATA_FILES)
        if any(Path(v).name.startswith("libjansson") for v in vendored):
            expected_data.add("Contents/Resources/licenses/jansson-LICENSE.txt")
        expected = expected_exec | expected_data
        self.assertEqual(sorted(set(files) - expected), [], "unexpected files in Scry.app")
        self.assertEqual(sorted(expected - set(files)), [], "missing files in Scry.app")
        for rel in sorted(expected):
            path = files[rel]
            with self.subTest(file=rel):
                self.assertFalse(path.is_symlink())
                mode = stat.S_IMODE(path.stat().st_mode)
                self.assertEqual(oct(mode), oct(0o755 if rel in expected_exec else 0o644))
        for d in [Ctx.app, *[p for p in Ctx.app.rglob("*") if p.is_dir()]]:
            with self.subTest(dir=str(d.relative_to(Ctx.app.parent))):
                self.assertEqual(oct(stat.S_IMODE(d.stat().st_mode)), oct(0o755))

    def test_vendored_jansson_license_notice(self) -> None:
        if not any(Path(v).name.startswith("libjansson") for v in vendored_dylibs()):
            self.skipTest("libjansson not vendored")
        notice = Ctx.app / "Contents" / "Resources" / "licenses" / "jansson-LICENSE.txt"
        self.assertTrue(notice.is_file(), "missing vendored Jansson MIT license notice")
        text = notice.read_text(encoding="utf-8")
        self.assertIn("Petri Lehtinen", text)
        self.assertIn("Permission is hereby granted", text)

    def test_gui_and_cli_executables_are_distinct(self) -> None:
        macos = Ctx.app / "Contents" / "MacOS"
        names = sorted(p.name for p in macos.iterdir())
        self.assertEqual(names, sorted(Path(e).name for e in EXECUTABLES))
        gui = (macos / "ScryApp").stat()
        cli = (macos / "scry").stat()
        self.assertNotEqual((gui.st_dev, gui.st_ino), (cli.st_dev, cli.st_ino))
        self.assertFalse(os.path.samefile(macos / "ScryApp", macos / "scry"))

    def test_sources_copied_verbatim(self) -> None:
        pairs = {
            "Contents/share/scry/scry-vmd.entitlements": ROOT / "src" / "vm" / "scry-vmd.entitlements",
            "Contents/Resources/skills/scry/SKILL.md": ROOT / "skills" / "scry" / "SKILL.md",
            "Contents/lib/libscry_probe.a": ROOT / "src" / "probe" / "build" / "libscry_probe.a",
            VERIFY_REL: VERIFY_SH,
        }
        for rel, src in pairs.items():
            with self.subTest(file=rel):
                if not src.exists():
                    self.skipTest(f"{src} absent")
                self.assertEqual(file_digest(Ctx.app / rel), file_digest(src))


class SigningTests(unittest.TestCase):
    def test_deep_strict_verify(self) -> None:
        run([CODESIGN, "--verify", "--deep", "--strict", "--verbose=2", Ctx.app])

    def test_every_nested_code_verifies(self) -> None:
        for rel in [*EXECUTABLES, *FIRST_PARTY_DYLIBS, *vendored_dylibs()]:
            with self.subTest(file=rel):
                run([CODESIGN, "--verify", "--strict", "--verbose=2", Ctx.app / rel])

    def test_bundle_identifier_and_signing_mode(self) -> None:
        info = signature_flags(Ctx.app)
        self.assertIn(f"Identifier={Ctx.bundle_id}", info)
        hardened = "runtime" in next((ln for ln in info.splitlines() if ln.startswith("CodeDirectory")), "")
        if Ctx.identity == "-":
            self.assertIn("Signature=adhoc", info)
        else:
            self.assertNotIn("Signature=adhoc", info)
            self.assertTrue(hardened, "Developer ID builds must enable the hardened runtime")
            for rel in [*EXECUTABLES, *FIRST_PARTY_DYLIBS, *vendored_dylibs()]:
                with self.subTest(file=rel):
                    self.assertIn("Timestamp=", signature_flags(Ctx.app / rel))

    def test_scry_vmd_keeps_virtualization_entitlement(self) -> None:
        out = run([CODESIGN, "-d", "--entitlements", "-", "--xml", Ctx.app / "Contents" / "MacOS" / "scry-vmd"]).stdout
        ents = plistlib.loads(out.encode())
        self.assertIs(ents.get("com.apple.security.virtualization"), True)

    def test_scry_vmd_doctor_reports_entitlement(self) -> None:
        state = Ctx.work / "vm-state"
        proc = run(
            [Ctx.app / "Contents" / "MacOS" / "scry-vmd", "--doctor", "--json", "--state-dir", state, "--golden-dir", Ctx.work / "vm-golden"],
            env=clean_env(),
            cwd=Ctx.work,
        )
        doc = json.loads(proc.stdout)
        self.assertIs(doc["host"]["entitlement_checked"], True)
        self.assertIs(doc["host"]["entitlement_virtualization"], True)


class MachOTests(unittest.TestCase):
    def test_minos(self) -> None:
        info = plist_of(Ctx.app / "Contents" / "Info.plist")
        ceiling = parse_version(info["LSMinimumSystemVersion"])
        first_party = [*EXECUTABLES, *FIRST_PARTY_DYLIBS, "Contents/lib/libscry_probe.a"]
        for rel in first_party:
            with self.subTest(file=rel):
                values = build_minos(Ctx.app / rel)
                self.assertTrue(values, "no LC_BUILD_VERSION found")
                for v in values:
                    self.assertGreaterEqual(v, MIN_OS + (0,))
                    self.assertLessEqual(v, ceiling, "binary cannot launch on LSMinimumSystemVersion")
        for rel in vendored_dylibs():
            with self.subTest(file=rel):
                values = build_minos(Ctx.app / rel)
                self.assertTrue(values, "no LC_BUILD_VERSION found")
                for v in values:
                    self.assertLessEqual(v, ceiling, "vendored dylib cannot load on LSMinimumSystemVersion")

    def test_all_machos_accounted_for(self) -> None:
        machos = sorted(rel for rel, p in bundle_files(Ctx.app).items() if is_macho(p))
        self.assertEqual(machos, sorted([*EXECUTABLES, *FIRST_PARTY_DYLIBS, *vendored_dylibs()]))

    def test_architectures_match(self) -> None:
        want = archs_of(Ctx.app / "Contents" / "MacOS" / "scry")
        for rel in [*EXECUTABLES, *FIRST_PARTY_DYLIBS]:
            with self.subTest(file=rel):
                self.assertEqual(archs_of(Ctx.app / rel), want)
        for rel in vendored_dylibs():
            with self.subTest(file=rel):
                self.assertTrue(want <= archs_of(Ctx.app / rel))

    def test_load_commands_stay_inside_bundle(self) -> None:
        referenced: set[str] = set()
        app_real = os.path.realpath(Ctx.app)
        for rel in [*EXECUTABLES, *FIRST_PARTY_DYLIBS, *vendored_dylibs()]:
            path = Ctx.app / rel
            _, deps, rpaths = load_commands(path)
            with self.subTest(file=rel):
                for dep in deps:
                    if dep.startswith(SYSTEM_PREFIXES):
                        continue
                    self.assertTrue(dep.startswith("@loader_path/"), f"{rel} loads {dep}")
                    target = os.path.realpath(path.parent / dep[len("@loader_path/"):])
                    self.assertTrue(target.startswith(app_real + "/Contents/lib/"), f"{dep} escapes Contents/lib")
                    self.assertTrue(os.path.isfile(target), f"{dep} does not resolve")
                    referenced.add(Path(target).name)
                for rp in rpaths:
                    self.assertTrue(rp.startswith(("@", *SYSTEM_PREFIXES)), f"{rel} has absolute LC_RPATH {rp}")
        for rel in vendored_dylibs():
            with self.subTest(vendored=rel):
                self.assertIn(Path(rel).name, referenced, "vendored dylib is not used")

    def test_probe_dylib_loads_bundled_dependencies(self) -> None:
        probe = Ctx.app / "Contents" / "lib" / "libscry_probe.dylib"
        proc = run(
            [sys.executable, "-I", "-c", "import ctypes, sys; ctypes.CDLL(sys.argv[1])", probe],
            env=clean_env(DYLD_PRINT_LIBRARIES="1"),
            cwd=Ctx.work,
        )
        assert_bundled_loads(self, proc.stderr, "python3 ctypes probe load")


def isolated_host_env(**extra: str) -> dict[str, str]:
    return clean_env(
        SCRY_APP_BUNDLE="",
        SCRY_DISABLE_DEFAULT_APP_DISCOVERY="1",
        SCRY_GLASS_HOST_SOCKET=str(Ctx.work / "no-host" / "glass-host.sock"),
        **extra,
    )


def is_stub_app() -> bool:
    return Ctx.app_source == "stub"


class VersionTests(unittest.TestCase):
    def test_scry_version_matches_info_plist(self) -> None:
        proc = run([Ctx.app / "Contents" / "MacOS" / "scry", "--version"], env=clean_env(), cwd=Ctx.work)
        self.assertEqual(proc.stdout.strip(), f"scry {Ctx.version}")
        self.assertEqual(plist_of(Ctx.app / "Contents" / "Info.plist")["CFBundleShortVersionString"], Ctx.version)

    def test_scryapp_version_matches_info_plist(self) -> None:
        proc = run(
            [Ctx.app / "Contents" / "MacOS" / "ScryApp", "--version"],
            env=clean_env(DYLD_PRINT_LIBRARIES="1"),
            cwd=Ctx.work,
        )
        self.assertEqual(proc.stdout.strip(), Ctx.version)
        if not is_stub_app():
            assert_bundled_loads(self, proc.stderr, "ScryApp --version")


class ScryAppTests(unittest.TestCase):
    def setUp(self) -> None:
        if is_stub_app():
            Ctx.gaps.append("ScryApp jansson vendoring and --self-check not exercised with the stub GUI binary")
            self.skipTest("stub ScryApp")

    def test_links_vendored_jansson(self) -> None:
        _, deps, rpaths = load_commands(Ctx.app / "Contents" / "MacOS" / "ScryApp")
        jansson = [d for d in deps if Path(d).name.startswith("libjansson")]
        self.assertTrue(jansson, f"ScryApp does not link libjansson: {deps}")
        for dep in jansson:
            self.assertTrue(dep.startswith("@loader_path/../lib/libjansson"), dep)
            self.assertTrue((Ctx.app / "Contents" / "lib" / Path(dep).name).is_file(), dep)
        self.assertFalse([d for d in deps if d.startswith(("@rpath/", "/nix/store/"))], deps)
        self.assertFalse([r for r in rpaths if not r.startswith(("@", *SYSTEM_PREFIXES))], rpaths)

    def test_self_check_in_bundle(self) -> None:
        proc = run(
            [Ctx.app / "Contents" / "MacOS" / "ScryApp", "--self-check"],
            env=clean_env(DYLD_PRINT_LIBRARIES="1"),
            cwd=Ctx.work,
        )
        self.assertIn("self-check: passed", proc.stdout)
        assert_bundled_loads(self, proc.stderr, "ScryApp --self-check")


def verify_install(*args: str, env: dict[str, str] | None = None) -> tuple[int, dict, str]:
    proc = run(
        [Ctx.app / VERIFY_REL, "--app", Ctx.app, "--bundle-id", Ctx.bundle_id, "--json", *args],
        env=env or clean_env(),
        cwd=Ctx.work,
        check=False,
    )
    try:
        doc = json.loads(proc.stdout)
    except json.JSONDecodeError as exc:
        raise AssertionError(f"verify-install.sh printed invalid JSON ({exc}):\n{proc.stdout}\n{proc.stderr}") from exc
    return proc.returncode, doc, proc.stdout + proc.stderr


def checks_by_name(doc: dict) -> dict[str, list[dict]]:
    found: dict[str, list[dict]] = {}
    for check in doc["checks"]:
        found.setdefault(check["name"], []).append(check)
    return found


def failed(doc: dict) -> list[str]:
    return [f"{c['name']}: {c['detail']}" for c in doc["checks"] if c["status"] == "fail"]


def fake_scry_dir(name: str, adhoc_binary: bool) -> Path:
    bindir = Ctx.work / name
    if bindir.exists():
        shutil.rmtree(bindir)
    bindir.mkdir()
    fake = bindir / "scry"
    if adhoc_binary:
        shutil.copyfile("/usr/bin/true", fake)
        fake.chmod(0o755)
        run([CODESIGN, "--force", "--sign", "-", fake])
    else:
        fake.write_text("#!/bin/sh\nexit 0\n")
        fake.chmod(0o755)
    return bindir


class VerifyInstallTests(unittest.TestCase):
    def adhoc_only(self) -> None:
        if Ctx.identity != "-":
            self.skipTest("bundle is Team-signed")

    def test_adhoc_fails_closed_without_allow_adhoc(self) -> None:
        self.adhoc_only()
        rc, doc, out = verify_install()
        self.assertEqual(rc, 1, out)
        self.assertIs(doc["ok"], False)
        self.assertEqual(doc["signature"]["mode"], "ad-hoc")
        self.assertEqual([c["status"] for c in checks_by_name(doc)["signing-authority"]], ["fail"], out)
        self.assertEqual([f for f in failed(doc) if not f.startswith("signing-authority")], [], out)
        self.assertTrue(any("SCRY_CODESIGN_IDENTITY" in r for r in doc["recovery"]), doc["recovery"])

    def test_adhoc_passes_with_allow_adhoc_and_reports_gap(self) -> None:
        self.adhoc_only()
        rc, doc, out = verify_install("--allow-adhoc")
        self.assertEqual(rc, 0, out)
        self.assertIs(doc["ok"], True)
        auth = checks_by_name(doc)["signing-authority"]
        self.assertEqual(auth[0]["status"], "gap")
        self.assertIn(ADHOC_GAP, auth[0]["detail"])
        names = checks_by_name(doc)
        for rel, ident in (
            ("Scry.app", Ctx.bundle_id),
            ("Contents/MacOS/ScryApp", Ctx.bundle_id),
            ("Contents/MacOS/scry", f"{Ctx.bundle_id}.scry"),
            ("Contents/MacOS/scryd", f"{Ctx.bundle_id}.scryd"),
            ("Contents/MacOS/scry-glassd", f"{Ctx.bundle_id}.scry-glassd"),
            ("Contents/MacOS/scry-vmd", f"{Ctx.bundle_id}.scry-vmd"),
            ("Contents/lib/libscry_probe.dylib", f"{Ctx.bundle_id}.libscry_probe"),
        ):
            with self.subTest(component=rel):
                check = names[f"signature:{rel}"][0]
                self.assertEqual(check["status"], "ok")
                self.assertIn(f"identifier={ident} ", check["detail"])
        self.assertEqual(names["entitlement:scry-vmd"][0]["status"], "ok")
        self.assertEqual(names["version:scry"][0]["status"], "ok")
        self.assertEqual(names["version:ScryApp"][0]["status"], "ok")
        text = run([Ctx.app / VERIFY_REL, "--app", Ctx.app, "--bundle-id", Ctx.bundle_id, "--allow-adhoc"], env=clean_env())
        self.assertIn(f"gap: signing-authority: {ADHOC_GAP}", text.stdout)
        self.assertIn("verify-install: PASS", text.stdout)

    def test_team_signed_passes(self) -> None:
        if Ctx.identity == "-":
            self.skipTest("bundle is ad-hoc")
        rc, doc, out = verify_install("--allow-development-identity")
        self.assertEqual(rc, 0, out)
        self.assertEqual(doc["signature"]["mode"], "team")
        self.assertRegex(doc["signature"]["team_id"], r"^[A-Z0-9]{10}$")
        rc, doc, out = verify_install("--allow-development-identity", "--expected-team", "ZZZZZZZZZZ")
        self.assertEqual(rc, 1, out)

    def test_wrong_bundle_id_fails(self) -> None:
        rc, doc, out = verify_install("--allow-adhoc", "--bundle-id", "com.example.other")
        self.assertEqual(rc, 1, out)
        self.assertTrue(any(f.startswith("bundle-id") for f in failed(doc)), out)
        self.assertTrue(any(f.startswith("signature:Contents/MacOS/scry:") for f in failed(doc)), out)

    def test_check_path_rejects_shadowing_scry(self) -> None:
        for name, adhoc in (("shadow-script", False), ("shadow-adhoc", True)):
            with self.subTest(shadow=name):
                bindir = fake_scry_dir(name, adhoc)
                path = f"{bindir}:{Ctx.app / 'Contents' / 'MacOS'}:/usr/bin:/bin:/usr/sbin:/sbin"
                rc, doc, out = verify_install("--allow-adhoc", "--check-path", env=clean_env(PATH=path))
                self.assertEqual(rc, 1, out)
                check = checks_by_name(doc)["path"][0]
                self.assertEqual(check["status"], "fail")
                self.assertIn("shadows the signed bundle CLI", check["detail"])
                self.assertIn(str(bindir / "scry"), check["detail"])
                if adhoc:
                    self.assertIn("ad-hoc signature", check["detail"])
                self.assertTrue(any("ln -sfn" in r for r in doc["recovery"]), doc["recovery"])

    def test_check_path_fails_when_scry_missing(self) -> None:
        rc, doc, out = verify_install("--allow-adhoc", "--check-path", env=clean_env(PATH="/usr/bin:/bin:/usr/sbin:/sbin"))
        self.assertEqual(rc, 1, out)
        self.assertIn("not on PATH", checks_by_name(doc)["path"][0]["detail"])

    def test_check_path_accepts_bundle_scry_direct_and_symlink(self) -> None:
        link_dir = Ctx.work / "path-link"
        link_dir.mkdir(exist_ok=True)
        link = link_dir / "scry"
        if link.is_symlink():
            link.unlink()
        link.symlink_to(Ctx.app / "Contents" / "MacOS" / "scry")
        for label, first in (("direct", Ctx.app / "Contents" / "MacOS"), ("symlink", link_dir)):
            with self.subTest(via=label):
                path = f"{first}:/usr/bin:/bin:/usr/sbin:/sbin"
                rc, doc, out = verify_install("--allow-adhoc", "--check-path", env=clean_env(PATH=path))
                self.assertEqual(rc, 0, out)
                self.assertEqual(checks_by_name(doc)["path"][0]["status"], "ok")

    def test_check_host_fails_closed_when_host_unreachable(self) -> None:
        rc, doc, out = verify_install("--allow-adhoc", "--check-host", env=isolated_host_env())
        self.assertEqual(rc, 1, out)
        names = checks_by_name(doc)
        for key in ("reachable", "installation_match", "version_compatible", "caller.transport_authorized",
                    "readiness.permissions_ready", "readiness.availability_ready"):
            with self.subTest(key=key):
                self.assertEqual(names[f"host:{key}"][0]["status"], "fail")
        self.assertEqual(names["host:fidelity"][0]["status"], "ok")
        blockers = [c["detail"] for c in names.get("host:blocker", [])]
        self.assertTrue(any("[HOST_NOT_RUNNING]" in b for b in blockers), blockers)
        self.assertTrue(any("host start" in r for r in doc["recovery"]), doc["recovery"])


class DoctorTests(unittest.TestCase):
    def doctor(self, exe: Path) -> tuple[dict, str]:
        cwd = Ctx.work / "doctor-cwd"
        cwd.mkdir(exist_ok=True)
        env = clean_env(
            SCRY_DOCTOR_NO_FRAMEWORKS="1",
            DYLD_PRINT_LIBRARIES="1",
            SCRY_APP_BUNDLE="",
            SCRY_DISABLE_DEFAULT_APP_DISCOVERY="1",
        )
        proc = run([exe, "--json", "doctor", "--state-dir", Ctx.work / "doctor-state"], env=env, cwd=cwd)
        return json.loads(proc.stdout), proc.stderr

    def check_doctor(self, exe: Path, label: str) -> None:
        doc, dyld_log = self.doctor(exe)
        self.assertIs(doc["ok"], True)
        bins = doc["result"]["data"]["binaries"]
        for name in DOCTOR_ARTIFACTS:
            with self.subTest(via=label, artifact=name):
                self.assertIs(bins[name]["found"], True)
                self.assertTrue(inside_app(bins[name]["path"]), f"{name} resolved to {bins[name]['path']}")
        self.assertEqual(doc["result"]["data"]["tcc"]["mode"], "skipped")
        self.assertIs(doc["result"]["data"]["host_service"]["queried"], False)
        self.assertEqual(doc["result"]["fidelity"]["verified"], [])
        assert_bundled_loads(self, dyld_log, f"scry doctor via {label}")

    def test_doctor_direct(self) -> None:
        self.check_doctor(Ctx.app / "Contents" / "MacOS" / "scry", "Contents/MacOS/scry")

    def test_doctor_via_symlink(self) -> None:
        link_dir = Ctx.work / "usr-local-bin"
        link_dir.mkdir(exist_ok=True)
        link = link_dir / "scry"
        if link.is_symlink():
            link.unlink()
        link.symlink_to(Ctx.app / "Contents" / "MacOS" / "scry")
        self.check_doctor(link, "symlink")


class DmgTests(unittest.TestCase):
    def dmg(self) -> Path:
        return Ctx.dist / f"Scry-{Ctx.version}-{arch_label()}.dmg"

    def test_hdiutil_verify(self) -> None:
        run([HDIUTIL, "verify", self.dmg()])

    def test_contents(self) -> None:
        mnt = Ctx.work / "dmg-mount"
        mnt.mkdir(exist_ok=True)
        run([HDIUTIL, "attach", "-nobrowse", "-readonly", "-noautoopen", "-noverify", "-mountpoint", mnt, self.dmg()])
        try:
            visible = sorted(p.name for p in mnt.iterdir() if not p.name.startswith("."))
            self.assertEqual(visible, ["Applications", "Scry.app"])
            self.assertTrue((mnt / "Applications").is_symlink())
            self.assertEqual(os.readlink(mnt / "Applications"), "/Applications")
            self.assertTrue((mnt / "Scry.app").is_dir())
            run([CODESIGN, "--verify", "--deep", "--strict", mnt / "Scry.app"])
            self.assertEqual(
                {k: file_digest(v) for k, v in bundle_files(mnt / "Scry.app").items()},
                {k: file_digest(v) for k, v in bundle_files(Ctx.app).items()},
            )
        finally:
            if run([HDIUTIL, "detach", mnt], check=False).returncode != 0:
                run([HDIUTIL, "detach", "-force", mnt], check=False)
        self.assertFalse(os.path.ismount(mnt), "dmg left mounted")
        self.assertNotIn(str(self.dmg()), run([HDIUTIL, "info"]).stdout)


def arch_label() -> str:
    archs = sorted(archs_of(Ctx.app / "Contents" / "MacOS" / "scry"))
    return archs[0] if len(archs) == 1 else "universal"


class PkgTests(unittest.TestCase):
    expanded: Path

    @classmethod
    def setUpClass(cls) -> None:
        cls.pkg = Ctx.dist / f"Scry-{Ctx.version}-{arch_label()}.pkg"
        cls.expanded = Ctx.work / "pkg-expanded"
        if cls.expanded.exists():
            shutil.rmtree(cls.expanded)
        run([PKGUTIL, "--expand-full", cls.pkg, cls.expanded])

    def components(self) -> dict[str, tuple[Path, ET.Element]]:
        found = {}
        for info in self.expanded.glob("*.pkg/PackageInfo"):
            root = ET.parse(info).getroot()
            found[root.get("identifier")] = (info.parent, root)
        return found

    def test_distribution(self) -> None:
        dist = ET.parse(self.expanded / "Distribution").getroot()
        refs = {r.get("id") for r in dist.iter("pkg-ref")}
        self.assertEqual(refs, {f"{Ctx.bundle_id}.app", f"{Ctx.bundle_id}.cli"})
        self.assertEqual(dist.findall("./allowed-os-versions"), [], "allowed-os-versions must be nested under volume-check")
        os_min = [e.get("min") for e in dist.findall("./volume-check/allowed-os-versions/os-version")]
        self.assertEqual(os_min, ["15.0"])
        opts = dist.find("options")
        self.assertIsNotNone(opts)
        want = sorted(archs_of(Ctx.app / "Contents" / "MacOS" / "scry"))
        self.assertEqual(sorted(opts.get("hostArchitectures", "").split(",")), want)
        self.assertEqual(set(self.components()), refs)

    def test_app_component(self) -> None:
        directory, info = self.components()[f"{Ctx.bundle_id}.app"]
        self.assertEqual(info.get("install-location"), "/Applications")
        self.assertEqual(info.get("relocatable"), "false")
        relocate = info.find("relocate")
        self.assertIsNotNone(relocate)
        self.assertEqual([b.get("id") for b in relocate.iter("bundle")], [], "Scry.app must not be relocatable")
        bundles = [(b.get("path"), b.get("id")) for b in info.findall("bundle")]
        self.assertIn(("./Scry.app", Ctx.bundle_id), bundles)
        self.assertEqual(info.get("version"), Ctx.version)
        payload_app = directory / "Payload" / "Scry.app"
        self.assertEqual(sorted(p.name for p in (directory / "Payload").iterdir()), ["Scry.app"])
        run([CODESIGN, "--verify", "--deep", "--strict", payload_app])
        self.assertEqual(
            {k: file_digest(v) for k, v in bundle_files(payload_app).items()},
            {k: file_digest(v) for k, v in bundle_files(Ctx.app).items()},
        )

    def test_cli_component(self) -> None:
        directory, info = self.components()[f"{Ctx.bundle_id}.cli"]
        self.assertFalse((directory / "Payload").exists(), "CLI link must not ship a /usr/local payload")
        script = directory / "Scripts" / "postinstall"
        self.assertTrue(os.access(script, os.X_OK))
        self.assertEqual([s.get("file") for s in info.iter("postinstall")], ["./postinstall"])
        target = Ctx.work / "pkg-target"
        if target.exists():
            shutil.rmtree(target)
        target.mkdir()
        link = target / "usr" / "local" / "bin" / "scry"
        argv = [script, self.pkg, "/Applications", target, "/"]
        for _ in range(2):
            run(argv, env=clean_env())
            self.assertTrue(link.is_symlink())
            self.assertEqual(os.readlink(link), CLI_LINK_TARGET)
        self.assertEqual(oct(stat.S_IMODE(link.parent.stat().st_mode)), oct(0o755))
        link.unlink()
        link.write_text("unrelated-tool")
        proc = run(argv, env=clean_env())
        self.assertIn("preserving existing", proc.stderr)
        self.assertFalse(link.is_symlink())
        self.assertEqual(link.read_text(), "unrelated-tool")
        link.unlink()
        link.symlink_to("/opt/other/bin/scry")
        proc = run(argv, env=clean_env())
        self.assertIn("preserving existing symlink", proc.stderr)
        self.assertTrue(link.is_symlink())
        self.assertEqual(os.readlink(link), "/opt/other/bin/scry")
        link.unlink()
        link.mkdir()
        proc = run(argv, env=clean_env())
        self.assertIn("preserving existing", proc.stderr)
        self.assertTrue(link.is_dir() and not link.is_symlink())

    def test_installer_signature(self) -> None:
        proc = run([PKGUTIL, "--check-signature", self.pkg], check=False)
        if Ctx.installer_identity:
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        else:
            self.assertIn("no signature", (proc.stdout + proc.stderr).lower())
            Ctx.gaps.append("pkg is unsigned (SCRY_INSTALLER_IDENTITY unset); Gatekeeper will block it on other Macs")


class ChecksumTests(unittest.TestCase):
    def test_sha256sums(self) -> None:
        lines = (Ctx.dist / "SHA256SUMS.txt").read_text().splitlines()
        entries = dict(reversed(ln.split("  ", 1)) for ln in lines)
        label = arch_label()
        want = {f"Scry-{Ctx.version}-{label}.dmg", f"Scry-{Ctx.version}-{label}.pkg"}
        self.assertEqual(set(entries), want)
        for name, digest in entries.items():
            with self.subTest(file=name):
                self.assertEqual(file_digest(Ctx.dist / name), digest)


def package_env() -> dict[str, str]:
    env = dict(os.environ)
    for key in ("SCRY_APP_BIN", "SCRY_APP_ICON", "SCRY_SKIP_BUILD"):
        env.pop(key, None)
    return env


class PackageScriptTests(unittest.TestCase):
    def setUp(self) -> None:
        if not Ctx.built_here:
            self.skipTest("verifying an existing --dist; package.sh behavior not exercised")

    def test_missing_artifact_fails_cleanly(self) -> None:
        out = Ctx.work / "dist-missing"
        missing = Ctx.work / "no-such-ScryApp"
        args = [a for a in Ctx.package_args if a != "--skip-build"]
        args = replace_flag(args, "--scry-app-bin", str(missing))
        proc = run(
            [PACKAGE_SH, "--mode", "app", "--dist", out, *args],
            env={**package_env(), "SCRY_SKIP_BUILD": "1"},
            check=False,
        )
        self.assertEqual(proc.returncode, 1, proc.stderr)
        self.assertIn(f"missing required artifact: {missing}", proc.stderr)
        self.assertEqual(sorted(p.name for p in out.iterdir()), [], "failed run left files behind")

    def test_version_mismatch_fails_cleanly(self) -> None:
        if "--skip-build" not in Ctx.package_args:
            self.skipTest("version parity rejection is exercised with prebuilt artifacts")
        out = Ctx.work / "dist-version"
        proc = run(
            [PACKAGE_SH, "--mode", "app", "--dist", out, *Ctx.package_args],
            env={**package_env(), "SCRY_VERSION": "9.8.7"},
            check=False,
        )
        self.assertEqual(proc.returncode, 1, proc.stderr)
        self.assertIn("expected 'scry 9.8.7'", proc.stderr)
        self.assertEqual(sorted(p.name for p in out.iterdir()), [], "failed run left files behind")

    def test_app_rerun_is_idempotent(self) -> None:
        before = {p.name: file_digest(p) for p in Ctx.dist.iterdir() if p.is_file()}
        run([PACKAGE_SH, "--mode", "app", "--dist", Ctx.dist, *Ctx.package_args], env=package_env())
        run([CODESIGN, "--verify", "--deep", "--strict", Ctx.app])
        after = {p.name: file_digest(p) for p in Ctx.dist.iterdir() if p.is_file()}
        self.assertEqual(before, after)
        self.assertEqual(sorted(p.name for p in Ctx.dist.iterdir()), sorted(["Scry.app", *before]))


def replace_flag(args: list[str], flag: str, value: str) -> list[str]:
    out = []
    skip = False
    for a in args:
        if skip:
            skip = False
            continue
        if a == flag:
            skip = True
            continue
        out.append(a)
    return [*out, flag, value]


def png_bytes(size: int) -> bytes:
    raw = b"".join(b"\x00" + b"\x2a\x6f\xd0\xff" * size for _ in range(size))

    def chunk(tag: bytes, body: bytes) -> bytes:
        return struct.pack(">I", len(body)) + tag + body + struct.pack(">I", zlib.crc32(tag + body) & 0xFFFFFFFF)

    header = struct.pack(">IIBBBBB", size, size, 8, 6, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"")


def make_stub_app(work: Path) -> tuple[Path, Path]:
    stub_dir = work / "stub"
    iconset = stub_dir / "AppIcon.iconset"
    iconset.mkdir(parents=True)
    src = stub_dir / "main.c"
    src.write_text(
        "#include <stdio.h>\n#include <string.h>\n"
        "int main(int argc, char **argv) {\n"
        f'    if (argc == 2 && strcmp(argv[1], "--version") == 0) puts("{Ctx.version}");\n'
        "    return 0;\n}\n"
    )
    scry = ROOT / "build" / "scry"
    archs = sorted(archs_of(scry)) if scry.is_file() else [os.uname().machine]
    binary = stub_dir / "Scry"
    cmd = ["/usr/bin/cc", "-mmacosx-version-min=15.0", "-O2", "-o", binary, src]
    for a in archs:
        cmd[1:1] = ["-arch", a]
    run(cmd)
    for size in (16, 32, 128, 256, 512):
        (iconset / f"icon_{size}x{size}.png").write_bytes(png_bytes(size))
    icon = stub_dir / "AppIcon.icns"
    run([ICONUTIL, "-c", "icns", "-o", icon, iconset])
    return binary, icon


def main() -> int:
    parser = argparse.ArgumentParser(description="Verify the macOS Scry.app, .dmg, and .pkg packaging.")
    parser.add_argument("--verbose", action="store_true")
    parser.add_argument("--build", action="store_true", help="run just build before packaging instead of --skip-build")
    parser.add_argument("--dist", type=Path, help="verify an existing dist directory instead of packaging into a temp dir")
    parser.add_argument("--stub-app", action="store_true", help="package a stub GUI binary even if apps/ScryApp/build/Scry exists")
    parser.add_argument("--scry-app-bin", type=Path)
    parser.add_argument("--app-icon", type=Path)
    parser.add_argument("--keep", action="store_true", help="keep the temporary work directory")
    opts = parser.parse_args()

    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))

    Ctx.version = os.environ.get("SCRY_VERSION", "0.1.0")
    Ctx.bundle_id = os.environ.get("SCRY_BUNDLE_ID", "io.griset.scry")
    Ctx.identity = os.environ.get("SCRY_CODESIGN_IDENTITY", "-") or "-"
    Ctx.installer_identity = os.environ.get("SCRY_INSTALLER_IDENTITY", "")
    Ctx.verbose = opts.verbose
    Ctx.gaps = []
    Ctx.work = Path(tempfile.mkdtemp(prefix="scry-pkgtest.")).resolve()
    (Ctx.work / "home").mkdir()
    try:
        if opts.dist:
            Ctx.dist = opts.dist.resolve()
            Ctx.built_here = False
            Ctx.app_source = "existing dist"
            Ctx.package_args = []
        else:
            Ctx.dist = Ctx.work / "dist"
            Ctx.built_here = True
            real_bin = ROOT / "apps" / "ScryApp" / "build" / "Scry"
            real_icon = ROOT / "apps" / "ScryApp" / "build" / "AppIcon.icns"
            if opts.scry_app_bin:
                app_bin = opts.scry_app_bin.resolve()
                app_icon = (opts.app_icon or real_icon).resolve()
                Ctx.app_source = f"provided {app_bin}"
                Ctx.package_args = ["--scry-app-bin", str(app_bin), "--app-icon", str(app_icon)]
            elif opts.stub_app:
                app_bin, app_icon = make_stub_app(Ctx.work)
                if opts.app_icon:
                    app_icon = opts.app_icon.resolve()
                Ctx.app_source = "stub"
                Ctx.gaps.append("ScryApp GUI binary is a stub; apps/ScryApp/build/Scry was not packaged")
                Ctx.package_args = ["--scry-app-bin", str(app_bin), "--app-icon", str(app_icon)]
            elif opts.build:
                Ctx.app_source = "apps/ScryApp/build"
                Ctx.package_args = []
            elif real_bin.is_file() and real_icon.is_file():
                Ctx.app_source = "apps/ScryApp/build"
                Ctx.package_args = ["--scry-app-bin", str(real_bin), "--app-icon", str(real_icon)]
            else:
                print(
                    "packaging: FAIL (apps/ScryApp/build/Scry or AppIcon.icns missing; pass --build to build the real GUI or --stub-app for a stub)",
                    file=sys.stderr,
                )
                return 1
            if not opts.build:
                Ctx.package_args.append("--skip-build")
            cmd = [PACKAGE_SH, "--mode", "all", "--dist", Ctx.dist, *Ctx.package_args]
            pkg_env = package_env()
            if opts.verbose:
                cmd.append("--verbose")
                proc = subprocess.run([str(c) for c in cmd], env=pkg_env)
                if proc.returncode != 0:
                    print(f"packaging: FAIL (package.sh exited {proc.returncode})", file=sys.stderr)
                    return proc.returncode
            else:
                proc = subprocess.run(
                    [str(c) for c in cmd],
                    env=pkg_env,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.STDOUT,
                    text=True,
                )
                if proc.returncode != 0:
                    sys.stderr.write(proc.stdout)
                    print(f"packaging: FAIL (package.sh exited {proc.returncode})", file=sys.stderr)
                    return proc.returncode
        Ctx.app = Ctx.dist / "Scry.app"
        if not Ctx.app.is_dir():
            print(f"packaging: FAIL ({Ctx.app} does not exist)", file=sys.stderr)
            return 1
        if Ctx.identity == "-":
            Ctx.gaps.append("ad-hoc signature; Developer ID signing, hardened runtime, and notarization not exercised")
        suite = unittest.TestSuite()
        loader = unittest.TestLoader()
        for case in (InfoPlistTests, LayoutTests, SigningTests, MachOTests, VersionTests, ScryAppTests, VerifyInstallTests, DoctorTests, DmgTests, PkgTests, ChecksumTests, PackageScriptTests):
            suite.addTests(loader.loadTestsFromTestCase(case))
        stream = sys.stderr if opts.verbose else io.StringIO()
        result = unittest.TextTestRunner(stream=stream, verbosity=2).run(suite)
        if not result.wasSuccessful():
            if not opts.verbose:
                sys.stderr.write(stream.getvalue())
            print(
                f"packaging: FAIL ({len(result.failures)} failures, {len(result.errors)} errors of {result.testsRun} tests)",
                file=sys.stderr,
            )
            return 1
        skipped = f", {len(result.skipped)} skipped" if result.skipped else ""
        print(f"packaging: ok ({result.testsRun} tests{skipped}; ScryApp={Ctx.app_source}; signature={'ad-hoc' if Ctx.identity == '-' else Ctx.identity})")
        for gap in dict.fromkeys(Ctx.gaps):
            print(f"unverified: {gap}")
        return 0
    finally:
        if opts.keep:
            print(f"packaging: kept {Ctx.work}", file=sys.stderr)
        else:
            shutil.rmtree(Ctx.work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
