#!/usr/bin/env python3
from __future__ import annotations

import argparse
from collections import Counter
from dataclasses import dataclass, field
import json
import math
import os
from pathlib import Path
import re
import shlex
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
from typing import Any, Callable


SCRIPT_DIR = Path(__file__).resolve().parent
DEFAULT_REPO_ROOT = SCRIPT_DIR.parent.parent
CALIBRATION_REL = Path("tests/calibration")
BINARY_TIMEOUT_S = 30.0
NEGATIVE_TIMEOUT_S = 10.0
PIPELINE_WAIT_S = 3.0
SUN_PATH_MAX_BYTES = 103
STAGES = ("layout", "glass")
FORBIDDEN_COMMENT_MARKERS = ("#", "//", "/*")
ALIAS_RE = re.compile(r"^@[A-Za-z]+\d+$")
SLUG_RE = re.compile(r"^[a-z][a-z0-9]*(?:-[a-z0-9]+)*$")
ID_RE = re.compile(r"^cal(?:\.[a-z0-9_]+)+$")
ACTION_RE = re.compile(r"^(?:last|\d+)$")
DURATION_RE = re.compile(r"^\+\d+(?:us|ms|s)$")
BUDGET_RE = re.compile(r"^\d+(?:ms|s|m)$")
INT_RE = re.compile(r"^-?\d+$")
POINT_RE = re.compile(r"^-?\d+(?:\.\d+)?,-?\d+(?:\.\d+)?$")
SCRUBBED_ENV = ("SCRY_CALIBRATION_DEFECTS", "SCRY_CALIBRATION_WORLD_SOCKET")
LIST_KEYS = frozenset({"app", "schema_version", "clean_mode", "defects"})
LIST_DEFECT_KEYS = frozenset(
    {
        "id",
        "slug",
        "primary_code",
        "primary_code_value",
        "secondary_codes",
        "secondary_code_values",
        "target_id",
        "summary",
    }
)
SELF_CHECK_KEYS = frozenset(
    {
        "app",
        "schema_version",
        "mode",
        "requested_backing_scale",
        "window_server_touched",
        "runtime_oracles_verified",
        "world_socket_tested",
        "passed",
        "checks",
    }
)
SELF_CHECK_CASE_KEYS = frozenset({"case", "passed", "metrics", "detail"})
MANIFEST_KEYS = frozenset(
    {
        "schema_version",
        "app",
        "binary",
        "build_command",
        "contracts_header",
        "clean_mode",
        "default_backing_scale",
        "verification_boundary",
        "accessibility_ids",
        "world_protocol",
        "oracles",
        "clean",
        "defects",
    }
)
CLEAN_KEYS = frozenset(
    {
        "slug",
        "summary",
        "cli_flags_by_stage",
        "env",
        "backing_scale",
        "case_file",
        "world_rules",
        "reproduction_steps",
        "expected_codes",
        "forbidden_codes",
        "required_stages",
        "required_oracles",
    }
)
DEFECT_KEYS = frozenset(
    {
        "id",
        "slug",
        "summary",
        "cli_flags_by_stage",
        "env",
        "backing_scale",
        "case_file",
        "target_id",
        "expected_finding_target_id",
        "world_rules",
        "reproduction_steps",
        "causal_step",
        "primary_code",
        "secondary_codes",
        "primary_oracle_credit_requires",
        "required_stages",
        "required_oracles",
    }
)
CREDIT_RULE = {
    "code_match": "primary_code",
    "target_or_region_match": "expected_finding_target_id",
    "causal_action_match": "causal_step",
}
FINDING_TARGET_OVERRIDES = {"modal-tracking-race": "cal.action.primary"}
OFFSCREEN_FLAG = "--offscreen"
VERIFICATION_BOUNDARY = {
    "wave1_scope": [
        "contract_consistency",
        "scry_case_grammar",
        "headless_fixture_invariants",
        "unix_world_rpc_ordering",
    ],
    "wave2_scope": [
        "live_layout_stage_oracles",
        "live_glass_stage_oracles",
        "100pct_catch_0pct_fp_certification",
    ],
}


class Report:
    def __init__(self, verbose: bool) -> None:
        self.verbose = verbose
        self.results: list[tuple[str, str, bool, str]] = []

    def check(self, group: str, name: str, ok: bool, detail: str = "") -> bool:
        self.results.append((group, name, ok, detail))
        if self.verbose:
            mark = "ok  " if ok else "FAIL"
            print(f"  {mark} [{group}] {name}", flush=True)
            if not ok and detail:
                print(indent(detail), flush=True)
        return ok

    def failures(self) -> list[tuple[str, str, bool, str]]:
        return [r for r in self.results if not r[2]]

    def count(self, group: str) -> tuple[int, int]:
        rows = [r for r in self.results if r[0] == group]
        return sum(1 for r in rows if r[2]), len(rows)


def indent(text: str, prefix: str = "      ") -> str:
    return "\n".join(prefix + line for line in text.splitlines())


def compact(obj: Any) -> str:
    return json.dumps(obj, separators=(",", ":"), ensure_ascii=False)


def canonical(obj: Any) -> str:
    return json.dumps(obj, separators=(",", ":"), ensure_ascii=False, sort_keys=True)


def is_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def is_number(value: Any) -> bool:
    return (isinstance(value, (int, float)) and not isinstance(value, bool)) and math.isfinite(value)


def parse_defect_codes(header_text: str) -> tuple[dict[str, int], str]:
    match = re.search(r"typedef\s+enum\s*\{(?P<body>[^{}]*)\}\s*ScryDefectCode\s*;", header_text, re.S)
    if match is None:
        return {}, "typedef enum { ... } ScryDefectCode; not found"
    codes: dict[str, int] = {}
    next_value = 0
    for raw in match.group("body").split(","):
        entry = raw.strip()
        if not entry:
            continue
        m = re.fullmatch(r"(?P<name>[A-Z][A-Z0-9_]*)\s*(?:=\s*(?P<value>\d+))?", entry)
        if m is None:
            return {}, f"unparseable ScryDefectCode entry: {entry!r}"
        name = m.group("name")
        value = int(m.group("value")) if m.group("value") is not None else next_value
        if name in codes:
            return {}, f"duplicate ScryDefectCode symbol {name}"
        codes[name] = value
        next_value = value + 1
    return codes, ""


@dataclass(frozen=True)
class FlagSpec:
    value: Callable[[str], str | None] | None = None
    required: bool = False


@dataclass(frozen=True)
class VerbSpec:
    positionals: Callable[[list[str]], str | None]
    flags: dict[str, FlagSpec] = field(default_factory=dict)
    one_of: tuple[frozenset[str], ...] = ()


def is_ref(token: str) -> bool:
    return token.startswith("id:") or bool(ALIAS_RE.match(token))


def any_value(token: str) -> str | None:
    return None if token else "empty value"


def choice(*options: str) -> Callable[[str], str | None]:
    def validate(token: str) -> str | None:
        return None if token in options else f"{token!r} not in {{{', '.join(options)}}}"

    return validate


def csv_of(*options: str) -> Callable[[str], str | None]:
    def validate(token: str) -> str | None:
        parts = token.split(",")
        bad = [p for p in parts if p not in options]
        if bad:
            return f"{bad} not in {{{', '.join(options)}}}"
        if len(set(parts)) != len(parts):
            return f"duplicate entries in {token!r}"
        return None

    return validate


def matches(pattern: re.Pattern[str], label: str) -> Callable[[str], str | None]:
    def validate(token: str) -> str | None:
        return None if pattern.match(token) else f"{token!r} is not a valid {label}"

    return validate


def ref_value(token: str) -> str | None:
    return None if is_ref(token) else f"{token!r} is not a REF (expected id:cal.*)"


def positions(*validators: Callable[[str], str | None], minimum: int | None = None) -> Callable[[list[str]], str | None]:
    low = len(validators) if minimum is None else minimum

    def validate(args: list[str]) -> str | None:
        if not low <= len(args) <= len(validators):
            return f"expected {low}..{len(validators)} positional arguments, got {len(args)}: {args}"
        for validator, token in zip(validators, args):
            err = validator(token)
            if err:
                return err
        return None

    return validate


def optional_ref_then(last: Callable[[str], str | None]) -> Callable[[list[str]], str | None]:
    def validate(args: list[str]) -> str | None:
        if len(args) == 1:
            return last(args[0])
        if len(args) == 2:
            return ref_value(args[0]) or last(args[1])
        return f"expected [REF] plus one argument, got {args}"

    return validate


NONE = positions()
REF = positions(ref_value)
OPT_REF = positions(ref_value, minimum=0)
ACTION = matches(ACTION_RE, "ACTION_ID|last")
STAGE = FlagSpec(choice(*STAGES))
HOST = FlagSpec(choice("vm", "local"))
BOOL = FlagSpec()

VERBS: dict[str, VerbSpec] = {
    "open": VerbSpec(
        positions(any_value),
        {
            "--stage": STAGE,
            "--host": HOST,
            "--world": FlagSpec(any_value),
            "--session": FlagSpec(matches(SLUG_RE, "session name")),
        },
    ),
    "reload": VerbSpec(NONE, {"--build": FlagSpec(any_value), "--replay": BOOL}),
    "redo": VerbSpec(NONE),
    "stage": VerbSpec(positions(choice(*STAGES)), {"--host": HOST}),
    "status": VerbSpec(NONE),
    "close": VerbSpec(NONE, {"--all": BOOL}),
    "doctor": VerbSpec(NONE),
    "see": VerbSpec(OPT_REF, {"-i": BOOL, "--diff": BOOL}),
    "look": VerbSpec(OPT_REF, {"--annotate": BOOL, "--raw": BOOL, "--out": FlagSpec(any_value)}),
    "film": VerbSpec(positions(ACTION, minimum=0), {"--stage": STAGE, "--world": FlagSpec(any_value)}),
    "zoom": VerbSpec(REF, {"--scale": FlagSpec(choice("4", "8")), "--grid": BOOL}),
    "diff": VerbSpec(positions(any_value, any_value)),
    "matrix": VerbSpec(
        NONE,
        {
            "--axes": FlagSpec(csv_of("appearance", "contrast", "scale", "motion", "rtl"), required=True),
            "--presets": FlagSpec(any_value),
        },
    ),
    "measure": VerbSpec(positions(ref_value, ref_value, minimum=1)),
    "why": VerbSpec(positions(ACTION, minimum=0)),
    "trace": VerbSpec(
        positions(ACTION, minimum=0),
        {"--filter": FlagSpec(csv_of("ipc", "layout", "ca", "stalls", "world"))},
    ),
    "click": VerbSpec(
        REF,
        {
            "--at": FlagSpec(matches(POINT_RE, "X,Y point")),
            "--modifiers": FlagSpec(csv_of("opt", "cmd", "shift")),
            "--film": BOOL,
        },
    ),
    "down": VerbSpec(REF),
    "up": VerbSpec(NONE, {"--same-position": BOOL}),
    "hover": VerbSpec(REF, {"--until": FlagSpec(choice("tooltip")), "--hold": FlagSpec(matches(re.compile(r"^\d+$"), "MS"))}),
    "press": VerbSpec(optional_ref_then(any_value)),
    "type": VerbSpec(optional_ref_then(any_value), {"--ime": BOOL}),
    "drag": VerbSpec(
        REF,
        {"--to": FlagSpec(ref_value), "--by": FlagSpec(matches(POINT_RE, "DX,DY")), "--cancel": BOOL},
        one_of=(frozenset({"--to", "--by"}),),
    ),
    "scroll": VerbSpec(REF, {"--dy": FlagSpec(matches(INT_RE, "N"), required=True), "--momentum": BOOL}),
    "resize": VerbSpec(
        NONE,
        {
            "--width": FlagSpec(matches(re.compile(r"^\d+$"), "W"), required=True),
            "--height": FlagSpec(matches(re.compile(r"^\d+$"), "H"), required=True),
            "--sweep": BOOL,
        },
    ),
    "do": VerbSpec(positions(choice("-"))),
    "sweep": VerbSpec(
        NONE,
        {
            "--axes": FlagSpec(
                csv_of(
                    "visual",
                    "strings",
                    "interactions",
                    "races",
                    "keyboard",
                    "scroll",
                    "resize",
                    "leaks",
                    "energy",
                    "sanitizers",
                )
            ),
            "--budget": FlagSpec(matches(BUDGET_RE, "budget duration")),
        },
    ),
    "hunt": VerbSpec(positions(any_value), {"--vary": FlagSpec(any_value, required=True)}),
    "repro": VerbSpec(positions(any_value)),
    "keep": VerbSpec(positions(any_value), {"--out": FlagSpec(any_value)}),
    "verify": VerbSpec(positions(any_value), {"--stage": STAGE}),
    "verdict": VerbSpec(NONE),
}

SUBCOMMANDS: dict[str, dict[str, VerbSpec]] = {
    "modal": {
        "accept": VerbSpec(NONE),
        "dismiss": VerbSpec(NONE),
        "click": VerbSpec(positions(matches(ALIAS_RE, "@mN modal button"))),
    },
    "world": {
        "preset": VerbSpec(positions(any_value)),
        "show": VerbSpec(NONE),
        "reset": VerbSpec(NONE),
        "set": VerbSpec(positions(matches(re.compile(r"^[^=\s]+=.*$"), "<path>=<val>"))),
        "patch": VerbSpec(positions(any_value, any_value)),
        "rule": VerbSpec(
            positions(any_value),
            {
                "--delay": FlagSpec(matches(re.compile(r"^\d+$"), "MS")),
                "--error": FlagSpec(any_value),
                "--drop": BOOL,
                "--once": BOOL,
            },
        ),
        "hold": VerbSpec(positions(any_value), {"--as": FlagSpec(matches(SLUG_RE, "barrier ID"))}),
        "release": VerbSpec(positions(matches(SLUG_RE, "barrier ID"))),
        "record": VerbSpec(
            positions(any_value),
            {"--read-only": FlagSpec(required=True), "--out": FlagSpec(any_value, required=True)},
        ),
    },
    "clock": {
        "freeze": VerbSpec(NONE),
        "resume": VerbSpec(NONE),
        "step": VerbSpec(positions(matches(DURATION_RE, "+DURATION"))),
        "fire-next-timer": VerbSpec(NONE),
    },
}


@dataclass
class Command:
    lineno: int
    raw: str
    tokens: list[str]
    verb: str
    sub: str | None
    flags: dict[str, str | bool]
    positionals: list[str]


def parse_command(lineno: int, raw: str) -> tuple[Command | None, str]:
    try:
        tokens = shlex.split(raw)
    except ValueError as exc:
        return None, f"shlex: {exc}"
    if not tokens or tokens[0] != "scry":
        return None, "line must start with 'scry'"
    if len(tokens) < 2:
        return None, "missing verb"
    verb = tokens[1]
    rest = tokens[2:]
    sub: str | None = None
    if verb in SUBCOMMANDS:
        if not rest or rest[0] not in SUBCOMMANDS[verb]:
            return None, f"'scry {verb}' needs one of {sorted(SUBCOMMANDS[verb])}"
        sub = rest[0]
        spec = SUBCOMMANDS[verb][sub]
        rest = rest[1:]
    elif verb in VERBS:
        spec = VERBS[verb]
    else:
        return None, f"unknown verb {verb!r}"
    if "--" in rest:
        return None, f"'--' argument passthrough is not in the ARCHITECTURE.md section 4 grammar for 'scry {verb}'; seeded-app launch flags belong in manifest.json cli_flags_by_stage"
    flags: dict[str, str | bool] = {}
    positional: list[str] = []
    i = 0
    while i < len(rest):
        token = rest[i]
        if token.startswith("-") and token != "-":
            name = token.split("=", 1)[0]
            if "=" in token and name in spec.flags:
                return None, f"use '{name} VALUE', not '{token}'"
            if token not in spec.flags:
                return None, f"unknown flag {token!r} for 'scry {verb}{' ' + sub if sub else ''}'"
            if token in flags:
                return None, f"duplicate flag {token!r}"
            fs = spec.flags[token]
            if fs.value is None:
                flags[token] = True
                i += 1
                continue
            if i + 1 >= len(rest):
                return None, f"flag {token!r} needs a value"
            value = rest[i + 1]
            err = fs.value(value)
            if err:
                return None, f"{token}: {err}"
            flags[token] = value
            i += 2
            continue
        positional.append(token)
        i += 1
    for name, fs in spec.flags.items():
        if fs.required and name not in flags:
            return None, f"missing required flag {name}"
    for group in spec.one_of:
        present = [g for g in group if g in flags]
        if len(present) != 1:
            return None, f"exactly one of {sorted(group)} is required"
    err = spec.positionals(positional)
    if err:
        return None, err
    return Command(lineno, raw, tokens, verb, sub, flags, positional), ""


def command_satisfies(cmd: Command, evidence: dict[str, Any]) -> bool:
    if cmd.verb != evidence.get("verb"):
        return False
    if "sub" in evidence and cmd.sub != evidence["sub"]:
        return False
    if "flag" in evidence:
        value = cmd.flags.get(evidence["flag"])
        if value is None:
            return False
        if "includes" in evidence and (not isinstance(value, str) or evidence["includes"] not in value.split(",")):
            return False
    if "target" in evidence and f"id:{evidence['target']}" not in cmd.tokens:
        return False
    return True


def is_subsequence(needle: list[str], haystack: list[str]) -> bool:
    it = iter(haystack)
    return all(any(line == item for line in it) for item in needle)


def binary_flag_errors(flags: Any, slugs: set[str]) -> list[str]:
    if not isinstance(flags, list) or not all(isinstance(f, str) for f in flags):
        return ["flags must be a list of strings"]
    errors: list[str] = []
    seen: Counter[str] = Counter()
    i = 0
    while i < len(flags):
        flag = flags[i]
        seen[flag] += 1
        if flag == OFFSCREEN_FLAG:
            i += 1
            continue
        if flag not in {
            "--mode",
            "--defect",
            "--defects",
            "--world-socket",
            "--backing-scale",
            "--poll-interval-ms",
            "--modal-timeout-ms",
        }:
            errors.append(f"unsupported seeded-app flag {flag!r}")
            i += 1
            continue
        if i + 1 >= len(flags):
            errors.append(f"{flag} needs a value")
            break
        value = flags[i + 1]
        if flag == "--mode" and value != "clean":
            errors.append(f"--mode {value!r} must be 'clean'")
        if flag == "--defect" and value not in slugs:
            errors.append(f"--defect {value!r} is not a manifest slug")
        if flag == "--defects" and any(v not in slugs for v in value.split(",")):
            errors.append(f"--defects {value!r} contains unknown slugs")
        if flag == "--world-socket" and not 1 <= len(value.encode("utf-8")) <= SUN_PATH_MAX_BYTES:
            errors.append(f"--world-socket path must be 1..{SUN_PATH_MAX_BYTES} UTF-8 bytes")
        if flag == "--backing-scale":
            try:
                scale = float(value)
                if not (math.isfinite(scale) and 1.0 <= scale <= 4.0):
                    errors.append(f"--backing-scale {value} outside [1.0, 4.0]")
            except ValueError:
                errors.append(f"--backing-scale {value!r} is not a number")
        for name, low, high in (("--poll-interval-ms", 20, 5000), ("--modal-timeout-ms", 0, 30000)):
            if flag == name and not (INT_RE.match(value) and low <= int(value) <= high):
                errors.append(f"{name} {value!r} outside [{low}, {high}]")
        i += 2
    errors += [f"flag {f} repeated" for f, n in seen.items() if n > 1 and f != "--defect"]
    return errors


def flag_value(flags: list[str], name: str) -> str | None:
    for i, flag in enumerate(flags[:-1]):
        if flag == name:
            return flags[i + 1]
    return None


def render_world_rule(rule: dict[str, Any]) -> str | None:
    if rule.get("verb") == "hold" and set(rule) <= {"verb", "target", "as"} and isinstance(rule.get("target"), str):
        line = f"scry world hold {rule['target']}"
        if "as" in rule:
            line += f" --as {rule['as']}"
        return line
    return None


class Static:
    def __init__(self, report: Report, root: Path) -> None:
        self.r = report
        self.root = root
        self.cal = root / CALIBRATION_REL
        self.codes: dict[str, int] = {}
        self.manifest: dict[str, Any] = {}
        self.ids: set[str] = set()
        self.entries: list[dict[str, Any]] = []
        self.commands: dict[str, list[Command]] = {}

    def ok(self, name: str, cond: bool, detail: str = "") -> bool:
        return self.r.check("static", name, cond, detail)

    def run(self) -> bool:
        if not self.load():
            return False
        self.check_top_level()
        self.check_codes()
        self.check_entries()
        self.check_world_protocol()
        self.check_oracle_catalog()
        self.check_cases()
        self.check_clean_full_load()
        return not self.r.failures()

    def load(self) -> bool:
        header = self.root / "include/scry/contracts.h"
        try:
            text = header.read_text(encoding="utf-8")
        except OSError as exc:
            return self.ok("contracts.h readable", False, str(exc))
        self.codes, err = parse_defect_codes(text)
        if not self.ok("contracts.h ScryDefectCode parsed", not err and bool(self.codes), err):
            return False
        values = list(self.codes.values())
        self.ok(
            "contracts.h ScryDefectCode values unique, SCRY_DEFECT_* prefixed, NONE == 0",
            len(set(values)) == len(values)
            and all(k.startswith("SCRY_DEFECT_") for k in self.codes)
            and self.codes.get("SCRY_DEFECT_NONE") == 0,
            json.dumps(self.codes),
        )
        path = self.cal / "manifest.json"
        try:
            manifest = json.loads(path.read_text(encoding="utf-8"))
        except (OSError, ValueError) as exc:
            return self.ok("manifest.json parses", False, str(exc))
        if not self.ok("manifest.json is an object", isinstance(manifest, dict)):
            return False
        self.manifest = manifest
        return True

    def check_top_level(self) -> None:
        m = self.manifest
        self.ok("manifest keys exact", set(m) == MANIFEST_KEYS, f"missing={sorted(MANIFEST_KEYS - set(m))} extra={sorted(set(m) - MANIFEST_KEYS)}")
        self.ok("manifest schema_version == 1", m.get("schema_version") == 1 and is_int(m.get("schema_version")))
        self.ok("manifest app == seeded-app", m.get("app") == "seeded-app")
        self.ok("manifest binary path", m.get("binary") == "examples/seeded-app/build/seeded-app", repr(m.get("binary")))
        self.ok("manifest build_command", m.get("build_command") == "make -C examples/seeded-app", repr(m.get("build_command")))
        self.ok("manifest contracts_header", m.get("contracts_header") == "include/scry/contracts.h")
        self.ok("manifest clean_mode == clean", m.get("clean_mode") == "clean")
        self.ok("manifest default_backing_scale == 2.0", m.get("default_backing_scale") == 2.0)
        self.ok("manifest verification_boundary exact", m.get("verification_boundary") == VERIFICATION_BOUNDARY, compact(m.get("verification_boundary")))
        ids = m.get("accessibility_ids")
        good = isinstance(ids, list) and all(isinstance(i, str) and ID_RE.match(i) for i in ids)
        self.ok("accessibility_ids are cal.* strings", good, compact(ids))
        if good:
            self.ok("accessibility_ids unique", len(set(ids)) == len(ids), str([i for i, n in Counter(ids).items() if n > 1]))
            self.ids = set(ids)
        clean = m.get("clean")
        defects = m.get("defects")
        if self.ok("clean entry is an object", isinstance(clean, dict)) and self.ok(
            "defects is a non-empty list of objects",
            isinstance(defects, list) and bool(defects) and all(isinstance(d, dict) for d in defects),
        ):
            self.entries = [clean] + defects

    def code_ref_ok(self, ref: Any) -> str:
        if not isinstance(ref, dict) or set(ref) != {"symbol", "value"}:
            return f"{compact(ref)} must be {{\"symbol\", \"value\"}}"
        sym, val = ref["symbol"], ref["value"]
        if sym not in self.codes:
            return f"{sym!r} is not a ScryDefectCode in contracts.h"
        if not is_int(val) or self.codes[sym] != val:
            return f"{sym} value {val!r} != contracts.h value {self.codes[sym]}"
        if val == 0:
            return f"{sym} is SCRY_DEFECT_NONE"
        return ""

    def check_codes(self) -> None:
        if not self.entries:
            return
        clean, defects = self.entries[0], self.entries[1:]
        nonzero = sorted(((s, v) for s, v in self.codes.items() if v != 0), key=lambda kv: kv[1])
        forbidden = clean.get("forbidden_codes")
        errs = [e for e in (self.code_ref_ok(r) for r in forbidden or []) if e] if isinstance(forbidden, list) else ["not a list"]
        self.ok("clean.forbidden_codes entries match contracts.h", not errs, "\n".join(errs))
        got = [(r.get("symbol"), r.get("value")) for r in forbidden or [] if isinstance(r, dict)] if isinstance(forbidden, list) else []
        self.ok(
            f"clean.forbidden_codes == all {len(nonzero)} non-zero ScryDefectCodes in value order",
            got == nonzero,
            f"missing={sorted(set(nonzero) - set(got))} extra={sorted(set(got) - set(nonzero), key=str)} count={len(got)}",
        )
        self.ok("clean.expected_codes == []", clean.get("expected_codes") == [])
        for d in defects:
            slug = d.get("slug")
            err = self.code_ref_ok(d.get("primary_code"))
            self.ok(f"{slug}: primary_code matches contracts.h", not err, err)
            sec = d.get("secondary_codes")
            if not self.ok(f"{slug}: secondary_codes is a list", isinstance(sec, list)):
                continue
            errs = [e for e in (self.code_ref_ok(r) for r in sec) if e]
            self.ok(f"{slug}: secondary_codes match contracts.h", not errs, "\n".join(errs))
            syms = [r.get("symbol") for r in sec if isinstance(r, dict)]
            prim = d.get("primary_code", {}).get("symbol") if isinstance(d.get("primary_code"), dict) else None
            self.ok(f"{slug}: secondary_codes unique and exclude primary", len(set(syms)) == len(syms) and prim not in syms, compact(syms))

    def check_entries(self) -> None:
        if not self.entries:
            return
        clean, defects = self.entries[0], self.entries[1:]
        self.ok("clean keys exact", set(clean) == CLEAN_KEYS, f"missing={sorted(CLEAN_KEYS - set(clean))} extra={sorted(set(clean) - CLEAN_KEYS)}")
        self.ok("clean.slug == clean", clean.get("slug") == "clean")
        self.ok("clean.case_file == cases/clean.scry", clean.get("case_file") == "cases/clean.scry")
        self.ok("defect ids are 1..N in canonical order", [d.get("id") for d in defects] == list(range(1, len(defects) + 1)), compact([d.get("id") for d in defects]))
        slugs = [d.get("slug") for d in defects]
        self.ok("defect slugs unique, kebab-case, not 'clean'", len(set(slugs)) == len(slugs) and all(isinstance(s, str) and SLUG_RE.match(s) and s != "clean" for s in slugs), compact(slugs))
        cases = [e.get("case_file") for e in self.entries]
        self.ok("case_file values unique", len(set(map(str, cases))) == len(cases), compact(cases))
        slug_set = {s for s in slugs if isinstance(s, str)}
        self.ok(
            "FINDING_TARGET_OVERRIDES name only manifest slugs",
            set(FINDING_TARGET_OVERRIDES) <= slug_set,
            f"unknown={sorted(set(FINDING_TARGET_OVERRIDES) - slug_set)}",
        )
        for d in defects:
            slug = d.get("slug")
            self.ok(f"{slug}: keys exact", set(d) == DEFECT_KEYS, f"missing={sorted(DEFECT_KEYS - set(d))} extra={sorted(set(d) - DEFECT_KEYS)}")
            self.ok(f"{slug}: case_file == cases/{slug}.scry", d.get("case_file") == f"cases/{slug}.scry", repr(d.get("case_file")))
            target = d.get("target_id")
            finding = d.get("expected_finding_target_id")
            want_finding = FINDING_TARGET_OVERRIDES.get(str(slug), target)
            self.ok(f"{slug}: target_id in accessibility_ids", target in self.ids, repr(target))
            self.ok(f"{slug}: expected_finding_target_id in accessibility_ids", finding in self.ids, repr(finding))
            self.ok(
                f"{slug}: expected_finding_target_id == {want_finding} (the control the seeded defect corrupts)",
                finding == want_finding,
                f"expected_finding_target_id={finding!r} target_id={target!r}",
            )
            self.ok(f"{slug}: primary_oracle_credit_requires exact", d.get("primary_oracle_credit_requires") == CREDIT_RULE, compact(d.get("primary_oracle_credit_requires")))
            causal = d.get("causal_step")
            steps = d.get("reproduction_steps")
            self.ok(
                f"{slug}: causal_step is null or one of reproduction_steps",
                causal is None or (isinstance(steps, list) and causal in steps),
                repr(causal),
            )
        for e in self.entries:
            slug = e.get("slug")
            self.check_launch(e, slug_set)
            stages = e.get("required_stages")
            self.ok(
                f"{slug}: required_stages start with layout, subset of {list(STAGES)}",
                isinstance(stages, list) and bool(stages) and stages[0] == "layout" and len(set(stages)) == len(stages) and set(stages) <= set(STAGES),
                compact(stages),
            )
            steps = e.get("reproduction_steps")
            self.ok(
                f"{slug}: reproduction_steps non-empty scry act/observe lines",
                isinstance(steps, list) and bool(steps) and all(isinstance(s, str) and s.startswith("scry ") and s.split()[1] not in {"open", "verdict", "close"} for s in steps),
                compact(steps),
            )
            rules = e.get("world_rules")
            self.ok(
                f"{slug}: world_rules renderable",
                isinstance(rules, list) and all(isinstance(r, dict) and render_world_rule(r) for r in rules),
                compact(rules),
            )
            summary = e.get("summary")
            self.ok(f"{slug}: summary non-empty", isinstance(summary, str) and bool(summary.strip()))

    def check_launch(self, e: dict[str, Any], slug_set: set[str]) -> None:
        slug = str(e.get("slug"))
        clean = slug == "clean"
        env = e.get("env")
        want_env = {"SCRY_CALIBRATION_DEFECTS": "" if clean else slug, "SCRY_CALIBRATION_WORLD_SOCKET": "{world_socket}"}
        self.ok(f"{slug}: env == {compact(want_env)}", env == want_env, compact(env))
        stages = e.get("required_stages") if isinstance(e.get("required_stages"), list) else []
        by_stage = e.get("cli_flags_by_stage")
        if not self.ok(
            f"{slug}: cli_flags_by_stage keys == required_stages",
            isinstance(by_stage, dict) and list(by_stage) == stages,
            f"cli_flags_by_stage={compact(by_stage)} required_stages={compact(stages)}",
        ):
            return
        scale = e.get("backing_scale")
        self.ok(f"{slug}: backing_scale in [1,4]", is_number(scale) and 1.0 <= scale <= 4.0, repr(scale))
        selection = "--mode clean" if clean else f"--defect {slug}"
        bases: list[list[str]] = []
        for stage, flags in by_stage.items():
            name = f"{slug}: cli_flags_by_stage[{stage}]"
            errs = binary_flag_errors(flags, slug_set)
            if not self.ok(f"{name} valid for seeded-app", not errs, "\n".join(errs)):
                continue
            if stage == "layout":
                self.ok(f"{name} includes {OFFSCREEN_FLAG} (headless layout stage)", OFFSCREEN_FLAG in flags, compact(flags))
            elif stage == "glass":
                self.ok(f"{name} omits {OFFSCREEN_FLAG} (glass captures and drives an on-display window)", OFFSCREEN_FLAG not in flags, compact(flags))
            if clean:
                selected = flag_value(flags, "--mode") == "clean" and "--defect" not in flags and "--defects" not in flags
            else:
                selected = flags.count("--defect") == 1 and flag_value(flags, "--defect") == slug and "--mode" not in flags and "--defects" not in flags
            self.ok(f"{name} selects exactly {selection}", selected, compact(flags))
            declared = flag_value(flags, "--backing-scale")
            consistent = is_number(scale) and (
                float(declared) == float(scale) if declared is not None and re.match(r"^\d+(\.\d+)?$", declared) else (declared is None and scale == 2.0)
            )
            self.ok(f"{name} agrees with backing_scale", consistent, f"backing_scale={scale!r} flag={declared!r}")
            bases.append([f for f in flags if f != OFFSCREEN_FLAG])
        self.ok(
            f"{slug}: cli_flags_by_stage variants differ only by {OFFSCREEN_FLAG}",
            all(b == bases[0] for b in bases),
            compact(by_stage),
        )

    def check_world_protocol(self) -> None:
        wp = self.manifest.get("world_protocol")
        if not self.ok("world_protocol is an object", isinstance(wp, dict)):
            return
        reqs, resps = wp.get("requests"), wp.get("responses")
        self.ok("world_protocol socket env/placeholder", wp.get("socket_env") == "SCRY_CALIBRATION_WORLD_SOCKET" and wp.get("socket_placeholder") == "{world_socket}")
        self.ok("world_protocol sun_path_max_bytes == 103", wp.get("sun_path_max_bytes") == SUN_PATH_MAX_BYTES)
        if not self.ok("world_protocol requests/responses are 3-element lists", isinstance(reqs, list) and isinstance(resps, list) and len(reqs) == len(resps) == 3):
            return
        self.ok("world_protocol request ids are 1,2,3", [r.get("id") for r in reqs if isinstance(r, dict)] == [1, 2, 3])
        try:
            generated = [world_response(wp, r) for r in reqs]
            self.ok(
                "world_protocol responses == generator(requests) byte-for-byte",
                [compact(g) for g in generated] == [compact(r) for r in resps],
                "\n".join(f"generated {compact(g)}\nmanifest  {compact(r)}" for g, r in zip(generated, resps)),
            )
        except (KeyError, TypeError, ValueError) as exc:
            self.ok("world_protocol responses generator", False, repr(exc))
        order = wp.get("held_reply_order")
        apply_ids = [r["id"] for r in reqs if isinstance(r, dict) and r.get("method") == "state.apply"]
        self.ok("world_protocol held_reply_order permutes state.apply ids", isinstance(order, list) and sorted(order) == sorted(apply_ids) and order != apply_ids, compact(order))
        finals = wp.get("expected_final_state")
        self.ok(
            "world_protocol expected_final_state covers clean and stale-async-reply",
            isinstance(finals, dict)
            and set(finals) == {"clean", "stale-async-reply"}
            and all(isinstance(v, dict) and set(v) == {"applied_seq", "applied_value"} for v in finals.values()),
            compact(finals),
        )

    def check_oracle_catalog(self) -> None:
        catalog = self.manifest.get("oracles")
        good = isinstance(catalog, dict) and bool(catalog)
        if good:
            for name, spec in catalog.items():
                ev = spec.get("evidence") if isinstance(spec, dict) else None
                entry_ok = (
                    isinstance(spec, dict)
                    and re.match(r"^\d+(\.\d+)?$", str(spec.get("section", "")))
                    and isinstance(spec.get("summary"), str)
                    and isinstance(ev, list)
                    and bool(ev)
                    and all(isinstance(x, dict) and (x.get("verb") in VERBS or x.get("verb") in SUBCOMMANDS) and set(x) <= {"verb", "sub", "flag", "includes", "target"} for x in ev)
                )
                self.ok(f"oracle {name}: section/summary/evidence well-formed", bool(entry_ok), compact(spec))
        self.ok("oracles catalog non-empty object", good)
        names = set(catalog) if good else set()
        for e in self.entries:
            req = e.get("required_oracles")
            self.ok(
                f"{e.get('slug')}: required_oracles non-empty, unique, in catalog",
                isinstance(req, list) and bool(req) and len(set(req)) == len(req) and set(req) <= names,
                compact(req),
            )

    def check_cases(self) -> None:
        cases_dir = self.cal / "cases"
        try:
            present = sorted(p.name for p in cases_dir.iterdir())
        except OSError as exc:
            self.ok("cases/ directory readable", False, str(exc))
            return
        expected = sorted(Path(str(e.get("case_file"))).name for e in self.entries)
        self.ok(
            "cases/ bijects with manifest (no orphan or missing .scry files)",
            present == expected and all(Path(str(e.get("case_file"))).parent == Path("cases") for e in self.entries),
            f"orphans={sorted(set(present) - set(expected))} missing={sorted(set(expected) - set(present))}",
        )
        binary = self.manifest.get("binary")
        catalog = self.manifest.get("oracles") if isinstance(self.manifest.get("oracles"), dict) else {}
        for e in self.entries:
            slug = str(e.get("slug"))
            path = self.cal / str(e.get("case_file"))
            label = f"{slug}.scry"
            try:
                text = path.read_text(encoding="utf-8")
            except (OSError, UnicodeDecodeError) as exc:
                self.ok(f"{label}: readable UTF-8", False, str(exc))
                continue
            hits = [
                f"line {n}: {marker!r} in {line!r}"
                for n, line in enumerate(text.splitlines(), 1)
                for marker in FORBIDDEN_COMMENT_MARKERS
                if marker in line
            ]
            self.ok(f"{label}: zero comment markers (#, //, /*)", not hits, "\n".join(hits))
            ws = [n for n, line in enumerate(text.split("\n"), 1) if line != line.rstrip() or "\t" in line or "\r" in line]
            self.ok(f"{label}: LF, final newline, no trailing whitespace or tabs", text.endswith("\n") and not ws, f"bad lines {ws}")
            cmds: list[Command] = []
            errs: list[str] = []
            for n, line in enumerate(text.splitlines(), 1):
                if not line.strip():
                    continue
                cmd, err = parse_command(n, line)
                if cmd is None:
                    errs.append(f"line {n}: {err}: {line!r}")
                    continue
                cmds.append(cmd)
            self.ok(f"{label}: every line parses with shlex as a valid ARCHITECTURE.md section 4 command", not errs, "\n".join(errs))
            self.commands[slug] = cmds
            aliases = [f"line {c.lineno}: {t}" for c in cmds for t in c.tokens if ALIAS_RE.match(t)]
            self.ok(f"{label}: no ephemeral @eN/@mN aliases", not aliases, "\n".join(aliases))
            unknown = [f"line {c.lineno}: {t}" for c in cmds for t in c.tokens if "id:" in t and (not t.startswith("id:") or t[3:] not in self.ids)]
            self.ok(f"{label}: every id: locator is a frozen cal.* identifier", not unknown, "\n".join(unknown))
            if not cmds:
                self.ok(f"{label}: non-empty", False)
                continue
            first, lines = cmds[0], [c.raw for c in cmds]
            opens = [c.lineno for c in cmds if c.verb == "open"]
            want_open = f"scry open {binary} --stage layout --session cal-{slug}"
            self.ok(
                f"{label}: starts with the only open line {want_open!r}",
                first.raw == want_open and opens == [first.lineno],
                f"open lines {opens}; line {first.lineno}: {first.raw!r}",
            )
            self.ok(f"{label}: ends with 'scry verdict' then 'scry close'", lines[-2:] == ["scry verdict", "scry close"], compact(lines[-2:]))
            for key in ("target_id", "expected_finding_target_id"):
                target = e.get(key)
                if target is not None:
                    self.ok(f"{label}: references {key} id:{target}", any(f"id:{target}" in c.tokens for c in cmds))
            steps = e.get("reproduction_steps") if isinstance(e.get("reproduction_steps"), list) else []
            self.ok(f"{label}: reproduction_steps appear in order", is_subsequence(steps, lines), compact(steps))
            holds = [c for c in cmds if c.verb == "world" and c.sub == "hold"]
            dangling = [c.raw for c in holds if not any(r.verb == "world" and r.sub == "release" and r.positionals == [c.flags.get("--as")] and r.lineno > c.lineno for r in cmds)]
            self.ok(f"{label}: every world hold --as ID is released later", not dangling and all("--as" in c.flags for c in holds), compact(dangling))
            rules = e.get("world_rules") if isinstance(e.get("world_rules"), list) else []
            declared = sorted(filter(None, (render_world_rule(r) for r in rules if isinstance(r, dict))))
            used = sorted(c.raw for c in cmds if c.verb == "world" and c.sub in {"hold", "rule", "set", "patch", "preset"})
            self.ok(f"{label}: world mutations == manifest world_rules", declared == used, f"declared={declared} used={used}")
            for oracle in e.get("required_oracles") or []:
                evidence = catalog.get(oracle, {}).get("evidence", []) if isinstance(catalog.get(oracle), dict) else []
                self.ok(
                    f"{label}: drives evidence for oracle {oracle}",
                    any(command_satisfies(c, ev) for c in cmds for ev in evidence),
                    f"needs one of {compact(evidence)}",
                )

    def check_clean_full_load(self) -> None:
        if not self.entries:
            return
        clean, defects = self.entries[0], self.entries[1:]
        clean_cmds = self.commands.get("clean", [])
        clean_tokens = {t for c in clean_cmds for t in c.tokens}
        missing_targets = sorted({str(d.get(k)) for d in defects for k in ("target_id", "expected_finding_target_id") if f"id:{d.get(k)}" not in clean_tokens})
        self.ok("clean.scry references every defect target_id and expected_finding_target_id", not missing_targets, compact(missing_targets))
        steps = Counter(clean.get("reproduction_steps") or [])
        short = []
        for d in defects:
            for step, n in Counter(d.get("reproduction_steps") or []).items():
                if steps[step] < n:
                    short.append(f"{d.get('slug')}: {step!r} x{n} (clean has x{steps[step]})")
        self.ok("clean.reproduction_steps cover every defect interaction path with multiplicity", not short, "\n".join(short))
        oracles = set(clean.get("required_oracles") or [])
        need = {o for d in defects for o in d.get("required_oracles") or []}
        catalog = set(self.manifest.get("oracles") or {})
        self.ok("clean.required_oracles == full oracle catalog (superset of every defect)", oracles == catalog and need <= oracles, f"missing={sorted((catalog | need) - oracles)}")
        stages = set(clean.get("required_stages") or [])
        need_stages = {s for d in defects for s in d.get("required_stages") or []}
        self.ok("clean.required_stages covers every defect stage", need_stages <= stages, f"missing={sorted(need_stages - stages)}")
        rules = {compact(r) for r in clean.get("world_rules") or []}
        need_rules = {compact(r) for d in defects for r in d.get("world_rules") or []}
        self.ok("clean.world_rules cover every defect world rule", need_rules <= rules, f"missing={sorted(need_rules - rules)}")


def world_response(wp: dict[str, Any], request: dict[str, Any]) -> dict[str, Any]:
    rid = request["id"]
    params = request["params"]
    if request["method"] == "state.apply":
        return {"id": rid, "result": {"seq": params["seq"], "value": params["value"], "status": "ok"}}
    if request["method"] == "poll.tick":
        tick = params["tick"]
        tpl = wp["poll_rows"]
        rows = [
            {
                "id": tpl["id"].format(index=i, tick=tick),
                "label": tpl["label"].format(index=i, tick=tick),
                "tooltip": tpl["tooltip"].format(index=i, tick=tick),
            }
            for i in range(tpl["count"])
        ]
        return {"id": rid, "result": {"tick": tick, "rows": rows}}
    raise ValueError(f"unknown method {request['method']!r}")


class Peer:
    def __init__(self, sock: socket.socket) -> None:
        self.sock = sock
        self.lock = threading.Lock()

    def send(self, obj: dict[str, Any]) -> None:
        with self.lock:
            try:
                self.sock.sendall((compact(obj) + "\n").encode("utf-8"))
            except OSError:
                pass


class MockWorld:
    def __init__(self, path: str, protocol: dict[str, Any]) -> None:
        self.path = path
        self.protocol = protocol
        self.order: list[int] = list(protocol["held_reply_order"])
        self.listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.listener.bind(path)
        self.listener.listen(8)
        self.listener.settimeout(0.1)
        self.cond = threading.Condition()
        self.stop = threading.Event()
        self.received: list[Any] = []
        self.sent_ids: list[Any] = []
        self.errors: list[str] = []
        self.connections = 0
        self.held: dict[int, tuple[Peer, dict[str, Any]]] = {}
        self.first_hold: float | None = None
        self.released = False
        self.peers: list[Peer] = []
        self.threads: list[threading.Thread] = []

    def __enter__(self) -> MockWorld:
        for target in (self._accept_loop, self._watchdog):
            t = threading.Thread(target=target, daemon=True)
            t.start()
            self.threads.append(t)
        return self

    def __exit__(self, *exc: object) -> None:
        self.stop.set()
        try:
            self.listener.close()
        except OSError:
            pass
        for peer in list(self.peers):
            try:
                peer.sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            peer.sock.close()
        for t in self.threads:
            t.join(timeout=2.0)

    def _accept_loop(self) -> None:
        while not self.stop.is_set():
            try:
                conn, _ = self.listener.accept()
            except socket.timeout:
                continue
            except OSError:
                return
            conn.settimeout(None)
            peer = Peer(conn)
            with self.cond:
                self.connections += 1
                self.peers.append(peer)
            t = threading.Thread(target=self._serve, args=(peer,), daemon=True)
            t.start()
            self.threads.append(t)

    def _watchdog(self) -> None:
        while not self.stop.wait(0.05):
            with self.cond:
                if self.held and not self.released and self.first_hold is not None and time.monotonic() - self.first_hold > PIPELINE_WAIT_S:
                    self.errors.append(
                        f"client did not pipeline state.apply: only ids {sorted(self.held)} were in flight after {PIPELINE_WAIT_S:.0f}s; "
                        f"all of {sorted(self.order)} must be sent before any reply so the world can reorder them"
                    )
                    self._flush_locked(sorted(self.held))

    def _flush_locked(self, ids: list[int]) -> None:
        self.released = True
        for rid in ids:
            if rid in self.held:
                peer, resp = self.held.pop(rid)
                peer.send(resp)
                self.sent_ids.append(rid)

    def _serve(self, peer: Peer) -> None:
        buf = b""
        while True:
            try:
                chunk = peer.sock.recv(65536)
            except OSError:
                break
            if not chunk:
                break
            buf += chunk
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                self._handle(peer, line)
        if buf.strip():
            with self.cond:
                self.errors.append(f"unterminated trailing bytes from client: {buf[:200]!r}")

    def _handle(self, peer: Peer, line: bytes) -> None:
        try:
            obj = json.loads(line.decode("utf-8"))
        except (UnicodeDecodeError, ValueError) as exc:
            with self.cond:
                self.errors.append(f"invalid JSON line {line[:200]!r}: {exc}")
            return
        with self.cond:
            self.received.append(obj)
        try:
            resp = world_response(self.protocol, obj)
        except (KeyError, TypeError, ValueError, AttributeError) as exc:
            with self.cond:
                self.errors.append(f"unanswerable request {compact(obj)}: {exc!r}")
            if isinstance(obj, dict) and "id" in obj:
                peer.send({"id": obj["id"], "error": {"code": -32600, "message": "invalid request"}})
            return
        if obj.get("method") == "state.apply" and obj.get("id") in self.order:
            with self.cond:
                if self.released:
                    peer.send(resp)
                    self.sent_ids.append(obj["id"])
                    return
                self.held[obj["id"]] = (peer, resp)
                if self.first_hold is None:
                    self.first_hold = time.monotonic()
                if all(i in self.held for i in self.order):
                    self._flush_locked(self.order)
            return
        peer.send(resp)
        with self.cond:
            self.sent_ids.append(obj.get("id"))


@dataclass
class Run:
    argv: list[str]
    code: int | None
    stdout: str
    stderr: str
    timed_out: bool
    seconds: float
    env: dict[str, str] = field(default_factory=dict)

    def describe(self) -> str:
        status = f"timed out after {self.seconds:.1f}s" if self.timed_out else f"exit {self.code}"
        assigns = "".join(f"{k}={shlex.quote(v)} " for k, v in self.env.items())
        return f"$ {assigns}{shlex.join(self.argv)}\n{status}\n--- stdout ---\n{self.stdout.rstrip()}\n--- stderr ---\n{self.stderr.rstrip()}"


def run_binary(binary: Path, args: list[str], timeout: float = BINARY_TIMEOUT_S, env: dict[str, str] | None = None) -> Run:
    argv = [str(binary)] + args
    child_env = {k: v for k, v in os.environ.items() if k not in SCRUBBED_ENV}
    overlay = dict(env or {})
    child_env.update(overlay)
    start = time.monotonic()
    try:
        proc = subprocess.run(argv, capture_output=True, text=True, timeout=timeout, env=child_env, stdin=subprocess.DEVNULL)
        return Run(argv, proc.returncode, proc.stdout, proc.stderr, False, time.monotonic() - start, overlay)
    except subprocess.TimeoutExpired as exc:
        out = exc.stdout.decode("utf-8", "replace") if isinstance(exc.stdout, bytes) else (exc.stdout or "")
        err = exc.stderr.decode("utf-8", "replace") if isinstance(exc.stderr, bytes) else (exc.stderr or "")
        return Run(argv, None, out, err, True, time.monotonic() - start, overlay)
    except OSError as exc:
        return Run(argv, None, "", f"{type(exc).__name__}: {exc}", False, time.monotonic() - start, overlay)


def case_matches(case: Any, slug: str) -> bool:
    return isinstance(case, str) and (case == slug or slug in re.split(r"[^a-z0-9-]+", case))


class Binary:
    def __init__(self, report: Report, static: Static, binary: Path) -> None:
        self.r = report
        self.s = static
        self.binary = binary
        self.m = static.manifest
        self.defects = static.entries[1:]
        self.slugs = [str(d.get("slug")) for d in self.defects]

    def ok(self, name: str, cond: bool, detail: str = "") -> bool:
        return self.r.check("binary", name, cond, detail)

    def json_run(self, label: str, args: list[str], expect_exit: int = 0, env: dict[str, str] | None = None) -> tuple[dict[str, Any] | None, Run]:
        run = run_binary(self.binary, args, env=env)
        self.ok(f"{label}: exits {expect_exit}", run.code == expect_exit and not run.timed_out, run.describe())
        return self.parse_json_object(label, run)

    def parse_json_object(self, label: str, run: Run) -> tuple[dict[str, Any] | None, Run]:
        name = f"{label}: stdout is one JSON object"
        try:
            doc = json.loads(run.stdout)
        except ValueError as exc:
            self.ok(name, False, f"{exc}\n{run.describe()}")
            return None, run
        if not self.ok(name, isinstance(doc, dict), f"decoded JSON {type(doc).__name__} {compact(doc)[:200]}, not an object\n{run.describe()}"):
            return None, run
        return doc, run

    def run(self) -> None:
        if not self.ok("binary exists and is executable", self.binary.is_file() and os.access(self.binary, os.X_OK), f"{self.binary} missing; build with `{self.m.get('build_command')}` or pass --static-only"):
            return
        self.list_defects()
        scale = float(self.m.get("default_backing_scale", 2.0))
        self.self_check("--self-check --all", ["--self-check", "--all"], "all", scale, False, ["clean"] + self.slugs)
        self.self_check("--self-check --mode clean", ["--self-check", "--mode", "clean"], "clean", scale, False, ["clean"])
        for value, expect in (("1", 1.0), ("2", 2.0)):
            self.self_check(f"--self-check --all --backing-scale {value}", ["--self-check", "--all", "--backing-scale", value], "all", expect, False, ["clean"] + self.slugs)
        for d in self.defects:
            slug = str(d.get("slug"))
            scale_flags = [] if d.get("backing_scale") == scale else ["--backing-scale", f"{d.get('backing_scale'):g}"]
            want_scale = float(d.get("backing_scale", scale))
            flags = ["--self-check", "--defect", slug] + scale_flags
            self.self_check(" ".join(flags), flags, "defect", want_scale, False, [slug])
            selector = {"SCRY_CALIBRATION_DEFECTS": str(d["env"]["SCRY_CALIBRATION_DEFECTS"])}
            env_flags = ["--self-check"] + scale_flags
            self.self_check(f"SCRY_CALIBRATION_DEFECTS={selector['SCRY_CALIBRATION_DEFECTS']} {' '.join(env_flags)}", env_flags, "defect", want_scale, False, [slug], env=selector)
        self.negatives()
        self.world()

    def list_defects(self) -> None:
        doc, run = self.json_run("--list-defects", ["--list-defects"])
        if doc is None:
            return
        detail = run.describe()
        if not self.ok("--list-defects: top-level keys exact", set(doc) == LIST_KEYS, detail):
            return
        self.ok("--list-defects: app/schema_version/clean_mode", doc["app"] == self.m.get("app") and doc["schema_version"] == 1 and is_int(doc["schema_version"]) and doc["clean_mode"] == self.m.get("clean_mode"), compact({k: doc[k] for k in ("app", "schema_version", "clean_mode")}))
        got = doc["defects"]
        if not self.ok(f"--list-defects: {len(self.defects)} defects", isinstance(got, list) and len(got) == len(self.defects), f"got {len(got) if isinstance(got, list) else type(got).__name__}"):
            return
        for want, have in zip(self.defects, got):
            slug = want.get("slug")
            if not self.ok(f"--list-defects {slug}: keys exact", isinstance(have, dict) and set(have) == LIST_DEFECT_KEYS, compact(have)):
                continue
            expected = {
                "id": want.get("id"),
                "slug": slug,
                "primary_code": want["primary_code"]["symbol"],
                "primary_code_value": want["primary_code"]["value"],
                "secondary_codes": [c["symbol"] for c in want["secondary_codes"]],
                "secondary_code_values": [c["value"] for c in want["secondary_codes"]],
                "target_id": want.get("target_id"),
            }
            actual = {k: have[k] for k in expected}
            diffs = [f"{k}: binary={compact(actual[k])} manifest={compact(v)}" for k, v in expected.items() if compact(actual[k]) != compact(v)]
            self.ok(f"--list-defects {slug}: matches manifest and contracts.h", not diffs, "\n".join(diffs))
            self.ok(f"--list-defects {slug}: summary non-empty", isinstance(have["summary"], str) and bool(have["summary"].strip()))

    def self_check(
        self,
        label: str,
        args: list[str],
        mode: str,
        scale: float,
        world: bool,
        cases: list[str],
        run_result: tuple[dict[str, Any] | None, Run] | None = None,
        env: dict[str, str] | None = None,
    ) -> dict[str, Any] | None:
        doc, run = run_result if run_result else self.json_run(label, args, env=env)
        if doc is None:
            return None
        detail = run.describe()
        if not self.ok(f"{label}: top-level keys exact", set(doc) == SELF_CHECK_KEYS, detail):
            return None
        fields = {
            "app": doc["app"] == self.m.get("app"),
            "schema_version": doc["schema_version"] == 1 and is_int(doc["schema_version"]),
            "mode": doc["mode"] == mode,
            "requested_backing_scale": is_number(doc["requested_backing_scale"]) and float(doc["requested_backing_scale"]) == scale,
            "window_server_touched": doc["window_server_touched"] is False,
            "runtime_oracles_verified": doc["runtime_oracles_verified"] is False,
            "world_socket_tested": doc["world_socket_tested"] is world,
            "passed": doc["passed"] is True,
        }
        bad = [f"{k}={compact(doc[k])}" for k, v in fields.items() if not v]
        self.ok(
            f"{label}: mode={mode} scale={scale:g} passed=true window_server_touched=false runtime_oracles_verified=false world_socket_tested={str(world).lower()}",
            not bad,
            f"unexpected {', '.join(bad)}\n{detail}",
        )
        checks = doc["checks"]
        shaped = isinstance(checks, list) and bool(checks) and all(
            isinstance(c, dict) and SELF_CHECK_CASE_KEYS <= set(c) and isinstance(c["case"], str) and isinstance(c["passed"], bool) and isinstance(c["metrics"], dict) and isinstance(c["detail"], str)
            for c in checks
        )
        if not self.ok(f"{label}: checks[] well-formed", shaped, compact(checks)):
            return None
        failed = [f"{c['case']}: {c['detail']} metrics={compact(c['metrics'])}" for c in checks if c["passed"] is not True]
        self.ok(f"{label}: every check passed", not failed, "\n".join(failed))
        missing = [s for s in cases if not any(case_matches(c["case"], s) for c in checks)]
        self.ok(f"{label}: covers {len(cases)} case(s)", not missing, f"missing cases {missing}; got {[c['case'] for c in checks]}")
        return doc

    def negatives(self) -> None:
        cases = [
            ("unknown defect", ["--defect", "nonexistent"]),
            ("conflicting mode", ["--mode", "clean", "--defect", "view-leak"]),
            ("invalid backing scale", ["--backing-scale", "0"]),
            ("overlong world socket", ["--world-socket", "/tmp/" + "a" * 110]),
        ]
        for name, args in cases:
            for prefix, suffix in ((["--self-check"], []), ([], ["--offscreen"])):
                argv = prefix + args + suffix
                run = run_binary(self.binary, argv, timeout=NEGATIVE_TIMEOUT_S)
                hint = "\nprocess did not exit; it likely accepted the arguments and launched UI" if run.timed_out else ""
                self.ok(
                    f"negative {name} ({shlex.join(argv)}): exit 2 with diagnostic",
                    run.code == 2 and bool((run.stderr + run.stdout).strip()),
                    run.describe() + hint,
                )

    def world(self) -> None:
        wp = self.m.get("world_protocol")
        finals = wp.get("expected_final_state", {}) if isinstance(wp, dict) else {}
        for slug, mode, args in (
            ("clean", "clean", ["--self-check", "--mode", "clean"]),
            ("stale-async-reply", "defect", ["--self-check", "--defect", "stale-async-reply"]),
        ):
            self.world_case(slug, mode, args, wp, finals.get(slug, {}))

    def world_case(self, slug: str, mode: str, args: list[str], wp: dict[str, Any], final: dict[str, Any]) -> None:
        label = f"world RPC {slug}"
        tmp = tempfile.mkdtemp(prefix="scry-", dir="/tmp")
        try:
            path = os.path.join(tmp, "w.sock")
            if not self.ok(f"{label}: socket path {path} under {SUN_PATH_MAX_BYTES} bytes", len(path.encode("utf-8")) <= SUN_PATH_MAX_BYTES):
                return
            with MockWorld(path, wp) as mock:
                run = run_binary(self.binary, args + ["--world-socket", path])
            transcript = (
                f"connections={mock.connections}\nreceived={compact(mock.received)}\nsent_ids={compact(mock.sent_ids)}\nerrors={compact(mock.errors)}"
            )
            detail = f"{run.describe()}\n--- mock world ---\n{transcript}"
            self.ok(f"{label}: mock world saw no protocol errors", not mock.errors, detail)
            want = sorted(canonical(r) for r in wp["requests"])
            got = sorted(canonical(r) for r in mock.received)
            self.ok(f"{label}: received exactly the 3 frozen requests", got == want, f"want={want}\ngot={got}\n{detail}")
            ids = [r.get("id") for r in mock.received if isinstance(r, dict) and r.get("method") == "state.apply"]
            self.ok(f"{label}: slow (id=1) sent before fast (id=2)", ids == sorted(ids), compact(ids))
            order = [i for i in mock.sent_ids if i in wp["held_reply_order"]]
            self.ok(f"{label}: replies delivered fast-first {compact(wp['held_reply_order'])}", order == wp["held_reply_order"], compact(mock.sent_ids))
            self.ok(f"{label}: self-check exits 0", run.code == 0 and not run.timed_out, detail)
            parsed = self.self_check(label, args, mode, float(self.m.get("default_backing_scale", 2.0)), True, [slug], self.parse_json_object(label, run))
            if parsed is None:
                return
            sources = []
            if "applied_seq" in parsed or "applied_value" in parsed:
                sources.append(("top-level", parsed))
            sources += [(f"checks[{c['case']}].metrics", c["metrics"]) for c in parsed["checks"] if "applied_seq" in c["metrics"] or "applied_value" in c["metrics"]]
            observed = [f"{where}: applied_seq={compact(src.get('applied_seq'))} applied_value={compact(src.get('applied_value'))}" for where, src in sources]
            self.ok(
                f"{label}: final applied_seq={final.get('applied_seq')} applied_value={final.get('applied_value')!r}",
                bool(sources) and all(src.get("applied_seq") == final.get("applied_seq") and is_int(src.get("applied_seq")) and src.get("applied_value") == final.get("applied_value") for _, src in sources),
                "\n".join(observed) or f"no applied_seq/applied_value reported\n{detail}",
            )
        finally:
            shutil.rmtree(tmp, ignore_errors=True)


def summarize(report: Report, static_only: bool) -> int:
    failures = report.failures()
    s_ok, s_n = report.count("static")
    b_ok, b_n = report.count("binary")
    gap = "live stage=layout/glass oracles unverified until Wave 2"
    if failures:
        if not report.verbose:
            for group, name, _, detail in failures:
                print(f"FAIL [{group}] {name}")
                if detail:
                    print(indent(detail))
        binary = "skipped (--static-only)" if static_only else f"{b_ok}/{b_n}"
        print(f"calibration: FAIL ({len(failures)} of {len(report.results)} checks failed; static {s_ok}/{s_n}, binary {binary}; {gap})")
        return 1
    if static_only:
        print(f"calibration: PASS (static {s_ok}/{s_n}; binary, self-check and world RPC checks SKIPPED by --static-only; {gap})")
    else:
        print(f"calibration: PASS (static {s_ok}/{s_n}, binary {b_ok}/{b_n} incl. self-check and AF_UNIX world RPC; {gap})")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Validate the scry seeded-defect calibration benchmark (Wave 1 scope).")
    parser.add_argument("--verbose", action="store_true", help="List every check as it runs.")
    parser.add_argument("--static-only", action="store_true", help="Skip seeded-app execution and world RPC checks.")
    parser.add_argument("--binary", type=Path, help="seeded-app binary (default <repo>/examples/seeded-app/build/seeded-app).")
    parser.add_argument("--repo-root", type=Path, default=DEFAULT_REPO_ROOT, help="Repository root to validate.")
    args = parser.parse_args(argv)
    root = args.repo_root.resolve()
    report = Report(args.verbose)
    static = Static(report, root)
    if args.verbose:
        print(f"calibration: static checks ({root})", flush=True)
    static_ok = static.run()
    if not args.static_only:
        if static_ok:
            binary = (args.binary or root / str(static.manifest.get("binary", ""))).resolve()
            if args.verbose:
                print(f"calibration: binary checks ({binary})", flush=True)
            Binary(report, static, binary).run()
        else:
            report.check("binary", "binary checks run", False, "not run: the manifest or cases failed static checks, so binary comparisons would be meaningless")
    return summarize(report, args.static_only)


if __name__ == "__main__":
    sys.exit(main())
