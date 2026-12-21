#!/usr/bin/env python3
import argparse
import contextlib
import json
import os
from pathlib import Path
import queue
import shutil
import socket
import stat
import subprocess
import sys
import tempfile
import threading
import time
import traceback


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
GLASSD = ROOT / "src/glass/build/scry-glassd"
GLASSD_TEST = HERE / "build/scry-glassd-test"
VMD = ROOT / "src/vm/build/scry-vmd"
VERBOSE = False
CHECKS = 0
UNVERIFIED = []
GIB = 1024 * 1024 * 1024
REPLY_KEYS = {"v", "type", "id", "action_id", "ok", "error", "data"}
ERROR_REPLY_KEYS = {"v", "type", "id", "action_id", "ok", "error"}


def check(condition, *details):
    global CHECKS
    CHECKS += 1
    if not condition:
        raise AssertionError(details)


def detail(*args):
    if VERBOSE:
        print(*args, flush=True)


def unverified(text):
    UNVERIFIED.append(text)
    detail("UNVERIFIED:", text)


def hv_vmm_present():
    try:
        out = subprocess.run(["/usr/sbin/sysctl", "-n", "kern.hv_vmm_present"], capture_output=True, text=True, timeout=5)
    except (OSError, subprocess.TimeoutExpired):
        return None
    value = out.stdout.strip()
    return value == "1" if out.returncode == 0 and value in ("0", "1") else None


def base_env():
    env = dict(os.environ)
    env.pop("SCRY_GLASS_ALLOW_TEST_LOCK", None)
    env.pop("SCRY_GLASS_SOCKET", None)
    env.pop("SCRY_VM_SOCKET", None)
    return env


def last_json_line(text):
    for line in reversed(text.strip().splitlines()):
        try:
            return json.loads(line)
        except ValueError:
            continue
    return None


def wait_path(path, proc, log, timeout=12.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if os.path.exists(path):
            return
        if proc is not None and proc.poll() is not None:
            break
        time.sleep(0.01)
    check(False, "path never appeared", str(path), proc.poll() if proc else None, read_log(log))


def read_log(log):
    try:
        return Path(log).read_text(errors="replace")[-4000:]
    except OSError:
        return ""


class Daemon:
    def __init__(self, stack, args, env, log):
        self.log = log
        self.handle = open(log, "wb")
        stack.callback(self.handle.close)
        self.proc = subprocess.Popen([str(a) for a in args], stdin=subprocess.DEVNULL, stdout=self.handle, stderr=self.handle, env=env)
        stack.callback(self.stop)

    def stop(self):
        if self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait(timeout=10)

    def wait_exit(self, timeout=10.0):
        try:
            return self.proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            check(False, "daemon did not exit", read_log(self.log))


class Conn:
    def __init__(self, path, timeout=10.0):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(timeout)
        self.sock.connect(str(path))
        self.buf = b""
        self.asyncs = []
        self.next_id = 100

    def close(self):
        self.sock.close()

    def send_raw(self, text):
        self.sock.sendall(text.encode() + b"\n")

    def frame(self):
        while b"\n" not in self.buf:
            chunk = self.sock.recv(1 << 20)
            check(chunk, "unexpected EOF from daemon", self.buf[:256])
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        obj = json.loads(line)
        check(isinstance(obj, dict) and obj.get("v") == 1, "frame is not a v1 object", obj)
        return obj

    def until_reply(self, rid):
        while True:
            obj = self.frame()
            if "ok" in obj and obj.get("id") == rid and obj.get("type", "reply") == "reply":
                return obj
            self.asyncs.append(obj)

    def request(self, op, params=None, action_id=0, rid=None):
        if rid is None:
            self.next_id += 1
            rid = self.next_id
        req = {"v": 1, "id": rid, "op": op, "action_id": action_id}
        if params is not None:
            req["params"] = params
        self.send_raw(json.dumps(req))
        reply = self.until_reply(rid)
        detail("  ", op, "->", json.dumps(reply)[:240])
        return reply

    def wait_async(self, predicate, timeout=5.0):
        for obj in self.asyncs:
            if predicate(obj):
                return obj
        deadline = time.monotonic() + timeout
        self.sock.settimeout(timeout)
        while time.monotonic() < deadline:
            obj = self.frame()
            self.asyncs.append(obj)
            if predicate(obj):
                return obj
        check(False, "async frame never arrived", self.asyncs[-8:])


def glass_ok(reply, rid=None):
    check(set(reply) == REPLY_KEYS, "ok reply keys", sorted(reply))
    check(reply["type"] == "reply" and reply["ok"] is True and reply["error"] is None, "reply not ok", reply)
    check(isinstance(reply["data"], dict), "data must be object", reply)
    if rid is not None:
        check(reply["id"] == rid, "id echo", reply)
    return reply["data"]


def glass_err(reply, *codes):
    check(set(reply) == ERROR_REPLY_KEYS, "error reply keys", sorted(reply))
    check(reply["type"] == "reply" and reply["ok"] is False, "expected error reply", reply)
    check(set(reply["error"]) == {"code", "message"}, "error object", reply)
    check(reply["error"]["code"] in codes, "unexpected error code", codes, reply)
    return reply["error"]


class MockProbe:
    def __init__(self, path):
        self.path = str(path)
        self.requests = []
        self.outbox = queue.Queue()
        self.errors = []
        self.stop = threading.Event()
        self.connected = threading.Event()
        self.closed = threading.Event()
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()

    def push(self, obj):
        self.outbox.put(json.dumps(obj))

    def respond(self, sock, req):
        rid = req.get("id")
        if req.get("op") == "clock":
            sock.sendall(json.dumps({"v": 1, "type": "event", "kind": "ca_commit", "action_id": 0, "seq": 7, "detail": "mock commit"}).encode() + b"\n")
            sock.sendall(json.dumps({"v": 1, "type": "finding", "code_name": "NO_EFFECT", "code": 1, "severity": 1, "summary": "mock finding"}).encode() + b"\n")
            sock.sendall(json.dumps({"v": 1, "id": rid, "ok": True, "result": {"generation": 2, "clock": "virtual"}}).encode() + b"\n")
        else:
            sock.sendall(json.dumps({"v": 1, "id": rid, "ok": True, "result": {}}).encode() + b"\n")

    def run(self):
        sock = None
        try:
            deadline = time.monotonic() + 10
            while not os.path.exists(self.path):
                if time.monotonic() > deadline or self.stop.is_set():
                    self.errors.append("probe socket never appeared")
                    return
                time.sleep(0.005)
            sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            sock.connect(self.path)
            sock.settimeout(0.02)
            hello = {"v": 1, "type": "hello", "protocol": "scry-probe", "pid": os.getpid(), "capabilities": 4095, "stages": ["layout"], "offscreen": False}
            sock.sendall(json.dumps(hello).encode() + b"\n")
            self.connected.set()
            buf = b""
            while not self.stop.is_set():
                while not self.outbox.empty():
                    sock.sendall(self.outbox.get().encode() + b"\n")
                try:
                    chunk = sock.recv(65536)
                except socket.timeout:
                    continue
                if not chunk:
                    break
                buf += chunk
                while b"\n" in buf:
                    line, buf = buf.split(b"\n", 1)
                    req = json.loads(line)
                    self.requests.append(req)
                    self.respond(sock, req)
        except Exception as exc:
            self.errors.append(repr(exc))
        finally:
            if sock is not None:
                sock.close()
            self.closed.set()


def run_glass(args, env, timeout=20, binary=None):
    exe = binary if binary is not None else GLASSD
    out = subprocess.run([str(exe)] + args, capture_output=True, text=True, env=env, timeout=timeout, stdin=subprocess.DEVNULL)
    return out.returncode, out.stdout, out.stderr


def test_glass_refusals(tmp):
    hv = hv_vmm_present()
    sock = tmp / "guest.sock"
    if hv is False:
        rc, out, err = run_glass(["--mode", "vm-guest", "--socket", str(sock), "--json"], base_env())
        check(rc == 3, "vm-guest on bare metal must exit 3", rc, out, err)
        e = last_json_line(err)
        check(e and e.get("type") == "error" and e.get("ok") is False, "startup error JSON", err)
        check(e["error"]["code"] == "HOST_LEASE_REQUIRED", "vm-guest refusal code", e)
        check("hv_vmm_present" in e["error"]["message"], "refusal names hv_vmm_present", e)
        check(not sock.exists(), "refused daemon must not bind a socket")
    else:
        unverified("vm-guest bare-metal refusal not exercised: kern.hv_vmm_present=%s" % hv)
    rc, out, err = run_glass(["--mode", "host-lease", "--opt-in-host-lease", "--socket", str(sock), "--json"], base_env())
    check(rc == 3, "production scry-glassd must refuse standalone host-lease serving", rc, out, err)
    e = last_json_line(err)
    check(e and e["error"]["code"] == "HOST_LEASE_REQUIRED" and "Scry.app" in e["error"]["message"], e)
    check(not sock.exists(), "production refusal must not bind a socket")
    rc, out, err = run_glass(["--mode", "host-lease", "--socket", str(sock), "--json"], base_env(), binary=GLASSD_TEST)
    check(rc == 3, "host-lease without opt-in must exit 3", rc, err)
    e = last_json_line(err)
    check(e and e["error"]["code"] == "HOST_LEASE_REQUIRED" and "--opt-in-host-lease" in e["error"]["message"], e)
    rc, out, err = run_glass(["--mode", "host-lease", "--opt-in-host-lease", "--socket", str(sock), "--lease-lock", str(tmp / "x.lock"), "--json"], base_env(), binary=GLASSD_TEST)
    check(rc == 2, "--lease-lock without test env must exit 2", rc, err)
    e = last_json_line(err)
    check(e and e["error"]["code"] == "INVALID_ARGUMENT" and "SCRY_GLASS_ALLOW_TEST_LOCK" in e["error"]["message"], e)
    check(not (tmp / "x.lock").exists(), "lockfile must not be created without test env")
    rc, out, err = run_glass(["--mode", "host-lease", "--opt-in-host-lease"], base_env())
    check(rc == 2 and "usage" in err, "missing transport must print usage", rc, err)
    rc, out, err = run_glass(["--mode", "sideways", "--socket", str(sock)], base_env())
    check(rc == 2, "invalid mode must exit 2", rc)
    check(not sock.exists())


def test_glass_host_lease(tmp, stack):
    sock = tmp / "g.sock"
    probe_sock = tmp / "p.sock"
    lock = tmp / "lease.lock"
    evidence = tmp / "evidence"
    env = base_env()
    env["SCRY_GLASS_ALLOW_TEST_LOCK"] = "1"
    env["SCRY_GLASS_EVIDENCE_DIR"] = str(evidence)
    owner = "scry-ipc-test"
    args = [GLASSD_TEST, "--mode", "host-lease", "--opt-in-host-lease", "--socket", sock, "--lease-lock", lock, "--lease-owner", owner,
            "--lease-ttl-ms", "600000", "--probe-socket", probe_sock, "--json"]
    mock = MockProbe(probe_sock)
    stack.callback(mock.stop.set)
    daemon = Daemon(stack, args, env, tmp / "glassd.log")
    check(mock.connected.wait(10), "mock probe never connected", mock.errors, read_log(daemon.log))
    wait_path(sock, daemon.proc, daemon.log)
    st = os.lstat(sock)
    check(stat.S_ISSOCK(st.st_mode) and stat.S_IMODE(st.st_mode) == 0o600, "control socket must be 0600", oct(st.st_mode))
    conn = Conn(sock)
    stack.callback(conn.close)
    hello = conn.frame()
    check(hello["type"] == "hello" and hello["protocol"] == "scry-probe", hello)
    check(hello["mode"] == "host-lease" and hello["attach_mode"] == "greybox", "probe hello must make the daemon grey-box", hello)
    check(hello["glass_pid"] == daemon.proc.pid and hello["pid"] == os.getpid(), hello)
    check(hello["fidelity"]["stage"] == "glass" and hello["fidelity"]["host"] == "local" and hello["fidelity"]["input"] == "hid", hello)
    check(hello["lease"]["lock_path"] == str(lock) and hello["lease"]["owner"] == owner, hello["lease"])
    data = glass_ok(conn.request("ping", rid=1), 1)
    check(data["status"] == "pong" and data["glass_pid"] == daemon.proc.pid and data["mode"] == "host-lease", data)
    check(data["attach_mode"] == "greybox" and data["pid"] == os.getpid(), data)
    doctor = glass_ok(conn.request("doctor", rid=2), 2)
    tcc = doctor["tcc"]
    detail("  observed tcc:", tcc)
    check(doctor["type"] == "doctor" and doctor["tool"] == "scry-glassd" and doctor["mode"] == "host-lease", doctor)
    check(doctor["probe"]["connected"] is True and doctor["probe"]["peer_pid"] == os.getpid(), doctor["probe"])
    check(doctor["ok"] == (doctor["missing_tcc_mask"] == 0), "doctor ok must equal TCC completeness in host-lease", doctor["ok"], doctor["missing_tcc_mask"])
    check(doctor["fidelity"]["verified_mask"] & 12 == 0, "ca_commits/schedule must stay unverified before probe evidence", doctor["fidelity"])
    check(doctor["fidelity"]["verified_mask"] | doctor["fidelity"]["unverified_mask"] == 4095, doctor["fidelity"])
    if not tcc["screen_recording"]:
        check(not set(doctor["fidelity"]["verified"]) & {"layer_pixels", "composited_glass", "live_backdrop", "promotion_120hz"}, doctor["fidelity"])
    lease = glass_ok(conn.request("lease.status", rid=3), 3)
    check(lease["applicable"] is True and lease["opt_in"] is True and lease["owner"] == owner and lease["lock_path"] == str(lock), lease)
    if not tcc["listen_event"]:
        check(lease["state"] == "paused-human-input" and lease["pause_reason"] == "tap-disabled", "no tap must pause the lease", lease)
        check(lease["tap_active"] is False and lease["tap_running"] is False and "tap_error" in lease, lease)
    else:
        check(lease["state"] in ("active", "paused-human-input"), lease)
    lst = os.lstat(lock)
    check(stat.S_ISREG(lst.st_mode) and stat.S_IMODE(lst.st_mode) == 0o600, "lockfile must be private regular file", oct(lst.st_mode))
    body = lock.read_text()
    check("owner=%s\n" % owner in body and "pid=%d\n" % daemon.proc.pid in body, "lockfile records owner and pid", body)
    rc, out, err = run_glass(["--mode", "host-lease", "--opt-in-host-lease", "--socket", str(tmp / "g2.sock"), "--lease-lock", str(lock), "--json"], env, binary=GLASSD_TEST)
    check(rc == 3, "second daemon on the same lockfile must exit 3", rc, err)
    e = last_json_line(err)
    check(e and e["error"]["code"] == "HOST_LEASE_BUSY", "contention code", err)
    check(not (tmp / "g2.sock").exists(), "busy daemon must not bind")
    check(daemon.proc.poll() is None, "first daemon must survive contention")
    if not tcc["listen_event"]:
        err_obj = glass_err(conn.request("lease.resume", rid=4), "HOST_LEASE_PAUSED_HUMAN_INPUT")
        check("not active" in err_obj["message"], err_obj)
    if not (tcc["post_event"] and tcc["listen_event"]):
        for rid, op in ((5, "click"), (6, "type"), (7, "press")):
            err_obj = glass_err(conn.request(op, {"x": 1, "y": 1, "text": "a", "key": "a"}, action_id=40 + rid, rid=rid), "TCC_PREFLIGHT_DENIED")
            check(err_obj["message"].startswith("TCC_PREFLIGHT_DENIED: missing"), err_obj)
    else:
        glass_ok(conn.request("lease.release", rid=5), 5)
        glass_err(conn.request("click", {"x": 1, "y": 1}, rid=6), "HOST_LEASE_REQUIRED", "HOST_LEASE_PAUSED_HUMAN_INPUT")
        unverified("TCC granted: actuation fail-closed path checked via released lease, not via TCC denial")
    if not tcc["screen_recording"]:
        glass_err(conn.request("look", rid=8), "TCC_PREFLIGHT_DENIED")
        glass_err(conn.request("film", {"frames": 2}, rid=9), "TCC_PREFLIGHT_DENIED")
    reply = conn.request("clock", {"action": "fire_next_timer"}, action_id=55, rid=10)
    data = glass_ok(reply, 10)
    check(reply["action_id"] == 55 and data["generation"] == 2 and data["clock"] == "virtual", reply)
    check(data["probe"]["connected"] and data["probe"]["ca_commits_observed"] and data["probe"]["schedule_observed"], data["probe"])
    fwd = [r for r in mock.requests if r.get("op") == "clock"]
    check(len(fwd) == 1, "probe must receive exactly one clock request", mock.requests)
    check(fwd[0]["v"] == 1 and fwd[0]["action_id"] == 55, fwd[0])
    check(fwd[0]["params"]["action"] == "fire-next-timer" and fwd[0]["params"]["op"] == "fire-next-timer", "clock dialect translation", fwd[0])
    ev = conn.wait_async(lambda f: f.get("type") == "event" and f["event"].get("probe_kind") == "ca_commit")
    check(ev["action_id"] == 55 and ev["event"]["kind"] == "ca.commit" and ev["event"]["seq"] == 7, "normalized ca.commit", ev)
    fi = conn.wait_async(lambda f: f.get("type") == "finding")
    check(fi["action_id"] == 55 and fi["finding"]["severity"] == "warn" and fi["finding"]["code"] == "NO_EFFECT" and fi["finding"]["code_value"] == 1, fi)
    mock.push({"v": 1, "type": "event", "kind": "layout.pass", "seq": 8, "action_id": 0})
    mock.push({"v": 1, "type": "observation", "key": "backdrop.luma", "value": 0.5})
    lay = conn.wait_async(lambda f: f.get("type") == "event" and f["event"].get("kind") == "layout.pass")
    check(lay["action_id"] == 55 and lay["generation"] == 2, "unsolicited event attributed to the active action", lay)
    obs = conn.wait_async(lambda f: f.get("type") == "observation")
    check(obs["key"] == "backdrop.luma" and obs["value"] == 0.5 and obs["action_id"] == 55, obs)
    doctor = glass_ok(conn.request("doctor", rid=11), 11)
    check(doctor["fidelity"]["verified_mask"] & 12 == 12, "grey-box probe evidence must verify ca_commits and schedule", doctor["fidelity"])
    check({"ca_commits", "schedule"} <= set(doctor["fidelity"]["verified"]), doctor["fidelity"])
    check(not any(g.startswith("black-box:") for g in doctor["unverified_gaps"]), "grey-box daemon must drop the black-box probe gap", doctor["unverified_gaps"])
    conn.send_raw(json.dumps({"v": 2, "id": 12, "op": "ping"}))
    e = glass_err(conn.until_reply(12), "INVALID_REQUEST")
    check("v=1" in e["message"], e)
    conn.send_raw("this is not json")
    glass_err(conn.until_reply(-1), "INVALID_REQUEST")
    conn.send_raw(json.dumps({"v": 1, "id": 13, "op": "see", "params": [1]}))
    glass_err(conn.until_reply(13), "INVALID_REQUEST")
    glass_err(conn.request("frobnicate", rid=14), "UNSUPPORTED_OPERATION")
    data = glass_ok(conn.request("quit", rid=15), 15)
    check(data["status"] == "bye", data)
    check(daemon.wait_exit() == 0, "daemon must exit 0 on quit", read_log(daemon.log))
    check(not sock.exists(), "control socket must be removed on quit")
    check(not probe_sock.exists(), "probe socket must be removed on quit")
    check(lock.exists() and stat.S_ISREG(os.lstat(lock).st_mode), "lockfile must persist after quit")
    check(lock.stat().st_size == 0, "released lockfile is truncated")
    check(mock.closed.wait(5), "mock probe must observe EOF after quit")
    check(not mock.errors, mock.errors)


def vm_ok(reply, rid):
    check(reply.get("protocol") == "scry-vm" and reply.get("v") == 1 and reply.get("id") == rid, reply)
    check(reply.get("ok") is True and isinstance(reply.get("data"), dict), "vm reply not ok", reply)
    return reply["data"]


def vm_err(reply, rid, *codes):
    check(reply.get("protocol") == "scry-vm" and reply.get("v") == 1 and reply.get("id") == rid, reply)
    check(reply.get("ok") is False and reply["error"]["code"] in codes, "unexpected vm error", codes, reply)
    return reply["error"]


def test_vmd(tmp, stack):
    state = tmp / "vmstate"
    golden = tmp / "no-golden"
    sock = tmp / "v.sock"
    daemon = Daemon(stack, [VMD, "--socket", sock, "--state-dir", state, "--golden-dir", golden], base_env(), tmp / "vmd.log")
    wait_path(sock, daemon.proc, daemon.log)
    conn = Conn(sock)
    stack.callback(conn.close)
    data = vm_ok(conn.request("ping", rid=1), 1)
    check(data["protocol"] == "scry-vm" and data["version"] == 1 and data["pid"] == daemon.proc.pid, data)
    check(data["active_vms"] == 0 and data["occupied_slots"] == 0 and data["max_concurrent_macos"] == 2, data)
    doc = vm_ok(conn.request("doctor", rid=2), 2)
    host = doc["host"]
    detail("  vm host:", {k: host[k] for k in ("vz_supported", "entitlement_virtualization", "apfs_clone_supported")})
    check(doc["state_dir"] == str(state) and doc["golden"]["dir"] == str(golden) and doc["golden"]["dir_exists"] is False, doc)
    check(doc["slots"]["max_concurrent_macos"] == 2 and doc["slots"]["occupied"] == 0, doc["slots"])
    check(doc["ready_cold_boot"] is False and doc["ready_warm_restore"] is False, "absent golden image must not report ready", doc)
    check(any("golden macOS VM image" in g for g in doc["unverified_gaps"]), doc["unverified_gaps"])
    check(any("does not boot a live macOS guest" in g for g in doc["unverified_gaps"]), doc["unverified_gaps"])
    listing = vm_ok(conn.request("vm.list", rid=3), 3)
    check(listing["vms"] == [] and listing["active_local"] == 0 and listing["occupied_slots"] == 0, listing)
    if not host["vz_supported"]:
        gate = "VM_UNSUPPORTED"
    elif not host["entitlement_virtualization"]:
        gate = "VM_ENTITLEMENT_MISSING"
    else:
        gate = None
    if gate:
        unverified("vm.start config validation not reachable: host gate %s fires first" % gate)
    valid = {"session_id": "t1", "cpu_count": 2, "memory_bytes": 4 * GIB, "golden_dir": str(golden), "prefer_warm_restore": False}
    cases = [
        (4, dict(valid, session_id="../evil"), "VM_CONFIG_INVALID", "invalid session_id"),
        (5, dict(valid, session_id=".hidden"), "VM_CONFIG_INVALID", "invalid session_id"),
        (6, dict(valid, memory_bytes=4 * GIB + 1), "VM_CONFIG_INVALID", "1 MiB"),
        (7, dict(valid, cpu_count=1), "VM_CONFIG_INVALID", "cpu_count"),
        (8, dict(valid, vsock_port=0), "VM_CONFIG_INVALID", "vsock_port"),
        (9, dict(valid, display_ppi=10), "VM_CONFIG_INVALID", "display_ppi"),
        (10, valid, "VM_IMAGE_MISSING", "does not exist"),
    ]
    check(not golden.exists(), "golden dir must be absent so vm.start cannot boot")
    for rid, params, code, needle in cases:
        e = vm_err(conn.request("vm.start", params, rid=rid), rid, gate or code)
        if not gate:
            check(needle in e["message"], "vm.start message", needle, e)
    data = vm_ok(conn.request("ping", rid=11), 11)
    check(data["occupied_slots"] == 0 and data["active_vms"] == 0, "failed vm.start must release its slot", data)
    listing = vm_ok(conn.request("vm.list", rid=12), 12)
    check(listing["vms"] == [], listing)
    check(not (state / "sessions").exists() or not any((state / "sessions").iterdir()), "failed vm.start must not leave session storage")
    vm_err(conn.request("vm.status", {"session_id": "nope"}, rid=13), 13, "VM_NOT_FOUND")
    vm_err(conn.request("vm.status", {"session_id": "../x"}, rid=14), 14, "VM_CONFIG_INVALID")
    vm_err(conn.request("vm.stop", {"session_id": "nope"}, rid=15), 15, "VM_NOT_FOUND", "VM_CONFIG_INVALID")
    conn.send_raw(json.dumps({"v": 2, "id": 16, "op": "ping"}))
    e = vm_err(conn.until_reply(16), 16, "VM_CONFIG_INVALID")
    check("v=1" in e["message"], e)
    conn.send_raw("not json")
    vm_err(conn.until_reply(0), 0, "VM_CONFIG_INVALID")
    conn.send_raw(json.dumps({"v": 1, "id": 17}))
    vm_err(conn.until_reply(17), 17, "VM_CONFIG_INVALID")
    vm_err(conn.request("frobnicate", rid=18), 18, "VM_UNSUPPORTED")
    data = vm_ok(conn.request("quit", rid=19), 19)
    check(data["stopping"] is True, data)
    check(daemon.wait_exit() == 0, "scry-vmd must exit 0 on quit", read_log(daemon.log))
    check(not sock.exists(), "scry-vmd must remove its socket")


def run_doctor(cmd, env):
    out = subprocess.run([str(c) for c in cmd], capture_output=True, text=True, env=env, timeout=60, stdin=subprocess.DEVNULL)
    try:
        doc = json.loads(out.stdout)
    except ValueError:
        doc = None
    return out.returncode, doc, out.stdout, out.stderr


def yn(value):
    return "granted" if value else "denied"


def host_check():
    env = base_env()
    failures = []
    glass_rc, glass, glass_out, glass_err_text = run_doctor([GLASSD, "--doctor", "--json", "--mode", "host-lease"], env)
    vm_rc, vm, vm_out, vm_err_text = run_doctor([VMD, "--doctor", "--json"], env)
    if not isinstance(glass, dict) or glass.get("type") != "doctor" or glass_rc not in (0, 1):
        failures.append("scry-glassd --doctor --json exit=%s produced invalid doctor JSON: %s %s" % (glass_rc, glass_out[:400], glass_err_text[:400]))
    elif glass.get("ok") is not (glass_rc == 0):
        failures.append("scry-glassd doctor ok=%s disagrees with exit=%d" % (glass.get("ok"), glass_rc))
    if not isinstance(vm, dict) or vm.get("protocol") != "scry-vm" or vm_rc != 0 or not isinstance(vm.get("host"), dict):
        failures.append("scry-vmd --doctor --json exit=%s produced invalid doctor JSON: %s %s" % (vm_rc, vm_out[:400], vm_err_text[:400]))
    if failures:
        for f in failures:
            print("host-check: PROBE FAILURE:", f, file=sys.stderr)
        return 2
    t = glass["tcc"]
    disp = glass.get("display", {})
    fid = glass["fidelity"]
    print("host-check: scry-glassd --doctor --json --mode host-lease exit=%d ok=%s" % (glass_rc, str(glass["ok"]).lower()))
    print("  tcc: accessibility=%s post_event=%s screen_recording=%s listen_event=%s (probed=%s)" % (
        yn(t["accessibility"]), yn(t["post_event"]), yn(t["screen_recording"]), yn(t["listen_event"]), str(t["probed"]).lower()))
    print("  missing_tcc_mask=%d %s" % (glass["missing_tcc_mask"], glass["missing_tcc"] or "none"))
    print("  vm guest: hv_vmm_present=%s guest_context_valid=%s" % (str(glass["hv_vmm_present"]).lower(), str(glass["guest_context_valid"]).lower()))
    print("  display: nominal_hz=%s refresh_hz=%s backing_scale=%s asleep=%s" % (
        glass["nominal_hz"], disp.get("refresh_hz"), glass["backing_scale"], str(disp.get("asleep")).lower()))
    print("  advertised=%s verified=%s" % (json.dumps(glass["advertised"]), json.dumps(fid["verified"])))
    host = vm["host"]
    gold = vm["golden"]
    slots = vm["slots"]
    golden_complete = bool(gold["has_disk"] and gold["has_aux"] and gold["has_hardware_model"])
    print("host-check: scry-vmd --doctor --json exit=%d state_dir=%s" % (vm_rc, vm.get("state_dir")))
    print("  virtualization: vz_supported=%s entitlement=%s (checked=%s) apfs_clone=%s" % (
        str(host["vz_supported"]).lower(), str(host["entitlement_virtualization"]).lower(),
        str(host["entitlement_checked"]).lower(), str(host["apfs_clone_supported"]).lower()))
    print("  host: cpus=[%s..%s] memory_bytes=[%s..%s] macos_build=%s" % (
        host["min_cpus"], host["max_cpus"], host["min_memory_bytes"], host["max_memory_bytes"], host["macos_build"]))
    print("  golden: dir=%s exists=%s complete=%s hardware_model_supported=%s warm_compatible=%s" % (
        gold["dir"], str(gold["dir_exists"]).lower(), str(golden_complete).lower(),
        str(gold["hardware_model_supported"]).lower(), str(gold["warm_compatible"]).lower()))
    print("  slots: occupied=%s/%s available=%s" % (slots["occupied"], slots["max_concurrent_macos"], slots["available"]))
    print("  ready_cold_boot=%s ready_warm_restore=%s" % (str(vm["ready_cold_boot"]).lower(), str(vm["ready_warm_restore"]).lower()))
    print("unverified gaps:")
    for g in glass["unverified_gaps"]:
        print("  - glass: %s" % g)
    for g in vm["unverified_gaps"]:
        print("  - vm: %s" % g)
    print("  - host-check: doctor preflights only; no HID event was posted, no frame captured, no VM booted")
    glass_ready = glass["ok"] is True
    vm_ready = vm["ready_cold_boot"] is True
    reasons = []
    if not glass_ready:
        reasons.append("glass host-lease preflight incomplete (missing_tcc_mask=%d)" % glass["missing_tcc_mask"])
    if not vm_ready:
        reasons.append("vm cold boot not ready" + ("" if golden_complete else " (golden image absent or incomplete)"))
    if reasons:
        print("host-check verdict: NOT READY: " + "; ".join(reasons))
        return 1
    print("host-check verdict: PREFLIGHT READY (capabilities remain unverified until exercised)")
    return 0


TESTS = (
    ("glass_refusals", lambda tmp, stack: test_glass_refusals(tmp)),
    ("glass_host_lease", test_glass_host_lease),
    ("vmd", test_vmd),
)


def main():
    global VERBOSE
    parser = argparse.ArgumentParser()
    parser.add_argument("--verbose", action="store_true")
    parser.add_argument("--host-check", action="store_true")
    args = parser.parse_args()
    VERBOSE = args.verbose
    for binary in (GLASSD, VMD):
        if not binary.is_file():
            print("missing daemon binary %s; build src/glass and src/vm first" % binary, file=sys.stderr)
            return 2
    if args.host_check:
        return host_check()
    failed = 0
    for name, fn in TESTS:
        tmp = Path(tempfile.mkdtemp(prefix="scry-ipc-", dir="/tmp"))
        before = CHECKS
        start = time.monotonic()
        try:
            with contextlib.ExitStack() as stack:
                fn(tmp, stack)
            if VERBOSE:
                print("ok   %-18s %4d checks %8.0f ms" % (name, CHECKS - before, (time.monotonic() - start) * 1000), flush=True)
        except Exception as exc:
            failed += 1
            print("FAIL %s: %r" % (name, exc), file=sys.stderr)
            for log in sorted(tmp.glob("*.log")):
                print("---- %s ----\n%s" % (log.name, read_log(log)), file=sys.stderr)
            traceback.print_exc()
        finally:
            shutil.rmtree(tmp, ignore_errors=True)
    print("daemon ipc: %d tests, %d checks, %d failures" % (len(TESTS), CHECKS, failed))
    for text in UNVERIFIED:
        print("daemon ipc UNVERIFIED: %s" % text)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
