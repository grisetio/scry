#!/usr/bin/env python3
import argparse
import json
import os
import re
import shlex
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
DEFAULT_RUSSET_SRC = ("/Users/kgriset/.local/state/t3-code-visuals/worktrees/nix-hosts/"
                      "01634968-8cf6a5298c439494/hosts/darwin/russet-menubar")
LOGICAL_SOCKET = "~/.local/state/russet/control.sock"
SESSION = "rm"
SUN_PATH_MAX = 103
COMMAND_TIMEOUT_S = 90
RECEIPT_MAX_LINES = 39
RUSSET_READ_DEADLINE_S = 3.0
GB = 1 << 30
HEADER_RE = re.compile(r"^(OK|FAIL) (.*) · (\d+)us · action #(\d+) · gen (\d+)$")
STAMP_RE = re.compile(r"^\[stage=(layout|glass) \| input=\S+ \| capture=\S+ \| time=\S+ \| host=\S+\]$")
STATUS_TITLE_RE = re.compile(r"^ \d+\.\dG$")
SLIM = "role=AXButton;title=Slim 6G;ivar=_modes"
AUTO = "role=AXButton;title=Auto 14G;ivar=_modes"
OPEN_T3 = "role=AXButton;title=Open T3;ivar=_open"
MODE_NOTICE = "Changing memory mode…"
SOURCE_FACTS = [
    ("main.m", '@".local/state/russet/control.sock"', "control socket under NSHomeDirectory()"),
    ("main.m", '@{@"v": @1, @"id": identifier, @"method": method, @"params": params}', "v1 request envelope"),
    ("main.m", 'rpc(@"status", @{}, &s, NULL)', "status poll"),
    ("main.m", 'rpc(@"telemetry", @{}, NULL, &t)', "telemetry poll after successful status"),
    ("main.m", '@"memory.set" params:@{@"mode":@[@"auto", @"slim", @"max"][index]}', "memory.set mode switch"),
    ("main.m", '@[@"Auto 14G", @"Slim 6G", @"Max 14G"]', "memory mode segments"),
    ("main.m", '@"Open T3"', "Open T3 button"),
    ("main.m", '_modes.selectedSegment = (NSInteger)s.mode - 1;', "segment re-derived from cached status"),
    ("main.m", '@"Changing memory mode…"', "busy notice inserted into header"),
    ("main.m", "self->_popover.shown ? 2 : 10", "2 s poll cadence while the popover is shown"),
    ("main.m", "[_readouts removeFromSuperview];", "readouts rebuilt on every update"),
    ("main.m", "type == ACTION ? 60000 : 3000", "3 s read deadline for polls"),
    ("main.m", "[alert runModal];", "NSAlert runModal on launch failure"),
    ("main.m", '[self launch:@"com.t3tools.t3code" arguments:nil];', "Open T3 workspace launch"),
    ("menubar_logic.c", "count(root, \"v\") == 1 && *id && !strcmp(id, string(root, \"id\"))", "strict v/id match"),
    ("menubar_logic.c", "ok == YES_VALUE && json_is_object(result) && !failure", "success forbids any error member"),
    ("menubar_logic.c", "ok == NO_VALUE && !result && *string(failure, \"code\")", "failure forbids any result member"),
    ("menubar_logic.h", "typedef enum { MODE_UNKNOWN, MODE_AUTO, MODE_SLIM, MODE_MAX } MemoryMode;", "mode enum order"),
]
BUILD_FACTS = ["-std=c11 -O2 -Wall -Wextra -Werror -c menubar_logic.c", "-fobjc-arc", "-ljansson",
               "-framework Foundation -framework AppKit -framework QuartzCore -framework CoreGraphics"]


def compact(value):
    return json.dumps(value, separators=(",", ":"), ensure_ascii=False)


def strict_reply_problem(request, reply):
    if not isinstance(reply, dict) or reply.get("v") != 1 or reply.get("id") != request.get("id"):
        return "reply must echo v=1 and the request id"
    if reply.get("ok") is True:
        if not isinstance(reply.get("result"), dict) or "error" in reply:
            return "ok:true requires an object result and no error member"
    elif reply.get("ok") is False:
        err = reply.get("error")
        if "result" in reply or not isinstance(err, dict) or not err.get("code") or not err.get("message"):
            return "ok:false requires error.code, error.message and no result member"
    else:
        return "ok must be a boolean"
    return None


class RussetUpstream:
    def __init__(self, path):
        self.path = path
        self.lock = threading.Lock()
        self.transcript = []
        self.violations = []
        self.mode = "auto"
        self.since = int(time.time()) - 3 * 3600 - 17 * 60
        self.ticks = 0
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.bind(path)
        self.sock.listen(64)
        self.sock.settimeout(0.2)
        self.running = True
        self.thread = threading.Thread(target=self.serve, daemon=True)
        self.thread.start()

    def status(self):
        configured = {"auto": 14 * GB, "slim": 6 * GB, "max": 14 * GB}[self.mode]
        return {
            "vm": {"state": "running", "since_unix": self.since, "vcpus": 8, "nested_kvm": True, "last_error": ""},
            "guestd": {"connected": True},
            "memory": {"mode": self.mode, "configured_bytes": configured, "next_start_bytes": configured,
                       "restart_required": False},
            "t3_mac": {"reachable": True, "nearest_expiry_days": 26.4, "nearest_expiry_client": "iPhone",
                       "nearest_expiry_iso": ""},
            "t3_vm": {"reachable": True, "nearest_expiry_days": 20.2, "nearest_expiry_client": "MacBook Pro",
                      "nearest_expiry_iso": ""},
            "tailscale_vm": {"running": True},
            "latch_vm": {"state": "unlocked"},
        }

    def telemetry(self):
        self.ticks += 1
        footprint = (4 * GB if self.mode != "slim" else 3 * GB) + (self.ticks % 5) * (1 << 20)
        return {
            "host": {"total_bytes": 24 * GB, "active_bytes": 10 * GB, "wired_bytes": 4 * GB,
                     "compressed_bytes": 2 * GB, "free_bytes": 6 * GB, "swap_used_bytes": 0,
                     "vm_footprint_bytes": footprint, "root_disk_bytes": 17 * GB, "root_logical_bytes": 96 * GB,
                     "pressure_level": "normal"},
            "guest": {"mem_total_bytes": 14 * GB, "mem_available_bytes": 8 * GB - (self.ticks % 7) * (1 << 24),
                      "zram_used_bytes": GB // 4, "active_ssh_sessions": 0,
                      "cpu_usage_pct": 18.0 + (self.ticks % 9)},
        }

    def reply(self, request):
        rid = request.get("id")
        if (request.get("v") != 1 or not isinstance(rid, str) or not rid or not isinstance(request.get("method"), str)
                or not isinstance(request.get("params"), dict)):
            self.violations.append(f"malformed request {compact(request)}")
            return {"v": 1, "id": rid if isinstance(rid, str) else "", "ok": False,
                    "error": {"code": "bad_request", "message": "malformed v1 request"}}
        method, params = request["method"], request["params"]
        with self.lock:
            if method == "status" and not params:
                return {"v": 1, "id": rid, "ok": True, "result": self.status()}
            if method == "telemetry" and not params:
                return {"v": 1, "id": rid, "ok": True, "result": self.telemetry()}
            if method == "memory.set" and params.get("mode") in ("auto", "slim", "max") and len(params) == 1:
                self.mode = params["mode"]
                return {"v": 1, "id": rid, "ok": True, "result": {"mode": self.mode}}
        self.violations.append(f"unexpected request {compact(request)}")
        return {"v": 1, "id": rid, "ok": False,
                "error": {"code": "unsupported", "message": f"unsupported request {method}"}}

    def handle(self, conn):
        buf = b""
        try:
            conn.settimeout(None)
            while True:
                chunk = conn.recv(65536)
                if not chunk:
                    return
                buf += chunk
                while b"\n" in buf:
                    line, buf = buf.split(b"\n", 1)
                    if not line.strip():
                        continue
                    received = time.monotonic()
                    try:
                        request = json.loads(line)
                    except ValueError as exc:
                        with self.lock:
                            self.violations.append(f"unparsable request line: {exc}")
                        continue
                    if not isinstance(request, dict):
                        with self.lock:
                            self.violations.append(f"non-object request {compact(request)}")
                        continue
                    response = self.reply(request)
                    problem = strict_reply_problem(request, response)
                    with self.lock:
                        if problem:
                            self.violations.append(f"upstream produced a non-strict reply ({problem})")
                        self.transcript.append({"t": received, "request": request, "response": response})
                    conn.sendall((compact(response) + "\n").encode())
        except OSError:
            return
        finally:
            conn.close()

    def serve(self):
        while self.running:
            try:
                conn, _ = self.sock.accept()
            except socket.timeout:
                continue
            except OSError:
                return
            threading.Thread(target=self.handle, args=(conn,), daemon=True).start()

    def snapshot(self):
        with self.lock:
            return list(self.transcript), list(self.violations), self.mode

    def close(self):
        self.running = False
        try:
            self.sock.close()
        finally:
            self.thread.join(2)
            if os.path.exists(self.path):
                os.unlink(self.path)


def methods_after(transcript, t0, method):
    return [x for x in transcript if x["t"] >= t0 and x["request"].get("method") == method]


class Proof:
    def __init__(self, args, tmp):
        self.args = args
        self.tmp = tmp
        self.state_dir = tmp / "st"
        self.world_toml = tmp / "world.toml"
        self.upstream = None
        self.steps = []
        self.problems = []
        self.evidence = {}
        self.artifacts = []
        self.target_pid = None

    def env(self):
        env = {k: v for k, v in os.environ.items() if not k.startswith("SCRY_")}
        env.update({"SCRY_STATE_DIR": str(self.state_dir), "SCRY_SESSION": SESSION,
                    "SCRY_DAEMON_BIN": str(self.args.scryd), "SCRY_PROBE_DYLIB": str(self.args.probe_dylib),
                    "PYTHONDONTWRITEBYTECODE": "1"})
        return env

    def run(self, argv, json_mode):
        cmd = [str(self.args.scry)] + (["--json"] if json_mode else []) + argv
        start = time.monotonic()
        try:
            proc = subprocess.run(cmd, cwd=REPO, env=self.env(), capture_output=True, text=True,
                                  timeout=COMMAND_TIMEOUT_S)
            rc, out, err = proc.returncode, proc.stdout, proc.stderr
        except subprocess.TimeoutExpired as exc:
            rc = None
            out = exc.stdout.decode() if isinstance(exc.stdout, bytes) else (exc.stdout or "")
            err = (exc.stderr.decode() if isinstance(exc.stderr, bytes) else (exc.stderr or "")) + \
                f"\ntimeout after {COMMAND_TIMEOUT_S}s"
        return {"cmd": cmd, "rc": rc, "stdout": out, "stderr": err, "start": start, "end": time.monotonic()}

    def human(self, label, argv):
        res = self.run(argv, False)
        res["label"] = label
        lines = res["stdout"].rstrip("\n").split("\n") if res["stdout"].strip() else []
        res["lines"] = lines
        match = HEADER_RE.match(lines[0]) if lines else None
        res["action_id"] = int(match.group(4)) if match else None
        res["headline"] = lines[0] if lines else ""
        self.steps.append(res)
        if res["rc"] not in (0, 1) or not match:
            raise ProofError(f"{label}: `{shlex.join(argv)}` rc={res['rc']} produced no receipt header "
                             f"(stderr={res['stderr'].strip()[-400:]!r})")
        errors = [l for l in lines[1:] if l.startswith("error: ")]
        if errors:
            raise ProofError(f"{label}: daemon refused `{shlex.join(argv)}`: {errors[0]}")
        if len(lines) > RECEIPT_MAX_LINES:
            self.problems.append(f"{label}: receipt has {len(lines)} lines (limit {RECEIPT_MAX_LINES})")
        if not (len(lines) >= 4 and STAMP_RE.match(lines[-3]) and lines[-2].startswith("verified=[")
                and lines[-1].startswith("unverified=[")):
            self.problems.append(f"{label}: receipt lacks the 3-line Fidelity Ledger")
        return res

    def structured(self, label, argv):
        res = self.run(argv, True)
        res["label"] = label
        try:
            doc = json.loads(res["stdout"])
        except ValueError as exc:
            raise ProofError(f"{label}: `{shlex.join(argv)}` rc={res['rc']} stdout is not JSON ({exc}); "
                             f"stderr={res['stderr'].strip()[-400:]!r}")
        if not isinstance(doc, dict) or doc.get("ok") is not True:
            raise ProofError(f"{label}: `{shlex.join(argv)}` refused: {compact((doc or {}).get('error'))}")
        return doc["result"]

    def findings(self, label, action_id):
        result = self.structured(f"{label} (why #{action_id})", ["why", str(action_id)])
        return [f for f in result.get("findings") or [] if f.get("action_id") == action_id]

    def see(self, label):
        data = self.structured(label, ["see"]).get("data") or {}
        return data.get("windows") or [], data.get("elements") or []

    def look(self, label, name):
        path = self.args.artifacts_dir / name
        if path.exists():
            path.unlink()
        res = self.human(label, ["look", "--annotate", "--out", str(path)] if name.endswith("-annotated.png")
                         else ["look", "--out", str(path)])
        data = path.read_bytes()[:24] if path.is_file() else b""
        if not data.startswith(b"\x89PNG\r\n\x1a\n"):
            raise ProofError(f"{label}: no PNG written at {path}")
        width, height = int.from_bytes(data[16:20], "big"), int.from_bytes(data[20:24], "big")
        self.artifacts.append(f"{path} ({width}x{height} px)")
        return res, path

    def upstream_snapshot(self):
        return self.upstream.snapshot()

    def wait_for(self, label, predicate, timeout):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            value = predicate()
            if value:
                return value
            time.sleep(0.05)
        raise ProofError(f"{label}: condition not met within {timeout:.1f}s")

    def require(self, ok, message):
        if not ok:
            self.problems.append(message)
        return ok


class ProofError(Exception):
    pass


def by_locator(elements, locator):
    hits = [e for e in elements if e.get("semantic_locator") == locator]
    return hits[0] if len(hits) == 1 else None


def visible_codes(res, code):
    return [l for l in res["lines"][1:-3] if re.match(rf"^(FAIL|WARN|INFO) {code} ", l)]


def inspect_sources(src):
    problems = []
    texts = {}
    for name in ("main.m", "menubar_logic.c", "menubar_logic.h", "package.nix"):
        path = src / name
        if not path.is_file():
            problems.append(f"missing {path}")
            continue
        texts[name] = path.read_text(errors="replace")
    for name, needle, meaning in SOURCE_FACTS:
        if name in texts and needle not in texts[name]:
            problems.append(f"{name} no longer contains {needle!r} ({meaning}); the proof's protocol model is stale")
    for needle in BUILD_FACTS:
        if "package.nix" in texts and needle not in texts["package.nix"]:
            problems.append(f"package.nix build phase no longer contains {needle!r}")
    return problems


def build_russet(args, src):
    build = args.build_dir
    build.mkdir(parents=True, exist_ok=True)
    cc = os.environ.get("CC") or "cc"
    obj = build / "menubar_logic.o"
    binary = build / "russet-menubar"
    test = build / "test_menubar_logic"
    common = ["-mmacosx-version-min=15.0"]
    steps = [
        [cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror"] + common +
        ["-c", str(src / "menubar_logic.c"), "-o", str(obj)],
        [cc, "-O2", "-fobjc-arc", "-Wall", "-Wextra", "-Werror"] + common +
        [f"-I{src}", str(src / "main.m"), str(obj), "-o", str(binary), "-ljansson",
         "-framework", "Foundation", "-framework", "AppKit", "-framework", "QuartzCore", "-framework", "CoreGraphics"],
        [cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror"] + common +
        [f"-I{src}", str(obj), str(src / "test_menubar_logic.c"), "-ljansson", "-o", str(test)],
        [str(test)],
    ]
    log = []
    for argv in steps:
        proc = subprocess.run(argv, cwd=build, capture_output=True, text=True)
        log.append(f"$ {shlex.join(argv)}\n{proc.stdout}{proc.stderr}")
        if proc.returncode != 0:
            return None, "\n".join(log), f"`{shlex.join(argv[:3])} ...` exited {proc.returncode}"
    return binary, "\n".join(log), None


def prove(proof, binary):
    up_path = proof.tmp / "up.sock"
    home_probe = f"/private{proof.state_dir}/sessions/{SESSION}/home-XXXXXX/{LOGICAL_SOCKET[2:]}"
    if len(str(up_path).encode()) > SUN_PATH_MAX or len(home_probe.encode()) > SUN_PATH_MAX:
        raise ProofError(f"socket paths exceed sun_path: {up_path} / {home_probe}")
    proof.upstream = RussetUpstream(str(up_path))
    proof.world_toml.write_text(f'[unix]\n"{LOGICAL_SOCKET}" = "{up_path}"\n')
    proof.state_dir.mkdir()
    opened = proof.human("open", ["open", str(binary), "--world", str(proof.world_toml)])
    match = re.search(r"pid=(\d+)", opened["headline"])
    proof.target_pid = int(match.group(1)) if match else None
    proof.require(opened["headline"].startswith("OK open"), f"open failed: {opened['headline']}")

    def status_item():
        _, elements = proof.see("wait for status item")
        hits = [e for e in elements if e.get("role") == "AXButton" and STATUS_TITLE_RE.match(e.get("title") or "")]
        return hits[0] if hits else None

    item = proof.wait_for("russet status item with footprint title", status_item, 12)
    transcript, _, _ = proof.upstream_snapshot()
    proof.require(bool(methods_after(transcript, 0, "status")) and bool(methods_after(transcript, 0, "telemetry")),
                  "upstream never received status+telemetry through ScryWorld; the "
                  f"{LOGICAL_SOCKET} -> world -> upstream path is unproven")
    popover = proof.human("open popover", ["click", item["ref"]])
    _, elements = proof.see("popover tree")
    for loc in (SLIM, AUTO, OPEN_T3):
        if not by_locator(elements, loc):
            raise ProofError(f"popover did not expose exactly one {loc!r} after {popover['headline']!r}")
    proof.evidence["popover"] = popover

    look_a, png_a = proof.look("a: look --annotate", "russet-a-sibling-overlap-annotated.png")
    found = proof.findings("a", look_a["action_id"])
    overlaps = [f for f in found if f.get("code") == "SIBLING_OVERLAP"]
    shown = visible_codes(look_a, "SIBLING_OVERLAP")
    proof.require(len(overlaps) >= 4, f"a: look receipt #{look_a['action_id']} has {len(overlaps)} SIBLING_OVERLAP "
                  "findings, expected >= 4")
    proof.require(len(shown) >= 4, f"a: human look receipt shows {len(shown)} SIBLING_OVERLAP lines, expected >= 4")
    proof.evidence["a"] = {"receipt": look_a, "count": len(overlaps), "png": png_a,
                           "pairs": [f.get("summary") for f in overlaps]}

    before_c = proof.human("c: baseline see", ["see"])
    t_base = before_c["end"]

    def next_tick():
        tr, _, _ = proof.upstream_snapshot()
        st = methods_after(tr, t_base, "status")
        tel = methods_after(tr, st[0]["t"], "telemetry") if st else []
        return (st[0], tel[0]) if st and tel else None

    tick_status, tick_tel = proof.wait_for("c: idle 2s poll tick", next_tick, 8)
    time.sleep(0.5)
    churn = proof.human("c: see --diff after idle tick", ["see", "--diff"])
    transcript, _, _ = proof.upstream_snapshot()
    statuses = [x["t"] for x in transcript if x["request"].get("method") == "status"]
    earlier = [t for t in statuses if t < tick_status["t"]]
    interval = tick_status["t"] - earlier[-1] if earlier else None
    proof.require(interval is not None and 1.6 <= interval <= 3.6,
                  f"c: idle poll interval {interval!r}s is not the 2s popover cadence")
    churned = [f for f in proof.findings("c", churn["action_id"]) if f.get("code") == "VIEW_CHURN"]
    best = max(churned, key=lambda f: f.get("measured_value") or 0) if churned else None
    proof.require(best is not None and (best.get("measured_value") or 0) >= 2,
                  f"c: see --diff receipt #{churn['action_id']} reports no VIEW_CHURN after an idle poll tick")
    proof.require(bool(visible_codes(churn, "VIEW_CHURN")), "c: human see --diff receipt does not show VIEW_CHURN")
    look_c, png_c = proof.look("c: look after churn", "russet-c-view-churn.png")
    proof.evidence["c"] = {"receipt": churn, "interval": interval, "finding": best, "png": png_c}

    _, before = proof.see("b: tree before click")
    slim0, auto0 = by_locator(before, SLIM), by_locator(before, AUTO)
    proof.require(bool(auto0 and auto0.get("is_selected")) and bool(slim0 and not slim0.get("is_selected")),
                  "b: precondition failed, Auto 14G is not the selected segment")
    proof.human("b: hold memory.set", ["world", "hold", "memory.set", "--as", "mode-set"])
    click_b = proof.human("b: click Slim 6G", ["click", SLIM])
    _, during = proof.see("b: tree while memory.set is held")
    slim1, auto1 = by_locator(during, SLIM), by_locator(during, AUTO)
    notice = [e for e in during if e.get("value") == MODE_NOTICE]
    gt_dx = slim1["frame"]["x"] - slim0["frame"]["x"] if slim1 and slim0 else 0.0
    gt_dy = slim1["frame"]["y"] - slim0["frame"]["y"] if slim1 and slim0 else 0.0
    reverted = bool(slim1 and not slim1.get("is_selected") and slim1.get("value") == "0"
                    and auto1 and auto1.get("is_selected"))
    proof.require(reverted, "b: ground truth does not show the Slim 6G click reverting to Auto 14G")
    proof.require(abs(gt_dy) > 4 and bool(notice),
                  f"b: ground truth shows no busy-notice shift (dy={gt_dy:.1f}pt, notice={bool(notice)})")
    look_b, png_b = proof.look("b: look while held", "russet-b-slim-revert-shift.png")
    found = proof.findings("b", click_b["action_id"])
    reversal = [f for f in found if f.get("code") == "STATE_REVERSAL" and "Slim 6G" in (f.get("summary") or "")]
    thrash = [f for f in found if f.get("code") == "LAYOUT_THRASH"]
    thrash_ok = [f for f in thrash if "Slim 6G" in (f.get("summary") or "")
                 and abs((f.get("measured_value") or 0) - max(abs(gt_dx), abs(gt_dy))) <= 1.0]
    proof.require(bool(reversal), f"b: click receipt #{click_b['action_id']} has no STATE_REVERSAL naming Slim 6G "
                  f"(got: {[f.get('summary') for f in found if f.get('code') == 'STATE_REVERSAL'] or 'none'})")
    proof.require(bool(thrash_ok), f"b: click receipt #{click_b['action_id']} has no LAYOUT_THRASH naming Slim 6G "
                  f"with the observed shift ({gt_dx:.1f}, {gt_dy:.1f})pt "
                  f"(got: {[f.get('summary') for f in thrash] or 'none'})")
    if reversal:
        proof.require(bool(visible_codes(click_b, "STATE_REVERSAL")),
                      "b: human click receipt does not show STATE_REVERSAL")
    t_release_b = time.monotonic()
    release_b = proof.human("b: release memory.set", ["world", "release", "mode-set"])

    def settled():
        tr, _, mode = proof.upstream_snapshot()
        sets = methods_after(tr, t_release_b, "memory.set")
        if not sets:
            return None
        tel = methods_after(tr, sets[0]["t"], "telemetry")
        return (sets, mode) if tel else None

    sets, mode = proof.wait_for("b: memory.set reaches upstream after release", settled, 8)
    time.sleep(0.4)
    _, after = proof.see("b: tree after release")
    slim2, auto2 = by_locator(after, SLIM), by_locator(after, AUTO)
    transcript, _, _ = proof.upstream_snapshot()
    all_sets = [x for x in transcript if x["request"].get("method") == "memory.set"]
    proof.require(mode == "slim" and len(all_sets) == 1 and all_sets[0]["request"]["params"] == {"mode": "slim"},
                  f"b: upstream saw {[x['request']['params'] for x in all_sets]} (mode={mode}), expected one slim")
    proof.require(bool(slim2 and slim2.get("is_selected") and slim2.get("value") == "1" and slim2.get("enabled")
                       and auto2 and not auto2.get("is_selected")),
                  "b: Slim 6G is not cleanly selected and enabled after release")
    proof.require(not [e for e in after if e.get("value") == MODE_NOTICE] and slim2 is not None
                  and abs(slim2["frame"]["y"] - slim0["frame"]["y"]) <= 0.5,
                  "b: busy notice or segment shift persisted after release")
    look_b2, png_b2 = proof.look("b: look after release", "russet-b-slim-settled.png")
    proof.evidence["b"] = {"receipt": click_b, "release": release_b, "dx": gt_dx, "dy": gt_dy,
                           "reversal": reversal, "thrash": thrash, "png": [png_b, png_b2]}

    windows, _ = proof.see("d: precondition")
    proof.require(not any(w.get("modal") for w in windows), "d: a modal is already active before the race")
    proof.human("d: hold status poll", ["world", "hold", "status", "--as", "poll-race"])

    def captured():
        data = proof.structured("d: world show", ["world", "show"]).get("data") or {}
        holds = [h for h in data.get("holds") or [] if h.get("id") == "poll-race"]
        return time.monotonic() if holds and holds[0].get("pending", 0) >= 1 else None

    t_capture = proof.wait_for("d: poll captured by hold", captured, 8)
    click_d = proof.human("d: click Open T3", ["click", OPEN_T3])
    release_d = proof.human("d: release held poll", ["world", "release", "poll-race"])
    held_for = release_d["start"] - t_capture
    windows, elements = proof.see("d: tree after release")
    modal_now = [w for w in windows if w.get("modal")]
    alert_text = [e.get("value") for e in elements if e.get("role") == "AXStaticText" and e.get("value")]
    look_d, png_d = proof.look("d: look at NSAlert", "russet-d-nsalert-modal.png")
    found = proof.findings("d", click_d["action_id"])
    denied = [f for f in found if f.get("code") == "DENIED_EFFECT"]
    trace = proof.structured("d: release trace", ["trace", str(release_d["action_id"]), "--filter", "world"])
    events = (trace.get("data") or {}).get("events") or []
    released = [e for e in events if e.get("kind") == "world.released" and "hold=poll-race" in (e.get("detail") or "")]
    conn = re.search(r"conn=(\d+)", released[0]["detail"]).group(1) if released else None
    replied = [e for e in events if e.get("kind") == "world.reply" and f"conn={conn} " in (e.get("detail") or "")
               and "source=upstream ok=true" in (e.get("detail") or "")]
    consumed = [e for e in events if e.get("kind") == "world.close" and f"conn={conn} " in (e.get("detail") or "")
                and "reason=closed" in (e.get("detail") or "")]
    transcript, _, _ = proof.upstream_snapshot()
    after_release = [x for x in transcript if x["t"] >= release_d["start"]]
    chain = [x["request"].get("method") for x in after_release[:2]]
    proof.require(held_for < RUSSET_READ_DEADLINE_S,
                  f"d: poll was held {held_for:.2f}s, beyond russet's {RUSSET_READ_DEADLINE_S:.0f}s read deadline")
    proof.require(bool(denied), f"d: click receipt #{click_d['action_id']} has no DENIED_EFFECT for the launch")
    proof.require(bool(visible_codes(click_d, "DENIED_EFFECT")), "d: human click receipt does not show DENIED_EFFECT")
    proof.require(bool(released and replied and consumed),
                  f"d: release trace #{release_d['action_id']} lacks released -> upstream reply ok=true -> client "
                  f"close for the held connection")
    proof.require(chain == ["status", "telemetry"],
                  f"d: upstream after release saw {chain}; telemetry proves russet parsed the released status reply")
    proof.require(bool(modal_now), "d: NSAlert modal was not active when the held reply was delivered")
    proof.require("modals" in (trace.get("fidelity") or {}).get("verified", []) or
                  "modals" in release_d["lines"][-2], "d: modals capability not verified")
    accept = proof.human("d: modal accept", ["modal", "accept"])
    t_accept = accept["end"]
    windows, elements = proof.see("d: tree after modal accept")
    proof.require(not any(w.get("modal") for w in windows) and by_locator(elements, OPEN_T3) is not None,
                  "d: modal still active or popover missing after modal accept")

    def resumed():
        tr, _, _ = proof.upstream_snapshot()
        st = methods_after(tr, t_accept, "status")
        return st[0] if st and methods_after(tr, st[0]["t"], "telemetry") else None

    proof.wait_for("d: polling resumes after modal dismissal", resumed, 8)
    proof.evidence["d"] = {"receipt": click_d, "release": release_d, "accept": accept, "held_for": held_for,
                           "denied": denied, "alert": alert_text[:3], "png": png_d, "chain": chain}

    verdict = proof.human("verdict", ["verdict"])
    vres = proof.structured("verdict (json)", ["verdict"])
    fid = vres.get("fidelity") or {}
    proof.evidence["verdict"] = verdict
    proof.evidence["unverified"] = fid.get("unverified") or []
    proof.require("modals" in (fid.get("verified") or []), "verdict: modals is not VERIFIED")
    _, violations, _ = proof.upstream_snapshot()
    for v in violations:
        proof.problems.append(f"protocol: {v}")


def finalize(proof):
    if proof.upstream is None:
        return
    for argv in (["close"], ["shutdown"]):
        try:
            proof.steps.append(dict(proof.run(argv, False), label=f"cleanup {argv[0]}", lines=[]))
        except OSError:
            pass
    if proof.target_pid:
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            try:
                os.kill(proof.target_pid, 0)
            except ProcessLookupError:
                break
            time.sleep(0.05)
        else:
            proof.problems.append(f"cleanup: russet-menubar pid {proof.target_pid} survived scry close; terminated")
            try:
                os.kill(proof.target_pid, signal.SIGKILL)
            except ProcessLookupError:
                pass


def tail(path, n):
    return path.read_text(errors="replace").rstrip("\n").split("\n")[-n:] if path.is_file() else []


def report(proof, status, verbose, failure):
    out = []
    if verbose or failure:
        for step in proof.steps:
            if not step.get("lines"):
                continue
            out.append(f"  [{step['label']}] $ {shlex.join(step['cmd'][1:])}")
            out += ["    | " + l for l in step["lines"]]
        for label in ("a", "b", "c", "d"):
            if label in proof.evidence:
                out.append(f"  evidence {label}: " + describe(label, proof.evidence[label]))
        out += [f"  artifact: {a}" for a in proof.artifacts]
        if "unverified" in proof.evidence:
            out.append("  verdict unverified=[" + ",".join(proof.evidence["unverified"]) + "]")
            out.append("  stage=glass UNVERIFIED (deferred to Slice 6): no glass-stage replay of this session ran")
    if failure:
        out += [f"  problem: {p}" for p in proof.problems]
        if failure is not True:
            out.append(f"  error: {failure}")
        if proof.upstream:
            transcript, _, _ = proof.upstream_snapshot()
            out.append(f"  upstream transcript (last 12 of {len(transcript)}):")
            out += ["    " + compact({"t": round(x["t"], 3), "method": x["request"].get("method"),
                                      "params": x["request"].get("params"), "ok": x["response"].get("ok")})
                    for x in transcript[-12:]]
        sess = proof.state_dir / "sessions" / SESSION
        for name, path in (("target.log", sess / "target.log"), ("scryd.log", proof.state_dir / "scryd.log")):
            lines = tail(path, 40)
            if lines:
                out.append(f"  {name} tail:")
                out += ["    | " + l for l in lines]
    out.append(status)
    print("\n".join(out))


def describe(label, ev):
    if label == "a":
        return f"look #{ev['receipt']['action_id']} {ev['count']} SIBLING_OVERLAP; png {ev['png']}"
    if label == "b":
        return (f"click #{ev['receipt']['action_id']} ground-truth shift ({ev['dx']:.1f}, {ev['dy']:.1f})pt; "
                f"STATE_REVERSAL={[f.get('summary') for f in ev['reversal']]}; "
                f"LAYOUT_THRASH={[f.get('summary') for f in ev['thrash']]}; release #{ev['release']['action_id']}")
    if label == "c":
        f = ev["finding"] or {}
        return (f"see --diff #{ev['receipt']['action_id']} after idle tick (interval {ev['interval']:.2f}s): "
                f"{f.get('summary')}")
    return (f"click #{ev['receipt']['action_id']} {[f.get('summary') for f in ev['denied']]}; held {ev['held_for']:.2f}s; "
            f"release #{ev['release']['action_id']} delivered during modal; upstream {ev['chain']}; "
            f"alert {ev['alert']}; accept #{ev['accept']['action_id']}")


def resolve(path):
    p = Path(path).expanduser()
    return p if p.is_absolute() else (REPO / p)


def main(argv):
    ap = argparse.ArgumentParser(prog="run_russet_proof.py")
    ap.add_argument("--russet-src", default=os.environ.get("SCRY_RUSSET_MENUBAR_SRC") or DEFAULT_RUSSET_SRC)
    ap.add_argument("--require-russet", action="store_true")
    ap.add_argument("--build-dir", default=".work/russet-menubar-build")
    ap.add_argument("--artifacts-dir", default=".work/integration-artifacts/russet")
    ap.add_argument("--scry", default="build/scry")
    ap.add_argument("--scryd", default="build/scryd")
    ap.add_argument("--probe-dylib", default="src/probe/build/libscry_probe.dylib")
    ap.add_argument("--verbose", action="store_true")
    args = ap.parse_args(argv)
    src = Path(args.russet_src).expanduser()
    if not src.is_dir():
        print(f"integration-russet: UNVERIFIED (russet-menubar checkout absent at {src}; set --russet-src or "
              f"SCRY_RUSSET_MENUBAR_SRC; 0/4 real defects proven)")
        return 1 if args.require_russet else 0
    for name in ("build_dir", "artifacts_dir", "scry", "scryd", "probe_dylib"):
        setattr(args, name, resolve(getattr(args, name)).resolve())
    missing = [f"--{n.replace('_', '-')} {getattr(args, n)}" for n in ("scry", "scryd", "probe_dylib")
               if not getattr(args, n).is_file()]
    if missing:
        print("integration-russet: FAIL (missing artifacts: " + "; ".join(missing) + ")")
        return 1
    drift = inspect_sources(src)
    if drift:
        print("\n".join(f"  problem: {p}" for p in drift))
        print(f"integration-russet: FAIL (russet-menubar sources at {src} drifted from the proof's model)")
        return 1
    binary, build_log, build_error = build_russet(args, src)
    if build_error:
        print(build_log)
        print(f"integration-russet: FAIL (build of {src} into {args.build_dir} failed: {build_error})")
        return 1
    if args.verbose:
        print(f"  built {binary} from read-only {src}")
        print("    | " + build_log.rstrip("\n").split("\n")[-1])
    args.artifacts_dir.mkdir(parents=True, exist_ok=True)
    tmp = Path(tempfile.mkdtemp(prefix="scry-rm-", dir="/tmp"))
    proof = Proof(args, tmp)
    failure = None
    try:
        prove(proof, binary)
    except ProofError as exc:
        failure = str(exc)
    except Exception as exc:
        failure = f"{type(exc).__name__}: {exc}"
    finally:
        try:
            finalize(proof)
        finally:
            if proof.upstream:
                proof.upstream.close()
    proven = [k for k in ("a", "b", "c", "d") if k in proof.evidence
              and not [p for p in proof.problems if p.startswith(f"{k}: ")]]
    if failure is None and proof.problems:
        failure = True
    glass = "stage=glass UNVERIFIED (deferred to Slice 6)"
    names = {"a": "sibling-overlap", "b": "slim-revert-shift", "c": "2s-view-churn", "d": "nsalert-poll-race"}
    if failure:
        status = (f"integration-russet: FAIL ({len(proven)}/4 real defects proven: "
                  f"{', '.join(names[k] for k in proven) or 'none'}; stage=layout, {glass})")
    else:
        status = (f"integration-russet: PASS (4/4 real defects proven in single-turn receipts: "
                  f"{', '.join(names.values())}; artifacts {args.artifacts_dir}; stage=layout verified, {glass})")
    report(proof, status, args.verbose, failure)
    if failure:
        keep = args.artifacts_dir / "failed-state"
        shutil.rmtree(keep, ignore_errors=True)
        sess = proof.state_dir / "sessions" / SESSION
        if sess.is_dir():
            shutil.copytree(sess, keep, ignore=shutil.ignore_patterns("home-*", "*.sock"), dirs_exist_ok=True)
    shutil.rmtree(tmp, ignore_errors=True)
    return 1 if failure else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
