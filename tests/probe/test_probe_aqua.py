#!/usr/bin/env python3
import argparse
import base64
import contextlib
import ctypes
import json
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import time
import zlib


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
LIBRARY = ROOT / "src/probe/build/libscry_probe.dylib"
VERBOSE = False


def check(condition, *details):
    if not condition:
        raise AssertionError(details)


def detail(*args):
    if VERBOSE:
        print(*args)


def aqua():
    check(sys.platform == "darwin", "Aqua unavailable: requires macOS")
    cg = ctypes.CDLL("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics")
    cg.CGSessionCopyCurrentDictionary.restype = ctypes.c_void_p
    session = cg.CGSessionCopyCurrentDictionary()
    check(session, "Aqua unavailable: no WindowServer session, live tests not verified")
    cf = ctypes.CDLL("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation")
    cf.CFRelease(ctypes.c_void_p(session))


class Client:
    def __init__(self, connection, host):
        self.socket = connection
        self.reader = connection.makefile("rb")
        self.host = host
        self.seq = 0
        self.events = []
        self.findings = []
        self.transcript = []

    def frame(self):
        raw = self.reader.readline(4194305)
        check(raw.endswith(b"\n"), "invalid NDJSON frame or EOF", self.host.poll(), raw[:256])
        obj = json.loads(raw)
        check(obj["v"] == 1, obj)
        return obj

    def request(self, op, expect=True, **params):
        self.seq += 1
        request = dict(v=1, id=self.seq, op=op, params=params)
        self.transcript.append(request)
        detail(self.seq, op, params)
        self.socket.sendall(json.dumps(request).encode() + b"\n")
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            response = self.frame()
            if response.get("type") == "event":
                self.events.append(response)
                continue
            if response.get("type") == "finding":
                self.findings.append(response)
                continue
            check(response.get("id") == self.seq, "duplicate or unexpected response", response)
            result = response.get("result", {})
            summary = {k: v for k, v in result.items() if k != "png_base64"}
            self.transcript.append(dict(ok=response["ok"], error=response.get("error"), result=summary))
            if expect is not None:
                check(response["ok"] is expect, response.get("error"), summary)
            if op in ("click", "down", "up", "hover", "press", "type", "drag", "scroll", "resize", "modal", "clock"):
                required = {"action_id", "status", "generation", "start_seq", "end_seq", "dropped_events",
                            "dropped_findings", "findings", "ivar_diffs", "fidelity"}
                check(required <= result.keys() and result["end_seq"] >= result["start_seq"], summary)
                check(result["fidelity"]["stage_name"] == "layout" and result["fidelity"]["unverified"], summary)
                detail(result["status"], result["ivar_diffs"], [f["code_name"] for f in result["findings"]])
            return result if response["ok"] else response
        raise TimeoutError(request)

    def see(self, title):
        deadline = time.monotonic() + 4
        while time.monotonic() < deadline:
            tree = self.request("see")
            if any(w["title"] == title for w in tree["windows"]):
                return tree
            time.sleep(0.01)
        raise AssertionError(("window missing", title, tree))

    def action_events(self, result):
        return [e for e in self.events if e["action_id"] == result["action_id"]]


@contextlib.contextmanager
def listener(path):
    with socket.socket(socket.AF_UNIX) as server:
        server.settimeout(8)
        server.bind(str(path))
        server.listen()
        yield server


@contextlib.contextmanager
def host(name):
    runtime = ROOT / ".run"
    runtime.mkdir(exist_ok=True)
    static = name.endswith("_static")
    with tempfile.TemporaryDirectory(prefix="", dir=runtime) as temp:
        root = Path(temp)
        evidence = root / "evidence"
        evidence.mkdir()
        control = root / "s"
        proxy = root / "p"
        check(len(os.fsencode(control)) < 104, "worktree too long for AF_UNIX", control)
        env = dict(HOME=temp, CFFIXED_USER_HOME=temp, TMPDIR=temp, SCRY_PROBE_EVIDENCE_DIR=str(evidence))
        if static:
            env["SCRY_TEST_SOCKET"] = str(control)
        else:
            env.update(SCRY_PROBE_SOCKET=str(control), SCRY_SANDBOX_MODE="deny",
                       SCRY_WORLD_MAP=f"/tmp/scry-mapped.sock={proxy}", DYLD_INSERT_LIBRARIES=str(LIBRARY))
        with listener(control) as server, listener(proxy) as world, tempfile.TemporaryFile(dir=temp) as log:
            process = subprocess.Popen([HERE / "build" / name], cwd=temp, env=env, stdout=log, stderr=log)
            client = None
            try:
                connection, _ = server.accept()
                with connection:
                    connection.settimeout(8)
                    client = Client(connection, process)
                    with client.reader:
                        hello = client.frame()
                        detail(name, hello)
                        check(hello["type"] == "hello" and hello["pid"] == process.pid and hello["abi_version"] == 1,
                              hello)
                        check(hello["posix_interpose"] != static and hello["stage"] == "layout" and hello["offscreen"]
                              and hello["backing_scale"] > 0 and hello["sandbox"] == "deny", hello)
                        check(client.request("ping")["status"] == "pong", "ping")
                        yield client, world, evidence
                        check(client.request("quit")["status"] == "quitting", "quit")
                        check(process.wait(timeout=5) == 0, name, process.returncode)
                log.seek(0)
                output = log.read().decode(errors="replace")
                if static:
                    check("static deny=-ENOTSUP opt-in=ok owned-config=ok conflict=-EALREADY" in output, output)
                preflight = next((line for line in output.splitlines() if line.startswith("preflight ")), None)
                check(preflight, "no TCC preflight evidence", output)
                print(name, preflight)
                detail(output)
            except BaseException:
                if client:
                    print("requests and responses:", json.dumps(client.transcript, ensure_ascii=False), file=sys.stderr)
                    print("events:", json.dumps(client.events), file=sys.stderr)
                    print("findings:", json.dumps(client.findings), file=sys.stderr)
                log.seek(0)
                print(name, "exit", process.poll(), log.read().decode(errors="replace"), file=sys.stderr)
                raise
            finally:
                if process.poll() is None:
                    process.kill()
                    process.wait()


def find(tree, **filters):
    nodes = [n for n in tree["elements"] if all(n.get(k) == v for k, v in filters.items())]
    check(nodes, "missing element", filters, tree)
    return nodes[-1]


def changed(result, name, after):
    check(any(d["ivar"] == name and d["after"] == after for d in result["ivar_diffs"]), name, after, result)


def appkit(client, world, evidence, static):
    tree = client.see("Probe AppKit")
    window = next(w for w in tree["windows"] if w["title"] == "Probe AppKit")
    check(window["x"] <= -10000 and window["y"] <= -10000 and window["alpha"] == 0, window)
    button = find(tree, title="Increment", role="AXButton")
    check(button["owning_ivar"] == "increment" and button["identifier"] == "increment", button)
    ref = button["ref"]
    for field in ("generation", "title", "identifier", "role", "semantic_locator", "image_revision"):
        bad = -1 if isinstance(button[field], int) else "different"
        failure = client.request("click", expect=False, ref=ref, **{"expected_" + field: bad})
        check("STALE" in failure["error"] and any(f["code"] == 3 for f in failure["result"]["findings"]), failure)
        check(not any(e["kind"] == "send_event" for e in client.action_events(failure["result"])), failure)
    disabled = find(tree, title="Disabled", role="AXButton")
    check("disabled" in client.request("click", expect=False, ref=disabled["ref"])["error"], disabled)
    click = client.request("click", ref=ref, expected_title="Increment", expected_generation=tree["generation"])
    changed(click, "counter", 1)
    events = client.action_events(click)
    ordering = ["send_event", "send_action", "layout", "ca_commit"]
    for event in events:
        if ordering and event["kind"] == ordering[0]:
            ordering.pop(0)
    check(not ordering and any(e["kind"] == "ca_commit" and "2000001" in e["detail"] for e in events), events)
    check(any(e["kind"] == "hit_test" for e in events), events)
    if static:
        return
    client.request("hover", ref=ref)
    segment = find(tree, title="Blue", segment=2)
    changed(client.request("click", ref=segment["ref"]), "selected", 2)
    cancelled = client.request("drag", ref=ref, cancel=True)
    check(not any(e["kind"] == "send_action" and e["target_id"] == "ProbeHost" for e in client.action_events(cancelled)), cancelled)
    check(not any(d["ivar"] == "counter" for d in cancelled["ivar_diffs"]), "drag-out incremented counter", cancelled)
    down = client.request("down", ref=ref)
    check(down["status"] == "dispatched", down)
    check(client.request("ping")["status"] == "pong", "ping during tracking")
    up = client.request("up", gesture_id=down["gesture_id"], same_position=True)
    check(up["status"] == "completed", up)
    changed(up, "counter", 2)
    sync = client.request("down", ref=find(tree, title="Tracking", role="AXButton")["ref"])
    check(sync["status"] == "dispatched", sync)
    check(client.request("metrics")["watchdog_available"], "tracking mode source")
    changed(client.request("up", gesture_id=sync["gesture_id"], same_position=True), "counter", 3)
    modal_down = client.request("down", ref=find(tree, title="ModalTrack", role="AXButton")["ref"])
    check(modal_down["status"] == "dispatched", modal_down)
    modal_up = client.request("up", gesture_id=modal_down["gesture_id"], same_position=True)
    check(modal_up["status"] == "modal_pending" and modal_up["modal_window_number"] > 0, modal_up)
    client.request("modal", action="accept")
    tree = client.see("Probe AppKit")
    check(not tree["windows"][0]["modal"], tree)
    check(any(n["value"] == "Dialog 1000" for n in tree["elements"]), tree)
    stale = client.request("click", expect=False, x=70, y=62, expected_image_revision=-1)
    check("STALE" in stale["error"] and all(e["kind"] != "send_event" for e in client.action_events(stale["result"])), stale)
    for choice, expected in (("accept", 1000), ("dismiss", 1001)):
        tree = client.see("Probe AppKit")
        modal = client.request("click", ref=find(tree, title="Dialog", role="AXButton")["ref"])
        check(modal["status"] == "modal_pending" and modal["modal_window_number"] > 0, modal)
        check(client.request("ping")["status"] == "pong", "ping during modal")
        panel = client.request("see")["windows"][0]
        check(panel["modal"] and panel["x"] <= -10000 and panel["alpha"] == 0, panel)
        client.request("modal", action=choice)
        tree = client.see("Probe AppKit")
        check(not tree["windows"][0]["modal"], tree)
        check(any(n["value"] == f"Dialog {expected}" for n in tree["elements"]), tree)
    field = find(tree, identifier="editor")
    client.request("type", ref=field["ref"], text="probe")
    composition = client.request("type", ref=field["ref"], text="字", ime=True, commit=True)
    check(composition["marked"], composition)
    changed(client.request("press", key="return"), "stars", 1)
    tree = client.see("Probe AppKit")
    check(any("字" in n["value"] for n in tree["elements"]), tree)
    changed(client.request("scroll", x=440, y=240, dy=-12), "scrolls", 1)
    client.request("resize", width=512, height=360)
    tree = client.see("Probe AppKit")
    check(tree["windows"][0]["width"] == 512, tree["windows"])
    effects = client.request("click", ref=find(tree, title="Effects", role="AXButton")["ref"])
    changed(effects, "effects", 8191)
    with world.accept()[0] as redirected:
        check(redirected.recv(1) == b"", "redirected connection not closed")
    check(any(e["kind"] == "sandbox_redirect" for e in client.action_events(effects)), effects)
    denied = [f for f in effects["findings"] if f["code"] == 30]
    check({"connect", "workspace", "pasteboard", "process"} <= {f["target_id"] for f in denied}, denied)
    conflict = client.request("click", ref=find(tree, title="Conflict", role="AXButton")["ref"])
    check(any(f["code"] == 26 for f in conflict["findings"]), conflict)
    violation = client.request("click", ref=find(tree, title="Violation", role="AXButton")["ref"])
    check({22, 29} <= {f["code"] for f in violation["findings"]}, violation)
    check(any(f["code"] == 22 and f["measured_value"] > f["threshold_value"] == 8 for f in violation["findings"]), violation)
    checkpoint(client, evidence)
    clock_tests(client)
    metrics = client.request("metrics", reset_deltas=True)
    detail(metrics)
    check(metrics["watchdog_available"] and metrics["stalls_count"] and metrics["max_stall_us"] > 8000, metrics)
    check(metrics["main_thread_violations"] and metrics["denied_effects"] and metrics["ca_commits"], metrics)
    check(metrics["created_views"] >= metrics["live_views"] > 0 and metrics["deallocated_views"] > 0, metrics)
    check(metrics["view_churn"] and metrics["ambiguous_layout"] >= 0 and metrics["unsatisfiable_constraints"] > 0, metrics)
    check(metrics["task_power_info"]["available"] and "interrupt_wakeups" in metrics["task_power_info"], metrics)
    check(metrics["task_vm_info"]["available"] and metrics["task_vm_info"]["phys_footprint_bytes"] > 0, metrics)
    check(not any(metrics[key] for key in ("dropped_events", "dropped_findings", "dropped_ipc_frames")), metrics)


def png_pixels(result):
    data = base64.b64decode(result["png_base64"], validate=True)
    check(data[:8] == b"\x89PNG\r\n\x1a\n", "PNG header")
    if "path" in result:
        check(Path(result["path"]).read_bytes() == data, "inline/file mismatch")
    offset = 8
    compressed = bytearray()
    while offset < len(data):
        size, tag = struct.unpack_from(">I4s", data, offset)
        payload = data[offset + 8:offset + 8 + size]
        crc, = struct.unpack_from(">I", data, offset + 8 + size)
        check(crc == zlib.crc32(tag + payload), tag, "bad PNG checksum")
        offset += size + 12
        if tag == b"IHDR":
            width, height, bits, color, compression, filtering, interlace = struct.unpack(">IIBBBBB", payload)
            check(width == result["width"] and height == result["height"] and bits == 8 and color in (2, 6)
                  and not (compression or filtering or interlace), "unexpected PNG format", payload)
        elif tag == b"IDAT":
            compressed.extend(payload)
    check(tag == b"IEND", "truncated PNG")
    raw = zlib.decompress(compressed)
    channels = 4 if color == 6 else 3
    stride = width * channels
    check(len(raw) == height * (stride + 1), "unexpected scanline count")
    prior = bytes(stride)
    colored = red = blue = 0
    for start in range(0, len(raw), stride + 1):
        method = raw[start]
        row = bytearray(raw[start + 1:start + 1 + stride])
        check(method < 5, "invalid filter")
        if method:
            for i, value in enumerate(row):
                a = row[i - channels] if i >= channels else 0
                b = prior[i]
                if method == 1:
                    predictor = a
                elif method == 2:
                    predictor = b
                elif method == 3:
                    predictor = (a + b) >> 1
                else:
                    c = prior[i - channels] if i >= channels else 0
                    pa, pb, pc = abs(b - c), abs(a - c), abs(a + b - 2 * c)
                    predictor = a if pa <= pb and pa <= pc else b if pb <= pc else c
                row[i] = (value + predictor) & 255
        prior = row
        for i in range(0, stride, channels):
            r, g, b = row[i:i + 3]
            if (channels == 3 or row[i + 3] > 128) and max(r, b) - g > 65:
                colored += 1
                red += r
                blue += b
    return colored, red, blue


def checkpoint(client, evidence):
    escape = evidence.parent / "escape.png"
    failure = client.request("look", expect=False, out_path=str(escape))
    check("out_path" in failure["error"] and not escape.exists(), failure)
    path = evidence / "layer.png"
    frames = []
    for offset in (0.1, 0.9):
        result = client.request("look", mode="layer", virtual_time_offset=offset, freeze_animations=True,
                                out_path=str(path))
        check(result["mode"] == "layer" and result["latency_us"] > 0 and result["capture_ns"] > 0
              and "layer_pixels" in result["fidelity"]["verified"], "layer metadata", result["fidelity"])
        check(result["width"] == result["backing_scale"] * 512, result["width"])
        frames.append(png_pixels(result))
    detail("layer RGBA evidence", frames)
    check(frames[0][0] > 10000 and frames[1][0] > 10000 and frames[0][1] > frames[0][2]
          and frames[1][1] < frames[1][2], "expected red to blue animation", frames)
    for alpha in (0, 1):
        result = client.request("look", mode="scstream", preserve_zero_alpha=not alpha)
        ledger = result["fidelity"]
        check(result["mode"] == "scstream" and ledger["capture_path"] == 1 and "live_backdrop" in ledger["unverified"]
              and result["capture_alpha"] == alpha and result["display_time_ns"] > 0 and result["latency_us"] > 0,
              ledger)
        colored, _, _ = png_pixels(result)
        print(f"SCStream alpha={alpha} colored_pixels={colored} latency_us={result['latency_us']}")
        if alpha:
            check(colored > 10000, "no colored swatch in offscreen SCStream", colored)
    check(client.see("Probe AppKit")["windows"][0]["alpha"] == 0, "window alpha not restored")


def clock_tests(client):
    tree = client.see("Probe AppKit")
    default_step = client.request("clock", action="step", delta_ns=1000000000)
    check(not default_step["frozen"], default_step)
    default_freeze = client.request("clock", action="freeze")
    check(default_freeze["frozen"], default_freeze)
    wall_check = client.request("click", ref=find(tree, title="Timer", role="AXButton")["ref"])
    wall_date = next((d["after"] for d in wall_check["ivar_diffs"] if d["ivar"] == "dateSeconds"), None)
    wall_ref = next((d["after"] for d in wall_check["ivar_diffs"] if d["ivar"] == "referenceSeconds"), None)
    check(wall_date is not None and wall_date > 1700000000, "freeze without time_ns jumped out of current epoch", wall_check)
    check(wall_ref is not None and wall_ref > 700000000, "referenceSeconds jumped out of current epoch", wall_check)
    first_wall = client.request("clock", action="fire-next-timer")
    changed(first_wall, "timerCount", 1)
    second_wall = client.request("clock", action="fire-next-timer")
    changed(second_wall, "timerCount", 11)
    epoch = 1700000000000000000
    frozen = client.request("clock", action="freeze", time_ns=epoch)
    check(frozen["frozen"] and frozen["virtual_ns"] == epoch, frozen)
    stepped = client.request("clock", action="step", delta_ns=1000000000)
    check(stepped["virtual_ns"] == epoch + 1000000000, stepped)
    scheduled = client.request("click", ref=find(tree, title="Timer", role="AXButton")["ref"])
    changed(scheduled, "dateSeconds", 1700000001)
    changed(scheduled, "referenceSeconds", 1700000001 - 978307200)
    status = client.request("clock", action="status")
    check(status["frozen"] and status["timer_count"] >= 2, status)
    first = client.request("clock", action="fire-next-timer")
    changed(first, "timerCount", 12)
    second = client.request("clock", action="fire-next-timer")
    changed(second, "timerCount", 22)
    check(not client.request("clock", action="resume")["frozen"], "clock resume")


def swiftui(client):
    tree = client.see("Probe SwiftUI")
    check(tree["ax_warmed"] and tree["ax_warmup_result"] == 0, tree)
    button = find(tree, identifier="swift-increment", role="AXButton")
    find(tree, identifier="swift-reset", role="AXButton")
    client.request("click", ref=button["ref"])
    tree = client.see("Probe SwiftUI")
    check(any("Swift count 1" in (n["title"], n["value"]) for n in tree["elements"]), tree)


def main():
    global VERBOSE
    parser = argparse.ArgumentParser()
    parser.add_argument("--verbose", action="store_true")
    args = parser.parse_args()
    VERBOSE = args.verbose
    aqua()
    for static in (False, True):
        with host("test_host_appkit_static" if static else "test_host_appkit") as (client, world, evidence):
            appkit(client, world, evidence, static)
    with host("test_host_swiftui") as (client, _, _):
        swiftui(client)
    print("probe Aqua: injected AppKit + SwiftUI and static AppKit passed; layout only, HID and live backdrop unverified")


if __name__ == "__main__":
    main()
