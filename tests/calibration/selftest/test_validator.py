from __future__ import annotations

import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest


HERE = Path(__file__).resolve().parent
CALIBRATION = HERE.parent
REPO = CALIBRATION.parent.parent
VALIDATOR = CALIBRATION / "validate_calibration.py"
FAKE = HERE / "fake_seeded_app.py"


def run_validator(*args: str) -> subprocess.CompletedProcess[str]:
    env = dict(os.environ, PYTHONDONTWRITEBYTECODE="1")
    return subprocess.run(
        [sys.executable, "-I", str(VALIDATOR), *args],
        capture_output=True,
        text=True,
        timeout=180,
        env=env,
    )


class ValidatorTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="scry-cal-test-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)

    def fake_binary(self, fault: str = "") -> Path:
        path = self.tmp / f"seeded-app-{fault or 'ok'}"
        path.write_text(
            "#!/bin/sh\n"
            f"SCRY_FAKE_FAULT={shlex.quote(fault)} exec {shlex.quote(sys.executable)} -I {shlex.quote(str(FAKE))} \"$@\"\n",
            encoding="utf-8",
        )
        path.chmod(0o755)
        return path

    def assert_result(self, proc: subprocess.CompletedProcess[str], code: int, needle: str) -> None:
        output = proc.stdout + proc.stderr
        self.assertEqual(proc.returncode, code, output)
        self.assertIn(needle, output, output)


class StaticTests(ValidatorTestCase):
    def copy_repo(self) -> Path:
        root = Path(tempfile.mkdtemp(prefix="repo-", dir=self.tmp))
        (root / "include/scry").mkdir(parents=True)
        shutil.copy2(REPO / "include/scry/contracts.h", root / "include/scry/contracts.h")
        dest = root / "tests/calibration"
        dest.mkdir(parents=True)
        shutil.copy2(CALIBRATION / "manifest.json", dest / "manifest.json")
        shutil.copytree(CALIBRATION / "cases", dest / "cases")
        return root

    def mutate_text(self, path: Path, old: str, new: str) -> None:
        text = path.read_text(encoding="utf-8")
        self.assertIn(old, text)
        path.write_text(text.replace(old, new, 1), encoding="utf-8")

    def mutate_manifest(self, root: Path, edit) -> None:
        path = root / "tests/calibration/manifest.json"
        doc = json.loads(path.read_text(encoding="utf-8"))
        edit(doc)
        path.write_text(json.dumps(doc, indent=2) + "\n", encoding="utf-8")

    def test_repository_passes(self) -> None:
        self.assert_result(run_validator("--static-only"), 0, "calibration: PASS (static")

    def test_copied_repository_passes(self) -> None:
        root = self.copy_repo()
        self.assert_result(run_validator("--static-only", "--repo-root", str(root)), 0, "SKIPPED by --static-only")

    def test_mutations_fail(self) -> None:
        cases = "tests/calibration/cases"
        text_mutations = [
            ("comment marker", f"{cases}/low-contrast.scry", "scry see -i\n", "scry see -i\n# note\n", "zero comment markers"),
            ("ephemeral alias", f"{cases}/broken-undo.scry", "scry click id:cal.action.undo", "scry click @e3", "no ephemeral @eN/@mN aliases"),
            ("unknown locator", f"{cases}/view-leak.scry", "scry see id:cal.poll.list --diff", "scry see id:cal.nope --diff", "frozen cal.* identifier"),
            ("unknown flag", f"{cases}/off-main-ui.scry", "scry click id:cal.action.poll", "scry click id:cal.action.poll --double", "unknown flag '--double'"),
            ("unknown verb", f"{cases}/sibling-overlap.scry", "scry see -i", "scry peek -i", "unknown verb 'peek'"),
            ("open passthrough", f"{cases}/view-churn.scry", "--session cal-view-churn\n", "--session cal-view-churn -- --defect view-churn --offscreen\n", "'--' argument passthrough is not in the ARCHITECTURE.md section 4 grammar"),
            ("open session drift", f"{cases}/view-churn.scry", "--session cal-view-churn\n", "--session cal-other\n", "view-churn.scry: starts with the only open line"),
            ("finding target unreferenced", f"{cases}/modal-tracking-race.scry", "scry down id:cal.action.primary\n", "", "references expected_finding_target_id id:cal.action.primary"),
            ("missing close", f"{cases}/low-contrast.scry", "scry verdict\nscry close\n", "scry verdict\n", "ends with 'scry verdict' then 'scry close'"),
            ("clean drops a path", f"{cases}/clean.scry", "scry click id:cal.action.async_fast\n", "", "clean.scry: reproduction_steps appear in order"),
            ("dangling hold", f"{cases}/stale-async-reply.scry", "scry world release slow1\n", "", "is released later"),
            ("header grows", "include/scry/contracts.h", "SCRY_DEFECT_STAGE_DIVERGENCE = 31", "SCRY_DEFECT_STAGE_DIVERGENCE = 31,\n    SCRY_DEFECT_NEW = 32", "all 32 non-zero ScryDefectCodes"),
        ]
        for name, rel, old, new, needle in text_mutations:
            with self.subTest(name):
                root = self.copy_repo()
                self.mutate_text(root / rel, old, new)
                self.assert_result(run_validator("--static-only", "--repo-root", str(root)), 1, needle)
        with self.subTest("orphan case"):
            root = self.copy_repo()
            (root / f"{cases}/extra.scry").write_text("scry status\n", encoding="utf-8")
            self.assert_result(run_validator("--static-only", "--repo-root", str(root)), 1, "orphans=['extra.scry']")

        def entry(doc, slug: str) -> dict:
            return doc["clean"] if slug == "clean" else next(d for d in doc["defects"] if d["slug"] == slug)

        manifest_mutations = [
            ("secondary value drift", lambda doc: entry(doc, "view-churn")["secondary_codes"][0].update(value=21), "view-churn: secondary_codes match contracts.h"),
            ("clean loses an interaction path", lambda doc: doc["clean"]["reproduction_steps"].remove("scry click id:cal.status.toggle"), "cover every defect interaction path"),
            ("unknown target", lambda doc: entry(doc, "subpixel-blur").update(target_id="cal.divider.thick"), "subpixel-blur: target_id in accessibility_ids"),
            ("defect glass stage offscreen", lambda doc: entry(doc, "one-frame-flash")["cli_flags_by_stage"]["glass"].append("--offscreen"), "one-frame-flash: cli_flags_by_stage[glass] omits --offscreen"),
            ("clean glass stage offscreen", lambda doc: entry(doc, "clean")["cli_flags_by_stage"]["glass"].append("--offscreen"), "clean: cli_flags_by_stage[glass] omits --offscreen"),
            ("layout stage on-display", lambda doc: entry(doc, "view-leak")["cli_flags_by_stage"]["layout"].remove("--offscreen"), "view-leak: cli_flags_by_stage[layout] includes --offscreen"),
            ("glass stage missing", lambda doc: entry(doc, "modal-tracking-race")["cli_flags_by_stage"].pop("glass"), "modal-tracking-race: cli_flags_by_stage keys == required_stages"),
            ("stage variants diverge", lambda doc: entry(doc, "clean")["cli_flags_by_stage"]["glass"].extend(["--poll-interval-ms", "50"]), "clean: cli_flags_by_stage variants differ only by --offscreen"),
            ("env loses defect selector", lambda doc: entry(doc, "view-leak")["env"].pop("SCRY_CALIBRATION_DEFECTS"), "view-leak: env =="),
            ("finding target credits trigger", lambda doc: entry(doc, "modal-tracking-race").update(expected_finding_target_id="cal.action.modal"), "modal-tracking-race: expected_finding_target_id == cal.action.primary"),
            ("finding target drifts", lambda doc: entry(doc, "broken-undo").update(expected_finding_target_id="cal.action.redo"), "broken-undo: expected_finding_target_id == cal.action.undo"),
            ("credit rule loses field binding", lambda doc: entry(doc, "low-contrast")["primary_oracle_credit_requires"].update(target_or_region_match=True), "low-contrast: primary_oracle_credit_requires exact"),
        ]
        for name, edit, needle in manifest_mutations:
            with self.subTest(name):
                root = self.copy_repo()
                self.mutate_manifest(root, edit)
                self.assert_result(run_validator("--static-only", "--repo-root", str(root)), 1, needle)


class BinaryTests(ValidatorTestCase):
    def test_conforming_fake_passes(self) -> None:
        proc = run_validator("--binary", str(self.fake_binary()))
        self.assert_result(proc, 0, "incl. self-check and AF_UNIX world RPC")

    def test_missing_binary_fails(self) -> None:
        proc = run_validator("--binary", str(self.tmp / "absent"))
        self.assert_result(proc, 1, "binary exists and is executable")

    def test_faults_fail(self) -> None:
        faults = [
            ("wrong-primary", "--list-defects view-churn: matches manifest and contracts.h"),
            ("no-stale-guard", "world RPC clean: final applied_seq=2"),
            ("serial-rpc", "client did not pipeline state.apply"),
            ("touch-window-server", "window_server_touched=true"),
            ("accept-bad-scale", "negative invalid backing scale"),
            ("drop-case", "missing cases"),
            ("ignore-env-defects", "SCRY_CALIBRATION_DEFECTS=view-leak --self-check: mode=defect"),
        ]
        for fault, needle in faults:
            with self.subTest(fault):
                proc = run_validator("--binary", str(self.fake_binary(fault)))
                self.assert_result(proc, 1, needle)

    def test_null_json_output_fails_every_consumer(self) -> None:
        proc = run_validator("--binary", str(self.fake_binary("null-output")))
        for needle in (
            "FAIL [binary] --list-defects: stdout is one JSON object",
            "FAIL [binary] --self-check --all: stdout is one JSON object",
            "FAIL [binary] --self-check --defect view-leak: stdout is one JSON object",
            "FAIL [binary] world RPC clean: stdout is one JSON object",
            "FAIL [binary] world RPC stale-async-reply: stdout is one JSON object",
        ):
            with self.subTest(needle):
                self.assert_result(proc, 1, needle)


if __name__ == "__main__":
    unittest.main()
