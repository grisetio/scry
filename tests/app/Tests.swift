import Foundation

@main
struct Tests {
    static let vm = """
    {"protocol":"scry-vm","version":1,"ready_cold_boot":true,"ready_warm_restore":false,
     "host":{"vz_supported":true,"entitlement_checked":true,"entitlement_virtualization":true,"apfs_clone_supported":true},
     "golden":{"dir_exists":true,"has_disk":true,"has_aux":true,"has_hardware_model":true,"hardware_model_supported":true},
     "slots":{"available":2},"observed":[]}
    """

    static let glass = """
    {"v":1,"type":"doctor","tool":"scry-glassd","ok":false,"mode":"host-lease",
     "tcc":{"accessibility":false,"post_event":false,"listen_event":true,"screen_recording":true,"probed":true}}
    """

    static let build = Bundle.main.executableURL!.resolvingSymlinksInPath().deletingLastPathComponent()
    static let app = build.appendingPathComponent("Scry")
    static let scratch = build.appendingPathComponent(UUID().uuidString)
    static let verbose = CommandLine.arguments.contains("--verbose")

    static func check(_ condition: @autoclosure () throws -> Bool, _ message: String) throws {
        guard try condition() else { throw CheckFailure(message) }
        if verbose { print("ok: \(message)") }
    }

    static func run(_ binary: URL, _ args: [String], accepting codes: [Int32] = [0]) throws -> Data {
        let task = Process()
        task.executableURL = binary
        task.arguments = args
        let output = Pipe()
        task.standardOutput = output
        if codes == [2] { task.standardError = output }
        try task.run()
        let data = try output.fileHandleForReading.readToEnd() ?? Data()
        task.waitUntilExit()
        guard task.terminationReason == .exit, codes.contains(task.terminationStatus) else {
            throw CheckFailure("\(binary.path) \(args) exited \(task.terminationStatus): \(String(decoding: data, as: UTF8.self))")
        }
        return data
    }

    static func permissions() throws {
        for mask in 0..<16 {
            let grants = Set(Permission.allCases.enumerated().compactMap { mask & (1 << $0.offset) != 0 ? $0.element : nil })
            var state = Permissions(preview: nil) { grants }
            try check(!state.shouldPoll && state.complete == (mask == 15), "hidden state \(mask)")
            state.visible = true
            try check(state.shouldPoll == (mask != 15), "visible state \(mask)")
            for permission in Permission.allCases {
                var prompted: [Permission] = []
                state.request(permission) { prompted.append($0) }
                try check(prompted == (grants.contains(permission) ? [] : [permission]) && state.grants == grants,
                          "request never grants \(permission.rawValue) in state \(mask)")
            }
            try check(state.screenRequested == !grants.contains(.screenRecording), "relaunch note \(mask)")
            state.refresh { Set(Permission.allCases) }
            try check(state.complete && !state.shouldPoll, "stop on grant \(mask)")
            state.refresh { [] }
            try check(state.shouldPoll, "resume on revocation \(mask)")
            state.visible = false
            try check(!state.shouldPoll, "stop on close \(mask)")
        }
        for scenario in Preview.allCases {
            var calls = 0
            var state = Permissions(preview: scenario) { calls += 1; return [] }
            state.visible = true
            state.refresh { calls += 1; return [] }
            try check(state.grants == scenario.grants && !state.shouldPoll, "preview \(scenario.rawValue)")
            for permission in Permission.allCases { state.request(permission) { _ in calls += 1 } }
            try check(calls == 0 && state.complete, "preview never touches TCC")
        }
    }

    static func doctors() throws {
        try check(try GlassDoctor.grants(from: Data(glass.utf8)) == [.screenRecording, .inputMonitoring],
                  "negative glass doctor is still a valid preflight")
        for (old, new) in [("scry-glassd", "other"), ("doctor", "hello"), ("\"v\":1", "\"v\":2"),
                           ("\"probed\":true", "\"probed\":false"), ("true", "1"), ("listen_event", "other")] {
            let data = Data(glass.replacingOccurrences(of: old, with: new).utf8)
            try check((try? GlassDoctor.grants(from: data)) == nil, "reject unverified glass \(old)")
        }
        let healthy = try VMDoctor.parse(Data(vm.utf8))
        try check(healthy.passed && healthy.checks.count == 5, "cold boot checks, warm restore optional")
        for key in ["vz_supported", "entitlement_checked", "entitlement_virtualization", "apfs_clone_supported",
                    "dir_exists", "has_disk", "has_aux", "has_hardware_model", "hardware_model_supported", "ready_cold_boot"] {
            let data = Data(vm.replacingOccurrences(of: "\"\(key)\":true", with: "\"\(key)\":false").utf8)
            try check(try !VMDoctor.parse(data).passed, "block VM on \(key)")
        }
        let busy = Data(vm.replacingOccurrences(of: "\"available\":2", with: "\"available\":0").utf8)
        try check(try VMDoctor.parse(busy).summary == "Busy", "no VM slots")
        for (old, new) in [("scry-vm", "other"), ("version", "v"), ("has_disk", "disk"),
                           ("true", "\"true\""), ("\"available\":2", "\"available\":-1")] {
            let data = Data(vm.replacingOccurrences(of: old, with: new).utf8)
            try check((try? VMDoctor.parse(data)) == nil, "reject invalid VM \(old)")
        }
        let binary = build.appendingPathComponent("AppTests")
        try check(VMStatus.read(binary) == .report(healthy), "doctor subprocess arguments and pipe")
        for (name, failure) in [("slow", "Check failed"), ("malformed", "Invalid report"),
                                ("failed", "Check failed"), ("huge", "Report too large")] {
            let helper = scratch.appendingPathComponent(name)
            try FileManager.default.linkItem(at: binary, to: helper)
            let result = VMStatus.read(helper, timeout: name == "slow" ? 0.2 : 5)
            try check(result == .unavailable(failure), "doctor \(name): \(result.summary)")
        }
        try check(VMStatus.read(scratch.appendingPathComponent("missing")) == .unavailable("Can’t start scry-vmd"),
                  "missing helper")
    }

    static func installation() throws {
        let files = FileManager.default
        let directory = scratch.appendingPathComponent("Scry user's $tools")
        try files.createDirectory(at: directory, withIntermediateDirectories: false)
        let gui = directory.appendingPathComponent("ScryApp")
        let cli = directory.appendingPathComponent("scry")
        try files.linkItem(at: app, to: gui)
        try files.linkItem(at: gui, to: cli)
        try check(Installation(executable: gui).cli == nil, "never mistake the GUI for scry on case-insensitive APFS")
        try files.removeItem(at: cli)
        for name in ["scry", "scryd", "libscry_probe.dylib", "scry-vmd"] {
            try files.linkItem(at: build.appendingPathComponent("AppTests"), to: directory.appendingPathComponent(name))
        }
        let installed = Installation(executable: gui)
        try check(installed.cli == cli && installed.vm != nil && installed.missingLayoutTools.isEmpty, "bundle lookup")
        let lib = directory.deletingLastPathComponent().appendingPathComponent("lib")
        try files.createDirectory(at: lib, withIntermediateDirectories: false)
        try files.moveItem(at: directory.appendingPathComponent("libscry_probe.dylib"),
                           to: lib.appendingPathComponent("libscry_probe.dylib"))
        try check(Installation(executable: gui).missingLayoutTools.isEmpty, "packaged probe in Contents/lib")
        let command = installed.pathCommand ?? ""
        try check(command.contains("user'\\''s $tools"), "quote shell metacharacters")
        let commandResult = try run(URL(fileURLWithPath: "/bin/sh"), ["-c", command + "; command -v scry"])
        try check(String(decoding: commandResult, as: UTF8.self) == cli.path + "\n", "PATH resolves the bundled CLI")
        let repo = scratch.appendingPathComponent("apps/ScryApp/build")
        try files.createDirectory(at: repo, withIntermediateDirectories: true)
        try files.linkItem(at: app, to: repo.appendingPathComponent("Scry"))
        let repoCLI = scratch.appendingPathComponent("build/scry")
        try files.createDirectory(at: repoCLI.deletingLastPathComponent(), withIntermediateDirectories: false)
        try files.linkItem(at: cli, to: repoCLI)
        try check(Installation(executable: repo.appendingPathComponent("Scry")).cli == repoCLI, "repo fallback")
    }

    static func contrast() throws {
        func luminance(_ rgb: Int) -> Double {
            func channel(_ shift: Int) -> Double {
                let x = Double((rgb >> shift) & 255) / 255
                return x <= 0.04045 ? x / 12.92 : pow((x + 0.055) / 1.055, 2.4)
            }
            return 0.2126 * channel(16) + 0.7152 * channel(8) + 0.0722 * channel(0)
        }
        for dark in [false, true] {
            for high in [false, true] {
                let palette = Palette(dark: dark, increasedContrast: high)
                var pairs = [(0xFFFFFF, palette.action)]
                for background in [palette.background, palette.surface] {
                    pairs += [palette.text, palette.detail, palette.success].map { ($0, background) }
                }
                let ratios = pairs.map { pair in
                    let a = luminance(pair.0), b = luminance(pair.1)
                    return (max(a, b) + 0.05) / (min(a, b) + 0.05)
                }
                try check(ratios.allSatisfy { $0 >= 7 },
                          "palette dark=\(dark), increased=\(high), minimum contrast \(ratios.min()!)")
            }
        }
    }

    static func artifacts() throws {
        let report = try run(app, ["--self-check"])
        try check(String(decoding: report, as: UTF8.self).contains("passed"), "executable self-check")
        for invalid in [["--preview-state"], ["--preview-state", "unknown"],
                        ["--preview-state", "all-granted", "--list-permissions"]] {
            let rejection = try run(app, invalid, accepting: [2])
            try check(String(decoding: rejection, as: UTF8.self).hasPrefix("usage:"), "reject \(invalid)")
        }
        let tcc = try run(app, ["--list-permissions"])
        let values = try JSONDecoder().decode([String: Bool].self, from: tcc)
        try check(values["probed"] == true && Set(values.keys) == Set(Permission.allCases.map(\.rawValue) + ["probed"]),
                  "complete boolean preflight report")
        if verbose { print(String(decoding: tcc, as: UTF8.self)) }
        _ = try run(URL(fileURLWithPath: "/usr/bin/codesign"), ["--verify", "--strict", app.path])
        let load = try run(URL(fileURLWithPath: "/usr/bin/otool"), ["-l", app.path])
        try check(String(decoding: load, as: UTF8.self).contains("minos 15.0\n"), "macOS 15.0 deployment target")
        let iconset = scratch.appendingPathComponent("AppIcon.iconset")
        _ = try run(URL(fileURLWithPath: "/usr/bin/iconutil"),
                    ["-c", "iconset", "-o", iconset.path, build.appendingPathComponent("AppIcon.icns").path])
        for n in [16, 32, 128, 256, 512] {
            for scale in [1, 2] {
                let filename = "icon_\(n)x\(n)\(scale == 2 ? "@2x" : "").png"
                let png = try Data(contentsOf: iconset.appendingPathComponent(filename))
                let dimensions = png.dropFirst(16).prefix(8).map(Int.init)
                let size = n * scale
                let encoded = [0, 0, size >> 8, size & 255]
                try check(dimensions == encoded + encoded, filename)
            }
        }
    }

    static func liveDoctors() throws {
        let repo = build.deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
        let doctor = ["--doctor", "--json"]
        let vm = try run(repo.appendingPathComponent("src/vm/build/scry-vmd"),
                         doctor + ["--state-dir", scratch.path, "--golden-dir", scratch.appendingPathComponent("absent").path])
        try check(try !VMDoctor.parse(vm).passed, "real VM doctor without a golden image")
        let glass = try run(repo.appendingPathComponent("src/glass/build/scry-glassd"),
                            doctor + ["--mode", "host-lease"], accepting: [0, 1])
        let grants = try GlassDoctor.grants(from: glass)
        print("glass doctor: \(grants.count) of 4 permissions observed for the helper")
    }

    static func main() {
        let args = Array(CommandLine.arguments.dropFirst())
        if args == ["--doctor", "--json"] {
            switch URL(fileURLWithPath: CommandLine.arguments[0]).lastPathComponent {
            case "slow": Thread.sleep(forTimeInterval: 3)
            case "malformed": print("{}"); return
            case "failed": print(vm); exit(1)
            case "huge": print(String(repeating: " ", count: 65537)); return
            default: break
            }
            print(vm)
            return
        }
        let allowed: Set<String> = ["--verbose", "--doctors"]
        let unknown = args.filter { !allowed.contains($0) }
        if !unknown.isEmpty {
            FileHandle.standardError.write(Data("usage: AppTests [--verbose] [--doctors]\n".utf8))
            exit(2)
        }
        do {
            try FileManager.default.createDirectory(at: scratch, withIntermediateDirectories: false)
            defer { try? FileManager.default.removeItem(at: scratch) }
            try SelfCheck.run()
            try permissions()
            try doctors()
            try installation()
            try contrast()
            try artifacts()
            if args.contains("--doctors") { try liveDoctors() }
            print("app: passed model, doctor, CLI, palette, signing, deployment and icon checks")
        } catch {
            FileHandle.standardError.write(Data("app: FAIL: \(error)\n".utf8))
            exit(1)
        }
    }
}
