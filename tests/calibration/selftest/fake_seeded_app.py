#!/usr/bin/env python3
from __future__ import annotations

import json
import os
import socket
import sys


FAULT = os.environ.get("SCRY_FAKE_FAULT", "")

DEFECTS = [
    ("subpixel-blur", "SCRY_DEFECT_SUBPIXEL_BLUR", 13, [], "cal.divider.hairline"),
    ("one-frame-flash", "SCRY_DEFECT_TRANSIENT_FLASH", 7, [], "cal.flash.surface"),
    ("sibling-overlap", "SCRY_DEFECT_SIBLING_OVERLAP", 9, [], "cal.action.secondary"),
    ("low-contrast", "SCRY_DEFECT_LOW_CONTRAST", 16, [], "cal.contrast.label"),
    ("clipped-descender", "SCRY_DEFECT_CLIPPED_GLYPH", 12, [("SCRY_DEFECT_ANCESTOR_CLIP", 10)], "cal.descender.label"),
    ("main-thread-stall", "SCRY_DEFECT_MAIN_THREAD_STALL", 22, [], "cal.action.primary"),
    ("view-leak", "SCRY_DEFECT_RESOURCE_LEAK", 27, [], "cal.poll.list"),
    ("view-churn", "SCRY_DEFECT_VIEW_CHURN", 19, [("SCRY_DEFECT_TOOLTIP_DROP", 20)], "cal.poll.list"),
    ("off-main-ui", "SCRY_DEFECT_MAIN_THREAD_VIOLATION", 29, [], "cal.poll.list"),
    ("color-only-status", "SCRY_DEFECT_COLOR_ONLY_SIGNAL", 17, [], "cal.status.indicator"),
    (
        "modal-tracking-race",
        "SCRY_DEFECT_TARGET_MOVED_RACE",
        4,
        [("SCRY_DEFECT_MODAL_DEADLOCK", 25), ("SCRY_DEFECT_STATE_REVERSAL", 6)],
        "cal.action.modal",
    ),
    ("stale-async-reply", "SCRY_DEFECT_STATE_REVERSAL", 6, [], "cal.async.status"),
    ("broken-undo", "SCRY_DEFECT_NO_EFFECT", 1, [("SCRY_DEFECT_STATE_REVERSAL", 6)], "cal.action.undo"),
]
SLUGS = [d[0] for d in DEFECTS]
REQUESTS = [
    {"id": 1, "method": "state.apply", "params": {"seq": 1, "value": "slow-1", "kind": "slow"}},
    {"id": 2, "method": "state.apply", "params": {"seq": 2, "value": "fast-2", "kind": "fast"}},
    {"id": 3, "method": "poll.tick", "params": {"tick": 1}},
]


class UsageError(Exception):
    pass


def usage(message: str) -> int:
    sys.stderr.write(f"fake-seeded-app: {message}\n")
    return 2


def list_defects() -> dict:
    entries = []
    for index, (slug, primary, value, secondary, target) in enumerate(DEFECTS, 1):
        if FAULT == "wrong-primary" and slug == "view-churn":
            primary, value = "SCRY_DEFECT_TOOLTIP_DROP", 20
        entries.append(
            {
                "id": index,
                "slug": slug,
                "primary_code": primary,
                "primary_code_value": value,
                "secondary_codes": [s for s, _ in secondary],
                "secondary_code_values": [v for _, v in secondary],
                "target_id": target,
                "summary": f"seeded {slug}",
            }
        )
    return {"app": "seeded-app", "schema_version": 1, "clean_mode": "clean", "defects": entries}


def exchange(path: str) -> list[dict]:
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.settimeout(10)
    sock.connect(path)
    stream = sock.makefile("rwb")
    replies: list[dict] = []
    if FAULT == "serial-rpc":
        for request in REQUESTS:
            stream.write((json.dumps(request, sort_keys=True) + "\n").encode())
            stream.flush()
            replies.append(json.loads(stream.readline()))
    else:
        for request in REQUESTS:
            stream.write((json.dumps(request, sort_keys=True) + "\n").encode())
        stream.flush()
        for _ in REQUESTS:
            replies.append(json.loads(stream.readline()))
    sock.close()
    return replies


def run_case(slug: str, replies: list[dict]) -> dict:
    applied_seq, applied_value = 0, "idle"
    rows = 0
    stale_guard = slug != "stale-async-reply" and FAULT != "no-stale-guard"
    for reply in replies:
        result = reply["result"]
        if "seq" in result:
            if stale_guard and result["seq"] < applied_seq:
                continue
            applied_seq, applied_value = result["seq"], result["value"]
        else:
            rows = len(result["rows"])
    want = (1, "slow-1") if slug == "stale-async-reply" else (2, "fast-2")
    passed = (applied_seq, applied_value) == want and rows == 3
    return {
        "case": slug,
        "passed": passed,
        "metrics": {"applied_seq": applied_seq, "applied_value": applied_value, "poll_row_count": rows},
        "detail": "model verified; UI not exercised",
    }


def self_check(mode: str, cases: list[str], scale: float, world: str | None) -> dict:
    if world is not None:
        replies = exchange(world)
    else:
        replies = [
            {"id": 2, "result": {"seq": 2, "value": "fast-2", "status": "ok"}},
            {"id": 1, "result": {"seq": 1, "value": "slow-1", "status": "ok"}},
            {"id": 3, "result": {"tick": 1, "rows": [{}, {}, {}]}},
        ]
    checks = [run_case(c, replies) for c in cases]
    if FAULT == "drop-case" and len(checks) > 1:
        checks.pop()
    return {
        "app": "seeded-app",
        "schema_version": 1,
        "mode": mode,
        "requested_backing_scale": scale,
        "window_server_touched": FAULT == "touch-window-server",
        "runtime_oracles_verified": False,
        "world_socket_tested": world is not None,
        "passed": all(c["passed"] for c in checks),
        "checks": checks,
    }


def main(argv: list[str]) -> int:
    command = "launch"
    clean = False
    check_all = False
    slugs: list[str] = []
    scale = 2.0
    world: str | None = None
    args = iter(argv)
    try:
        for flag in args:
            if flag in ("--list-defects", "--self-check"):
                command = flag
            elif flag == "--all":
                check_all = True
            elif flag == "--offscreen" or flag == "--verbose":
                pass
            elif flag in ("--mode", "--defect", "--defects", "--backing-scale", "--world-socket", "--poll-interval-ms", "--modal-timeout-ms"):
                value = next(args, None)
                if value is None:
                    raise UsageError(f"{flag} needs a value")
                if flag == "--mode":
                    if value != "clean":
                        raise UsageError("--mode must be clean")
                    clean = True
                elif flag == "--defect":
                    slugs.append(value)
                elif flag == "--defects":
                    slugs += value.split(",")
                elif flag == "--backing-scale":
                    scale = float(value)
                    if not 1.0 <= scale <= 4.0 and FAULT != "accept-bad-scale":
                        raise UsageError("--backing-scale outside [1, 4]")
                elif flag == "--world-socket":
                    world = value
                    if not 1 <= len(value.encode()) <= 103:
                        raise UsageError("--world-socket too long")
            else:
                raise UsageError(f"unknown option {flag}")
        if clean and slugs:
            raise UsageError("--mode clean conflicts with --defect")
        fallback = os.environ.get("SCRY_CALIBRATION_DEFECTS", "")
        if command != "--list-defects" and not clean and not slugs and fallback and FAULT != "ignore-env-defects":
            slugs = fallback.split(",")
        unknown = [s for s in slugs if s not in SLUGS]
        if unknown:
            raise UsageError(f"unknown defect {unknown[0]}")
    except (UsageError, ValueError) as exc:
        return usage(str(exc))
    if command == "--list-defects":
        print(json.dumps(None if FAULT == "null-output" else list_defects()))
        return 0
    if command == "--self-check":
        if check_all or (not clean and not slugs):
            doc = self_check("all", ["clean"] + SLUGS, scale, world)
        elif clean:
            doc = self_check("clean", ["clean"], scale, world)
        else:
            doc = self_check("defect", slugs, scale, world)
        print(json.dumps(None if FAULT == "null-output" else doc))
        return 0 if doc["passed"] else 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
