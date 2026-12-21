import argparse
import json
from pathlib import Path
import subprocess
import tempfile


root = Path(__file__).resolve().parents[2]
build = root / "apps" / "ScryApp" / "build"
permissions = {"accessibility", "post_event", "screen_recording", "listen_event"}
scenarios = {"all-denied": set(), "partial": {"accessibility", "post_event"}, "all-granted": permissions}


def require(condition, detail):
    if not condition:
        raise AssertionError(detail)


def preview(scry, scenario):
    scry("open", build / "Scry", "--stage", "layout", "--probe-dylib", build / "probe/libscry_probe.dylib",
         "--", "--preview-state", scenario)

    def tree():
        data = scry("see")
        nodes = [node for node in data["elements"] if node["identifier"]]
        index = {node["identifier"]: node for node in nodes}
        require(data["ax_warmed"] and len(index) == len(nodes), nodes)
        return index

    return tree


def test_preview(scry, scenario, grants):
    tree = preview(scry, scenario)
    nodes = tree()
    for name in ("scry.preview", "scry.recheck", "stage.layout", "stage.glass", "stage.glass.vm", "cli.path", "cli.copy"):
        require(nodes[name]["visible"], nodes[name])
    for key in ("host.service", "host.launch", "host.signing", "host.display", "host.lock",
                "host.console", "host.lease", "host.fidelity", "auth.sessions", "stage.glass.availability"):
        require(key in nodes, (key, list(nodes)))
    require(nodes["host.lock"]["value"] == "Screen lock, Unknown", nodes["host.lock"])
    require("auth.empty" in nodes and "auth.pending" not in nodes, nodes)
    require(nodes["stage.layout.status"]["value"] == "Ready", nodes)
    require(nodes["stage.glass.host"]["value"] == f"Host, {len(grants)} of 4 allowed", nodes)
    for name in permissions:
        row = "permission." + name
        expected = "Allowed" if name in grants else "Not allowed"
        require(nodes[row]["visible"] and nodes[row + ".status"]["value"] == expected, nodes[row])
        for action in (".allow", ".settings"):
            if name in grants:
                require(row + action not in nodes, row + action)
            else:
                button = nodes[row + action]
                require(button["role"] == "AXButton" and button["enabled"] and button["visible"], button)
    matrix = scry("matrix", "--axes", "appearance,contrast")
    cells = {(c["matrix"]["axis"], c["matrix"]["preset"]) for c in matrix["cells"] if c["frame"]["matrix_applied"]}
    require(not matrix["unverified"] and cells == {
        ("appearance", "light"), ("appearance", "dark"), ("contrast", "normal"), ("contrast", "high")
    }, matrix)
    scry("click", "id:stage.glass.vm")
    nodes = tree()
    for key in ("virtualization", "entitlement", "apfs", "golden", "slot"):
        require(nodes["vm." + key]["visible"], key)
    expected_image = "Passed" if scenario == "all-granted" else "Missing"
    require(nodes["vm.golden"]["value"] == "Golden image, " + expected_image, nodes["vm.golden"])
    scry("click", "id:stage.glass.vm")
    if scenario == "all-denied":
        for count, name in enumerate(("screen_recording", "accessibility", "post_event", "listen_event"), 1):
            scry("click", f"id:permission.{name}.allow")
            nodes = tree()
            require(nodes["screen.relaunch"]["visible"] and nodes["screen.relaunch.note"]["visible"], nodes)
            require(nodes["stage.glass.host"]["value"] == f"Host, {count} of 4 allowed", nodes)
            require(f"permission.{name}.allow" not in nodes, nodes)
        scry("click", "id:scry.recheck")
        restored = tree()
        require("screen.relaunch" not in restored and restored["stage.glass.host"]["value"] == "Host, 0 of 4 allowed",
                restored)
    scry("verdict")
    scry("close")


def test_consent(scry, scenario):
    tree = preview(scry, scenario)

    def click(identifier):
        scry("click", "id:" + identifier)
        return tree()

    def revoke(nodes):
        grants = [key for key in nodes if key.startswith("auth.revoke.")]
        require(len(grants) == 1, nodes)
        return click(grants[0])

    nodes = tree()
    if scenario == "consent-pending":
        for name in ("pending", "caller", "executable", "session", "target", "mode", "ttl", "once", "timed", "deny"):
            require(nodes["auth." + name]["visible"], nodes["auth." + name])
        require("Example.app" in nodes["auth.target"]["value"], nodes["auth.target"])
        require("deny-default" in nodes["auth.mode"]["value"], nodes["auth.mode"])
        require("auth.empty" in click("auth.deny"), "denied request retained")
        click("scry.recheck")
        once = click("auth.once")
        require("auth.pending" not in once and "auth.empty" in revoke(once), once)
        click("scry.recheck")
        timed = click("auth.timed")
        require(any(key.startswith("auth.remaining.") and "Timed" in item["value"] for key, item in timed.items()), timed)
        require("auth.empty" in revoke(timed), "timed grant retained")
    else:
        require(nodes["auth.active"]["visible"] and nodes["auth.stop"]["visible"], nodes)
        stopped = click("auth.stop")
        require("auth.active" not in stopped and "auth.empty" in revoke(stopped), stopped)
        active = click("scry.recheck")
        revoked = revoke(active)
        require("auth.active" not in revoked and "auth.empty" in revoked, revoked)
    scry("verdict")
    scry("close")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--verbose", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="ui.", dir="/tmp") as temp:
        command = [root / "build/scry", "--json", "--state-dir", temp, "--socket", Path(temp) / "ui.sock",
                   "--session", "preview"]

        def scry(*args_):
            result = subprocess.run(command + list(args_), stdout=subprocess.PIPE, text=True, timeout=30)
            if result.returncode:
                log = Path(temp) / "scryd.log"
                detail = log.read_text(errors="replace") if log.exists() else ""
                raise RuntimeError(f"scry {args_} failed ({result.returncode}): {result.stdout}\n{detail}")
            reply = json.loads(result.stdout)
            require(reply["ok"], reply)
            if args.verbose:
                print(reply["result"]["summary"])
                for finding in reply["result"].get("findings", []):
                    print(f"{finding['severity']}: {finding['code']}: {finding['summary']}")
                if args_[0] == "verdict":
                    ledger = reply["result"]["fidelity"]
                    print(f"{ledger['stamp']} verified={ledger['verified']} unverified={ledger['unverified']}")
            return reply["result"]["data"]

        try:
            for scenario, grants in scenarios.items():
                test_preview(scry, scenario, grants)
            for scenario in ("consent-pending", "session-active"):
                test_consent(scry, scenario)
            require(not list(Path(temp).rglob("glass-host.*")), "preview created live host files")
        finally:
            if (Path(temp) / "ui.sock").exists():
                scry("shutdown")
    print("app UI: 5 layout previews, 12 appearance/contrast captures, VM details, simulated requests, consent, stop and revoke passed")
    print("Not tested: live prompts, guest boot, Glass sessions, status bar, compositing, VoiceOver or system motion settings")


if __name__ == "__main__":
    main()
