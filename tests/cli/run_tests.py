#!/usr/bin/env python3
from __future__ import annotations

import argparse
import json
import os
import platform
import re
import secrets
import select
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import traceback
import zlib
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable

MAX_RECEIPT_LINES = 39
HEADER_RE = re.compile(r"^(OK|FAIL) .* · \d+us · action #\d+ · gen \d+$")
STAMP_RE = re.compile(
    r"^(\[stage=\S+ \| input=\S+ \| capture=\S+ \| time=\S+ \| host=\S+\]|\[mixed runs \| see individual fidelity ledgers\])$"
)
GLASS_ONLY = ["composited_glass", "live_backdrop", "hid_routing", "real_popover", "statusbar", "promotion_120hz"]
ALL_CAPS = [
    "geometry",
    "semantics",
    "ca_commits",
    "schedule",
    "layer_pixels",
    "composited_glass",
    "live_backdrop",
    "hid_routing",
    "real_popover",
    "statusbar",
    "modals",
    "promotion_120hz",
]
STOP_LOCATOR = "role=AXButton;id=stop;title=Stop;ivar=stopButton"
FETCH_LOCATOR = "role=AXButton;id=fetch;title=Fetch;ivar=fetchButton"
STATUS_LOCATOR = "role=AXStaticText;id=status;title=Status;ivar=statusLabel"


class TestFailure(AssertionError):
    pass


def check(cond: Any, message: str) -> None:
    if not cond:
        raise TestFailure(message)


def pid_alive(pid: int) -> bool:
    if pid <= 0:
        return False
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    return True


@dataclass
class Result:
    argv: list[str]
    rc: int
    stdout: str
    stderr: str
    elapsed: float
    doc: Any = None

    @property
    def lines(self) -> list[str]:
        return self.stdout.splitlines()

    @property
    def result(self) -> dict:
        return (self.doc or {}).get("result") or {}

    @property
    def data(self) -> dict:
        return self.result.get("data") or {}

    @property
    def findings(self) -> list[dict]:
        return self.result.get("findings") or []

    @property
    def error_code(self) -> str:
        return ((self.doc or {}).get("error") or {}).get("code", "")

    def codes(self) -> list[str]:
        return [f.get("code", "") for f in self.findings]


@dataclass
class Transcript:
    entries: list[str] = field(default_factory=list)

    def add(self, text: str) -> None:
        self.entries.append(text)


class Env:
    def __init__(self, runner: "Runner", name: str, state_dir: Path | None = None) -> None:
        self.runner = runner
        self.name = name
        self.root = Path(tempfile.mkdtemp(prefix="scry-cli-"))
        self.state = state_dir or (self.root / "state")
        self.ctl = self.root / "ctl"
        self.work = self.root / "work"
        (self.ctl / "in").mkdir(parents=True)
        self.work.mkdir()
        self.transcript = Transcript()
        self.ctl_seq = 0
        self.extra_pids: set[int] = set()
        self.short_dirs: set[str] = set()
        self.scry_bin = runner.scry
        self.scryd_bin = runner.scryd
        self.home = Path(tempfile.mkdtemp(prefix="scry-h-", dir="/tmp"))
        self.mock_hosts: list[MockGlassHost] = []
        self.env = {k: v for k, v in os.environ.items() if not k.startswith("SCRY_") and k != "DYLD_INSERT_LIBRARIES"}
        self.env.pop("SCRY_GLASS_HOST_SOCKET", None)
        self.env.pop("SCRY_GLASS_AUTH_TOKEN", None)
        self.env.update(
            {
                "HOME": str(self.home),
                "SCRY_APP_BUNDLE": "",
                "SCRY_DISABLE_DEFAULT_APP_DISCOVERY": "1",
                "SCRY_STATE_DIR": str(self.state),
                "SCRY_DAEMON_BIN": str(runner.scryd),
                "SCRY_DOCTOR_NO_FRAMEWORKS": "1",
                "PYTHONDONTWRITEBYTECODE": "1",
            }
        )

    def use_test_build(self) -> None:
        self.scry_bin = self.runner.scry_test
        self.scryd_bin = self.runner.scryd_test
        self.env["SCRY_DAEMON_BIN"] = str(self.scryd_bin)

    def use_production_build(self) -> None:
        self.scry_bin = self.runner.scry
        self.scryd_bin = self.runner.scryd
        self.env["SCRY_DAEMON_BIN"] = str(self.scryd_bin)

    def mock_host(self) -> "MockGlassHost":
        host = MockGlassHost(self)
        self.mock_hosts.append(host)
        self.env["SCRY_GLASS_HOST_SOCKET"] = host.sock
        return host

    def fake_app(self, name: str = "Scry.app", executable: str | None = None) -> Path:
        app = self.root / name
        macos = app / "Contents" / "MacOS"
        macos.mkdir(parents=True, exist_ok=True)
        link = macos / "ScryApp"
        if link.exists() or link.is_symlink():
            link.unlink()
        link.symlink_to(executable or os.path.realpath(sys.executable))
        return app

    @property
    def mock(self) -> str:
        return str(self.runner.mock)

    def scry(
        self,
        *args: str,
        stdin: str | None = None,
        expect: int | None = 0,
        timeout: float = 60,
        cwd: Path | None = None,
        pass_fds: tuple[int, ...] = (),
    ) -> Result:
        argv = [str(self.scry_bin), *args]
        start = time.monotonic()
        try:
            proc = subprocess.run(
                argv,
                input=stdin,
                capture_output=True,
                text=True,
                env=self.env,
                cwd=cwd or self.work,
                timeout=timeout,
                pass_fds=pass_fds,
            )
            rc, out, err = proc.returncode, proc.stdout, proc.stderr
        except subprocess.TimeoutExpired as exc:
            rc = -999
            out = exc.stdout.decode() if isinstance(exc.stdout, bytes) else (exc.stdout or "")
            err = exc.stderr.decode() if isinstance(exc.stderr, bytes) else (exc.stderr or "")
        elapsed = time.monotonic() - start
        res = Result(argv, rc, out, err, elapsed)
        self.transcript.add(
            f"$ {' '.join(args)}\n  rc={rc} elapsed={elapsed * 1000:.0f}ms\n"
            + "".join(f"  | {line}\n" for line in out.splitlines())
            + "".join(f"  ! {line}\n" for line in err.splitlines())
        )
        if rc != -999 and "--json" in args:
            check(bool(out.strip()), f"--json produced empty stdout for {args}")
            try:
                res.doc = json.loads(out)
            except json.JSONDecodeError as exc:
                raise TestFailure(f"--json output is not valid JSON for {args}: {exc}")
            check(isinstance(res.doc, dict), f"--json output is not an object for {args}")
            check(res.doc.get("v") == 1, f"--json output lacks v=1 for {args}")
            check("ok" in res.doc and "error" in res.doc and "result" in res.doc, f"--json envelope incomplete: {args}")
        elif rc in (0, 1) and "--verbose" not in args and "--help" not in args and "--version" not in args:
            check(bool(out.strip()), f"receipt command produced empty stdout for {args}")
            self.check_receipt(res)
        if rc == -999:
            raise TestFailure(f"scry {' '.join(args)} timed out after {timeout}s")
        if expect is not None:
            check(rc == expect, f"scry {' '.join(args)} exited {rc}, expected {expect}")
        return res

    def js(
        self,
        *args: str,
        expect: int | None = 0,
        stdin: str | None = None,
        timeout: float = 60,
        cwd: Path | None = None,
        pass_fds: tuple[int, ...] = (),
    ) -> Result:
        return self.scry("--json", *args, expect=expect, stdin=stdin, timeout=timeout, cwd=cwd, pass_fds=pass_fds)

    def check_receipt(self, res: Result) -> None:
        lines = res.lines
        check(len(lines) <= MAX_RECEIPT_LINES, f"receipt has {len(lines)} lines (limit {MAX_RECEIPT_LINES})")
        check(len(lines) >= 4, f"receipt too short: {lines}")
        check(HEADER_RE.match(lines[0]), f"receipt header lacks status/timing/action/gen: {lines[0]!r}")
        check(STAMP_RE.match(lines[-3]), f"receipt lacks fidelity stamp: {lines[-3]!r}")
        check(lines[-2].startswith("verified=[") and lines[-2].endswith("]"), f"receipt lacks verified=[]: {lines[-2]!r}")
        check(
            lines[-1].startswith("unverified=[") and lines[-1].endswith("]"),
            f"receipt lacks unverified=[]: {lines[-1]!r}",
        )
        check(lines[0].startswith("OK ") == (res.rc == 0), f"receipt status disagrees with exit code {res.rc}")
        self.runner.receipts_checked += 1

    def open(
        self,
        *extra: str,
        args: tuple[str, ...] = (),
        expect: int | None = 0,
        pass_fds: tuple[int, ...] = (),
    ) -> Result:
        dylib = () if "--probe-dylib" in extra else ("--probe-dylib", "none")
        res = self.js(
            "open", self.mock, *dylib, *extra, "--", "--ctl", str(self.ctl), *args, expect=expect, pass_fds=pass_fds
        )
        pid = res.data.get("pid") or 0
        if pid:
            self.extra_pids.add(pid)
        return res

    def ctl_cmd(self, cmd: dict, wait: bool = True, timeout: float = 5.0) -> dict:
        self.ctl_seq += 1
        name = f"{self.ctl_seq:04d}"
        tmp = self.ctl / "in" / f".{name}.tmp"
        tmp.write_text(json.dumps(cmd))
        tmp.rename(self.ctl / "in" / f"{name}.json")
        self.transcript.add(f"ctl {name} {json.dumps(cmd)}\n")
        if not wait:
            return {}
        ack = self.ctl / "in" / f"{name}.ack"
        self.wait_for(lambda: ack.exists(), timeout, f"mock ack for ctl {name}")
        doc = json.loads(ack.read_text())
        self.transcript.add(f"ack {name} {json.dumps(doc)}\n")
        return doc

    def result_file(self, name: str) -> Path:
        return self.ctl / f"res-{name}.json"

    def wait_result(self, name: str, timeout: float = 5.0) -> dict:
        path = self.result_file(name)
        self.wait_for(path.exists, timeout, f"world request result {name}")
        doc = json.loads(path.read_text())
        self.transcript.add(f"result {name} {json.dumps(doc)}\n")
        return doc

    def wait_for(self, pred: Callable[[], Any], timeout: float, what: str) -> Any:
        deadline = time.monotonic() + timeout
        while True:
            value = pred()
            if value:
                return value
            if time.monotonic() >= deadline:
                raise TestFailure(f"timed out after {timeout}s waiting for {what}")
            time.sleep(0.01)

    def env_reports(self) -> list[dict]:
        out = []
        for path in sorted(self.ctl.glob("env-*.json")):
            try:
                out.append(json.loads(path.read_text()))
            except (OSError, json.JSONDecodeError):
                pass
        return out

    def env_report(self, pid: int) -> dict:
        path = self.ctl / f"env-{pid}.json"
        self.wait_for(path.exists, 5, f"mock env report for pid {pid}")
        return json.loads(path.read_text())

    def ops(self, pid: int | None = None) -> list[dict]:
        path = self.ctl / "ops.log"
        if not path.exists():
            return []
        rows = [json.loads(line) for line in path.read_text().splitlines() if line.strip()]
        return [r for r in rows if pid is None or r["pid"] == pid]

    def daemon_pid(self) -> int:
        try:
            return int((self.state / "scryd.pid").read_text().strip() or 0)
        except (OSError, ValueError):
            return 0

    def remember_socket(self, path: str) -> None:
        if path.startswith("/tmp/scry-"):
            self.short_dirs.add(str(Path(path).parent))

    def diagnostics(self) -> str:
        parts = ["--- transcript ---", *self.transcript.entries]
        logs = [self.state / "scryd.log", *sorted(self.state.glob("sessions/*/target.log")),
                *sorted(self.state.glob("sessions/*/build.log")), self.ctl / "ops.log"]
        for path in logs:
            if path.exists():
                text = path.read_text(errors="replace")
                tail = "\n".join(text.splitlines()[-80:])
                parts.append(f"--- {path} ---\n{tail}")
        for report in self.env_reports():
            parts.append(f"--- mock env pid={report.get('pid')} ---\n{json.dumps(report, indent=1)}")
        for host in self.mock_hosts:
            parts.append(f"--- mock glass host {host.sock} ---\n" + "\n".join(host.log[-80:]))
        return "\n".join(parts)

    def cleanup(self) -> list[str]:
        problems = []
        pid = self.daemon_pid()
        self.env.pop("SCRY_GLASS_AUTH_TOKEN", None)
        for report in self.env_reports():
            self.extra_pids.add(int(report.get("pid") or 0))
        if pid and pid_alive(pid):
            self.scry("shutdown", expect=None, timeout=15)
            deadline = time.monotonic() + 5
            while pid_alive(pid) and time.monotonic() < deadline:
                time.sleep(0.02)
            if pid_alive(pid):
                problems.append(f"scryd pid {pid} survived shutdown; killed")
                os.kill(pid, signal.SIGKILL)
        if (self.state / "scryd.pid").exists():
            problems.append("scryd.pid left behind after shutdown")
        sock = self.state / "scryd.sock"
        if sock.exists() or sock.is_symlink():
            problems.append(f"scryd.sock left behind: {sock}")
        deadline = time.monotonic() + 2
        while any(pid_alive(p) for p in self.extra_pids) and time.monotonic() < deadline:
            time.sleep(0.02)
        for child in sorted(self.extra_pids):
            if pid_alive(child):
                problems.append(f"target pid {child} survived daemon shutdown; killed")
                try:
                    os.kill(child, signal.SIGKILL)
                except ProcessLookupError:
                    pass
        homes = list(self.state.glob("sessions/*/home-*")) + list(self.state.glob("sessions/.replay-*"))
        if homes:
            problems.append(f"isolated homes left behind: {[str(h) for h in homes]}")
        for short in sorted(self.short_dirs):
            if os.path.exists(short):
                problems.append(f"short socket dir left behind: {short}")
                shutil.rmtree(short, ignore_errors=True)
        for host in self.mock_hosts:
            problems.extend(host.stop())
        shutil.rmtree(self.root, ignore_errors=True)
        shutil.rmtree(self.home, ignore_errors=True)
        if not str(self.state).startswith(str(self.root)):
            shutil.rmtree(self.state, ignore_errors=True)
        return problems

def png_bytes(width: int, height: int, rgba: tuple[int, int, int, int]) -> bytes:
    raw = (b"\x00" + bytes(rgba) * width) * height

    def chunk(kind: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)

    header = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"")


def peer_pid(sock: socket.socket) -> int:
    return int.from_bytes(sock.getsockopt(0, 2, 4), sys.byteorder)


def dumps(obj: Any) -> bytes:
    return (json.dumps(obj, separators=(",", ":")) + "\n").encode()


class LineConn:
    def __init__(self, sock: socket.socket) -> None:
        self.sock = sock
        self.buf = b""
        self.eof = False

    def take(self) -> bytes | None:
        if b"\n" in self.buf:
            line, self.buf = self.buf.split(b"\n", 1)
            return line
        return None

    def pump(self) -> bool:
        try:
            data = self.sock.recv(65536)
        except OSError:
            data = b""
        if not data:
            self.eof = True
            return False
        self.buf += data
        return True

    def readline(self, timeout: float) -> bytes | None:
        deadline = time.monotonic() + timeout
        while True:
            line = self.take()
            if line is not None:
                return line
            remaining = deadline - time.monotonic()
            if self.eof or remaining <= 0:
                return None
            ready, _, _ = select.select([self.sock], [], [], min(remaining, 0.05))
            if ready and not self.pump():
                return None

    def send(self, obj: Any) -> None:
        self.sock.sendall(dumps(obj))

    def close(self) -> None:
        try:
            self.sock.close()
        except OSError:
            pass


def mock_status() -> dict:
    return {
        "protocol_version": 1,
        "app_version": "0.1.0",
        "version_compatible": True,
        "host_owner": "Scry.app",
        "pid": os.getpid(),
        "bundle_id": "io.griset.scry",
        "app_path": "",
        "executable_path": os.path.realpath(sys.executable),
        "recommended_cli_path": "",
        "launch_context": "launch_services",
        "launch_context_evidence": "mock glass host",
        "signing": {"valid": True, "mode": "developer-id", "identifier": "io.griset.scry", "team_id": "MOCKTEAM01",
                    "hardened_runtime": True, "anchor_apple_generic": True},
        "caller": {"pid": 0, "path": "", "signing_valid": True, "signing_mode": "ad-hoc", "identifier": "",
                   "team_id": "", "transport_authorized": True, "reject_reason": ""},
        "tcc": {"probed": True, "accessibility": True, "screen_recording": True, "post_event": True,
                "listen_event": True, "missing": []},
        "display": {"display_id": 1, "online": True, "active": True, "asleep": False, "nominal_hz": 60,
                    "refresh_hz": 60.0, "backing_scale": 2.0},
        "gui_session": {"available": True, "on_console": True, "login_done": True, "uid_matches": True,
                        "screen_locked": "unlocked", "lock_state_verified": True},
        "lease": {"state": "released", "busy": False, "owner": "", "expires_in_ms": 0, "tap_active": False,
                  "tap_keyboard_covered": False, "tap_demonstrated": False},
        "grants": {"active_count": 0, "pending_count": 0},
        "readiness": {"permissions_ready": True, "availability_ready": True, "ready_for_session": True,
                      "blockers": [], "recovery": ""},
        "fidelity": {"verified": [], "unverified": list(GLASS_ONLY)},
    }


def block_status(status: dict, code: str, dimension: str, message: str, recovery: str) -> None:
    readiness = status["readiness"]
    readiness["blockers"].append({"code": code, "dimension": dimension, "message": message})
    readiness["permissions_ready" if dimension == "permissions" else "availability_ready"] = False
    readiness["ready_for_session"] = False
    readiness["recovery"] = recovery


def scenario_status(name: str) -> dict:
    st = mock_status()
    if name == "ready":
        return st
    if name in ("tcc_missing", "tcc_revoked"):
        key = "accessibility" if name == "tcc_missing" else "screen_recording"
        st["tcc"][key] = False
        st["tcc"]["missing"] = [key]
        block_status(st, "TCC_PREFLIGHT_DENIED", "permissions", f"{key} is not granted to the host process",
                     "grant the permission to Scry.app")
    elif name == "asleep":
        st["display"]["asleep"] = True
        block_status(st, "HOST_DISPLAY_UNAVAILABLE", "availability", "the capture display is asleep", "wake the display")
    elif name == "locked":
        st["gui_session"]["screen_locked"] = "locked"
        block_status(st, "HOST_SESSION_LOCKED", "availability", "the screen is locked", "unlock the session")
    elif name == "version":
        st["app_version"] = "9.9.9"
        st["version_compatible"] = False
    elif name == "caller":
        st["caller"]["transport_authorized"] = False
        st["caller"]["reject_reason"] = "ad-hoc caller is not io.griset.scry.scry"
    elif name == "busy":
        st["lease"].update({"state": "active", "busy": True, "owner": "other-session"})
        block_status(st, "HOST_LEASE_BUSY", "availability", "another Glass session holds the host lease",
                     "wait for the active session to end")
    else:
        raise TestFailure(f"unknown mock scenario {name}")
    return st


class MockHostSession:
    def __init__(self, host: "MockGlassHost", conn: LineConn, conn_id: int, req: dict) -> None:
        self.host = host
        self.conn = conn
        self.conn_id = conn_id
        self.req = req
        params = req.get("params") or {}
        self.attach = params.get("attach_mode", "")
        self.evidence = params.get("evidence_dir", "")
        self.token = params.get("auth_token")
        self.grant: dict = {}
        self.listener: socket.socket | None = None
        self.probe_dir = ""
        self.probe_socket = ""
        self.target: LineConn | None = None
        self.pid = 0
        self.kill: tuple[str, ...] | None = None
        self.films = 0
        self.closed = threading.Event()

    def reply(self, req: dict, data: Any = None, error: tuple[str, str] | None = None) -> None:
        self.host.reply(self.conn, req, data, error)

    def probe_reply(self, req: dict, data: Any = None, error: tuple[str, str] | None = None) -> None:
        self.conn.send({"v": 1, "type": "reply", "id": req.get("id"), "action_id": req.get("action_id"),
                        "ok": error is None, "error": None if error is None else {"code": error[0], "message": error[1]},
                        "data": data if error is None else None})

    def new_probe(self) -> None:
        self.probe_dir = tempfile.mkdtemp(prefix="p", dir=self.host.dir)
        self.probe_socket = f"{self.probe_dir}/p.sock"
        self.listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.listener.bind(self.probe_socket)
        self.listener.listen(4)

    def drop_probe(self) -> None:
        if self.target:
            self.target.close()
            self.target = None
        if self.listener:
            self.listener.close()
            self.listener = None
        if self.probe_socket and os.path.exists(self.probe_socket):
            os.unlink(self.probe_socket)
        if self.probe_dir and os.path.isdir(self.probe_dir):
            os.rmdir(self.probe_dir)
        self.probe_socket = self.probe_dir = ""

    def find_grant(self) -> tuple[str, str] | None:
        params = self.req.get("params") or {}
        if not self.token:
            self.grant = {"grant_id": secrets.token_hex(8), "kind": "once", "state": "ATTACHED",
                          "session": params.get("session"), "target_binary": params.get("target_binary"),
                          "attach_mode": self.attach, "sandbox_mode": params.get("sandbox_mode"),
                          "requester_identifier": "", "caller_label": params.get("caller_label"),
                          "expires_in_ms": params.get("ttl_ms"), "token": ""}
            self.host.grants[self.grant["grant_id"]] = self.grant
            return None
        for grant in self.host.grants.values():
            if grant.get("token") == self.token:
                if grant["state"] == "REVOKED":
                    return ("HOST_AUTH_REVOKED", "the authorization grant was revoked")
                if (grant["target_binary"] != params.get("target_binary") or grant["attach_mode"] != self.attach or
                        grant["sandbox_mode"] != params.get("sandbox_mode")):
                    return ("HOST_AUTH_SCOPE_MISMATCH", "the token does not cover this target or mode")
                self.grant = grant
                grant["state"] = "ATTACHED"
                return None
        return ("HOST_AUTH_DENIED", "unknown authorization token")

    def run(self) -> None:
        host = self.host
        try:
            if host.open_error:
                self.reply(self.req, error=host.open_error)
                return
            denied = self.find_grant()
            if denied:
                self.reply(self.req, error=denied)
                return
            if self.attach == "greybox":
                self.new_probe()
            status = host.status
            self.reply(self.req, {"status": "ready", "glass_pid": os.getpid(), "grant_id": self.grant["grant_id"],
                                  "grant_kind": self.grant["kind"], "probe_socket": self.probe_socket,
                                  "lease": {"state": "active", "busy": True, "owner": self.grant.get("session")},
                                  "tcc": status["tcc"], "display": status["display"]})
            with host.lock:
                host.sessions.append(self)
            self.loop()
        except (OSError, ValueError) as exc:
            host.note(f"session {self.conn_id} error {exc!r}")
        finally:
            self.conn.close()
            self.drop_probe()
            if self.grant:
                self.grant["state"] = "APPROVED" if self.grant["kind"] == "timed" and self.grant["state"] != "REVOKED" else (
                    "REVOKED" if self.grant["state"] == "REVOKED" else "CLOSED")
            with host.lock:
                if self in host.sessions:
                    host.sessions.remove(self)
            self.closed.set()

    def next_request(self, timeout: float) -> dict | None:
        line = self.conn.readline(timeout)
        if line is None:
            return None
        req = json.loads(line)
        self.host.record(self.conn_id, req)
        return req

    def attach_target(self, req: dict) -> bool:
        host = self.host
        pid = int((req.get("params") or {}).get("pid") or 0)
        if host.attach_error:
            self.reply(req, error=host.attach_error)
            return False
        greybox = self.attach == "greybox"
        if greybox:
            ready, _, _ = select.select([self.listener], [], [], 5)
            if not ready:
                self.reply(req, error=("HOST_ATTACH_TIMEOUT", "target never connected to the probe socket"))
                return False
            sock, _ = self.listener.accept()
            self.target = LineConn(sock)
            if peer_pid(sock) != pid:
                self.reply(req, error=("HOST_TARGET_FORBIDDEN", "probe peer pid does not match the attached pid"))
                return False
            line = self.target.readline(5)
            if line is None:
                self.reply(req, error=("HOST_ATTACH_TIMEOUT", "no probe hello"))
                return False
            hello = json.loads(line)
        else:
            hello = {"v": 1, "type": "hello", "protocol": "scry-probe", "pid": pid, "bundle_id": "dev.scry.blackbox",
                     "backing_scale": 2.0, "nominal_hz": 60, "capabilities": 3}
        hello.update({"stage": "glass", "host": "local", "host_owner": "Scry.app", "sandbox_enforced": greybox,
                      "glass_pid": os.getpid()})
        self.pid = pid
        attached = {"v": 1, "id": req.get("id"), "ok": True, "error": None,
                    "data": {"status": "attached", "pid": pid, "attach_mode": self.attach, "sandbox_enforced": greybox}}
        self.conn.sock.sendall(dumps(attached) + dumps(hello))
        return True

    def film(self, req: dict) -> dict:
        self.films += 1
        params = req.get("params") or {}
        now = time.monotonic_ns()
        frames = []
        for i, color in enumerate(((255, 0, 0, 255), (0, 255, 0, 255), (0, 0, 255, 255))):
            path = f"{self.evidence}/mockhost-film{self.films}-{i}.png"
            Path(path).write_bytes(png_bytes(16, 16, color))
            frames.append({"path": path, "format": "png", "width": 16, "height": 16, "stride_bytes": 64,
                           "backing_scale": 2.0, "image_rev": i + 1, "capture_ns": now + i * 16_000_000,
                           "display_time_ns": now + i * 16_000_000})
        manifest = f"{self.evidence}/mockhost-film{self.films}.json"
        Path(manifest).write_text(json.dumps({"frames": frames}))
        return {"frames": frames, "manifest_path": manifest, "continuous": True,
                "duration_ms": params.get("duration_ms", 1000), "dropped_frames": 0, "span_ms": 32}

    def blackbox(self, req: dict) -> None:
        op = req.get("op")
        if op == "see":
            self.probe_reply(req, {"generation": 1, "image_rev": 1, "backing_scale": 2.0, "elements": [
                {"ref": "@e1", "role": "AXButton", "title": "Stop", "identifier": "stop",
                 "frame": {"x": 10, "y": 20, "w": 80, "h": 24}, "visible": True, "enabled": True}]})
        elif op == "look":
            self.probe_reply(req, error=("UNSUPPORTED_OPERATION", "mock black-box host captures no stills"))
        else:
            self.probe_reply(req, {"effect": False})

    def client_line(self, line: bytes) -> bool:
        req = json.loads(line)
        self.host.record(self.conn_id, req)
        op = req.get("op")
        if op == "film":
            self.probe_reply(req, self.film(req))
        elif op == "session.begin_reload":
            if self.host.reload_error:
                self.reply(req, error=self.host.reload_error)
                return True
            if self.grant.get("kind") != "timed":
                self.reply(req, error=("HOST_AUTH_REQUIRED", "a once grant cannot be reused for reload; approve again"))
                return True
            self.drop_probe()
            if self.attach == "greybox":
                self.new_probe()
            self.reply(req, {"status": "reload_ready", "probe_socket": self.probe_socket})
            follow = self.next_request(10)
            if not follow or follow.get("op") != "session.attach_target":
                return False
            return self.attach_target(follow)
        elif op == "session.attach_target":
            return self.attach_target(req)
        elif self.attach != "greybox":
            self.blackbox(req)
        elif self.target is None:
            self.probe_reply(req, error=("TARGET_EXITED", "the attached target probe disconnected"))
        else:
            self.target.sock.sendall(line + b"\n")
        return True

    def loop(self) -> None:
        req = self.next_request(15)
        if not req or req.get("op") != "session.attach_target":
            return
        if not self.attach_target(req):
            return
        while not self.host.stopping:
            if self.kill:
                if self.kill[0] == "terminate":
                    self.conn.send({"v": 1, "type": "host_terminated", "reason_code": self.kill[1],
                                    "message": self.kill[2]})
                return
            while True:
                line = self.conn.take()
                if line is None:
                    break
                if not self.client_line(line):
                    return
            while self.target:
                line = self.target.take()
                if line is None:
                    break
                self.conn.sock.sendall(line + b"\n")
            watch = [self.conn.sock] + ([self.target.sock] if self.target else [])
            ready, _, _ = select.select(watch, [], [], 0.05)
            if self.conn.sock in ready and not self.conn.pump():
                return
            if self.target and self.target.sock in ready and not self.target.pump():
                self.target.close()
                self.target = None


class MockGlassHost:
    def __init__(self, env: "Env") -> None:
        self.env = env
        self.dir = tempfile.mkdtemp(prefix="scry-mh-", dir="/tmp")
        self.sock = f"{self.dir}/h.sock"
        self.status = mock_status()
        self.open_error: tuple[str, str] | None = None
        self.attach_error: tuple[str, str] | None = None
        self.reload_error: tuple[str, str] | None = None
        self.requests: list[dict] = []
        self.grants: dict[str, dict] = {}
        self.sessions: list[MockHostSession] = []
        self.log: list[str] = []
        self.lock = threading.Lock()
        self.stopping = False
        self.server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.server.bind(self.sock)
        self.server.listen(16)
        self.threads = [threading.Thread(target=self.accept_loop, daemon=True)]
        self.threads[0].start()

    def scenario(self, name: str) -> None:
        self.status = scenario_status(name)

    def note(self, text: str) -> None:
        with self.lock:
            self.log.append(text)

    def record(self, conn_id: int, req: dict) -> None:
        params = req.get("params") or {}
        with self.lock:
            self.requests.append({"conn": conn_id, "op": req.get("op"), "params": params})
        shown = {k: ("<redacted>" if k == "auth_token" else v) for k, v in params.items()}
        self.note(f"conn {conn_id} {req.get('op')} {json.dumps(shown)}")

    def ops(self, name: str | None = None) -> list[dict]:
        with self.lock:
            return [r for r in self.requests if name is None or r["op"] == name]

    def reply(self, conn: LineConn, req: dict, data: Any = None, error: tuple[str, str] | None = None) -> None:
        conn.send({"v": 1, "id": req.get("id"), "ok": error is None,
                   "error": None if error is None else {"code": error[0], "message": error[1]},
                   "data": data if error is None else None})

    def accept_loop(self) -> None:
        conn_id = 0
        while not self.stopping:
            try:
                ready, _, _ = select.select([self.server], [], [], 0.05)
                if not ready or self.stopping:
                    continue
                sock, _ = self.server.accept()
            except (OSError, ValueError):
                break
            conn_id += 1
            worker = threading.Thread(target=self.serve, args=(LineConn(sock), conn_id), daemon=True)
            self.threads.append(worker)
            worker.start()

    def grant_view(self, grant: dict) -> dict:
        return {k: v for k, v in grant.items() if k != "token"}

    def serve(self, conn: LineConn, conn_id: int) -> None:
        handed_off = False
        try:
            while not self.stopping:
                line = conn.readline(0.2)
                if line is None:
                    if conn.eof:
                        return
                    continue
                req = json.loads(line)
                self.record(conn_id, req)
                op = req.get("op")
                params = req.get("params") or {}
                if op == "host.status":
                    status = json.loads(json.dumps(self.status))
                    status["pid"] = os.getpid()
                    status["caller"]["pid"] = peer_pid(conn.sock)
                    self.reply(conn, req, status)
                elif op == "auth.request":
                    grant = {"grant_id": secrets.token_hex(8), "token": secrets.token_hex(32),
                             "kind": params.get("kind", "timed"), "state": "APPROVED", "session": params.get("session"),
                             "target_binary": params.get("target_binary"), "attach_mode": params.get("attach_mode"),
                             "sandbox_mode": params.get("sandbox_mode"), "requester_identifier": "",
                             "caller_label": params.get("caller_label"), "expires_in_ms": params.get("ttl_ms")}
                    self.grants[grant["grant_id"]] = grant
                    data = self.grant_view(grant)
                    data["auth_token"] = grant["token"]
                    self.reply(conn, req, data)
                elif op == "auth.list":
                    active = self.sessions[0] if self.sessions else None
                    self.reply(conn, req, {"grants": [self.grant_view(g) for g in self.grants.values()],
                                           "active_session": {"active": bool(active),
                                                              "grant_id": active.grant.get("grant_id") if active else "",
                                                              "target_pid": active.pid if active else 0}})
                elif op == "auth.revoke":
                    chosen = [g for g in self.grants.values() if params.get("all") or g["grant_id"] == params.get("grant_id")]
                    if not chosen:
                        self.reply(conn, req, error=("INVALID_ARGUMENT", "unknown grant"))
                        continue
                    stopped = False
                    for grant in chosen:
                        grant["state"] = "REVOKED"
                        for session in list(self.sessions):
                            if session.grant is grant:
                                session.kill = ("terminate", "HOST_AUTH_REVOKED", "the grant was revoked in Scry.app")
                                stopped = True
                    self.reply(conn, req, {"revoked_count": len(chosen), "stopped_active_session": stopped})
                elif op == "session.open":
                    handed_off = True
                    MockHostSession(self, conn, conn_id, req).run()
                    return
                else:
                    self.reply(conn, req, error=("UNSUPPORTED_OPERATION", str(op)))
        except (OSError, ValueError) as exc:
            self.note(f"conn {conn_id} error {exc!r}")
        finally:
            if not handed_off:
                conn.close()

    def active(self, timeout: float = 5) -> MockHostSession:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            with self.lock:
                if self.sessions:
                    return self.sessions[-1]
            time.sleep(0.01)
        raise TestFailure("mock glass host has no active session")

    def end_session(self, mode: str, code: str = "", message: str = "") -> None:
        session = self.active()
        session.kill = (mode, code, message)
        check(session.closed.wait(5), "mock glass host session did not close")

    def wait_idle(self, timeout: float = 5) -> None:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            with self.lock:
                if not self.sessions:
                    return
            time.sleep(0.01)
        raise TestFailure("mock glass host session stayed open")

    def stop(self) -> list[str]:
        problems = []
        self.stopping = True
        try:
            self.server.close()
        except OSError:
            pass
        for session in list(self.sessions):
            if not session.closed.wait(2):
                problems.append(f"mock glass host session {session.conn_id} never closed")
        for thread in self.threads:
            thread.join(2)
        shutil.rmtree(self.dir, ignore_errors=True)
        return problems


TESTS: list[tuple[str, Callable[[Env], None], dict]] = []


def test(name: str, **opts: Any) -> Callable[[Callable[[Env], None]], Callable[[Env], None]]:
    def wrap(fn: Callable[[Env], None]) -> Callable[[Env], None]:
        TESTS.append((name, fn, opts))
        return fn

    return wrap


def status_value(env: Env) -> str:
    res = env.js("see", "@e2")
    elems = res.data.get("elements") or []
    check(len(elems) == 1, f"see @e2 returned {len(elems)} elements")
    return elems[0].get("value", "")


def element(res: Result, ref: str) -> dict:
    for e in res.data.get("elements") or []:
        if e.get("ref") == ref:
            return e
    raise TestFailure(f"{ref} missing from see")


@test("lifecycle_autostart_ping_status_close_shutdown")
def t_lifecycle(env: Env) -> None:
    check(not env.state.exists(), "state dir should not exist before first command")
    ping = env.js("ping")
    dpid = ping.data.get("pid")
    check(ping.data.get("protocol") == "scry-ipc", "ping protocol mismatch")
    check(dpid and pid_alive(dpid), "auto-started scryd is not alive")
    check(env.daemon_pid() == dpid, "scryd.pid does not match ping pid")
    check((env.state / "scryd.sock").exists(), "scryd.sock missing in worktree state dir")
    st = env.js("status")
    check(st.data.get("state") == "closed" and st.data.get("running") is False, "fresh status should be closed")
    a = env.open()
    b = env.open("--session", "b")
    check(env.js("ping").data.get("pid") == dpid, "second command spawned a second daemon")
    apid, bpid = a.data["pid"], b.data["pid"]
    check(pid_alive(apid) and pid_alive(bpid) and apid != bpid, "two sessions should run two targets")
    text = env.scry("status")
    check("state=running" in text.stdout and f"pid={apid}" in text.stdout, "status receipt lacks running pid")
    st = env.js("status")
    names = sorted(s["name"] for s in st.data.get("sessions", []))
    check(names == ["b", "default"], f"status sessions: {names}")
    closed = env.js("close")
    check(closed.data.get("closed") == 1, "close should close one session")
    env.wait_for(lambda: not pid_alive(apid), 3, "default target exit after close")
    check(pid_alive(bpid), "close without --all must not touch session b")
    closed = env.js("close", "--all")
    check(closed.data.get("closed") == 1, "close --all should close the remaining session")
    env.wait_for(lambda: not pid_alive(bpid), 3, "session b exit after close --all")
    check(not os.path.exists(a.data["home"]) and not os.path.exists(b.data["home"]), "homes not removed on close")
    down = env.js("shutdown")
    check(down.result.get("summary") == "scryd shutting down", "shutdown summary mismatch")
    env.wait_for(lambda: not pid_alive(dpid), 5, "scryd exit after shutdown")
    env.wait_for(lambda: not (env.state / "scryd.pid").exists(), 2, "scryd.pid removal")
    check(not (env.state / "scryd.sock").exists(), "scryd.sock not removed on shutdown")
    again = env.js("close")
    check(again.data.get("daemon_running") is False, "close without daemon should report daemon_running=false")
    check(env.daemon_pid() == 0, "close without a daemon must not auto-start scryd")


@test("worktree_scoped_default_state_dir", worktree=True)
def t_worktree(env: Env) -> None:
    check("SCRY_STATE_DIR" not in env.env, "worktree test must not set SCRY_STATE_DIR")
    ping = env.js("ping")
    check(env.daemon_pid() == ping.data["pid"], "daemon state not placed at <worktree>/.run/scry")
    opened = env.open()
    sessions = os.path.realpath(env.state / "sessions" / "default")
    check(os.path.realpath(opened.data["home"]).startswith(sessions + "/home-"), "session not under worktree state")
    sibling = env.root / "sibling"
    (sibling / ".git").mkdir(parents=True)
    other = env.js("ping", cwd=sibling)
    other_pid = other.data["pid"]
    try:
        check(other_pid != ping.data["pid"], "two worktrees shared one daemon")
        check((sibling / ".run" / "scry" / "scryd.pid").exists(), "sibling worktree daemon state missing")
        check(env.js("status", cwd=sibling).data.get("running") is False, "sibling daemon sees another worktree")
    finally:
        env.js("shutdown", cwd=sibling, expect=None)
        env.wait_for(lambda: not pid_alive(other_pid), 5, "sibling daemon exit")
    check(not (sibling / ".run" / "scry" / "scryd.pid").exists(), "sibling scryd.pid not removed")
    check(env.js("status").data.get("running") is True, "shutting down a sibling stopped this worktree")


@test("deep_state_dir_short_socket_cleanup", deep=True)
def t_deep_state(env: Env) -> None:
    check(len(str(env.state)) > 110, f"state dir only {len(str(env.state))} bytes")
    ping = env.js("ping")
    link = env.state / "scryd.sock"
    check(link.is_symlink(), "deep state dir should expose scryd.sock as a convenience symlink")
    target = os.readlink(link)
    env.remember_socket(target)
    check(len(target.encode()) < 104, f"resolved daemon socket {target} exceeds sun_path")
    check(Path(target).is_socket(), "symlink target is not a live socket")
    opened = env.open()
    probe = opened.data.get("probe_socket", "")
    env.remember_socket(probe)
    check(len(probe.encode()) < 104 and Path(probe).is_socket(), f"probe socket {probe} is not short and live")
    for value in opened.data.get("world_map", {}).values():
        if value.startswith("/"):
            env.remember_socket(value)
            check(len(value.encode()) < 104, f"world socket {value} exceeds sun_path")
    env.js("see")
    env.js("click", "@e1")
    env.js("shutdown")
    env.wait_for(lambda: not pid_alive(ping.data["pid"]), 5, "scryd exit")
    check(not link.is_symlink() and not link.exists(), "deep-dir symlink not removed")
    check(not os.path.exists(target), "short daemon socket not removed")
    check(not os.path.exists(probe), "short probe socket not removed")
    for short in env.short_dirs:
        check(not os.path.exists(short), f"short socket dir {short} not removed")


@test("ttl_reaping_kills_child_and_removes_home")
def t_ttl(env: Env) -> None:
    opened = env.open("--ttl-ms", "250")
    pid, home = opened.data["pid"], opened.data["home"]
    check(opened.data.get("ttl_ms") == 250, "ttl_ms not recorded")
    check(os.path.isdir(home), "home missing while running")
    env.wait_for(lambda: not pid_alive(pid), 3, "TTL reaping of the target")
    st = env.js("status")
    check(st.data.get("state") == "reaped" and st.data.get("reaped") is True, f"status after TTL: {st.data.get('state')}")
    check(not os.path.exists(home), "isolated home not removed after reaping")
    check(st.data.get("home") == "", "status still reports a home after reaping")
    see = env.js("see", expect=1)
    check(see.error_code == "SESSION_REAPED", f"see after reap: {see.error_code}")


@test("home_isolation_marker_removed_on_close")
def t_home(env: Env) -> None:
    opened = env.open()
    pid, home = opened.data["pid"], opened.data["home"]
    report = env.env_report(pid)
    fixed = report["env"]["CFFIXED_USER_HOME"]
    check(fixed == home and report["env"]["HOME"] == home, "CFFIXED_USER_HOME/HOME not set to the session home")
    check(os.path.realpath(fixed) != os.path.realpath(os.path.expanduser("~")), "target sees the real HOME")
    sessions = os.path.realpath(env.state / "sessions" / "default")
    check(os.path.realpath(fixed).startswith(sessions + "/home-"), f"home {fixed} not under {sessions}")
    marker = Path(report["marker"])
    check(marker.parent == Path(fixed) and marker.read_text() == f"pid={pid}\n", "marker not written in isolated home")
    check(oct(os.stat(fixed).st_mode & 0o777) == "0o700", "isolated home is not private")
    check(report["env"]["SCRY_SANDBOX_MODE"] == "deny", "default sandbox mode is not translated to deny")
    check(report["env"]["DYLD_INSERT_LIBRARIES"] is None, "DYLD_INSERT_LIBRARIES set without a probe dylib")
    env.js("close")
    env.wait_for(lambda: not pid_alive(pid), 3, "target exit after close")
    check(not marker.exists() and not os.path.exists(fixed), "isolated home survived close")


@test("probe_dylib_injected_via_dyld_insert_libraries")
def t_inject(env: Env) -> None:
    dylib = str(env.runner.inject)
    opened = env.open("--probe-dylib", dylib)
    report = env.env_report(opened.data["pid"])
    check(report["env"]["DYLD_INSERT_LIBRARIES"] == os.path.realpath(dylib), "DYLD_INSERT_LIBRARIES mismatch")
    check(report["env"]["SCRY_MOCK_INJECTED"] == "1", "injected dylib constructor did not run in the target")


@test("fail_closed_missing_probe_dylib_before_spawn")
def t_missing_dylib(env: Env) -> None:
    res = env.open("--probe-dylib", str(env.root / "missing" / "libscry_probe.dylib"), expect=1)
    check(res.error_code == "PROBE_DYLIB_MISSING", f"error {res.error_code}")
    time.sleep(0.2)
    check(env.env_reports() == [], "target was spawned despite a missing probe library")
    check(not list(env.state.glob("sessions/*/home-*")), "home created despite fail-closed open")
    check(env.js("status").data.get("running") is False, "session running after failed open")


@test("fail_closed_target_exits_before_hello")
def t_exit_before_hello(env: Env) -> None:
    res = env.open(args=("--exit-before-hello", "3"), expect=1)
    check(res.error_code == "TARGET_EXITED", f"error {res.error_code}")
    report = env.env_reports()
    check(len(report) == 1, "target should have been spawned exactly once")
    pid = report[0]["pid"]
    check(not pid_alive(pid), "exited target still alive")
    check(not os.path.exists(report[0]["env"]["CFFIXED_USER_HOME"]), "home not removed after early exit")
    check(not os.path.exists(report[0]["env"]["SCRY_PROBE_SOCKET"]), "probe socket not removed after early exit")
    check(res.data.get("running") is False, "failed open reports running")


@test("fail_closed_handshake_timeout_reaps_child")
def t_handshake_timeout(env: Env) -> None:
    start = time.monotonic()
    res = env.open("--handshake-timeout-ms", "300", args=("--no-hello",), expect=1)
    elapsed = time.monotonic() - start
    check(res.error_code == "HANDSHAKE_TIMEOUT", f"error {res.error_code}")
    check(0.3 <= elapsed < 3.0, f"handshake timeout took {elapsed:.2f}s")
    report = env.env_reports()
    check(len(report) == 1, "target not spawned for handshake test")
    pid = report[0]["pid"]
    check(not pid_alive(pid), "silent target not terminated after handshake timeout")
    check(not os.path.exists(report[0]["env"]["CFFIXED_USER_HOME"]), "home not removed after handshake timeout")


@test("fail_closed_invalid_hello_pid_mismatch")
def t_bad_hello(env: Env) -> None:
    res = env.open(args=("--bad-hello",), expect=1)
    check(res.error_code == "INVALID_HELLO", f"error {res.error_code}")
    pid = env.env_reports()[0]["pid"]
    env.wait_for(lambda: not pid_alive(pid), 2, "target with invalid hello terminated")


@test("crash_capture_sigabrt_during_action")
def t_crash_abort(env: Env) -> None:
    opened = env.open()
    pid = opened.data["pid"]
    env.js("see")
    res = env.js("click", "@e6", expect=1)
    check(res.error_code in ("TARGET_CRASH", "TARGET_EXITED", "PROBE_DISCONNECTED"), f"error {res.error_code}")
    crash = [f for f in res.findings if f["code"] == "TARGET_CRASH"]
    check(crash and crash[0]["severity"] == "fail", f"no TARGET_CRASH FAIL finding: {res.codes()}")
    exit_info = res.data.get("exit") or {}
    check(exit_info.get("signal_name") == "SIGABRT", f"crash signal {exit_info}")
    check("CRASH-7731" in exit_info.get("stderr_tail", ""), "stderr tail lacks the crash marker")
    check("SIGABRT" in crash[0]["summary"] and "CRASH-7731" in crash[0]["summary"], "finding summary incomplete")
    check(crash[0]["evidence_path"].endswith("target.log"), "crash finding lacks target.log evidence")
    check(not pid_alive(pid), "crashed target still alive")
    st = env.js("status")
    check(st.data.get("state") == "crashed" and st.data.get("crashed") is True, "status not crashed")
    check(st.data.get("signal_name") == "SIGABRT", "status lacks retained signal")
    again = env.js("see", expect=1)
    check(again.error_code == "TARGET_CRASH", f"see after crash: {again.error_code}")


@test("crash_capture_async_nonzero_exit_while_idle")
def t_crash_exit(env: Env) -> None:
    opened = env.open()
    pid = opened.data["pid"]
    env.ctl_cmd({"op": "exit", "code": 9, "stderr": "mock_probe: async exit marker=ASYNC-5521"})
    env.wait_for(lambda: not pid_alive(pid), 3, "target exit")
    time.sleep(0.35)
    st = env.js("status", expect=1)
    check(st.data.get("state") == "crashed", f"status state {st.data.get('state')}")
    check(st.data.get("exit_code") == 9, f"exit code {st.data.get('exit_code')}")
    check("ASYNC-5521" in st.data.get("stderr_tail", ""), "stderr tail lacks async marker")
    crash = [f for f in st.findings if f["code"] == "TARGET_CRASH"]
    check(crash and "exit=9" in crash[0]["summary"], f"idle crash not reported: {st.findings}")


@test("reload_failed_build_preserves_session")
def t_reload_fail(env: Env) -> None:
    opened = env.open()
    pid = opened.data["pid"]
    env.js("see")
    env.js("click", "@e1")
    res = env.js("reload", "--build", "echo BUILD-BROKE-8812 >&2; exit 3", "--replay", expect=1)
    check(res.error_code == "BUILD_FAILED", f"error {res.error_code}")
    build = res.data.get("build") or {}
    check(build.get("exit_code") == 3 and "BUILD-BROKE-8812" in build.get("output", ""), f"build info {build}")
    st = env.js("status")
    check(st.data.get("state") == "running" and st.data.get("pid") == pid, "failed build replaced the target")
    check(pid_alive(pid), "original target died after failed build")
    check(status_value(env) == "clicked Stop #1", "session state lost after failed build")


@test("reload_success_respawns_replays_and_redo")
def t_reload_ok(env: Env) -> None:
    opened = env.open()
    pid, home = opened.data["pid"], opened.data["home"]
    env.js("see")
    env.js("click", "@e1")
    built = env.ctl / "built.stamp"
    res = env.js("reload", "--build", f"touch {built}", "--replay")
    new_pid = res.data["pid"]
    env.extra_pids.add(new_pid)
    check(built.exists(), "build command did not run")
    check(new_pid != pid and pid_alive(new_pid), "reload did not respawn the target")
    env.wait_for(lambda: not pid_alive(pid), 3, "old target exit")
    check(res.data.get("home") != home and not os.path.exists(home), "reload did not create a fresh home")
    check(res.data.get("replayed") == 1 and res.data.get("mismatches") == 0, f"replay counts {res.data}")
    clicks = [o for o in env.ops(new_pid) if o["op"] == "click"]
    check(len(clicks) == 1 and clicks[0]["params"].get("ref") == "@e1", "journal not replayed into new target")
    check(status_value(env) == "clicked Stop #1", "replayed state mismatch")
    check(env.js("status").data.get("journal_length") == 1, "replay appended duplicate journal entries")
    redo = env.js("redo")
    check(redo.result["summary"].startswith("redo "), "redo summary")
    check(status_value(env) == "clicked Stop #2", "redo did not repeat the last mutation")
    check(len([o for o in env.ops(new_pid) if o["op"] == "click"]) == 2, "redo did not dispatch a click")
    fresh = env.js("reload")
    env.extra_pids.add(fresh.data["pid"])
    check(fresh.data["pid"] != new_pid, "plain reload did not respawn")
    check(status_value(env) == "idle", "reload without --replay replayed the journal")
    check(env.js("status").data.get("journal_length") == 0, "reload without --replay kept the old journal")
    check(env.js("redo", expect=1).error_code == "NO_REPLAY", "redo with empty journal should refuse")


@test("world_map_unix_rpc_and_http_through_proxy")
def t_world_map(env: Env) -> None:
    opened = env.open()
    report = env.env_report(opened.data["pid"])
    wmap = json.loads(report["env"]["SCRY_WORLD_MAP"])
    check(set(wmap) == {"/scry/world.sock", "http://127.0.0.1:0"}, f"world map keys {wmap}")
    unix_path = wmap["/scry/world.sock"]
    env.remember_socket(unix_path)
    check(Path(unix_path).is_socket() and len(unix_path.encode()) < 104, "unix world socket not bound")
    http = wmap["http://127.0.0.1:0"]
    match = re.fullmatch(r"http://127\.0\.0\.1:(\d+)", http)
    check(match and int(match.group(1)) > 0, f"http origin {http} lacks an ephemeral port")
    check(report["world_unix"] == unix_path and report["world_http_port"] == int(match.group(1)), "mock parse")
    env.ctl_cmd({"op": "rpc", "name": "u", "method": "get", "params": {"path": "service.status"}})
    env.ctl_cmd({"op": "http", "name": "h", "method": "GET", "path": "/network/online"})
    u, h = env.wait_result("u"), env.wait_result("h")
    check(u["ok"] and u["reply"].get("result") == "running", f"unix rpc reply {u}")
    check(h["status"] == 200 and h["body"] is True, f"http reply {h}")
    show = env.js("world", "show")
    check(show.data.get("requests_total", 0) >= 2, "world did not count proxied requests")
    kinds = sorted(e["kind"] for e in show.data.get("bound_endpoints", []))
    check(kinds == ["http", "unix"], f"bound endpoints {kinds}")


@test("world_preset_show_reset_set_patch")
def t_world_state(env: Env) -> None:
    env.open()
    show = env.js("world", "show")
    check(show.data["preset"] == "default" and show.data["ground_truth"]["service"]["status"] == "running", "default")
    env.js("world", "preset", "degraded")
    show = env.js("world", "show")
    check(show.data["preset"] == "degraded" and len(show.data["rules"]) == 1, "degraded preset not applied")
    check(show.data["ground_truth"]["service"]["healthy"] is False, "degraded truth not applied")
    env.js("world", "set", "service.status=maintenance")
    check(env.js("world", "show").data["ground_truth"]["service"]["status"] == "maintenance", "world set ignored")
    env.js("world", "reset")
    show = env.js("world", "show")
    check(show.data["ground_truth"]["service"]["status"] == "degraded", "reset did not restore the preset baseline")
    env.js("world", "preset", "default")
    env.js("world", "set", "service.status=maintenance")
    env.js("world", "set", "user.age=41")
    truth = env.js("world", "show").data["ground_truth"]
    check(truth["user"]["age"] == 41, "world set did not parse a scalar number")
    env.js("world", "patch", "GET /service", '{"status":"patched","region":"eu"}')
    show = env.js("world", "show")
    check(show.data["ground_truth"]["service"] == {"status": "patched", "healthy": True, "region": "eu"}, "patch")
    env.ctl_cmd({"op": "http", "name": "svc", "method": "GET", "path": "/service"})
    env.ctl_cmd({"op": "rpc", "name": "st", "method": "get", "params": {"path": "service.status"}})
    check(env.wait_result("svc")["body"].get("region") == "eu", "HTTP did not serve patched truth")
    check(env.wait_result("st")["reply"]["result"] == "patched", "Unix RPC did not serve patched truth")
    text = env.scry("world", "show")
    check(any(line.startswith("world preset=default") for line in text.lines), "world show receipt lacks preset")
    bad = env.js("world", "preset", "no-such-preset", expect=1)
    check(bad.error_code == "WORLD_ERROR", f"unknown preset error {bad.error_code}")


@test("world_rule_error_once_consumed_after_first_hit")
def t_rule_once(env: Env) -> None:
    env.open()
    env.js("world", "rule", "get", "--error", '{"code":-32000,"message":"injected"}', "--once")
    check(len(env.js("world", "show").data["rules"]) == 1, "rule not installed")
    env.ctl_cmd({"op": "rpc", "name": "a", "method": "get", "params": {"path": "service.status"}})
    a = env.wait_result("a")
    check(a["reply"].get("error", {}).get("code") == -32000, f"first hit not injected: {a}")
    check(env.js("world", "show").data["rules"] == [], "--once rule not consumed")
    env.ctl_cmd({"op": "rpc", "name": "b", "method": "get", "params": {"path": "service.status"}})
    b = env.wait_result("b")
    check(b["reply"].get("result") == "running" and not b["reply"].get("error"), f"second hit affected: {b}")


@test("world_rule_drop_closes_connection")
def t_rule_drop(env: Env) -> None:
    env.open()
    env.js("world", "rule", "read", "--drop")
    for name in ("d1", "d2"):
        env.ctl_cmd({"op": "rpc", "name": name, "method": "read", "params": {"path": "service"}})
        res = env.wait_result(name)
        check(res["dropped"] is True and res["reply"] is None, f"{name} not dropped: {res}")
    env.ctl_cmd({"op": "rpc", "name": "ok", "method": "get", "params": {"path": "service.status"}})
    check(env.wait_result("ok")["reply"]["result"] == "running", "drop rule leaked to another method")


@test("world_rule_delay_is_per_request")
def t_rule_delay(env: Env) -> None:
    env.open()
    env.js("world", "rule", "state.get", "--delay", "300")
    env.ctl_cmd({"op": "rpc", "name": "slow", "method": "state.get", "params": {"path": "network.online"}})
    env.ctl_cmd({"op": "rpc", "name": "fast", "method": "get", "params": {"path": "network.online"}})
    fast, slow = env.wait_result("fast"), env.wait_result("slow")
    check(slow["reply"]["result"] is True and slow["elapsed_ms"] >= 280, f"delay not applied: {slow}")
    check(fast["elapsed_ms"] < 200, f"delay leaked to an unmatched request: {fast}")
    check(fast["finished_ns"] < slow["finished_ns"], "unmatched request waited for the delayed one")


@test("world_hold_release_barrier_is_non_blocking")
def t_hold(env: Env) -> None:
    env.open()
    held = env.js("world", "hold", "get", "--as", "h1")
    check(held.data.get("id") == "h1", "hold id not echoed")
    env.ctl_cmd({"op": "rpc", "name": "A", "method": "get", "params": {"path": "service.status"}})

    def pending() -> bool:
        holds = env.js("world", "show").data.get("holds") or []
        return bool(holds) and holds[0].get("pending", 0) >= 1

    env.wait_for(pending, 5, "request A parked on hold h1")
    env.ctl_cmd({"op": "rpc", "name": "B", "method": "read", "params": {"path": "network.online"}})
    env.ctl_cmd({"op": "http", "name": "C", "method": "GET", "path": "/user/name"})
    b, c = env.wait_result("B"), env.wait_result("C")
    check(b["reply"]["result"] is True and b["elapsed_ms"] < 500, f"concurrent unix request blocked: {b}")
    check(c["status"] == 200 and c["body"] == "scry", f"concurrent http request blocked: {c}")
    check(not env.result_file("A").exists(), "held request A completed before release")
    env.js("world", "set", "service.status=released-truth")
    rel = env.js("world", "release", "h1")
    check(rel.data.get("released", 0) >= 1, f"release count {rel.data.get('released')}")
    a = env.wait_result("A")
    check(a["reply"]["result"] == "released-truth", f"held reply not computed at release: {a}")
    check(a["finished_ns"] > c["finished_ns"] and a["finished_ns"] > b["finished_ns"], "ordering not proven")
    again = env.js("world", "release", "h1", expect=1)
    check(again.error_code == "WORLD_ERROR", "releasing an unknown hold should fail")


@test("world_ground_truth_vs_cached_observation_staleness")
def t_truth_cache(env: Env) -> None:
    env.open()
    env.ctl_cmd({"op": "rpc", "name": "a", "method": "get", "params": {"path": "service.status"}})
    check(env.wait_result("a")["reply"]["result"] == "running", "initial read")
    show = env.js("world", "show")
    check(show.data["cached_observations"].get("service.status") == "running", "read not cached")
    check(show.data["truth_vs_cache"]["consistent"] is True, "cache should start consistent")
    res = env.js("world", "set", "service.status=down")
    stale = res.data.get("stale_diffs") or []
    check(len(stale) == 1 and stale[0]["key"] == "service.status", f"stale diffs {stale}")
    check(stale[0]["truth"] == "down" and stale[0]["cached"] == "running", f"stale diff values {stale}")
    deltas = [d for d in res.result.get("deltas", []) if d.get("field") == "truth_vs_cache"]
    check(deltas and deltas[0]["before"] == "running" and deltas[0]["after"] == "down", f"deltas {deltas}")
    text = env.scry("world", "show")
    check(
        'WARN world truth!=cache: service.status truth="down" cache="running"' in text.stdout,
        "world show receipt lacks the stale truth!=cache line",
    )
    show = env.js("world", "show")
    check(show.data["ground_truth"]["service"]["status"] == "down", "truth not updated")
    check(show.data["cached_observations"]["service.status"] == "running", "cache overwritten by world set")
    check(show.data["truth_vs_cache"]["count"] == 1, "truth_vs_cache count")
    env.ctl_cmd({"op": "frames", "frames": [{"type": "observation", "key": "user.name", "value": "mallory"}]})
    time.sleep(0.35)
    show = env.js("world", "show")
    keys = sorted(d["key"] for d in show.data["stale_diffs"])
    check(keys == ["service.status", "user.name"], f"probe observation not diffed: {keys}")
    check(show.data["ground_truth"]["user"]["name"] == "scry", "probe observation leaked into ground truth")


@test("world_record_strictly_read_only")
def t_record(env: Env) -> None:
    sock_dir = tempfile.mkdtemp(prefix="scrt-", dir="/tmp")
    sock_path = os.path.join(sock_dir, "live.sock")
    frames = [{"method": "state", "params": {"status": "busy"}}, {"event": "tick", "n": 1}, {"event": "tick", "n": 2}]
    received = bytearray()
    connections = []
    server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    server.bind(sock_path)
    server.listen(4)
    server.settimeout(10)

    def serve() -> None:
        try:
            while True:
                conn, _ = server.accept()
                connections.append(conn)
                conn.settimeout(0.3)
                for frame in frames:
                    conn.sendall((json.dumps(frame) + "\n").encode())
                    time.sleep(0.02)
                deadline = time.monotonic() + 0.3
                while time.monotonic() < deadline:
                    try:
                        chunk = conn.recv(4096)
                    except socket.timeout:
                        break
                    if not chunk:
                        break
                    received.extend(chunk)
                conn.close()
        except OSError:
            pass

    thread = threading.Thread(target=serve, daemon=True)
    thread.start()
    try:
        out = env.root / "preset.json"
        refused = env.js("world", "record", sock_path, "--out", str(out), expect=1)
        check(refused.error_code == "INVALID_ARGUMENT", "record without --read-only must be refused")
        check(not connections, "record without --read-only connected to the live socket")
        res = env.js("world", "record", sock_path, "--read-only", "--out", str(out), "--timeout-ms", "2000")
        check(res.data.get("frames") == 3, f"recorded frames {res.data.get('frames')}")
        time.sleep(0.4)
        check(len(connections) == 1, f"recorder made {len(connections)} connections")
        check(len(received) == 0, f"recorder wrote {len(received)} bytes to the live daemon")
        doc = json.loads(out.read_text())
        check(doc["read_only"] is True and doc["format"] == "scry-world-preset", "preset metadata")
        check(doc["ended_by_eof"] is True and len(doc["frames"]) == 3, f"preset frames {doc}")
        check(doc["source_socket"] == sock_path, "source socket not recorded")
    finally:
        server.close()
        shutil.rmtree(sock_dir, ignore_errors=True)


@test("virtual_clock_freeze_step_fire_resume")
def t_clock(env: Env) -> None:
    env.open()
    fz = env.scry("clock", "freeze")
    check("time=virtual" in fz.lines[-3], "frozen clock not stamped time=virtual")
    fz = env.js("world", "show")
    check(fz.data["clock"]["frozen"] is True, "clock not frozen")
    env.js("world", "rule", "get", "--delay", "200")
    env.ctl_cmd({"op": "rpc", "name": "A", "method": "get", "params": {"path": "service.status"}})
    time.sleep(0.6)
    check(not env.result_file("A").exists(), "delayed reply fired while the clock was frozen")
    pend = env.js("world", "show").data["clock"]
    check(pend["pending_timers"] == 1, f"pending timers {pend}")
    step = env.js("clock", "step", "+200ms")
    check(step.data.get("fired_timers") == 1, f"step fired {step.data.get('fired_timers')}")
    check(step.data.get("probe", {}).get("acknowledged") is True, "probe did not receive the clock step")
    check(env.wait_result("A", 2)["reply"]["result"] == "running", "stepped reply")
    env.ctl_cmd({"op": "rpc", "name": "B", "method": "get", "params": {"path": "service.status"}})
    env.wait_for(lambda: env.js("world", "show").data["clock"]["pending_timers"] == 1, 3, "B armed")
    before = env.js("world", "show").data["clock"]["virtual_ns"]
    fire = env.js("clock", "fire-next-timer")
    check(fire.data.get("fired_timers") == 1, "fire-next-timer fired nothing")
    check(fire.data["clock"]["virtual_ns"] >= before + 200_000_000, "virtual time did not jump to the deadline")
    check(env.wait_result("B", 2)["reply"]["result"] == "running", "fired reply")
    clock_ops = [o["params"].get("action") for o in env.ops() if o["op"] == "clock"]
    check(clock_ops == ["freeze", "step", "fire-next-timer"], f"probe clock ops {clock_ops}")
    resumed = env.scry("clock", "resume")
    check("time=wall" in resumed.lines[-3], "resumed clock still stamped virtual")
    check(env.js("world", "show").data["clock"]["frozen"] is False, "clock not resumed")


@test("stale_ref_refused_before_dispatch")
def t_stale(env: Env) -> None:
    opened = env.open()
    pid = opened.data["pid"]
    see = env.js("see")
    e1 = element(see, "@e1")
    check(e1["title"] == "Stop" and e1["owning_ivar"] == "stopButton" and e1["source_loc"] == "Controls.m:42", "e1")
    env.ctl_cmd({"op": "set", "ref": "@e1", "title": "Start"})
    text = env.scry("click", "@e1", expect=1)
    check("STALE @e1 · expected Stop, now Start" in text.stdout, "stale receipt line missing")
    check(any("FAIL STALE_TARGET @e1 [Controls.m:42]" in line for line in text.lines), "finding lacks source loc")
    res = env.js("click", "@e1", expect=1)
    check(res.doc["ok"] is False and res.error_code == "STALE_TARGET", f"error {res.error_code}")
    stale = [f for f in res.findings if f["code"] == "STALE_TARGET"]
    check(stale and stale[0]["summary"] == "STALE @e1 · expected Stop, now Start", f"stale finding {stale}")
    check(stale[0]["severity"] == "fail" and stale[0]["ivar_name"] == "stopButton", "stale finding fields")
    check([o for o in env.ops(pid) if o["op"] == "click"] == [], "probe received a click for a stale ref")
    env.js("see")
    ok = env.js("click", "@e1")
    check(ok.result["summary"] == "click @e1 (Start)", "rebinding after see did not allow the click")


@test("click_at_coordinates_and_stale_point")
def t_click_at(env: Env) -> None:
    opened = env.open()
    pid = opened.data["pid"]
    env.js("see")
    res = env.js("click", "--at", "50,32")
    clicks = [o for o in env.ops(pid) if o["op"] == "click"]
    check(len(clicks) == 1 and clicks[0]["params"]["x"] == 50 and clicks[0]["params"]["y"] == 32, f"{clicks}")
    check(res.result["summary"] == "click @e1 (Stop)", f"summary {res.result['summary']}")
    deltas = [d for d in res.result["deltas"] if d.get("field") == "value"]
    check(deltas and deltas[0]["after"] == "clicked Stop #1" and deltas[0]["locator"] == STATUS_LOCATOR, f"{deltas}")
    stale = env.js("click", "--at", "50,32", "--rev", "999", expect=1)
    check(stale.error_code == "STALE_TARGET", f"stale point error {stale.error_code}")
    check(len([o for o in env.ops(pid) if o["op"] == "click"]) == 1, "stale point dispatched a click")


@test("down_then_up_same_position_reports_moved_race")
def t_race(env: Env) -> None:
    opened = env.open()
    pid = opened.data["pid"]
    env.js("see")
    refused = env.js("up", "--same-position", expect=1)
    check(refused.error_code == "NO_POINTER_DOWN", f"up without down: {refused.error_code}")
    env.js("down", "@e1")
    downs = [o for o in env.ops(pid) if o["op"] == "down"]
    check(len(downs) == 1 and (downs[0]["params"]["x"], downs[0]["params"]["y"]) == (50, 32), f"down {downs}")
    env.ctl_cmd({"op": "set", "ref": "@e1", "title": "Start"})
    res = env.js("up", "--same-position")
    ups = [o for o in env.ops(pid) if o["op"] == "up"]
    check(len(ups) == 1 and (ups[0]["params"]["x"], ups[0]["params"]["y"]) == (50, 32), f"up {ups}")
    check("ref" not in ups[0]["params"], "up --same-position retargeted by ref")
    race = [f for f in res.findings if f["code"] == "TARGET_MOVED_RACE"]
    check(race and race[0]["summary"] == "TARGET_MOVED_RACE @e1 · expected Stop, now Start", f"race {res.findings}")
    check(race[0]["severity"] == "warn" and race[0]["source_loc"] == "Controls.m:42", "race finding fields")
    check(res.doc["ok"] is True, "release must not be suppressed")
    check(status_value(env) == "up at 50,32 on Start", "probe did not release at the original point")


@test("do_batch_from_stdin")
def t_do_stdin(env: Env) -> None:
    opened = env.open()
    res = env.js("do", "-", stdin="see\nclick @e1\nscry status\n\n")
    check(res.data.get("executed") == 3 and res.data.get("failed") == 0 and res.data.get("total") == 3, f"{res.data}")
    cmds = [r["result"]["cmd"] for r in res.data["results"]]
    check(cmds == ["see", "click", "status"], f"batch commands {cmds}")
    check(all(r["ok"] for r in res.data["results"]), "batch entry failed")
    check(len([o for o in env.ops(opened.data["pid"]) if o["op"] == "click"]) == 1, "batch click not dispatched")
    text = env.scry("do", "-", stdin="see\nstatus\n")
    check(any(line.startswith("batch: executed=2 failed=0 total=2") for line in text.lines), "batch receipt line")
    nested = env.scry("do", "-", stdin="do -\n", expect=2)
    check("not allowed" in nested.stderr, "nested do not rejected")


@test("do_batch_file_stop_on_error_and_continue")
def t_do_file(env: Env) -> None:
    opened = env.open()
    pid = opened.data["pid"]
    script = env.root / "batch.scry-do"
    script.write_text("see\nclick @e99\nclick @e1\n")
    stop = env.js("do", str(script), expect=1)
    check(stop.error_code == "BATCH_FAILED", f"error {stop.error_code}")
    check(stop.data["executed"] == 2 and stop.data["failed"] == 1 and stop.data["total"] == 3, f"{stop.data}")
    check([o for o in env.ops(pid) if o["op"] == "click"] == [], "stop-on-error ran commands after the failure")
    cont = env.js("do", str(script), "--continue-on-error", expect=1)
    check(cont.data["executed"] == 3 and cont.data["failed"] == 1, f"continue: {cont.data}")
    check(cont.error_code == "BATCH_FAILED", "failure hidden by --continue-on-error")
    check(len([o for o in env.ops(pid) if o["op"] == "click"]) == 1, "continue-on-error skipped the click")


def run_flow(env: Env) -> None:
    env.js("see")
    env.js("status")
    env.js("world", "set", "user.name=alice")
    env.js("world", "rule", "get", "--error", '{"code":-32001,"message":"once"}', "--once")
    env.js("click", "@e4")
    check(status_value(env) == "fetch:error:-32001", "fetch with --once error rule")
    env.js("click", "@e4")
    check(status_value(env) == "fetch:running", "fetch after the rule was consumed")
    env.js("click", "@e1")
    env.js("drag", "@e1", "--to", "@e2")
    check(status_value(env) == "dropped Stop on Status", "drag effect")
    env.js("why")
    env.js("world", "show")


@test("keep_promote_verify_and_stage_divergence")
def t_keep_verify(env: Env) -> None:
    env.use_test_build()
    env.env["SCRY_ALLOW_DIRECT_GLASS_MOCK"] = "1"
    env.open(args=("--diverge-glass",))
    run_flow(env)
    out = env.root / "checks" / "flow.scry"
    kept = env.js("keep", "flow", "--out", str(out))
    check(kept.data.get("step_count") == 6, f"step_count {kept.data.get('step_count')}")
    alias = env.js("promote", "flow2", "--out", str(env.root / "checks" / "flow2.scry"))
    check(alias.result["cmd"] == "keep" and alias.data.get("step_count") == 6, "promote alias")
    default = env.js("keep", "flowdefault")
    check((env.work / "tests" / "flowdefault.scry").exists(), f"default keep path {default.data.get('path')}")
    doc = json.loads(out.read_text())
    check(doc["format"] == "scry-check" and doc["v"] == 1 and doc["name"] == "flow", "check header")
    check(doc["baseline_stage"] == "layout" and doc["binary"] == os.path.realpath(env.mock), "check launch fields")
    check(doc["argv"] == ["--ctl", str(env.ctl), "--diverge-glass"], f"argv {doc['argv']}")
    check(doc["initial_world"]["ground_truth"]["user"]["name"] == "scry", "initial_world not frozen pre-mutation")
    check(doc["initial_world"]["rules"] == [], "initial_world captured the later rule")
    cmds = [s["cmd"] for s in doc["steps"]]
    check(cmds == ["world.set", "world.rule", "click", "click", "click", "drag"], f"steps {cmds}")
    check(all("action_id" not in s for s in doc["steps"]), "transient action ids leaked into the check")
    raw = out.read_text()
    check('"@e' not in raw, "ephemeral @eN refs leaked into the check")
    check(doc["steps"][1]["args"].get("once") is True, "once rule not preserved as an ordered step")
    check(doc["steps"][2]["locator"] == FETCH_LOCATOR and doc["steps"][4]["locator"] == STOP_LOCATOR, "locators")
    drag = doc["steps"][5]
    check(drag["locator"] == STOP_LOCATOR and drag["to_locator"] == STATUS_LOCATOR, f"drag locators {drag}")
    exp = drag["expect"]
    check(exp["ok"] is True and {"locator": STATUS_LOCATOR, "field": "value", "after": "dropped Stop on Status"}
          in exp["deltas"], f"drag expectation {exp}")
    doc2 = json.loads((env.root / "checks" / "flow2.scry").read_text())
    check(doc2["steps"] == doc["steps"], "promote produced different steps than keep")
    passed = env.js("verify", str(out), timeout=120)
    row = passed.data["checks"][0]
    check(passed.data["passed"] == 1 and row["ok"] and row["replayed"] == 6 and row["mismatches"] == 0, f"{row}")
    text = env.scry("verify", str(out))
    check(any(line.startswith("check PASS") for line in text.lines), "verify receipt lacks PASS row")
    glass = env.js("verify", str(out), "--stage", "glass", expect=1, timeout=120)
    check(glass.error_code == "STAGE_DIVERGENCE", f"glass verify error {glass.error_code}")
    div = [f for f in glass.findings if f["code"] == "STAGE_DIVERGENCE"]
    check(div and all(f["severity"] == "fail" for f in div), f"divergence findings {glass.codes()}")
    check(glass.data["checks"][0]["stage"] == "glass" and glass.data["failed"] == 1, "glass row")
    glass_pids = {r["pid"] for r in env.env_reports() if r["env"]["SCRY_STAGE"] == "glass"}
    check(len(glass_pids) == 1 and env.env_reports()[-1]["env"]["SCRY_HOST"] == "vm", "glass replay launch")
    for gp in glass_pids:
        check(not pid_alive(gp), "replay target survived verify")
    check(not list(env.state.glob("sessions/.replay-*")), "replay directories left behind")


@test("verify_cross_stage_match_passes_and_tampered_check_fails")
def t_verify_controls(env: Env) -> None:
    env.use_test_build()
    env.env["SCRY_ALLOW_DIRECT_GLASS_MOCK"] = "1"
    env.open()
    env.js("see")
    env.js("click", "@e1")
    env.js("world", "set", "network.online=false")
    out = env.root / "c.scry"
    env.js("keep", "c", "--out", str(out))
    glass = env.js("verify", str(out), "--stage", "glass", timeout=120)
    check(glass.data["passed"] == 1 and "STAGE_DIVERGENCE" not in glass.codes(), "consistent glass replay failed")
    doc = json.loads(out.read_text())
    for delta in doc["steps"][0]["expect"]["deltas"]:
        if delta.get("field") == "value":
            delta["after"] = "tampered"
    out.write_text(json.dumps(doc))
    bad = env.js("verify", str(out), expect=1, timeout=120)
    check(bad.error_code == "CHECK_MISMATCH", f"tampered error {bad.error_code}")
    check(bad.data["checks"][0]["mismatches"] == 1, "tampered mismatch count")
    junk = env.root / "junk.scry"
    junk.write_text('{"format":"scry-check","v":1}')
    check(env.js("verify", str(junk), expect=1).error_code == "INVALID_CHECK", "invalid check accepted")


@test("why_and_trace_report_correlated_async_events")
def t_why_trace(env: Env) -> None:
    env.open()
    env.js("see")
    click = env.js("click", "@e5")
    aid = click.result["action_id"]
    stall_findings = [f for f in click.findings if f["code"] == "MAIN_THREAD_STALL"]
    check(len(click.findings) == 1 and stall_findings, f"animate findings {click.codes()}")
    check(stall_findings[0]["severity"] == "warn" and stall_findings[0]["source_loc"] == "Motion.m:31", "stall")
    check(stall_findings[0]["start_seq"] > 0, "oracle stall finding not linked to its event sequence")
    why = env.js("why")
    check(why.data["action_id"] == aid, "why did not default to the last mutation")
    kinds = [e["kind"] for e in why.data["events"]]
    for kind in ("ipc.dispatch", "layout.pass", "ca.commit", "main.stall"):
        check(kind in kinds, f"why lacks {kind}: {kinds}")
    check(all(e["action_id"] == aid for e in why.data["events"]), "why mixed events from other actions")
    stall = [e for e in why.data["events"] if e["kind"] == "main.stall"][0]
    check(stall["duration_us"] == 12000 and stall["source_loc"] == "Motion.m:31", f"stall event {stall}")
    check(stall["seq"] == stall_findings[0]["start_seq"], "finding does not point at the stall event")
    check([f["code"] for f in why.findings] == ["MAIN_THREAD_STALL"], "why findings")
    text = env.scry("why")
    check(any("ca.commit" in line and "[Motion.m:31]" in line for line in text.lines), "why receipt lacks ca.commit")
    share = env.js("click", "@e8", expect=1)
    denied = [f for f in share.findings if f["code"] == "DENIED_EFFECT"]
    check(share.doc["ok"] is True and denied and denied[0]["severity"] == "fail", f"share findings {share.codes()}")
    check(denied[0]["source_loc"] == "Share.m:12" and "openURL" in denied[0]["summary"], f"denied {denied}")
    sid = share.result["action_id"]
    why = env.js("why", expect=1)
    check(why.data["action_id"] == sid, "why did not follow the newest mutation")
    check([e["kind"] for e in why.data["events"]] == ["sandbox.denied"], f"share events {why.data['events']}")
    check([f["code"] for f in why.findings] == ["DENIED_EFFECT"], "why lacks DENIED_EFFECT")
    old = env.js("why", str(aid))
    check(old.data["action_id"] == aid and "main.stall" in [e["kind"] for e in old.data["events"]], "why ACTION_ID")
    trace = env.js("trace", str(aid), "--filter", "ipc,layout,ca,stalls,world")
    tkinds = [e["kind"] for e in trace.data["events"]]
    check(set(tkinds) == {"ipc.dispatch", "layout.pass", "ca.commit", "main.stall"}, f"trace kinds {tkinds}")
    only_ca = env.js("trace", str(aid), "--filter", "ca")
    check([e["kind"] for e in only_ca.data["events"]] == ["ca.commit"], "ca filter")
    unfiltered = env.js("trace", "--filter", "ipc,layout,ca,stalls,world", expect=1)
    check(unfiltered.data["events"] == [], "filter leaked sandbox.denied into trace")
    fetch = env.js("click", "@e4")
    wtrace = env.js("trace", "--filter", "world")
    wkinds = [e["kind"] for e in wtrace.data["events"]]
    check(wtrace.data["action_id"] == fetch.result["action_id"] and "world.request" in wkinds, f"world trace {wkinds}")
    env.js("see")
    env.ctl_cmd(
        {
            "op": "frames",
            "frames": [
                {"type": "event", "event": {"kind": "sandbox.denied", "target_id": "@e4", "detail": "launchctl",
                                            "source_loc": "Network.m:40"}},
                {"type": "finding", "finding": {"code": "DENIED_EFFECT", "severity": "fail", "target_id": "@e4",
                                                "source_loc": "Network.m:40", "summary": "DENIED_EFFECT launchctl"}},
            ],
        }
    )
    time.sleep(0.4)
    late = env.js("why", expect=1)
    check(late.data["action_id"] == fetch.result["action_id"], "idle frames not attributed to the last mutation")
    check(any(e["detail"] == "launchctl" for e in late.data["events"]), "unsolicited event missing from why")
    check(any(f["summary"] == "DENIED_EFFECT launchctl" and f["severity"] == "fail" for f in late.findings), "finding")


@test("receipt_bounded_under_40_lines_with_many_elements")
def t_receipt(env: Env) -> None:
    env.open(args=("--elements", "90"))
    text = env.scry("see")
    check(len(text.lines) <= MAX_RECEIPT_LINES, f"see receipt {len(text.lines)} lines")
    check(re.match(r"^OK see: 98 elements · \d+us · action #\d+ · gen \d+$", text.lines[0]), text.lines[0])
    check(any(re.match(r"^\.\.\. \(\+\d+ more lines; use scry trace or --json\)$", l) for l in text.lines), "no elision")
    full = env.js("see")
    check(len(full.data["elements"]) == 98, "--json see truncated elements")
    verbose = env.scry("--verbose", "see")
    check(len(verbose.lines) > 98, "--verbose did not print the full body")
    click = env.scry("click", "@e1")
    check('delta: @e2 value "idle" -> "clicked Stop #1"' in click.stdout, "click receipt lacks the semantic delta")
    anim = env.scry("click", "@e5")
    check(any(l.startswith("WARN MAIN_THREAD_STALL @e5 [Motion.m:31]") for l in anim.lines), "warn finding line")
    share = env.scry("click", "@e8", expect=1)
    check(share.lines[0].startswith("FAIL click @e8 (Share)"), "FAIL finding did not mark the receipt FAIL")
    check(any(l.startswith("FAIL DENIED_EFFECT @e8 [Share.m:12]") for l in share.lines), "fail finding line")


@test("json_output_on_all_core_verbs")
def t_json(env: Env) -> None:
    checks = [
        ("open", env.open),
        ("see", lambda: env.js("see")),
        ("click", lambda: env.js("click", "@e1")),
        ("world.show", lambda: env.js("world", "show")),
        ("why", lambda: env.js("why")),
        ("trace", lambda: env.js("trace")),
        ("verdict", lambda: env.js("verdict")),
        ("doctor", lambda: env.js("doctor")),
        ("status", lambda: env.js("status")),
        ("close", lambda: env.js("close")),
    ]
    for cmd, fn in checks:
        res = fn()
        check(res.doc is not None and res.result.get("cmd") == cmd, f"--json {cmd} cmd={res.result.get('cmd')}")
        fid = res.result.get("fidelity") or {}
        check(STAMP_RE.match(fid.get("stamp", "")), f"--json {cmd} fidelity stamp")
        check(isinstance(res.result.get("duration_us"), int), f"--json {cmd} duration_us")
        check(sorted(fid.get("verified", []) + fid.get("unverified", [])) == sorted(ALL_CAPS), f"{cmd} cap split")


@test("verdict_claim_table_never_overclaims_glass")
def t_verdict(env: Env) -> None:
    none = env.js("verdict")
    check(none.data["verdict"] == "UNVERIFIED", "verdict without a session must be UNVERIFIED")
    env.open()
    v = env.js("verdict")
    claims = v.data["claims"]
    check(sorted(claims) == sorted(ALL_CAPS), f"claims {sorted(claims)}")
    check(claims["geometry"]["verified"] and claims["semantics"]["verified"], "observed see claims not verified")
    check(claims["geometry"]["evidence"] == "positive element bounds in see", "geometry evidence")
    check(not claims["ca_commits"]["verified"] and claims["ca_commits"]["gap"] == "advertised but not observed", "ca")
    for cap in GLASS_ONLY:
        check(not claims[cap]["verified"], f"{cap} overclaimed by a layout probe advertising it")
        check(claims[cap]["gap"] == "requires independent glass backend evidence", f"{cap} gap")
    check(v.data["advertised_mask"] == 4095, "mock should advertise every capability")
    text = env.scry("verdict")
    rows = [l for l in text.lines if re.match(r"^[a-z_0-9]+\s+(VERIFIED|UNVERIFIED)\s", l)]
    check(len(rows) == 12, f"verdict table rows {len(rows)}")
    for cap in GLASS_ONLY:
        check(any(l.split()[0] == cap and l.split()[1] == "UNVERIFIED" for l in rows), f"{cap} row")
    env.js("click", "@e5")
    env.js("clock", "freeze")
    after = env.js("verdict").data["claims"]
    check(after["ca_commits"]["verified"] and after["ca_commits"]["evidence"] == "ca.commit event", "ca not verified")
    check(after["schedule"]["verified"], "schedule not verified after clock acknowledgement")
    check(not after["layer_pixels"]["verified"], "layer_pixels claimed without any capture")
    env.js("close")
    narrow = env.open(args=("--caps", "3"))
    check(narrow.result["fidelity"]["advertised_mask"] == 3, "narrow advertisement")
    env.js("see")
    env.js("click", "@e5")
    claims = env.js("verdict").data["claims"]
    check(not claims["ca_commits"]["verified"] and claims["ca_commits"]["gap"] == "not advertised by probe", "narrow")


@test("doctor_reports_host_without_starting_scryd")
def t_doctor(env: Env) -> None:
    res = env.js("doctor")
    d = res.data
    check(d["host"]["macos_version"] == platform.mac_ver()[0], f"macOS version {d['host']['macos_version']}")
    check(d["host"]["arch"] == platform.machine(), f"arch {d['host']['arch']}")
    check(d["binaries"]["scry"]["path"] == os.path.realpath(env.runner.scry), "scry path")
    check(d["binaries"]["scryd"]["found"] and os.path.realpath(d["binaries"]["scryd"]["path"]) ==
          os.path.realpath(env.runner.scryd), "scryd path")
    check(d["tcc"]["mode"] == "skipped", "TCC mode should be skipped under SCRY_DOCTOR_NO_FRAMEWORKS")
    for key in ("screen_capture", "post_event", "listen_event", "accessibility"):
        check(d["tcc"][key] == "skipped", f"TCC {key} claimed {d['tcc'][key]} without a preflight")
    probe_found = d["binaries"]["libscry_probe.dylib"]["found"]
    check(d["stages"]["layout"]["status"] == ("ready" if probe_found else "degraded"), "layout stage readiness")
    glass_ready = d["binaries"]["scry-glassd"]["found"] and d["binaries"]["scry-vmd"]["found"]
    check(d["stages"]["glass/vm"]["status"] == "unavailable", "glass/vm readiness must stay unavailable without guest VM provisioning")
    if glass_ready:
        check("binaries installed" in d["stages"]["glass/vm"]["reason"], f"glass/vm reason {d['stages']['glass/vm']}")
    check(d["stages"]["glass/host"]["status"] == "unavailable", "glass/host ready despite skipped TCC")
    check(d["daemon"]["reachable"] is False, "doctor claims a daemon")
    check(res.result["fidelity"]["verified"] == [], "doctor verified capabilities without a session")
    text = env.scry("doctor")
    check(any(l.startswith("daemon: not running") for l in text.lines), "doctor text daemon line")
    check(env.daemon_pid() == 0 and not (env.state / "scryd.log").exists(), "doctor started scryd")
    env.js("ping")
    check(env.js("doctor").data["daemon"]["reachable"] is True, "doctor did not see the running daemon")


@test("stale_ref_recovery_then_keep_and_verify")
def t_stale_recovery_keep(env: Env) -> None:
    env.open()
    env.js("see")
    env.js("click", "@e3")
    stale = env.js("click", "@e1", expect=1)
    check(stale.error_code == "STALE_TARGET", f"expected STALE_TARGET, got {stale.error_code}")
    env.js("see")
    env.js("click", "@e1")
    out = env.work / "recovered.scry"
    env.js("keep", "recovered", "--out", str(out))
    doc = json.loads(out.read_text())
    check(all(s["expect"]["ok"] is True for s in doc["steps"]), f"refused step leaked into check: {doc['steps']}")
    ver = env.js("verify", str(out))
    check(ver.data["passed"] == 1 and ver.data["failed"] == 0, f"verify failed: {ver.data}")


@test("reload_clears_prior_history_and_failed_reload_preserves_session")
def t_reload_history_and_failure_preserve(env: Env) -> None:
    wrapper = env.work / "target_wrap.sh"
    flag = env.work / "should_fail"
    wrapper.write_text(
        f"#!/bin/sh\nif [ -f '{flag}' ]; then echo 'BOOTFAIL' >&2; exit 42; fi\nexec '{env.mock}' \"$@\"\n"
    )
    wrapper.chmod(0o755)
    env.js("open", str(wrapper), "--probe-dylib", "none", "--", "--ctl", str(env.ctl))
    env.js("see")
    denied = env.js("click", "@e8", expect=1)
    check(any(f["code"] == "DENIED_EFFECT" for f in denied.findings), "expected DENIED_EFFECT")
    rel_res = env.js("reload")
    reload_action_id = rel_res.result["action_id"]
    verdict = env.js("verdict")
    check(verdict.data.get("verdict") == "PASS", f"stale finding persisted across reload: {verdict.data}")
    why = env.js("why")
    check(
        all(e.get("action_id", 0) >= reload_action_id for e in why.data.get("events", [])) and why.findings == [],
        f"pre-reload history leaked: {why.data}",
    )
    env.js("see")
    env.js("click", "@e1")
    flag.write_text("1")
    bad = env.js("reload", "--replay", expect=1)
    check(bad.error_code in ("TARGET_EXITED", "PROBE_HANDSHAKE_FAILED"), f"unexpected reload error: {bad.error_code}")
    st = env.js("status")
    check(st.data.get("state") == "crashed", f"failed reload pruned session: {st.data}")
    check(
        os.path.realpath(st.data.get("binary", "")) == os.path.realpath(wrapper),
        f"failed reload lost binary: {st.data}",
    )
    flag.unlink()
    ok = env.js("reload", "--replay")
    check(ok.data.get("running") is True, f"retry reload failed: {ok.data}")
    check(status_value(env) == "clicked Stop #1", "retry reload did not replay preserved journal")


@test("close_overlong_socket_optional_hold_id_and_subdir_paths")
def t_close_hold_subdir(env: Env) -> None:
    overlong = str(env.root / ("s" * 130) / "scryd.sock")
    bad_close = env.js("--socket", overlong, "close", "--all", expect=1)
    check(bad_close.error_code == "IPC_CONNECT_ERROR", f"expected IPC_CONNECT_ERROR, got {bad_close.error_code}")
    env.open()
    env.js("world", "hold", "get")
    rel = env.js("world", "release", "get")
    check(rel.doc["ok"] is True, f"default hold id release failed: {rel.doc}")
    sub = env.work / "nested"
    sub.mkdir()
    env.js("see", cwd=sub)
    env.js("click", "@e1", cwd=sub)
    env.js("keep", "subflow", "--out", "subflow.scry", cwd=sub)
    check((sub / "subflow.scry").exists(), "relative --out did not resolve against caller cwd")
    ver = env.js("verify", "subflow.scry", cwd=sub)
    check(ver.data["passed"] == 1 and ver.data["failed"] == 0, f"relative verify failed: {ver.data}")


@test("clock_step_deadline_order_and_http_head_not_cached")
def t_clock_order_and_head(env: Env) -> None:
    env.open()
    env.js("clock", "freeze")
    env.js("world", "rule", "set", "--delay", "100", "--once")
    env.ctl_cmd({"op": "rpc", "name": "W1", "method": "set", "params": {"path": "service.status", "value": "first"}})
    env.wait_for(lambda: len(env.js("world", "show").data.get("pending", [])) == 1, 2.0, "W1 pending")
    env.js("world", "rule", "set", "--delay", "200", "--once")
    env.ctl_cmd({"op": "rpc", "name": "W2", "method": "set", "params": {"path": "service.status", "value": "second"}})
    env.wait_for(lambda: len(env.js("world", "show").data.get("pending", [])) == 2, 2.0, "W2 pending")
    env.js("clock", "step", "+250ms")
    env.wait_result("W1", 2.0)
    env.wait_result("W2", 2.0)
    truth = env.js("world", "show").data["ground_truth"]["service"]["status"]
    check(truth == "second", f"timers fired out of deadline order: got {truth!r}, expected 'second'")
    env.js("clock", "resume")
    env.ctl_cmd({"op": "http", "name": "G1", "method": "GET", "path": "/service/status"})
    env.wait_result("G1", 2.0)
    env.js("world", "set", "service.status=changed")
    env.ctl_cmd({"op": "http", "name": "H1", "method": "HEAD", "path": "/service/status"})
    env.wait_result("H1", 2.0)
    show = env.js("world", "show").data
    diffs = show.get("truth_vs_cache", {}).get("discrepancies", [])
    check(any(d.get("key") == "/service/status" for d in diffs), f"HEAD wrongly cleared stale diff: {diffs}")


@test("click_without_any_effect_reports_no_effect")
def t_no_effect(env: Env) -> None:
    env.open()
    env.js("see")
    quiet = env.js("click", "@e2", expect=1)
    none = [f for f in quiet.findings if f["code"] == "NO_EFFECT"]
    check(none and none[0]["target_id"] == "status" and none[0]["severity"] == "fail", f"no effect {quiet.findings}")
    check(none[0]["source_loc"] == "Controls.m:57", f"no effect source {none[0]}")
    busy = env.js("click", "@e1")
    check("NO_EFFECT" not in busy.codes(), f"effective click flagged: {busy.codes()}")
    toggled = env.js("click", "@e3")
    check("NO_EFFECT" not in toggled.codes(), f"title mutation flagged: {toggled.codes()}")
    fetch = env.js("click", "@e4")
    check("NO_EFFECT" not in fetch.codes(), f"world rpc flagged: {fetch.codes()}")


@test("identifier_and_locator_addressing_for_all_verbs")
def t_id_addressing(env: Env) -> None:
    opened = env.open()
    pid = opened.data["pid"]
    env.js("see")
    one = env.js("see", "id:status")
    check([e["ref"] for e in one.data["elements"]] == ["@e2"], f"see id: {one.data['elements']}")
    res = env.js("click", "id:stop")
    check(res.result["summary"] == "click @e1 (Stop)", f"summary {res.result['summary']}")
    clicks = [o for o in env.ops(pid) if o["op"] == "click"]
    check(len(clicks) == 1 and clicks[0]["params"]["ref"] == "@e1", f"id: not resolved to a ref: {clicks}")
    m = env.js("measure", "id:stop", "id:status")
    check(m.data["frame"]["x"] == 10 and m.data["frame2"]["x"] == 102 and m.data["gap_x"] == 12, f"measure {m.data}")
    loc = env.js("click", "role=AXButton;id=toggle;title=Toggle;ivar=toggleButton")
    check(loc.result["summary"] == "click @e3 (Toggle)", f"locator click {loc.result['summary']}")
    missing = env.js("click", "id:nope", expect=1)
    check(missing.error_code == "STALE_TARGET", f"missing id error {missing.error_code}")
    kept = env.work / "ids.scry"
    env.js("keep", "ids", "--out", str(kept))
    steps = json.loads(kept.read_text())["steps"]
    check(steps and steps[0].get("locator") == "id:stop", f"journal lost the id locator: {steps}")


@test("open_env_merge_reserved_keys_and_scry_session_default")
def t_env_session(env: Env) -> None:
    opened = env.open("--env", "SCRY_MOCK_EXTRA=hello world")
    report = env.env_report(opened.data["pid"])
    check(report["env"]["SCRY_MOCK_EXTRA"] == "hello world", f"--env not merged: {report['env']}")
    evidence = report["env"]["SCRY_PROBE_EVIDENCE_DIR"]
    check(evidence and os.path.isdir(evidence), f"evidence dir missing: {evidence}")
    check(oct(os.stat(evidence).st_mode & 0o777) == "0o700", "evidence dir is not private")
    check(Path(evidence).parent == Path(os.path.realpath(env.state / "sessions" / "default")), "evidence location")
    for key in ("HOME", "DYLD_INSERT_LIBRARIES", "SCRY_SANDBOX_MODE", "SCRY_PROBE_EVIDENCE_DIR"):
        bad = env.js("--session", "other", "open", env.mock, "--probe-dylib", "none", "--env", f"{key}=/tmp/x",
                     "--", "--ctl", str(env.ctl), expect=1)
        check(bad.error_code == "RESERVED_ENV", f"{key} override accepted: {bad.error_code}")
    check(len(env.env_reports()) == 1, "a reserved-env open spawned a target")
    saved = dict(env.env)
    try:
        env.env["SCRY_SESSION"] = "default"
        check(env.js("status").data.get("running") is True, "SCRY_SESSION=default did not reach the session")
        env.env["SCRY_SESSION"] = "elsewhere"
        st = env.js("status")
        check(st.result["session"] == "elsewhere" and st.data.get("running") is False, f"session {st.result}")
        check(env.js("--session", "default", "status").data.get("running") is True, "--session lost priority")
    finally:
        env.env.clear()
        env.env.update(saved)


@test("default_probe_dylib_resolution_fails_closed")
def t_default_dylib(env: Env) -> None:
    env.env["SCRY_PROBE_DYLIB"] = str(env.root / "absent" / "libscry_probe.dylib")
    try:
        res = env.js("open", env.mock, "--", "--ctl", str(env.ctl), expect=1)
        check(res.error_code == "PROBE_DYLIB_MISSING", f"missing env dylib accepted: {res.error_code}")
        env.env["SCRY_PROBE_DYLIB"] = "none"
        res = env.js("open", env.mock, "--", "--ctl", str(env.ctl))
        report = env.env_report(res.data["pid"])
        check(report["env"]["DYLD_INSERT_LIBRARIES"] is None, "SCRY_PROBE_DYLIB=none still injected")
    finally:
        env.env.pop("SCRY_PROBE_DYLIB", None)


@test("world_unix_reply_omits_unused_member")
def t_world_reply_shape(env: Env) -> None:
    env.open()
    env.ctl_cmd({"op": "rpc", "name": "ok", "method": "get", "params": {"path": "service.status"}})
    ok = env.wait_result("ok")["reply"]
    check("result" in ok and "error" not in ok, f"ok reply carries error: {ok}")
    env.js("world", "rule", "get", "--error", '{"code":-32001,"message":"boom"}', "--once")
    env.ctl_cmd({"op": "rpc", "name": "bad", "method": "get", "params": {"path": "service.status"}})
    bad = env.wait_result("bad")["reply"]
    check("error" in bad and "result" not in bad, f"error reply carries result: {bad}")


@test("pixel_oracles_contrast_zoom_film_and_flash")
def t_pixels(env: Env) -> None:
    opened = env.open(args=("--pixels",))
    initial = opened.data.get("initial_frame") or {}
    check(initial.get("format") == "rgba" and "/evidence/" in initial.get("path", ""), f"initial frame {initial}")
    check("LOW_CONTRAST" not in opened.codes(), f"dark ink flagged: {opened.codes()}")
    check("layer_pixels" in opened.result["fidelity"]["verified"], "decoded capture did not verify LAYER_PIXELS")
    env.ctl_cmd({"op": "set", "ref": "@e2", "ink": "#c8c8c8"})
    look = env.js("look", expect=1)
    low = [f for f in look.findings if f["code"] == "LOW_CONTRAST"]
    check(low and low[0]["target_id"] == "status" and low[0]["severity"] == "fail", f"contrast {look.findings}")
    check(low[0]["measured_value"] < 4.5, f"contrast ratio {low[0]}")
    zoom = env.js("zoom", "id:status", "--scale", "4", "--grid")
    check(zoom.data["composed_by_core"] is True and os.path.exists(zoom.data["frame"]["path"]), f"zoom {zoom.data}")
    env.ctl_cmd({"op": "set", "ref": "@e2", "ink": "#202020"})
    env.js("see")
    flash = env.js("click", "@e5", "--film", expect=1)
    frames = flash.data.get("frames", [])
    check(len(frames) == 3, f"film frames {frames}")
    hit = [f for f in flash.findings if f["code"] == "TRANSIENT_FLASH"]
    check(hit and hit[0]["target_id"] == "status", f"flash findings {flash.findings}")
    strip = env.js("film", "last")
    check(strip.data["runs"] == [1, 1, 1] and os.path.exists(strip.data["path"]), f"film {strip.data}")
    calm = env.js("click", "@e1", "--film")
    check("TRANSIENT_FLASH" not in calm.codes(), f"steady film flagged: {calm.codes()}")


def held_reply_scenario(env: Env, late: str) -> Result:
    env.open()
    env.js("see")
    env.js("world", "hold", "get", "--as", "slow")
    env.ctl_cmd({"op": "rpc", "name": "slow", "method": "get", "params": {"path": "service.status"},
                 "apply": {"ref": "@e2", "value": late}})

    def parked() -> bool:
        holds = env.js("world", "show").data.get("holds") or []
        return bool(holds) and holds[0].get("pending", 0) >= 1

    env.wait_for(parked, 5, "slow request parked on the hold")
    env.ctl_cmd({"op": "rpc", "name": "fast", "method": "get", "params": {"path": "service.status"},
                 "apply": {"ref": "@e2", "value": "Async seq=2 value=fast-2"}})
    fast = env.wait_result("fast")
    check(fast["elapsed_ms"] < 500 and fast["reply"].get("result") == "running", f"second request held: {fast}")
    env.wait_for(lambda: status_value(env) == "Async seq=2 value=fast-2", 3, "fast reply applied")
    return env.js("world", "release", "slow", expect=None)


@test("stale_async_reply_after_release_reports_state_reversal")
def t_state_reversal(env: Env) -> None:
    rel = held_reply_scenario(env, "Async seq=1 value=slow-1")
    rev = [f for f in rel.findings if f["code"] == "STATE_REVERSAL"]
    check(rel.doc["ok"] is True and rev and rev[0]["target_id"] == "status", f"release findings {rel.findings}")
    check(rev[0]["action_id"] == rel.result["action_id"] and rev[0]["severity"] == "fail", f"reversal {rev[0]}")
    check(any(d.get("field") == "value" and d.get("after") == "Async seq=1 value=slow-1" for d in rel.result["deltas"]),
          f"release did not observe the late reply: {rel.result['deltas']}")


@test("newer_async_reply_after_release_is_not_a_reversal")
def t_no_reversal(env: Env) -> None:
    rel = held_reply_scenario(env, "Async seq=3 value=slow-3")
    check("STATE_REVERSAL" not in rel.codes(), f"monotonic update flagged: {rel.findings}")
    check(any(d.get("after") == "Async seq=3 value=slow-3" for d in rel.result["deltas"]), f"{rel.result['deltas']}")


@test("sweep_reports_observed_axes_gaps_and_leaks")
def t_sweep(env: Env) -> None:
    env.open(args=("--pixels",))
    partial = env.js("sweep", "--axes", "visual,strings,leaks", "--budget", "10s", expect=1)
    check(partial.error_code == "SWEEP_INCOMPLETE", f"unchecked axis accepted: {partial.error_code}")
    check(set(partial.data["observed"]) == {"visual", "strings"}, f"observed {partial.data['observed']}")
    check(partial.data["unverified"] == ["leaks"], f"gaps {partial.data['unverified']}")
    check("UNLABELED_INK" not in partial.codes(), f"labelled ink flagged: {partial.codes()}")
    env.js("close")
    env.open(args=("--leak",))
    env.js("see")
    poll = env.js("click", "@e1")
    leaks = env.js("sweep", "--axes", "leaks", "--budget", "10s", expect=1)
    found = [f for f in leaks.findings if f["code"] == "RESOURCE_LEAK"]
    check(found and found[0]["target_id"] == "status", f"leak findings {leaks.findings}")
    check(found[0]["action_id"] == poll.result["action_id"], "leak not attributed to the last mutation")
    check(leaks.data["observed"]["leaks"]["samples"] >= 7, f"samples {leaks.data['observed']}")


@test("repro_shrinks_the_prefix_with_ddmin")
def t_repro_shrink(env: Env) -> None:
    env.open()
    env.js("see")
    env.js("click", "@e1")
    env.js("click", "@e3")
    quiet = env.js("click", "@e2", expect=1)
    fid = [f for f in quiet.findings if f["code"] == "NO_EFFECT"][0]["id"]
    rep = env.js("repro", str(fid), expect=None)
    check(rep.data["reproduced"] is True, f"repro failed: {rep.error_code} {rep.data}")
    shrink = rep.data["shrink"]
    check(shrink["initial_steps"] == 3 and shrink["minimal_steps"] == 1 and shrink["reproduced"], f"shrink {shrink}")
    minimal = rep.data["minimal_steps"]
    check(len(minimal) == 1 and minimal[0]["cmd"] == "click" and "id=status" in minimal[0]["locator"], f"{minimal}")
    plain = env.js("repro", str(fid), "--no-shrink", expect=None)
    check("shrink" not in plain.data and plain.data["reproduced"] is True, f"--no-shrink {plain.data}")


@test("glass_stage_fail_closed_and_film_validation")
def t_glass_fail_closed(env: Env) -> None:
    vm = env.open("--stage", "glass", "--host", "vm", expect=1)
    check(vm.error_code == "STAGE_UNAVAILABLE", f"vm glass error {vm.error_code}")
    check(env.env_reports() == [], f"vm glass bypassed isolation and spawned target: {env.env_reports()}")
    env.env["SCRY_ALLOW_DIRECT_GLASS_MOCK"] = "1"
    env.js("shutdown", expect=None)
    local = env.open("--stage", "glass", "--host", "local", expect=1)
    check(local.error_code == "HOST_APP_MISSING", f"local glass without Scry.app: {local.error_code}")
    check(env.env_reports() == [], f"local glass spawned a target without Scry.app: {env.env_reports()}")
    grey = env.open("--stage", "glass", "--host", "local", "--probe-dylib", str(env.runner.inject), expect=1)
    check(grey.error_code == "HOST_APP_MISSING", f"grey-box local glass without Scry.app: {grey.error_code}")
    check(env.env_reports() == [], f"grey-box local glass spawned a target: {env.env_reports()}")
    layout_film = env.js("film", "--live", expect=1)
    check(layout_film.error_code in ("FILM_UNAVAILABLE", "NO_SESSION", "SESSION_NOT_RUNNING"), f"{layout_film.doc}")
    env.js("shutdown", expect=None)
    env.use_test_build()
    opened = env.open("--stage", "glass", "--host", "local")
    fid = opened.result["fidelity"]
    check(fid["stage"] == "glass" and fid["input"] == "hid", f"glass fidelity {fid}")
    check(fid["capture"] in ("display@60", "display@120"), f"glass capture {fid}")
    bad_film = env.js("film", "999999", expect=1)
    check(bad_film.error_code != "", f"film 999999 unexpectedly succeeded: {bad_film.doc}")
    explicit_last = env.js("film", "last", expect=1)
    check(explicit_last.error_code == "NO_REPLAY", f"explicit film last should use historical lookup: {explicit_last.doc}")
    check(all(op["op"] != "film" for op in env.ops()), f"explicit film last sent live burst: {env.ops()}")
    frozen = env.js("clock", "freeze")
    ffid = frozen.result["fidelity"]
    check(ffid["time"] == "virtual", f"clock freeze time {ffid}")
    for cap in ("composited_glass", "live_backdrop", "promotion_120hz"):
        check(cap not in ffid["verified"], f"{cap} remained verified under virtual time")


def glass_host_env(env: Env, scenario: str = "ready", app: bool = True) -> MockGlassHost:
    env.use_test_build()
    env.env["SCRY_ALLOW_MOCK_GLASS_HOST"] = "1"
    if app:
        env.env["SCRY_APP_BUNDLE"] = str(env.fake_app())
    host = env.mock_host()
    if scenario != "ready":
        host.scenario(scenario)
    return host


def grey_args(env: Env) -> tuple[str, ...]:
    return ("--stage", "glass", "--host", "local", "--probe-dylib", str(env.runner.inject))


BLACK_ARGS = ("--stage", "glass", "--host", "local")


def authorize_fd(env: Env, *extra: str) -> tuple[Result, str]:
    rfd, wfd = os.pipe()
    try:
        res = env.js("host", "authorize", "--target", env.mock, *extra, "--token-out-fd", str(wfd), pass_fds=(wfd,))
    finally:
        os.close(wfd)
    chunks = []
    while True:
        chunk = os.read(rfd, 4096)
        if not chunk:
            break
        chunks.append(chunk)
    os.close(rfd)
    return res, b"".join(chunks).decode().strip()


def tree_bytes(root: Path) -> list[tuple[Path, bytes]]:
    out = []
    for path in sorted(root.rglob("*")):
        if path.is_file() and not path.is_symlink():
            try:
                out.append((path, path.read_bytes()))
            except OSError:
                pass
    return out


def stage_of(res: Result, key: str = "glass/host") -> dict:
    return res.data["stages"][key]


@test("c19_env_isolation_ignores_installed_scry_app")
def t_c19(env: Env) -> None:
    check(env.env["SCRY_APP_BUNDLE"] == "" and env.env["SCRY_DISABLE_DEFAULT_APP_DISCOVERY"] == "1", "isolation env")
    check("SCRY_GLASS_HOST_SOCKET" not in env.env and "SCRY_GLASS_AUTH_TOKEN" not in env.env, "host env leaked in")
    check(env.env["HOME"] == str(env.home) and str(env.home).startswith("/tmp/scry-h-"), "HOME not isolated")
    del env.env["SCRY_DOCTOR_NO_FRAMEWORKS"]
    res = env.js("doctor")
    svc = res.data["host_service"]
    check(svc["queried"] is True and svc["installed"] is False and svc["app_source"] == "none", f"discovery {svc}")
    check(svc["socket_path"].startswith(str(env.home) + "/Library/Application Support/Scry/"),
          f"default glass-host.sock escaped the isolated HOME: {svc['socket_path']}")
    check(svc["reachable"] is False and svc["blocker"]["code"] == "HOST_APP_MISSING", f"blocker {svc['blocker']}")
    check(res.data["tcc"]["mode"] == "app-missing", f"tcc mode {res.data['tcc']}")
    for key in ("screen_capture", "post_event", "listen_event", "accessibility"):
        check(res.data["tcc"][key] == "unverified", f"tcc {key} claimed {res.data['tcc'][key]} without Scry.app")
    for key in ("glass/host", "glass/local"):
        check(stage_of(res, key)["status"] == "unavailable" and stage_of(res, key)["code"] == "HOST_APP_MISSING",
              f"{key} {stage_of(res, key)}")
    check(res.result["fidelity"]["verified"] == [], "doctor verified capabilities")
    status = env.js("host", "status", expect=1)
    check(status.error_code == "HOST_APP_MISSING", f"host status {status.error_code}")
    start = env.js("host", "start", expect=1)
    check(start.error_code == "HOST_APP_MISSING" and start.data.get("launched") is False, f"host start {start.doc}")
    check(env.daemon_pid() == 0, "local host verbs started scryd")


@test("doctor_host_service_scenarios")
def t_doctor_host(env: Env) -> None:
    host = glass_host_env(env)
    ready = env.js("doctor")
    svc = ready.data["host_service"]
    check(svc["ready"] is True and svc["blocker"] is None and svc["recovery"] == "", f"ready host {svc}")
    check(svc["mock_host"] is True and svc["installation_checked"] and svc["installation_match"], f"trust {svc}")
    check(svc["version_compatible"] is True and svc["transport_authorized"] is True, f"version/caller {svc}")
    tcc = ready.data["tcc"]
    check(tcc["mode"] == "host-service" and tcc["owner"] == "Scry.app", f"tcc mode {tcc}")
    for key in ("screen_capture", "post_event", "listen_event", "accessibility"):
        check(tcc[key] == "granted", f"tcc {key} {tcc[key]}")
    for key in ("glass/host", "glass/local"):
        check(stage_of(ready, key)["status"] == "ready" and stage_of(ready, key)["code"] == "", f"{stage_of(ready, key)}")
    check(ready.result["fidelity"]["verified"] == [], "doctor verified capabilities without a session")
    check([r["params"].get("client_role") for r in host.ops("host.status")] == ["cli"], f"{host.ops()}")
    text = env.scry("doctor")
    check(any(line.startswith("host_service: reachable") for line in text.lines), f"doctor text {text.lines}")
    check(any(line.startswith("stage glass/host:") and "ready" in line for line in text.lines), "doctor stage line")
    cases = [
        ("tcc_missing", "TCC_PREFLIGHT_DENIED", ("accessibility", "denied")),
        ("tcc_revoked", "TCC_PREFLIGHT_DENIED", ("screen_capture", "denied")),
        ("asleep", "HOST_DISPLAY_UNAVAILABLE", None),
        ("locked", "HOST_SESSION_LOCKED", None),
        ("version", "HOST_VERSION_MISMATCH", ("accessibility", "unverified")),
        ("caller", "HOST_CALLER_UNTRUSTED", None),
        ("busy", "HOST_LEASE_BUSY", None),
    ]
    for name, code, tcc_check in cases:
        host.scenario(name)
        res = env.js("doctor")
        svc = res.data["host_service"]
        check(svc["ready"] is False and (svc["blocker"] or {}).get("code") == code, f"{name}: blocker {svc['blocker']}")
        if name == "version":
            check(res.data["tcc"]["mode"] == "host-untrusted", "version mismatch must not trust host TCC")
        check(svc["recovery"] != "", f"{name}: no recovery text")
        for key in ("glass/host", "glass/local"):
            stage = stage_of(res, key)
            check(stage["status"] == "unavailable" and stage["code"] == code and stage["recovery"], f"{name} {stage}")
        if tcc_check:
            check(res.data["tcc"][tcc_check[0]] == tcc_check[1], f"{name}: tcc {res.data['tcc']}")
        check(res.result["fidelity"]["verified"] == [], f"{name}: doctor verified capabilities")
        text = env.scry("doctor")
        check(any(code in line for line in text.lines), f"{name}: doctor text lacks {code}")
    host.scenario("ready")
    env.env["SCRY_GLASS_HOST_SOCKET"] = str(env.home / "nothing.sock")
    stopped = env.js("doctor")
    check(stopped.data["host_service"]["blocker"]["code"] == "HOST_NOT_RUNNING", f"{stopped.data['host_service']}")
    check(stopped.data["tcc"]["mode"] == "host-not-running", f"tcc {stopped.data['tcc']}")
    check(stage_of(stopped)["code"] == "HOST_NOT_RUNNING" and "scry host start" in stage_of(stopped)["recovery"], "rec")
    env.env["SCRY_APP_BUNDLE"] = ""
    missing = env.js("doctor")
    check(missing.data["host_service"]["blocker"]["code"] == "HOST_APP_MISSING", f"{missing.data['host_service']}")
    check(missing.data["tcc"]["mode"] == "app-missing", f"tcc {missing.data['tcc']}")
    env.env["SCRY_GLASS_HOST_SOCKET"] = host.sock
    unselected = env.js("doctor")
    check(unselected.data["host_service"]["blocker"]["code"] == "HOST_APP_MISSING", "unselected install was trusted")
    env.env["SCRY_APP_BUNDLE"] = str(env.fake_app("Other.app", "/bin/sh"))
    other = env.js("doctor")
    osvc = other.data["host_service"]
    check(osvc["blocker"]["code"] == "HOST_INSTALLATION_MISMATCH" and osvc["installation_match"] is False, f"{osvc}")
    check(osvc["peer_trusted"] is False and "selected installation" in osvc["trust_reason"], f"{osvc['trust_reason']}")
    check(env.daemon_pid() == 0, "doctor started scryd")


@test("host_subcommands_status_start_authorize_grants_revoke")
def t_host_verbs(env: Env) -> None:
    host = glass_host_env(env)
    status = env.js("host", "status")
    check(status.data["ready"] is True and status.data["peer"]["pid"] == os.getpid(), f"host status {status.data}")
    check(status.result["fidelity"]["verified"] == [], "host status verified capabilities")
    env.scry("host", "status")
    started = env.js("host", "start")
    check(started.data["running"] is True and started.data["launched"] is False, f"host start {started.data}")
    bare = env.scry("host", "authorize", "--target", env.mock, expect=2)
    check("--print-token" in bare.stderr and "--token-out-fd" in bare.stderr, f"authorize usage {bare.stderr}")
    check(host.ops("auth.request") == [], "authorize without a token sink reached Scry.app")
    check(env.scry("host", "authorize", expect=2).rc == 2, "authorize without --target")
    printed = env.js("host", "authorize", "--target", env.mock, "--print-token")
    token = printed.data.get("auth_token", "")
    grants = {g["grant_id"]: g for g in host.grants.values()}
    check(token and grants[printed.data["grant_id"]]["token"] == token, f"--print-token {printed.data}")
    req = host.ops("auth.request")[-1]["params"]
    check(req["kind"] == "timed" and req["target_binary"] == os.path.realpath(env.mock), f"auth.request {req}")
    check(req["attach_mode"] == "greybox" and req["sandbox_mode"] == "deny-default", f"auth.request {req}")
    piped, piped_token = authorize_fd(env, "--attach", "blackbox")
    check(piped_token and piped_token != token, "token was not written to --token-out-fd")
    check("auth_token" not in piped.data and piped_token not in piped.stdout + piped.stderr, "fd token leaked")
    check(host.ops("auth.request")[-1]["params"]["sandbox_mode"] == "none", "blackbox grant sandbox")
    text, text_token = authorize_fd(env)
    check(text_token not in env.transcript.entries[-1], "authorize receipt leaked the fd token")
    listed = env.js("host", "grants")
    rows = listed.data["grants"]
    check(len(rows) == 3 and all("token" not in g and "auth_token" not in g for g in rows), f"grants {rows}")
    check(piped_token not in listed.stdout and text_token not in listed.stdout, "grants leaked tokens")
    env.scry("host", "grants")
    check(env.scry("host", "revoke", expect=2).rc == 2, "revoke without id")
    check(env.scry("host", "revoke", "x", "--all", expect=2).rc == 2, "revoke with id and --all")
    one = env.js("host", "revoke", piped.data["grant_id"])
    check(one.data["revoked_count"] == 1 and host.grants[piped.data["grant_id"]]["state"] == "REVOKED", f"{one.data}")
    unknown = env.js("host", "revoke", "nope", expect=1)
    check(unknown.error_code == "INVALID_ARGUMENT", f"unknown grant {unknown.error_code}")
    everything = env.js("host", "revoke", "--all")
    check(everything.data["revoked_count"] == 3, f"revoke --all {everything.data}")
    check(env.daemon_pid() == 0, "host verbs started scryd")
    flag = env.scry("open", env.mock, "--auth-token", "abc", expect=2)
    check("--auth-token-fd" in flag.stderr, f"--auth-token flag {flag.stderr}")
    env.env["SCRY_GLASS_AUTH_TOKEN"] = "bad token"
    check(env.js("open", env.mock, expect=2).error_code == "CLI_USAGE", "invalid env token accepted")
    check(env.daemon_pid() == 0, "invalid token still reached scryd")
    del env.env["SCRY_GLASS_AUTH_TOKEN"]
    version = env.scry("--version")
    check(version.stdout.strip() == "scry 0.1.0", f"--version {version.stdout}")


@test("token_scrubbed_from_daemon_target_build_journal_check_and_receipts")
def t_token_scrub(env: Env) -> None:
    host = glass_host_env(env)
    _, token = authorize_fd(env)
    check(len(token) >= 32, "authorize produced no token")
    probe_env_file = env.root / "pre_daemon.env"
    real_daemon = env.env["SCRY_DAEMON_BIN"]
    probe_wrap = env.root / "scryd-env-probe.sh"
    probe_wrap.write_text(f"#!/bin/sh\nenv > '{probe_env_file}'\nexit 1\n")
    probe_wrap.chmod(0o755)
    env.env["SCRY_DAEMON_BIN"] = str(probe_wrap)
    env.env["SCRY_GLASS_AUTH_TOKEN"] = token
    env.open(*grey_args(env), expect=1)
    check(probe_env_file.exists(), "scry did not invoke daemon binary during scrub probe")
    denv = probe_env_file.read_text()
    check("SCRY_STATE_DIR=" in denv, f"daemon exec env capture missing SCRY_STATE_DIR: {denv[:200]}")
    check(token not in denv and "SCRY_GLASS_AUTH_TOKEN" not in denv, "token reached scryd's exec environment")
    env.env["SCRY_DAEMON_BIN"] = real_daemon
    opened = env.open(*grey_args(env))
    pid = opened.data["pid"]
    opens = host.ops("session.open")
    check(len(opens) == 1 and opens[0]["params"].get("auth_token") == token, "token not forwarded to Scry.app")
    check(opens[0]["params"]["attach_mode"] == "greybox", f"open params {opens[0]['params']}")
    check(host.active().grant["kind"] == "timed", "token did not select the timed grant")
    report = env.env_report(pid)["env"]
    check(report.get("SCRY_GLASS_AUTH_TOKEN") is None and report.get("SCRY_GLASS_HOST_SOCKET") is None, f"{report}")
    check(token not in json.dumps(report), "token reached the target's environment")
    env.js("see")
    env.js("click", "@e1")
    build_env = env.root / "build.env"
    reloaded = env.js("reload", "--build", f"env > {build_env}")
    new_pid = reloaded.data["pid"]
    env.extra_pids.add(new_pid)
    text = build_env.read_text()
    check("SCRY_STATE_DIR=" in text, "build env capture is empty")
    check(token not in text and "SCRY_GLASS_AUTH_TOKEN" not in text, "token reached the build command env")
    check(env.env_report(new_pid)["env"].get("SCRY_GLASS_AUTH_TOKEN") is None, "token reached the reloaded target")
    check(len(host.ops("session.open")) == 1 and len(host.ops("session.begin_reload")) == 1, f"{host.ops()}")
    out = env.root / "t.scry"
    env.js("keep", "t", "--out", str(out))
    env.js("film", "--live")
    del env.env["SCRY_GLASS_AUTH_TOKEN"]
    env.js("close")
    host.wait_idle()
    leaks = [str(p) for p, data in tree_bytes(env.state) + tree_bytes(env.work) + [(out, out.read_bytes())]
             if token.encode() in data]
    check(not leaks, f"token persisted in {leaks}")
    check(not any(token in entry for entry in env.transcript.entries), "token appeared in a receipt or stderr")
    check(token not in "\n".join(host.log), "mock host log is expected to redact tokens")


@test("glass_host_prelaunch_failures_preserve_layout_session")
def t_prelaunch(env: Env) -> None:
    host = glass_host_env(env)
    layout = env.open("--probe-dylib", str(env.runner.inject))
    pid = layout.data["pid"]
    env.js("see")
    env.js("click", "@e1")
    running = env.open(*grey_args(env), expect=1)
    check(running.error_code == "SESSION_EXISTS" and host.ops() == [], "open over a running session reached Scry.app")
    for code in ("HOST_AUTH_DENIED", "HOST_LEASE_BUSY", "HOST_SESSION_LOCKED"):
        host.open_error = (code, f"mock {code}")
        res = env.js("stage", "glass", "--host", "local", "--non-interactive", "--auth-wait-ms", "0", expect=1)
        check(res.error_code == code, f"prelaunch error {res.error_code}, expected {code}")
        last_open = host.ops("session.open")[-1]["params"]
        check(last_open.get("non_interactive") is True and last_open.get("auth_wait_ms") == 0, f"stage consent flags {last_open}")
        st = env.js("status").data
        check(st["state"] == "running" and st["pid"] == pid and st.get("stage") == "layout", f"{code}: {st}")
        check("glass_host" not in st, f"{code}: failed prelaunch attached host info {st.get('glass_host')}")
        check(pid_alive(pid) and status_value(env) == "clicked Stop #1", f"{code}: layout session state lost")
        check(len(env.env_reports()) == 1, f"{code}: a target was spawned before Scry.app approved")
    check(len(host.ops("session.open")) == 3 and host.ops("session.attach_target") == [], f"{host.ops()}")
    host.open_error = None
    host.scenario("version")
    version = env.js("stage", "glass", "--host", "local", expect=1)
    check(version.error_code == "HOST_VERSION_MISMATCH", f"version prelaunch {version.error_code}")
    check(env.js("status").data["pid"] == pid, "version mismatch replaced the layout session")
    check([r["params"].get("client_role") for r in host.ops("host.status")][-1] == "daemon", "daemon status role")


@test("glass_host_postlaunch_attach_failure_terminates_new_target")
def t_postlaunch(env: Env) -> None:
    host = glass_host_env(env)
    layout = env.open("--probe-dylib", str(env.runner.inject))
    old = layout.data["pid"]
    host.attach_error = ("HOST_TARGET_FORBIDDEN", "mock refuses this target")
    res = env.js("stage", "glass", "--host", "local", expect=1)
    check(res.error_code == "HOST_TARGET_FORBIDDEN", f"attach error {res.error_code}")
    attaches = host.ops("session.attach_target")
    check(len(attaches) == 1, f"expected one attach_target, saw {attaches}")
    spawned = int(attaches[0]["params"]["pid"])
    check(spawned != old, "attach_target named the old layout target")
    env.wait_for(lambda: not pid_alive(spawned), 5, "new target termination after attach failure")
    env.wait_for(lambda: not pid_alive(old), 5, "replaced layout target exit")
    host.wait_idle()
    check(env.js("status").data["running"] is False, "failed attach left a running session")
    host.attach_error = None
    env.js("close")
    ok = env.open(*grey_args(env))
    check(ok.data["glass_host"]["connected"] is True, f"host session after recovery {ok.data.get('glass_host')}")


@test("glass_host_greybox_session_live_film_reload_close")
def t_greybox(env: Env) -> None:
    host = glass_host_env(env)
    opened = env.open(*grey_args(env))
    pid = opened.data["pid"]
    fid = opened.result["fidelity"]
    check(fid["stage"] == "glass" and fid["host"] == "local", f"fidelity {fid}")
    check(fid["sandbox"]["enforced"] is True and fid["sandbox"]["attach_mode"] == "greybox", f"sandbox {fid}")
    gh = opened.data["glass_host"]
    check(gh["owner"] == "Scry.app" and gh["attach_mode"] == "greybox" and gh["connected"] is True, f"{gh}")
    check(gh["sandbox_enforced"] is True and gh["grant_kind"] == "once", f"{gh}")
    session = host.active()
    env_rep = env.env_report(pid)["env"]
    check(env_rep["SCRY_PROBE_SOCKET"] == session.probe_socket, f"probe socket {env_rep['SCRY_PROBE_SOCKET']}")
    check(env_rep.get("SCRY_PROBE_DISABLE_OFFSCREEN") == "1", "host sessions must disable offscreen capture")
    check(env_rep.get("SCRY_STAGE") == "glass" and env_rep.get("SCRY_HOST") == "local", f"{env_rep}")
    params = host.ops("session.open")[0]["params"]
    check(params["target_binary"] == os.path.realpath(env.mock) and params["sandbox_mode"] == "deny-default", f"{params}")
    check(params["opt_in_host_lease"] is True and params["evidence_dir"].startswith(os.path.realpath(env.state)), f"{params}")
    check("auth_token" not in params, "an untokened open sent an auth_token")
    see = env.js("see")
    check(element(see, "@e1")["title"] == "Stop", "see through Scry.app relay")
    env.js("click", "@e1")
    check(status_value(env) == "clicked Stop #1", "click through Scry.app relay")
    film = env.js("film", "--live")
    check(film.data.get("live_capture") is True and film.data.get("continuous") is True, f"film {film.data}")
    check(len(film.data["frames"]) == 3 and film.data["runs"] == [1, 1, 1], f"film frames {film.data}")
    check(len(host.ops("film")) == 1, "film --live did not reach Scry.app")
    bad = env.js("film", "--live", "--duration-ms", "20000", expect=2)
    check(bad.error_code == "CLI_USAGE", "duration bound")
    reload = env.js("reload", expect=1)
    check(reload.error_code == "HOST_AUTH_REQUIRED", f"once-grant reload {reload.error_code}")
    st = env.js("status").data
    check(st["running"] is True and st["pid"] == pid and pid_alive(pid), f"failed reload replaced the session {st}")
    check(st["glass_host"]["connected"] is True and host.active() is session, "failed reload dropped the host link")
    check(status_value(env) == "clicked Stop #1", "failed reload lost state")
    check(len(host.ops("session.open")) == 1, "reload reopened instead of using begin_reload")
    env.js("close")
    env.wait_for(lambda: not pid_alive(pid), 5, "target exit on close")
    host.wait_idle()
    check(env.js("host", "status").data["reachable"] is True, "close stopped the host service")


@test("glass_host_timed_grant_reload_reuses_connection")
def t_reload_host(env: Env) -> None:
    host = glass_host_env(env)
    _, token = authorize_fd(env)
    rfd, wfd = os.pipe()
    os.write(wfd, (token + "\n").encode())
    os.close(wfd)
    try:
        opened = env.open(*grey_args(env), "--auth-token-fd", str(rfd), pass_fds=(rfd,))
    finally:
        os.close(rfd)
    check(host.ops("session.open")[0]["params"].get("auth_token") == token, "--auth-token-fd not forwarded")
    pid = opened.data["pid"]
    session = host.active()
    old_socket = session.probe_socket
    env.js("see")
    env.js("click", "@e1")
    reloaded = env.js("reload", "--replay")
    new_pid = reloaded.data["pid"]
    env.extra_pids.add(new_pid)
    check(new_pid != pid and pid_alive(new_pid), "reload did not respawn")
    env.wait_for(lambda: not pid_alive(pid), 5, "old target exit after reload")
    check(host.active() is session and len(host.ops("session.open")) == 1, "reload opened a second host session")
    begins = host.ops("session.begin_reload")
    check(len(begins) == 1 and begins[0]["conn"] == host.ops("session.open")[0]["conn"], "begin_reload connection")
    new_socket = env.env_report(new_pid)["env"]["SCRY_PROBE_SOCKET"]
    check(new_socket == session.probe_socket and new_socket != old_socket, "reload did not use a fresh probe socket")
    check(reloaded.data["glass_host"]["reloads"] == 1, f"reload count {reloaded.data['glass_host']}")
    check(status_value(env) == "clicked Stop #1", "replay through the reloaded host session")
    film = env.js("film", "--live")
    check(film.data["live_capture"] is True, "film --live after reload")
    env.js("close")
    host.wait_idle()


@test("glass_host_blackbox_session_reports_unenforced_sandbox")
def t_blackbox(env: Env) -> None:
    host = glass_host_env(env)
    opened = env.open(*BLACK_ARGS)
    pid = opened.data["pid"]
    gh = opened.data["glass_host"]
    check(gh["attach_mode"] == "blackbox" and gh["sandbox_mode"] == "none" and gh["probe_socket"] == "", f"{gh}")
    sandbox = opened.result["fidelity"]["sandbox"]
    check(sandbox["enforced"] is False and "not enforced" in sandbox["note"], f"sandbox {sandbox}")
    env_rep = env.env_report(pid)["env"]
    check(env_rep.get("SCRY_PROBE_SOCKET") is None and env_rep.get("DYLD_INSERT_LIBRARIES") is None, f"{env_rep}")
    check(host.ops("session.open")[0]["params"]["sandbox_mode"] == "none", "blackbox sandbox mode")
    see = env.js("see")
    check(element(see, "@e1")["identifier"] == "stop", "blackbox see")
    clicked = env.js("click", "@e1", expect=1)
    check(clicked.codes() == ["NO_EFFECT"], f"blackbox click findings {clicked.codes()}")
    film = env.js("film", "--live")
    check(film.data["live_capture"] is True and len(film.data["frames"]) == 3, f"blackbox film {film.data}")
    env.js("close")
    env.wait_for(lambda: not pid_alive(pid), 5, "blackbox target exit on close")
    host.wait_idle()
    check(env.js("host", "status").data["reachable"] is True, "close stopped the host service")


@test("glass_host_termination_and_disconnect_are_not_target_crashes")
def t_host_loss(env: Env) -> None:
    host = glass_host_env(env)
    _, token = authorize_fd(env)
    env.env["SCRY_GLASS_AUTH_TOKEN"] = token
    first = env.open(*grey_args(env))
    del env.env["SCRY_GLASS_AUTH_TOKEN"]
    pid = first.data["pid"]
    env.js("see")
    revoked = env.js("host", "revoke", "--all")
    check(revoked.data["stopped_active_session"] is True, f"revoke {revoked.data}")
    host.wait_idle()
    res = env.js("see", expect=1)
    check(res.error_code == "HOST_AUTH_REVOKED", f"after revoke {res.error_code}")
    st = env.js("status").data
    check(st["glass_host"]["termination_code"] == "HOST_AUTH_REVOKED", f"status {st.get('glass_host')}")
    check("TARGET_CRASH" not in json.dumps(st), "host revocation reported as a target crash")
    env.js("close")
    env.wait_for(lambda: not pid_alive(pid), 5, "target exit after revoked session close")
    second = env.open(*grey_args(env))
    pid2 = second.data["pid"]
    env.js("see")
    host.end_session("drop")
    lost = env.js("see", expect=1)
    check(lost.error_code == "HOST_DISCONNECTED", f"after drop {lost.error_code}")
    check("TARGET_CRASH" not in lost.codes(), f"host drop reported as a crash: {lost.codes()}")
    st = env.js("status").data
    check(st["glass_host"]["termination_code"] == "HOST_DISCONNECTED" and "TARGET_CRASH" not in json.dumps(st), f"{st}")
    check((st.get("exit") or {}).get("signal_name", "") in ("SIGTERM", "SIGKILL", ""), f"target exit {st.get('exit')}")
    env.wait_for(lambda: not pid_alive(pid2), 5, "scryd stopping the target after the host link dropped")
    env.js("close")


@test("production_binaries_ignore_mock_glass_bypasses")
def t_zero_bypass(env: Env) -> None:
    for binary in (env.runner.scry, env.runner.scryd):
        data = binary.read_bytes()
        for marker in (b"SCRY_ALLOW_MOCK_GLASS_HOST", b"SCRY_ALLOW_DIRECT_GLASS_MOCK"):
            check(marker not in data, f"{binary.name} contains {marker.decode()}")
    for binary in (env.runner.scry_test, env.runner.scryd_test):
        data = binary.read_bytes()
        check(b"SCRY_ALLOW_MOCK_GLASS_HOST" in data and b"SCRY_ALLOW_DIRECT_GLASS_MOCK" in data, f"{binary} lacks gates")
    env.env["SCRY_ALLOW_MOCK_GLASS_HOST"] = "1"
    env.env["SCRY_ALLOW_DIRECT_GLASS_MOCK"] = "1"
    env.env["SCRY_APP_BUNDLE"] = str(env.fake_app())
    host = env.mock_host()
    status = env.js("host", "status", expect=1)
    check(status.error_code == "HOST_INSTALLATION_MISMATCH", f"production host status {status.error_code}")
    check(status.data.get("mock_host") is False and status.data.get("peer_trusted") is False, f"{status.data}")
    doctor = env.js("doctor")
    check(stage_of(doctor)["code"] == "HOST_INSTALLATION_MISMATCH", f"production doctor {stage_of(doctor)}")
    blocked = env.open(*BLACK_ARGS, expect=1)
    check(blocked.error_code == "HOST_INSTALLATION_MISMATCH", f"production open {blocked.error_code}")
    grey = env.open(*grey_args(env), expect=1)
    check(grey.error_code == "HOST_INSTALLATION_MISMATCH", f"production grey open {grey.error_code}")
    check(env.env_reports() == [], "production scryd spawned a target through a mock host")
    check(host.ops() == [], f"production binaries talked to an untrusted host: {host.ops()}")


@test("daemon_signature_mismatch_sends_nothing")
def t_daemon_mismatch(env: Env) -> None:
    short = tempfile.mkdtemp(prefix="scry-fd-", dir="/tmp")
    env.short_dirs.add(short)
    path = f"{short}/d.sock"
    server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    server.bind(path)
    server.listen(4)
    received: list[bytes] = []
    accepted: list[int] = []

    def serve() -> None:
        while True:
            try:
                conn, _ = server.accept()
            except OSError:
                return
            accepted.append(1)
            conn.settimeout(5)
            data = b""
            try:
                while True:
                    chunk = conn.recv(4096)
                    if not chunk:
                        break
                    data += chunk
            except OSError:
                pass
            received.append(data)
            conn.close()

    worker = threading.Thread(target=serve, daemon=True)
    worker.start()
    try:
        env.env["SCRY_SOCKET"] = path
        env.env["SCRY_GLASS_AUTH_TOKEN"] = "secret-token-0123456789"
        res = env.js("open", env.mock, *BLACK_ARGS, expect=1)
        check(res.error_code == "DAEMON_SIGNATURE_MISMATCH", f"fake daemon accepted: {res.error_code}")
        check("scry shutdown" in res.doc["error"]["message"], "mismatch error lacks recovery")
        del env.env["SCRY_GLASS_AUTH_TOKEN"]
        text = subprocess.run([str(env.scry_bin), "reload"], capture_output=True, text=True, env=env.env, cwd=env.work)
        check(text.returncode == 1 and "scryd socket is served by" in text.stderr, f"text mismatch {text.stderr}")
        env.wait_for(lambda: len(received) == 2, 5, "fake daemon connections to close")
        check(received == [b"", b""], f"scry sent bytes to an unverified scryd: {received}")
    finally:
        server.close()
        os.unlink(path)
        os.rmdir(short)
        env.short_dirs.discard(short)
        env.env.pop("SCRY_SOCKET", None)


class Runner:
    def __init__(self, build: Path, test_build: Path, verbose: bool) -> None:
        self.build = build
        self.verbose = verbose
        self.scry = build / "scry"
        self.scryd = build / "scryd"
        self.mock = build / "mock_probe"
        self.inject = build / "mock_inject.dylib"
        self.scry_test = test_build / "scry-test"
        self.scryd_test = test_build / "scryd-test"
        self.receipts_checked = 0

    def make_env(self, name: str, opts: dict) -> Env:
        if opts.get("worktree"):
            env = Env(self, name)
            repo = env.root / "repo"
            (repo / ".git").mkdir(parents=True)
            env.work = repo / "a" / "b"
            env.work.mkdir(parents=True)
            env.state = repo / ".run" / "scry"
            del env.env["SCRY_STATE_DIR"]
            return env
        if not opts.get("deep"):
            return Env(self, name)
        base = Path(tempfile.mkdtemp(prefix="scry-cli-deep-"))
        deep = base / ("d" * 40) / ("e" * 40) / ("p" * 40) / "state"
        env = Env(self, name, deep)
        env.deep_base = base
        return env

    def run_one(self, name: str, fn: Callable[[Env], None], opts: dict) -> tuple[bool, float, str]:
        start = time.monotonic()
        env = self.make_env(name, opts)
        error = ""
        try:
            fn(env)
        except Exception:
            error = traceback.format_exc()
        diag = env.diagnostics() if error or self.verbose else ""
        try:
            problems = env.cleanup()
        except Exception:
            problems = [traceback.format_exc()]
        base = getattr(env, "deep_base", None)
        if base:
            shutil.rmtree(base, ignore_errors=True)
        if problems:
            error += "\ncleanup problems:\n" + "\n".join(f"  - {p}" for p in problems)
            if not diag:
                diag = env.diagnostics()
        return not error, time.monotonic() - start, (error + "\n" + diag) if error else diag


def main() -> int:
    parser = argparse.ArgumentParser(description="scry Tier 1 CLI/daemon/world end-to-end tests")
    parser.add_argument("--build", default=str(Path(__file__).resolve().parents[2] / "build"))
    parser.add_argument("--test-build", default=str(Path(__file__).resolve().parent / "build"))
    parser.add_argument("--verbose", action="store_true")
    parser.add_argument("--list", action="store_true")
    parser.add_argument("filters", nargs="*")
    args = parser.parse_args()
    if args.list:
        for name, _, _ in TESTS:
            print(name)
        return 0
    runner = Runner(Path(args.build).resolve(), Path(args.test_build).resolve(), args.verbose)
    missing = [p for p in (runner.scry, runner.scryd, runner.mock, runner.inject, runner.scry_test, runner.scryd_test)
               if not p.exists()]
    if missing:
        print(f"tests/cli: missing build artifacts: {', '.join(map(str, missing))}", file=sys.stderr)
        return 1
    selected = [t for t in TESTS if not args.filters or any(f in t[0] for f in args.filters)]
    if not selected:
        print(f"tests/cli: no tests match {args.filters}", file=sys.stderr)
        return 1
    failures = []
    start = time.monotonic()
    for name, fn, opts in selected:
        ok, elapsed, detail = runner.run_one(name, fn, opts)
        if args.verbose:
            print(f"{'PASS' if ok else 'FAIL'} {name} ({elapsed:.2f}s)")
            if detail:
                print("\n".join(f"    {line}" for line in detail.splitlines()))
        if not ok:
            failures.append((name, detail))
    total = time.monotonic() - start
    for name, detail in failures:
        if not args.verbose:
            print(f"FAIL {name}\n{detail}", file=sys.stderr)
    passed = len(selected) - len(failures)
    print(
        f"tests/cli: {passed} passed, {len(failures)} failed, {len(selected)} total, "
        f"{runner.receipts_checked} receipts checked in {total:.1f}s"
    )
    if failures:
        print("failed: " + ", ".join(name for name, _ in failures), file=sys.stderr)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
