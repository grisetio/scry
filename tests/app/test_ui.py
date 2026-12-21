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


def test_preview(scry, scenario, grants):
    scry("open", build / "Scry", "--stage", "layout", "--", "--preview-state", scenario)

    def tree():
        data = scry("see")
        nodes = [node for node in data["elements"] if node["identifier"]]
        index = {node["identifier"]: node for node in nodes}
        require(data["ax_warmed"] and len(index) == len(nodes), nodes)
        return index

    nodes = tree()
    for name in ("scry.preview", "scry.recheck", "stage.layout", "stage.glass", "stage.glass.vm", "cli.path", "cli.copy"):
        require(nodes[name]["visible"], nodes[name])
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
    scry("close")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--verbose", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="ui.", dir=build) as temp:
        command = [root / "build/scry", "--json", "--state-dir", temp, "--socket", Path(temp) / "ui.sock",
                   "--session", "preview"]

        def scry(*args_):
            result = subprocess.run(command + list(args_), stdout=subprocess.PIPE, text=True, timeout=30)
            if result.returncode:
                raise RuntimeError(f"scry {args_} failed ({result.returncode}): {result.stdout}")
            reply = json.loads(result.stdout)
            require(reply["ok"], reply)
            if args.verbose:
                print(reply["result"]["summary"])
            return reply["result"]["data"]

        try:
            for scenario, grants in scenarios.items():
                test_preview(scry, scenario, grants)
        finally:
            scry("shutdown")
    print("app UI: 3 layout previews, 12 appearance/contrast captures, VM details, 4 simulated requests and reset passed")
    print("Not tested: live prompts, guest boot, compositing, VoiceOver or system motion settings")


if __name__ == "__main__":
    main()
