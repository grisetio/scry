#!/usr/bin/env python3
import argparse
import json
import os
import re
import shlex
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
CAL = REPO / "tests" / "calibration"
SUN_PATH_MAX = 103
LOGICAL_SOCKET = "/scry/world.sock"
COMMAND_TIMEOUT_S = 240
RECEIPT_MAX_LINES = 39
EXPECTED_REFUSALS = {
    ("broken-undo", "scry click id:cal.action.redo"): ("NO_TARGET", "target is disabled"),
}
IMPLEMENTED_SWEEP_AXES = {"visual", "strings", "leaks", "energy", "sanitizers"}
UNVERIFIED_SWEEP_AXES = {"interactions", "races", "keyboard", "scroll", "resize"}


def sweep_axes_arg(tokens):
    for i, tok in enumerate(tokens):
        if tok == "--axes" and i + 1 < len(tokens):
            return [a for a in tokens[i + 1].split(",") if a]
        if tok.startswith("--axes="):
            return [a for a in tok.split("=", 1)[1].split(",") if a]
    return []
STAMP_RE = re.compile(r"^\[stage=(layout|glass) \| input=\S+ \| capture=\S+ \| time=\S+ \| host=\S+\]$")


def compact(value):
    return json.dumps(value, separators=(",", ":"), ensure_ascii=False)


class CalibrationWorld:
    def __init__(self, path, protocol):
        self.path = path
        self.protocol = protocol
        self.transcript = []
        self.lock = threading.Lock()
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.bind(path)
        self.sock.listen(64)
        self.sock.settimeout(0.2)
        self.running = True
        self.thread = threading.Thread(target=self.serve, daemon=True)
        self.thread.start()

    def reply(self, request):
        method = request.get("method")
        params = request.get("params") if isinstance(request.get("params"), dict) else {}
        rid = request.get("id")
        if method == "state.apply":
            return {"id": rid, "result": {"seq": params.get("seq"), "value": params.get("value"), "status": "ok"}}
        if method == "poll.tick":
            tick = params.get("tick")
            rows_spec = self.protocol["poll_rows"]
            rows = []
            for index in range(rows_spec["count"]):
                rows.append({
                    "id": rows_spec["id"].format(index=index),
                    "label": rows_spec["label"].format(index=index, tick=tick),
                    "tooltip": rows_spec["tooltip"].format(index=index),
                })
            return {"id": rid, "result": {"tick": tick, "rows": rows}}
        return {"id": rid, "error": {"code": "unknown_method", "message": f"unknown method {method!r}"}}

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
                    try:
                        request = json.loads(line)
                    except ValueError as exc:
                        with self.lock:
                            self.transcript.append({"t": time.monotonic(), "bad": line.decode("utf-8", "replace"), "error": str(exc)})
                        continue
                    response = self.reply(request)
                    with self.lock:
                        self.transcript.append({"t": time.monotonic(), "request": request, "response": response})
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

    def take_transcript(self):
        with self.lock:
            out = list(self.transcript)
            self.transcript.clear()
        return out

    def close(self):
        self.running = False
        try:
            self.sock.close()
        finally:
            self.thread.join(2)
            if os.path.exists(self.path):
                os.unlink(self.path)


def load_manifest():
    manifest = json.loads((CAL / "manifest.json").read_text())
    entries = [dict(manifest["clean"], slug="clean", is_clean=True)]
    for defect in manifest["defects"]:
        entries.append(dict(defect, is_clean=False))
    return manifest, entries


def strip_code(symbol):
    return symbol[len("SCRY_DEFECT_"):] if symbol.startswith("SCRY_DEFECT_") else symbol


def parse_json(stdout):
    text = stdout.strip()
    if not text:
        return None, "empty stdout"
    try:
        doc = json.loads(text)
    except ValueError as exc:
        return None, f"stdout is not one JSON document: {exc}"
    if not isinstance(doc, dict):
        return None, f"stdout is JSON {type(doc).__name__}, not an object"
    return doc, None


class Runner:
    def __init__(self, args, tmp, world):
        self.args = args
        self.tmp = tmp
        self.world = world
        self.world_toml = tmp / "world.toml"

    def env(self, state_dir, slug):
        env = {k: v for k, v in os.environ.items()
               if not k.startswith("SCRY_") or k in ("SCRY_DOCTOR_NO_FRAMEWORKS",)}
        env["SCRY_STATE_DIR"] = str(state_dir)
        env["SCRY_SESSION"] = f"cal-{slug}"
        env["SCRY_DAEMON_BIN"] = str(self.args.scryd)
        env["SCRY_PROBE_DYLIB"] = str(self.args.probe_dylib)
        env["PYTHONDONTWRITEBYTECODE"] = "1"
        return env

    def scry(self, argv, env, json_mode=True):
        cmd = [str(self.args.scry)] + (["--json"] if json_mode else []) + argv
        start = time.monotonic()
        try:
            proc = subprocess.run(cmd, cwd=REPO, env=env, capture_output=True, text=True, timeout=COMMAND_TIMEOUT_S)
            rc, out, err = proc.returncode, proc.stdout, proc.stderr
        except subprocess.TimeoutExpired as exc:
            rc = None
            out = exc.stdout.decode() if isinstance(exc.stdout, bytes) else (exc.stdout or "")
            err = (exc.stderr.decode() if isinstance(exc.stderr, bytes) else (exc.stderr or "")) + f"\ntimeout after {COMMAND_TIMEOUT_S}s"
        return {"cmd": cmd, "rc": rc, "stdout": out, "stderr": err, "elapsed": time.monotonic() - start}

    def open_argv(self, entry, tokens):
        argv = list(tokens[1:])
        argv[1] = str(self.args.seeded_app)
        argv += ["--world", str(self.world_toml)]
        for key, value in entry["env"].items():
            argv += ["--env", f"{key}={value.replace('{world_socket}', LOGICAL_SOCKET)}"]
        argv += ["--"] + list(entry["cli_flags_by_stage"]["layout"]) + ["--modal-timeout-ms", "8000"]
        return argv

    def run_case(self, index, entry):
        slug = entry["slug"]
        lines = [l for l in (CAL / entry["case_file"]).read_text().splitlines() if l.strip()]
        state_dir = self.tmp / f"c{index:02d}"
        state_dir.mkdir()
        env = self.env(state_dir, slug)
        case = {"slug": slug, "entry": entry, "lines": [], "errors": [], "started": time.monotonic(),
                "state_dir": state_dir, "text_verdict": None}
        try:
            for number, line in enumerate(lines, 1):
                tokens = shlex.split(line)
                if not tokens or tokens[0] != "scry":
                    case["errors"].append(f"line {number}: not a scry command: {line!r}")
                    continue
                argv = self.open_argv(entry, tokens) if tokens[1] == "open" else tokens[1:]
                res = self.scry(argv, env)
                res["line"] = line
                res["number"] = number
                doc, perr = parse_json(res["stdout"])
                res["doc"] = doc
                res["parse_error"] = perr
                result = (doc or {}).get("result") or {}
                res["action_id"] = result.get("action_id")
                res["findings"] = result.get("findings") or []
                res["ok"] = bool(doc and doc.get("ok") is True)
                res["error"] = (doc or {}).get("error")
                res["expected_refusal"] = False
                case["lines"].append(res)
                if perr or res["rc"] is None or res["rc"] == 2:
                    case["errors"].append(f"line {number} {line!r}: rc={res['rc']} {perr or 'CLI/parse failure'}")
                elif tokens[1] == "sweep":
                    err = res["error"] or {}
                    data = result.get("data") or {}
                    requested = sweep_axes_arg(tokens) or ["visual", "strings"]
                    want_obs = {a for a in requested if a in IMPLEMENTED_SWEEP_AXES}
                    want_unv = [a for a in requested if a in UNVERIFIED_SWEEP_AXES]
                    got_obs = set((data.get("observed") or {}).keys())
                    got_unv = list(data.get("unverified") or [])
                    if want_unv:
                        if (not res["ok"] and err.get("code") == "SWEEP_INCOMPLETE"
                                and got_obs == want_obs and got_unv == want_unv):
                            res["expected_refusal"] = True
                            case["unverified_sweep"] = got_unv
                        else:
                            case["errors"].append(
                                f"line {number} {line!r}: sweep coverage mismatch "
                                f"(ok={res['ok']} err={compact(err)} observed={sorted(got_obs)} unverified={got_unv})"
                            )
                    elif not res["ok"] or got_obs != want_obs or got_unv:
                        case["errors"].append(
                            f"line {number} {line!r}: sweep coverage mismatch "
                            f"(ok={res['ok']} err={compact(err)} observed={sorted(got_obs)} unverified={got_unv})"
                        )
                elif not res["ok"]:
                    want = EXPECTED_REFUSALS.get((slug, line))
                    err = res["error"] or {}
                    if want and err.get("code") == want[0] and want[1] in (err.get("message") or ""):
                        res["expected_refusal"] = True
                    else:
                        case["errors"].append(f"line {number} {line!r}: refused {compact(err)}")
                if tokens[1] == "matrix" and res["ok"]:
                    data = result.get("data") or {}
                    unv = data.get("unverified") or []
                    if unv:
                        case["unverified_matrix"] = unv
                if tokens[1] == "verdict":
                    text = self.scry(["verdict"], env, json_mode=False)
                    case["text_verdict"] = text
        finally:
            case["transcript"] = self.world.take_transcript()
            shutdown = self.scry(["shutdown"], env, json_mode=False)
            case["shutdown"] = shutdown
            log = state_dir / "scryd.log"
            case["scryd_log"] = log.read_text(errors="replace")[-6000:] if log.exists() else ""
            case["elapsed"] = time.monotonic() - case["started"]
        return case


def collect_findings(case):
    seen = {}
    for res in case["lines"]:
        for f in res["findings"]:
            key = f.get("id") if f.get("id") is not None else compact(f)
            seen.setdefault(key, f)
    return list(seen.values())


def verdict_of(case):
    for res in case["lines"]:
        if res["line"].split()[1:2] == ["verdict"] and res["doc"]:
            return ((res["doc"].get("result") or {}).get("data") or {}).get("verdict")
    return None


def check_text_verdict(case, verdict):
    text = case["text_verdict"]
    problems = []
    if text is None:
        return ["text verdict receipt was not captured"]
    lines = text["stdout"].rstrip("\n").split("\n") if text["stdout"].strip() else []
    if not lines:
        problems.append(f"text verdict printed nothing (rc={text['rc']}, stderr={text['stderr'].strip()!r})")
        return problems
    if len(lines) > RECEIPT_MAX_LINES:
        problems.append(f"text verdict has {len(lines)} lines (limit {RECEIPT_MAX_LINES})")
    if not (len(lines) >= 3 and STAMP_RE.match(lines[-3]) and lines[-2].startswith("verified=[")
            and lines[-1].startswith("unverified=[")):
        problems.append("text verdict lacks the 3-line Fidelity Ledger (stamp, verified=[...], unverified=[...])")
    if verdict and verdict not in lines[0]:
        problems.append(f"text verdict line 1 {lines[0]!r} disagrees with JSON verdict {verdict!r}")
    case["text_verdict_lines"] = len(lines)
    return problems


def score(case, forbidden):
    entry = case["entry"]
    findings = collect_findings(case)
    verdict = verdict_of(case)
    problems = list(case["errors"])
    problems += check_text_verdict(case, verdict)
    methods = {t["request"].get("method") for t in case["transcript"] if "request" in t}
    texts = [r["line"] for r in case["lines"]]
    needed = set()
    if any("id:cal.action.poll" in l for l in texts):
        needed.add("poll.tick")
    if any("id:cal.action.async_" in l for l in texts):
        needed.add("state.apply")
    for method in sorted(needed - methods):
        problems.append(f"world upstream never received {method}; the {LOGICAL_SOCKET} -> ScryWorld -> upstream path "
                        f"is unproven (received: {sorted(m for m in methods if m)})")
    bad_lines = [t for t in case["transcript"] if "bad" in t]
    if bad_lines:
        problems.append(f"world upstream received {len(bad_lines)} unparsable request line(s)")
    row = {"slug": case["slug"], "elapsed": case["elapsed"], "verdict": verdict or "-",
           "findings": len(findings), "stages": entry["required_stages"],
           "unverified_sweep": case.get("unverified_sweep") or [],
           "unverified_matrix": case.get("unverified_matrix") or []}
    if entry["is_clean"]:
        bad = [f for f in findings if f.get("code") in forbidden]
        for f in bad:
            problems.append(f"false positive {f.get('code')} severity={f.get('severity')} target={f.get('target_id')} "
                            f"action={f.get('action_id')}: {f.get('summary')}")
        if verdict != "PASS":
            problems.append(f"clean verdict is {verdict!r}, expected 'PASS'")
        if len(case["lines"]) != 51:
            problems.append(f"clean executed {len(case['lines'])} lines, expected 51")
        row.update(expected="(none)", observed=f"{len(bad)} forbidden", causal="-", credit=not problems)
        row["world"] = sorted(m for m in methods if m)
        row["false_positives"] = len(bad)
        return row, problems
    code = strip_code(entry["primary_code"]["symbol"])
    target = entry["expected_finding_target_id"]
    causal_line = entry["causal_step"]
    causal_lines = [r for r in case["lines"] if (r["number"] == 1 if causal_line is None else r["line"] == causal_line)]
    causal_ids = {r["action_id"] for r in causal_lines if r["action_id"] is not None}
    full = [f for f in findings if f.get("code") == code and f.get("target_id") == target
            and f.get("action_id") in causal_ids]
    by_code = [f for f in findings if f.get("code") == code]
    best = full[0] if full else (by_code[0] if by_code else None)
    row.update(expected=f"{code}@{target}",
               observed=f"{best.get('code')}@{best.get('target_id')}" if best else "(no finding)",
               causal=f"#{best.get('action_id')} in {sorted(causal_ids)}" if best else f"- in {sorted(causal_ids)}",
               credit=bool(full))
    if not causal_ids:
        problems.append(f"causal step {causal_line or 'line 1 open'!r} produced no action_id")
    if not full:
        rules = {
            "code_match": bool(by_code),
            "target_or_region_match": any(f.get("target_id") == target for f in by_code),
            "causal_action_match": any(f.get("target_id") == target and f.get("action_id") in causal_ids for f in by_code),
        }
        failed = [k for k, v in rules.items() if not v]
        problems.append(f"no finding satisfies all credit rules for {code}@{target} on causal actions "
                        f"{sorted(causal_ids)}; first failing rule(s): {', '.join(failed) or 'combined'}")
    return row, problems


def format_findings(findings):
    out = []
    for f in findings:
        out.append(f"      #{f.get('id')} {f.get('severity')} {f.get('code')} target={f.get('target_id')} "
                   f"action={f.get('action_id')} :: {f.get('summary')}")
    return out


def diagnostics(case, problems):
    out = [f"FAIL [calibration] {case['slug']}"]
    out += [f"  problem: {p}" for p in problems]
    out.append(f"  state_dir: {case['state_dir']}")
    for res in case["lines"]:
        err = res["error"]
        status = "ok" if res["ok"] else ("expected-refusal" if res["expected_refusal"] else "REFUSED")
        out.append(f"  line {res['number']:>2} rc={res['rc']} {status} action={res['action_id']} "
                   f"{res['elapsed']:.2f}s :: {res['line']}")
        out.append(f"      argv: {shlex.join(res['cmd'])}")
        if err:
            out.append(f"      error: {compact(err)}")
        if res["parse_error"]:
            out.append(f"      parse_error: {res['parse_error']}")
            out.append("      stdout: " + res["stdout"][-4000:].replace("\n", "\n      "))
        if res["stderr"].strip():
            out.append("      stderr: " + res["stderr"].strip()[-4000:].replace("\n", "\n      "))
        out += format_findings(res["findings"])
    tv = case.get("text_verdict")
    if tv:
        out.append(f"  text verdict (rc={tv['rc']}):")
        out += ["    | " + l for l in tv["stdout"].rstrip("\n").split("\n")]
    out.append(f"  world transcript ({len(case['transcript'])} exchanges):")
    for t in case["transcript"][-40:]:
        out.append("    " + compact({k: v for k, v in t.items() if k != "t"}))
    if case["scryd_log"].strip():
        out.append("  scryd.log tail:")
        out += ["    | " + l for l in case["scryd_log"].rstrip("\n").split("\n")[-60:]]
    return out


def matrix(rows):
    head = f"{'case':<20} {'expected':<42} {'observed':<42} {'causal action':<22} {'credit':<6} {'verdict':<10} {'secs':>6}"
    out = [head, "-" * len(head)]
    for r in rows:
        out.append(f"{r['slug']:<20} {r['expected']:<42} {r['observed']:<42} {r['causal']:<22} "
                   f"{'yes' if r['credit'] else 'NO':<6} {r['verdict']:<10} {r['elapsed']:>6.1f}")
    return out


def summary_line(rows, failed, total_cases):
    defects = [r for r in rows if r["slug"] != "clean"]
    tp = sum(1 for r in defects if r["credit"])
    clean = [r for r in rows if r["slug"] == "clean"]
    fp = sum(1 for r in clean if r.get("false_positives", 0) or not r["credit"])
    passed = total_cases - len(failed)
    status = "PASS" if not failed else "FAIL"
    clean_part = f"{fp}/{len(clean)} FP on clean" if clean else "clean not run"
    sweep_gaps = []
    matrix_gaps = []
    for r in rows:
        for ax in r.get("unverified_sweep") or []:
            if ax not in sweep_gaps:
                sweep_gaps.append(ax)
        for u in r.get("unverified_matrix") or []:
            tag = f"{u.get('variant', {}).get('axis')}={u.get('variant', {}).get('preset')}"
            if tag not in matrix_gaps:
                matrix_gaps.append(tag)
    gap_parts = []
    if sweep_gaps:
        gap_parts.append("sweep=[" + ",".join(sweep_gaps) + "]")
    if matrix_gaps:
        gap_parts.append("matrix=[" + ",".join(matrix_gaps) + "]")
    gap_text = ("; unverified " + " ".join(gap_parts)) if gap_parts else ""
    glass = "stage=glass UNVERIFIED (deferred to Slice 6)"
    return (f"integration-calibration: {status} ({passed}/{total_cases}: {tp}/{len(defects)} TP, {clean_part}; "
            f"stage=layout verified{gap_text}; {glass})")


def resolve(path):
    p = Path(path)
    return p if p.is_absolute() else (REPO / p)


def main(argv):
    ap = argparse.ArgumentParser(prog="run_calibration.py")
    ap.add_argument("--scry", default="build/scry")
    ap.add_argument("--scryd", default="build/scryd")
    ap.add_argument("--probe-dylib", default="src/probe/build/libscry_probe.dylib")
    ap.add_argument("--seeded-app", default="examples/seeded-app/build/seeded-app")
    ap.add_argument("--case", action="append", default=[], metavar="SLUG")
    ap.add_argument("--verbose", action="store_true")
    args = ap.parse_args(argv)
    for name in ("scry", "scryd", "probe_dylib", "seeded_app"):
        setattr(args, name, resolve(getattr(args, name)).resolve())
    missing = [f"--{n.replace('_', '-')} {getattr(args, n)}" for n in ("scry", "scryd", "probe_dylib", "seeded_app")
               if not getattr(args, n).is_file()]
    if missing:
        print("integration-calibration: FAIL (missing artifacts: " + "; ".join(missing) + ")")
        return 1
    manifest, entries = load_manifest()
    known = [e["slug"] for e in entries]
    unknown = [s for s in args.case if s not in known]
    if unknown:
        print(f"integration-calibration: FAIL (unknown --case {', '.join(unknown)}; known: {', '.join(known)})")
        return 1
    if args.case:
        entries = [e for e in entries if e["slug"] in args.case]
    forbidden = {strip_code(c["symbol"]) for c in manifest["clean"]["forbidden_codes"]}
    if len(forbidden) != 31:
        print(f"integration-calibration: FAIL (manifest lists {len(forbidden)} forbidden codes, expected 31)")
        return 1
    tmp = Path(tempfile.mkdtemp(prefix="scry-cal-", dir="/tmp")).resolve()
    world = None
    rows, failed, out = [], [], []
    try:
        upstream = tmp / "up.sock"
        if len(str(upstream).encode()) > SUN_PATH_MAX:
            raise RuntimeError(f"upstream socket path too long: {upstream}")
        world = CalibrationWorld(str(upstream), manifest["world_protocol"])
        (tmp / "world.toml").write_text(f'[unix]\n"{LOGICAL_SOCKET}" = "{upstream}"\n')
        runner = Runner(args, tmp, world)
        for index, entry in enumerate(entries, 1):
            case = runner.run_case(index, entry)
            row, problems = score(case, forbidden)
            rows.append(row)
            if args.verbose:
                print(f"  {'PASS' if not problems else 'FAIL'} {row['slug']:<20} {row['elapsed']:6.1f}s "
                      f"findings={row['findings']} verdict={row['verdict']} text_verdict_lines={case.get('text_verdict_lines', '-')}",
                      flush=True)
            if args.verbose and case["slug"] == "clean" and case.get("text_verdict"):
                print("  clean text verdict receipt:")
                print("\n".join("    | " + l for l in case["text_verdict"]["stdout"].rstrip("\n").split("\n")), flush=True)
            if problems:
                failed.append(case["slug"])
                out += diagnostics(case, problems)
    finally:
        if world:
            world.close()
        shutil.rmtree(tmp, ignore_errors=True)
    if out:
        print("\n".join(out))
    if args.verbose or failed:
        print("\n".join(matrix(rows)))
        for r in rows:
            if r.get("unverified_sweep"):
                print(f"unverified sweep axes on {r['slug']}: " + ", ".join(r["unverified_sweep"]))
            if r.get("unverified_matrix"):
                items = [f"{u.get('variant', {}).get('axis')}={u.get('variant', {}).get('preset')} ({u.get('reason')})"
                         for u in r["unverified_matrix"]]
                print(f"unverified matrix variants on {r['slug']}: " + "; ".join(items))
        glass = [e["slug"] for e in entries if "glass" in e["required_stages"]]
        print("stage=glass UNVERIFIED (deferred to Slice 6): no glass-stage replay ran"
              + (f"; required by {', '.join(glass)}" if glass else ""))
    print(summary_line(rows, failed, len(entries)))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
