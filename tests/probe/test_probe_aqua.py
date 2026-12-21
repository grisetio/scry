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
        request = dict(v=1, id=self.seq, action_id=2**32 + self.seq, op=op, params=params)
        self.transcript.append(request)
        detail(self.seq, op, params)
        self.socket.sendall(json.dumps(request).encode() + b"\n")
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            response = self.frame()
            kind = response["type"]
            if kind in ("event", "finding"):
                check(response["generation"] > 0 and response["action_id"] >= 0, response)
                item = dict(response[kind], action_id=response["action_id"], generation=response["generation"])
                if kind == "event":
                    check({"seq", "parent_seq", "monotonic_ns", "virtual_ns", "kind", "target_id", "detail",
                           "source_loc"} <= item.keys() and "." in item["kind"], item)
                    self.events.append(item)
                else:
                    check({"code", "severity", "start_seq", "end_seq", "region_pt", "measured_value",
                           "threshold_value", "target_id", "ivar_name", "source_loc", "summary", "evidence_path"}
                          <= item.keys() and item["severity"] in ("info", "warn", "fail") and item["code"].isupper(), item)
                    self.findings.append(item)
                continue
            check(kind == "reply" and response["id"] == self.seq and response["action_id"] == request["action_id"],
                  "duplicate or unexpected response", response)
            check(response["error"] is None if response["ok"] else response["error"]["code"] and
                  response["error"]["message"], response)
            result = response["data"]
            summary = {k: v for k, v in result.items() if k != "png_base64"}
            self.transcript.append(dict(ok=response["ok"], error=response.get("error"), result=summary))
            if expect is not None:
                check(response["ok"] is expect, response.get("error"), summary)
            if op in ("click", "down", "up", "hover", "press", "type", "drag", "scroll", "resize", "modal", "clock"):
                required = {"action_id", "status", "generation", "start_seq", "end_seq", "dropped_events",
                            "dropped_findings", "findings", "ivar_diffs", "fidelity"}
                check(result["action_id"] == request["action_id"] and required <= result.keys() and result["end_seq"] >= result["start_seq"], summary)
                check(result["fidelity"]["stage_name"] == "layout" and result["fidelity"]["unverified"], summary)
                detail(result["status"], result["ivar_diffs"], [f["code"] for f in result["findings"]])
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
def host(name, popup=False):
    static = name.endswith("_static")
    with tempfile.TemporaryDirectory(prefix="scry-probe-", dir="/tmp") as temp, socket.socket() as tcp:
        tcp.bind(("127.0.0.1", 0))
        tcp.listen()
        tcp.settimeout(4)
        port = tcp.getsockname()[1]
        root = Path(temp)
        evidence = root / "evidence"
        evidence.mkdir()
        control = root / "s"
        proxy = root / "p"
        check(len(os.fsencode(control)) < 104, "worktree too long for AF_UNIX", control)
        env = dict(HOME=temp, CFFIXED_USER_HOME=temp, TMPDIR=temp, SCRY_PROBE_EVIDENCE_DIR=str(evidence))
        env["SCRY_TEST_PORT"] = str(port)
        if popup:
            env["SCRY_TEST_POPOVER"] = "1"
        if static:
            env["SCRY_TEST_SOCKET"] = str(control)
        else:
            env.update(SCRY_PROBE_SOCKET=str(control), SCRY_SANDBOX_MODE="observe" if popup else "deny-default",
                       SCRY_WORLD_MAP=json.dumps({"/tmp/scry-mapped.sock": str(proxy),
                                                  "web": f"http://127.0.0.1:{port}"}), DYLD_INSERT_LIBRARIES=str(LIBRARY))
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
                              and hello["protocol"] == "scry-probe" and hello["capabilities"] == 1055
                              and hello["host"] == "local" and hello["nominal_hz"] > 0 and hello["backing_scale"] > 0 and hello["sandbox"] == ("record" if popup else "deny"), hello)
                        check(client.request("ping")["status"] == "pong", "ping")
                        yield client, world, evidence
                        if not static and not popup and name == "test_host_appkit":
                            with tcp.accept()[0] as redirected:
                                check(redirected.recv(1) == b"", "TCP world connection not closed")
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
    check(tree["coordinate_origin"] == "content_top_left" and tree["backing_scale"] == window["backing_scale"], tree)
    required = set("ref parent_ref window_number object_id role class_name title identifier value tooltip owning_ivar "
                   "source_loc path frame clip_frame clips_to_bounds is_text is_truncated is_hairline is_container "
                   "is_selected font_size_pt corner_radius_pt layer_rasterizes rasterization_scale text_extent_h_pt "
                   "visible enabled focused occluded".split())
    for node in tree["elements"]:
        check(required <= node.keys() and "semantic_locator" not in node and node["object_id"].startswith("0x"), node)
    check(sum(n["identifier"] == "increment" for n in tree["elements"]) == 1, button)
    check(button["frame"] == dict(x=12, y=22, w=132, h=32), button)
    label = find(tree, identifier="short")
    box = find(tree, identifier="box")
    check(label["is_text"] and label["is_truncated"] and label["text_extent_h_pt"] > 0 and label["font_size_pt"] > 0, label)
    check(box["is_container"] and label["clips_to_bounds"] and label["clip_frame"] == box["frame"], label, box)
    rule = find(tree, identifier="hairline")
    check(rule["is_hairline"] and rule["layer_rasterizes"] and rule["rasterization_scale"] == 1.5
          and rule["corner_radius_pt"] == 0.5, rule)
    for field in ("generation", "title", "identifier", "role", "semantic_locator", "image_rev"):
        bad = -1 if field in ("generation", "image_rev") else "different"
        failure = client.request("click", expect=False, ref=ref, **{"expected_" + field: bad})
        check(failure["error"]["code"] == "STALE_TARGET" and
              any(f["code"] == "STALE_TARGET" for f in failure["data"]["findings"]), failure)
        check(not any(e["kind"] == "input.send_event" for e in client.action_events(failure["data"])), failure)
    disabled = find(tree, title="Disabled", role="AXButton")
    check(client.request("click", expect=False, ref=disabled["ref"])["error"]["code"] == "NO_TARGET", disabled)
    click = client.request("click", ref=ref, expected_title="Increment", expected_generation=tree["generation"])
    changed(click, "counter", 1)
    events = client.action_events(click)
    ordering = ["input.send_event", "input.send_action", "layout.pass", "ca.commit"]
    for event in events:
        if ordering and event["kind"] == ordering[0]:
            ordering.pop(0)
    check(not ordering and any(e["kind"] == "ca.commit" and "2000001" in e["detail"] for e in events), events)
    check(any(e["kind"] == "input.hit_test" for e in events), events)
    if static:
        return
    check(client.request("hover", ref=ref, until="tooltip", hold_ms=500)["tooltip"] == button["tooltip"] == "Add one", button)
    segment = find(tree, title="Blue", segment=2)
    check(find(tree, ref=segment["parent_ref"])["class_name"] == "NSSegmentedControl" and not segment["is_selected"], segment)
    changed(client.request("click", ref=segment["ref"]), "selected", 2)
    tree = client.see("Probe AppKit")
    check(find(tree, title="Blue", segment=2)["is_selected"], segment)
    checkbox = find(tree, identifier="flag", role="AXCheckBox")
    check(not checkbox["is_selected"] and checkbox["value"] == "0", checkbox)
    changed(client.request("click", ref=checkbox["ref"]), "flagged", 1)
    tree = client.see("Probe AppKit")
    checkbox = find(tree, identifier="flag", role="AXCheckBox")
    check(checkbox["is_selected"] and checkbox["value"] == "1", checkbox)
    for destination in (dict(to_ref=segment["ref"]), dict(by=dict(dx=300, dy=180))):
        drag = client.request("drag", ref=ref, **destination)
        check(not any(d["ivar"] == "counter" for d in drag["ivar_diffs"]), "drag did not leave control", drag)
    cancelled = client.request("drag", ref=ref, cancel=True)
    check(not any(e["kind"] == "input.send_action" and e["target_id"] == "increment" for e in client.action_events(cancelled)), cancelled)
    check(not any(d["ivar"] == "counter" for d in cancelled["ivar_diffs"]), "drag-out incremented counter", cancelled)
    down = client.request("down", ref=ref)
    check(down["status"] == "dispatched", down)
    check(client.request("ping")["status"] == "pong", "ping during tracking")
    intervening = client.request("click", ref=find(tree, title="Film")["ref"])
    check(any(e["kind"] == "input.send_action" and e["target_id"] == "film"
              for e in client.action_events(intervening)), intervening)
    up = client.request("up", gesture_id=down["gesture_id"], same_position=True)
    check(up["status"] == "completed", up)
    changed(up, "counter", 2)
    sync = client.request("down", ref=find(tree, title="Tracking", role="AXButton")["ref"])
    check(sync["status"] == "dispatched", sync)
    check(client.request("metrics")["watchdog_available"], "tracking mode source")
    changed(client.request("click", ref=ref), "counter", 3)
    changed(client.request("up", gesture_id=sync["gesture_id"], same_position=True), "counter", 4)
    first = client.see("Probe AppKit")
    second = client.see("Probe AppKit")
    check(first["image_rev"] == second["image_rev"], "see changed idle revision", first["image_rev"], second["image_rev"])
    modified = client.request("click", x=78, y=38, modifiers=["opt", "cmd"], expected_image_rev=second["image_rev"])
    changed(modified, "counter", 5)
    changed(modified, "flags", (1 << 19) | (1 << 20))
    changed(client.request("click", ref=ref, modifiers="shift,ctrl"), "flags", (1 << 17) | (1 << 18))
    changed(client.request("click", ref=ref, modifiers=1 << 19), "flags", 1 << 19)
    for count in range(8, 16):
        held = client.request("down", ref=ref)
        client.request("ping")
        changed(client.request("up", gesture_id=held["gesture_id"], same_position=True), "counter", count)
    modal_down = client.request("down", ref=find(tree, title="ModalTrack", role="AXButton")["ref"])
    check(modal_down["status"] == "dispatched", modal_down)
    modal_up = client.request("up", gesture_id=modal_down["gesture_id"], same_position=True)
    check(modal_up["status"] == "modal_pending" and modal_up["modal_window_number"] > 0, modal_up)
    client.request("modal", action="accept")
    tree = client.see("Probe AppKit")
    check(not tree["windows"][0]["modal"], tree)
    check(any(n["value"] == "Dialog 1000" for n in tree["elements"]), tree)
    stale = client.request("click", expect=False, x=70, y=62, expected_image_revision=-1)
    check(stale["error"]["code"] == "STALE_TARGET" and all(e["kind"] != "input.send_event" for e in client.action_events(stale["data"])), stale)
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
    changed(effects, "effects", 16383)
    with world.accept()[0] as redirected:
        check(redirected.recv(1) == b"", "redirected connection not closed")
    check(any(e["kind"] == "sandbox.redirect" for e in client.action_events(effects)), effects)
    denied = [f for f in effects["findings"] if f["code"] == "DENIED_EFFECT"]
    check({"connect", "workspace", "pasteboard", "process"} <= {f["target_id"] for f in denied}, denied)
    conflict = client.request("click", ref=find(tree, title="Conflict", role="AXButton")["ref"])
    check(any(f["code"] == "AMBIGUOUS_LAYOUT" for f in conflict["findings"]), conflict)
    violation = client.request("click", ref=find(tree, title="Violation", role="AXButton")["ref"])
    check({"MAIN_THREAD_STALL", "MAIN_THREAD_VIOLATION"} <= {f["code"] for f in violation["findings"]}, violation)
    violations = {(f["target_id"], f["summary"]) for f in violation["findings"] if f["code"] == "MAIN_THREAD_VIOLATION"}
    check({("detached", "setNeedsDisplay:"), ("detached", "setNeedsLayout:"), ("detached", "setFrame:"),
           ("worker-label", "setStringValue:")} <= violations, violations)
    detail("stall attribution", [f for f in violation["findings"] if f["code"] == "MAIN_THREAD_STALL"])
    check(any(f["code"] == "MAIN_THREAD_STALL" and f["severity"] == "warn" and f["target_id"] == "violation"
              and f["measured_value"] > f["threshold_value"] == 8 for f in violation["findings"]), violation)
    check(any(f["target_id"] == "detached" and f["severity"] == "fail" and
              f["action_id"] == violation["action_id"] and f["code"] == "MAIN_THREAD_VIOLATION"
              for f in client.findings), violation)
    checkpoint(client, evidence)
    movie(client, evidence)
    tree = client.see("Probe AppKit")
    baseline = client.request("metrics", axis="leaks")
    client.request("click", ref=find(tree, title="Retain")["ref"])
    metrics = client.request("metrics", axis="leaks")
    check(metrics["axis"] == "leaks" and metrics["checked"] and metrics["live_layers"] > 0 and metrics["wakeups"] >= 0,
          metrics)
    check(metrics["detached_views"] > baseline["detached_views"] and metrics["leak_owner_id"] == "canvas", baseline, metrics)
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
    tree = client.see("Probe AppKit")
    client.request("click", ref=find(tree, title="Noise")["ref"])
    large = next(w for w in client.see("Large capture")["windows"] if w["title"] == "Large capture")
    failure = client.request("look", window_number=large["window_number"], expect=False)
    check("IPC frame limit" in failure["error"]["message"], failure)
    direct = client.request("look", window_number=large["window_number"], out_path=str(evidence / "large.png"))
    check("png_base64" not in direct and Path(direct["frame"]["path"]).stat().st_size > 4194304, direct)


def png_pixels(result, samples=None):
    frame = result["frame"]
    check(frame["format"] == "png" and frame["image_rev"] >= 0 and frame["capture_ns"] > 0
          and frame["stride_bytes"] == frame["width"] * 4 and frame["display_time_ns"] >= 0, frame)
    if frame["path"]:
        check("png_base64" not in result, "unexpected inline PNG")
        data = Path(frame["path"]).read_bytes()
    else:
        data = base64.b64decode(result["png_base64"], validate=True)
    check(data[:8] == b"\x89PNG\r\n\x1a\n", "PNG header")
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
            check(width == frame["width"] and height == frame["height"] and bits == 8 and color in (2, 6)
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
        if samples is not None:
            y = start // (stride + 1)
            for x, sample_y in samples:
                if y == sample_y:
                    samples[x, y] = tuple(row[x * channels:x * channels + 3])
        prior = row
        for i in range(0, stride, channels):
            r, g, b = row[i:i + 3]
            if (channels == 3 or row[i + 3] > 128) and max(r, b) - g > 65:
                colored += 1
                red += r
                blue += b
    return colored, red, blue


def movie(client, evidence):
    tree = client.see("Probe AppKit")
    ref = find(tree, title="Film")["ref"]
    failure = client.request("click", expect=False, ref=ref, film=True, out_dir=str(evidence.parent))
    check("out_path" in failure["error"]["message"] and not (evidence.parent / "film_0.png").exists(), failure)
    action = client.request("click", ref=ref, film=True, out_dir=str(evidence))
    frames = action["frames"]
    check(len(frames) == 4, frames)
    colors = []
    animation = []
    for index, frame in enumerate(frames):
        check(Path(frame["path"]).samefile(evidence / f"film_{index}.png"), frame)
        if index:
            check(frame["capture_ns"] > frames[index - 1]["capture_ns"], frames)
        scale = frame["backing_scale"]
        key = (int(10 * scale), int(320 * scale))
        animated = (int(100 * scale), int(320 * scale))
        samples = {key: None, animated: None}
        png_pixels(dict(frame=frame), samples)
        colors.append(samples[key])
        animation.append(samples[animated])
    check(colors[0][1] > colors[0][0] and colors[1][0] > colors[1][1] and colors[-1] == colors[0], colors)
    check(abs(animation[2][0] - animation[2][2]) <= 5 and animation[2][0] > 80, "not at animation midpoint", animation)
    detail("film colors", colors, "animation", animation)


def checkpoint(client, evidence):
    escape = evidence.parent / "escape.png"
    failure = client.request("look", expect=False, out_path=str(escape))
    check("out_path" in failure["error"]["message"] and not escape.exists(), failure)
    path = evidence / "layer.png"
    frames = []
    for offset in (0.1, 0.9):
        result = client.request("look", mode="layer", virtual_time_offset=offset, freeze_animations=True,
                                out_path=str(path))
        check(result["mode"] == "layer" and result["latency_us"] > 0 and result["frame"]["capture_ns"] > 0
              and "layer_pixels" in result["fidelity"]["verified"], "layer metadata", result["fidelity"])
        check(result["frame"]["width"] == result["frame"]["backing_scale"] * 512, result["frame"]["width"])
        check(Path(result["frame"]["path"]).samefile(path), result["frame"])
        frames.append(png_pixels(result))
    detail("layer RGBA evidence", frames)
    check(frames[0][0] > 10000 and frames[1][0] > 10000 and frames[0][1] > frames[0][2]
          and frames[1][1] < frames[1][2], "expected red to blue animation", frames)
    def markers(result):
        scale = result["frame"]["backing_scale"]
        samples = {(int(470 * scale), int(y * scale)): None for y in (342, 318, 294)}
        png_pixels(result, samples)
        return tuple(samples.values())

    original = markers(client.request("look"))
    for axis, preset in (("scale", "1x"), ("scale", "2x"), ("appearance", "light"), ("appearance", "dark"),
                         ("contrast", "high"), ("rtl", "rtl"), ("motion", "reduced")):
        matrix = dict(axis=axis, preset=preset)
        result = client.request("look", mode="layer", matrix=matrix, out_path=str(path))
        check(result["matrix"] == matrix and "png_base64" not in result, result)
        if axis == "scale":
            scale = int(preset[0])
            check(result["frame"]["backing_scale"] == scale and result["frame"]["width"] == scale * 512, result)
        if axis in ("appearance", "contrast", "rtl"):
            appearance, layout, contrast = markers(result)
            if axis == "appearance":
                check(appearance == ((255, 0, 0) if preset == "dark" else (0, 0, 255)), preset, appearance)
            if axis == "contrast":
                check(contrast == (0, 255, 0), contrast)
                check(result["matrix_applied"] and appearance == (0, 255, 0), result, appearance)
                detail("contrast matched", result["effective_appearance"], appearance)
            if axis == "rtl":
                check(layout == (0, 255, 0), layout)
        if axis == "motion":
            check("not overridden" in result["note"], result)
    check(markers(client.request("look")) == original, "matrix not restored")
    for alpha in (0, 1):
        result = client.request("look", mode="scstream", preserve_zero_alpha=not alpha)
        ledger = result["fidelity"]
        check(result["mode"] == "scstream" and ledger["capture_path"] == 1 and "live_backdrop" in ledger["unverified"]
              and result["capture_alpha"] == alpha and result["frame"]["display_time_ns"] > 0 and result["latency_us"] > 0,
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
    first_wall = client.request("clock", action="fire_next_timer")
    changed(first_wall, "modalTimerCount", 1)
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
    client.request("click", ref=find(tree, title="Timer", role="AXButton")["ref"])
    stepped = client.request("clock", action="step", delta_ns=300000000)
    changed(stepped, "timerCount", 33)
    changed(stepped, "modalTimerCount", 3)
    check(sum(e["kind"] == "timer.fire" for e in client.action_events(stepped)) == 2, stepped)
    check(not client.request("clock", action="resume")["frozen"], "clock resume")


def status_item(client):
    deadline = time.monotonic() + 4
    prior = None
    while time.monotonic() < deadline:
        tree = client.request("see")
        if any(n["identifier"] == "toggle" for n in tree["elements"]):
            if prior == tree["windows"]:
                break
            prior = tree["windows"]
        time.sleep(0.05)
    else:
        raise AssertionError(("status item did not finish positioning", tree))
    toggle = find(tree, identifier="toggle", role="AXButton")
    status = tree["windows"][-1]
    check(toggle["window_number"] == status["window_number"] and status["x"] > -10000 and status["alpha"] > 0, status)
    client.request("click", ref=toggle["ref"])
    client.request("clock", action="step", delta_ns=300000000)
    tree = client.request("see")
    popup = tree["windows"][0]
    check(find(tree, identifier="popup-label")["window_number"] == popup["window_number"], tree)
    check(popup["x"] == popup["y"] == -20000 and popup["alpha"] == 0 and tree["windows"][-1] == status, tree)
    client.request("click", ref=find(tree, identifier="toggle", role="AXButton")["ref"])
    check(not any(n["identifier"] == "popup-label" for n in client.request("see")["elements"]), "popover not closed")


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
    with host("test_host_appkit", popup=True) as (client, _, _):
        status_item(client)
    with host("test_host_swiftui") as (client, _, _):
        swiftui(client)
    print("probe Aqua: injected AppKit + SwiftUI, status popover and static AppKit passed; layout only, HID and live backdrop unverified")


if __name__ == "__main__":
    main()
