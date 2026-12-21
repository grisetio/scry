import Foundation

#if !HOST_TEST
@main
#endif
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

    final class Clock: @unchecked Sendable {
        private let lock = NSLock()
        private var value: UInt64 = 10

        func read() -> UInt64 { lock.withLock { value } }
        func set(_ now: UInt64) { lock.withLock { value = now } }
    }

    static func rejects(_ expected: HostFailure, _ description: String, _ operation: () throws -> Void) throws {
        do {
            try operation()
            throw CheckFailure("Accepted \(description)")
        } catch let failure as HostFailure {
            try check(failure.code == expected.code, "\(description): \(failure.code)")
        }
    }

    static func authorization() throws {
        let clock = Clock()
        let store = AuthStore(clock: clock.read)
        let scope = SelfCheck.scope
        let first = try SelfCheck.approve(store, kind: .timed)
        let second = try SelfCheck.approve(store, kind: .once)
        try check(first.grant.grantId != second.grant.grantId && first.token != second.token, "independent credentials")
        try check(first.grant.request.requesterPath == "/tools/scry" && first.grant.request.requester.signingId == "io.griset.scry.scry"
                  && first.grant.scope.authorizedDaemon == SelfCheck.daemon, "CLI requester and daemon are distinct")
        try check(first.grant.createdNs == 10 && first.grant.expiresNs == 1_000_000_010, "monotonic grant deadline")
        try check(store.snapshot().grants.allSatisfy { $0.state == .approved }, "control disconnect leaves approved grants")
        for token in ["", "invalid", String(repeating: "0", count: 64), String(first.token.dropLast())] {
            try rejects(.required, "invalid token without reprompt") { _ = try store.authorized(token: token, scope: scope) }
        }
        try check(store.snapshot().pending.isEmpty, "no implicit consent")
        func changed(daemon: Principal = SelfCheck.daemon, name: String = "Example", target: String = "/example",
                     mode: AttachMode = .greybox, sandbox: SandboxMode = .denyDefault) -> GrantScope {
            GrantScope(authorizedDaemon: daemon, sessionName: name, targetBinary: target, attachMode: mode, sandboxMode: sandbox)
        }
        let mismatches = [changed(daemon: first.grant.request.requester),
                          changed(daemon: Principal(signingId: SelfCheck.daemon.signingId, teamId: "OTHER")),
                          changed(name: "Other"), changed(target: "/other"), changed(mode: .blackbox), changed(sandbox: .observe)]
        for bad in mismatches {
            try rejects(.scope, "token scope") { _ = try store.authorized(token: first.token, scope: bad) }
        }
        let id = first.grant.id
        try store.claim(id, scope: scope)
        try rejects(.busy, "single active session") { try store.claim(second.grant.id, scope: scope) }
        try check(try store.validateActive(id, scope: scope, reload: true) == first.grant.expiresNs, "timed reload preserves expiry")
        for bad in mismatches {
            try rejects(.scope, "reload scope") { _ = try store.validateActive(id, scope: bad, reload: true) }
        }
        let target = TargetIdentity(pid: 32, startSec: 123, startUsec: 7)
        try store.bind(target, to: id)
        try check(store.snapshot().active?.binding == target, "PID and start time bound")
        try store.bind(nil, to: id)
        try check(store.snapshot().active?.binding == nil, "reload clears old process")
        store.finish(id)
        try check(try store.authorized(token: first.token, scope: scope).state == .approved, "timed session disconnect")
        try store.claim(second.grant.id, scope: scope)
        try rejects(.required, "once reload") { _ = try store.validateActive(second.grant.id, scope: scope, reload: true) }
        store.finish(second.grant.id)
        try rejects(.required, "once reuse") { _ = try store.authorized(token: second.token, scope: scope) }
        try store.claim(id, scope: scope)
        let revoked = store.revoke(id)
        try check(revoked.count == 1 && revoked.active == id, "active revoke signals cancellation")
        try rejects(.revoked, "revoked reload") { _ = try store.validateActive(id, scope: scope, reload: true) }
        store.finish(id)
        try rejects(.revoked, "revoked token") { _ = try store.authorized(token: first.token, scope: scope) }
        let third = try SelfCheck.approve(store, kind: .timed)
        try store.claim(third.grant.id, scope: scope)
        clock.set(third.grant.expiresNs)
        try rejects(.expired, "expiry boundary") { _ = try store.validateActive(third.grant.id, scope: scope, reload: true) }
        store.finish(third.grant.id)
        try rejects(.expired, "expired token") { _ = try store.authorized(token: third.token, scope: scope) }
        try check(store.snapshot().grants.isEmpty, "no unusable grants listed")
        let denied = SelfCheck.request(.once)
        try store.enqueue(denied) { _ in }
        store.decide(denied.id, kind: .timed)
        try check(store.snapshot().grants.isEmpty, "once request cannot silently escalate")
        let pending = SelfCheck.request(.timed)
        try store.enqueue(pending) { _ in }
        clock.set(pending.deadlineNs)
        store.decide(pending.id, kind: .timed)
        try check(store.snapshot().grants.isEmpty, "late approval ignored")
        let inlineReq = PendingConsentRequest(requester: SelfCheck.daemon, requesterPath: "/Applications/Scry.app/Contents/MacOS/scryd",
                                              callerLabel: "Inline", scope: scope, kind: .once,
                                              ttlMS: 60_000, deadlineNs: clock.read() + 5_000_000_000, inline: true)
        try store.enqueue(inlineReq) { _ in }
        store.decide(inlineReq.id, kind: .timed)
        guard let inlineGrant = store.snapshot().grants.first else { throw CheckFailure("inline timed approval failed") }
        try store.claim(inlineGrant.id, scope: scope)
        try check(try store.validateActive(inlineGrant.id, scope: scope, reload: true) == inlineGrant.expiresNs, "inline timed reload while attached")
        store.finish(inlineGrant.id)
        try check(store.snapshot().grants.isEmpty, "inline timed grant closes on disconnect")
        let restarted = AuthStore(clock: clock.read)
        try rejects(.required, "restart forgets grants") { _ = try restarted.authorized(token: first.token, scope: scope) }
    }

    static func readiness() throws {
        let all = Set(Permission.allCases)
        let denied = HostReadiness.preview([])
        try check(!denied.permissionsReady && denied.available && denied.blockers.count == 4, "permissions independent of availability")
        let idle = HostReadiness.preview(all)
        try check(idle.permissionsReady && idle.available && idle.screenLock == "unknown" && idle.gaps.count == 1,
                  "missing lock key is an explicit gap")
        try check(idle.gui["lock_state_verified"] as? Bool == false && idle.lease.json["tap_demonstrated"] as? Bool == false
                  && HostReadiness.fidelity["verified"] as? [String] == [], "preflight does not prove a tap or live capabilities")
        var signals = idle.signals
        signals.screen_locked = 1
        let locked = HostReadiness(signals)
        try check(locked.permissionsReady && !locked.available && locked.screenLock == "locked"
                  && locked.blockers.first?.failure.code == "HOST_SESSION_LOCKED", "locked screen is unavailable")
        signals.screen_locked = 0
        signals.display_asleep = true
        try check(HostReadiness(signals).blockers.first?.failure.code == "HOST_DISPLAY_UNAVAILABLE", "sleep blocks sessions")
        signals.display_asleep = false
        signals.on_console = false
        try check(!HostReadiness(signals).available, "off-console blocks sessions")
        try check(!HostReadiness(idle.signals, compatible: false).available, "protocol mismatch")
        try check(!HostReadiness(idle.signals, rejection: .untrusted).available, "untrusted caller")
        try check(!HostReadiness.preview(all, active: true).available, "busy host lease")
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
                        ["--preview-state", "all-granted", "--list-permissions"],
                        ["--preview-state", "partial", "--background"], ["--preview-state", "all-denied", "--takeover"],
                        ["--dev-allow-adhoc-peer-dir"], ["--background", "--background"]] {
            let rejection = try run(app, invalid, accepting: [2])
            try check(String(decoding: rejection, as: UTF8.self).hasPrefix("usage:"), "reject \(invalid)")
        }
        let version = try run(app, ["--version"])
        try check(String(decoding: version, as: UTF8.self) == SCRY_APP_VERSION + "\n", "app version")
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
        let tcc = try run(app, ["--list-permissions"])
        let values = try JSONDecoder().decode([String: Bool].self, from: tcc)
        try check(values["probed"] == true && Set(values.keys) == Set(Permission.allCases.map(\.rawValue) + ["probed"]),
                  "complete boolean preflight report")
        if verbose { print(String(decoding: tcc, as: UTF8.self)) }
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
            try authorization()
            try readiness()
            try doctors()
            try installation()
            try contrast()
            try artifacts()
            if args.contains("--doctors") { try liveDoctors() }
            print("app: passed model, authorization, readiness, doctor, CLI, palette, signing, deployment and icon checks")
        } catch {
            FileHandle.standardError.write(Data("app: FAIL: \(error)\n".utf8))
            exit(1)
        }
    }
}

#if HOST_TEST
@main
struct HostTests {
    struct Client {
        let file: FileHandle
        let channel: HostChannel

        init(_ path: String) throws {
            let fd = socket(AF_UNIX, SOCK_STREAM, 0)
            guard fd >= 0 else { throw CheckFailure("socket") }
            file = FileHandle(fileDescriptor: fd, closeOnDealloc: true)
            channel = HostChannel(fd)
            var address = sockaddr_un()
            address.sun_family = sa_family_t(AF_UNIX)
            address.sun_len = UInt8(MemoryLayout<sockaddr_un>.size)
            withUnsafeMutableBytes(of: &address.sun_path) { $0.copyBytes(from: path.utf8) }
            let rc = withUnsafePointer(to: &address) { ptr in
                ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                    Darwin.connect(fd, $0, socklen_t(MemoryLayout<sockaddr_un>.size))
                }
            }
            guard rc == 0 else { throw CheckFailure("connect: \(String(cString: strerror(errno)))") }
        }

        func send(_ op: String, _ extra: JSONObject = [:], id: Int = 1) throws {
            var params: JSONObject = ["client_version": SCRY_APP_VERSION, "protocol_version": 1, "client_role": "daemon"]
            params.merge(extra) { _, rhs in rhs }
            try channel.send(["v": 1, "op": op, "params": params, "id": id])
        }

        func receive(error expected: String? = nil, id: Int = 1) throws -> JSONObject {
            var bytes = Data()
            while bytes.last != 10 {
                var ready = pollfd(fd: channel.fd, events: Int16(POLLIN), revents: 0)
                guard poll(&ready, 1, 5000) > 0 else { throw CheckFailure("Host did not reply") }
                var buffer = [UInt8](repeating: 0, count: 8192)
                let count = recv(channel.fd, &buffer, buffer.count, 0)
                guard count > 0 else { throw CheckFailure("Host disconnected") }
                bytes.append(buffer, count: count)
            }
            guard let reply = try JSONSerialization.jsonObject(with: bytes) as? JSONObject,
                  reply["v"] as? Int == 1, reply["id"] as? Int == id,
                  reply["ok"] as? Bool == (expected == nil) else { throw CheckFailure("Host response envelope") }
            if let expected {
                let error = reply["error"] as? JSONObject
                try Tests.check(error?["code"] as? String == expected && reply["data"] is NSNull, expected)
                return [:]
            }
            guard let data = reply["data"] as? JSONObject else { throw CheckFailure("No host response data") }
            return data
        }
    }

    @MainActor static func run() async throws {
        let root = "/tmp/scry-host-\(UUID().uuidString)"
        guard mkdir(root, 0o700) == 0 else { throw CheckFailure("Creating isolated socket directory") }
        defer { try? FileManager.default.removeItem(atPath: root) }
        let socket = root + "/glass-host.sock"
        guard setenv(SCRY_ENV_GLASS_HOST_SOCKET, socket, 1) == 0 else { throw CheckFailure("Setting test socket") }
        let cli = Tests.scratch.appendingPathComponent("scry")
        try FileManager.default.createDirectory(at: Tests.scratch, withIntermediateDirectories: false)
        defer { try? FileManager.default.removeItem(at: Tests.scratch) }
        let repo = Tests.build.appendingPathComponent("../../../..").standardizedFileURL
        try FileManager.default.copyItem(at: repo.appendingPathComponent("build/scry"), to: cli)
        let bundle = URL(fileURLWithPath: root).appendingPathComponent("Scry.app")
        let macOS = bundle.appendingPathComponent("Contents/MacOS")
        try FileManager.default.createDirectory(at: macOS, withIntermediateDirectories: true)
        try FileManager.default.createSymbolicLink(at: macOS.appendingPathComponent("ScryApp"),
                                                   withDestinationURL: Bundle.main.executableURL!.resolvingSymlinksInPath())
        let plist: [String: Any] = [
            "CFBundleExecutable": "ScryApp",
            "CFBundleIdentifier": "io.griset.scry",
            "CFBundleShortVersionString": SCRY_APP_VERSION
        ]
        let plistData = try PropertyListSerialization.data(fromPropertyList: plist, format: .xml, options: 0)
        try plistData.write(to: bundle.appendingPathComponent("Contents/Info.plist"))
        func command(_ args: String..., bundleOverride: String? = nil, expectFail: String? = nil) throws -> JSONObject {
            let process = Process()
            process.environment = ["HOME": root, SCRY_ENV_GLASS_HOST_SOCKET: socket,
                                   SCRY_ENV_APP_BUNDLE: bundleOverride ?? bundle.path,
                                   SCRY_ENV_DISABLE_DEFAULT_APP_DISCOVERY: "1"]
            process.executableURL = cli
            process.arguments = ["--json", "host"] + args
            let pipe = Pipe()
            process.standardOutput = pipe
            try process.run()
            let output = try pipe.fileHandleForReading.readToEnd() ?? Data()
            process.waitUntilExit()
            guard let reply = try JSONSerialization.jsonObject(with: output) as? JSONObject else {
                throw CheckFailure("scry host \(args): \(String(decoding: output, as: UTF8.self))")
            }
            if let code = expectFail {
                guard process.terminationStatus != 0, reply["ok"] as? Bool == false,
                      (reply["error"] as? JSONObject)?["code"] as? String == code else {
                    throw CheckFailure("scry host \(args) expected \(code): \(String(decoding: output, as: UTF8.self))")
                }
                return reply
            }
            guard process.terminationStatus == 0, reply["ok"] as? Bool == true,
                  let result = reply["result"] as? JSONObject,
                  let data = result["data"] as? JSONObject else {
                throw CheckFailure("scry host \(args): \(String(decoding: output, as: UTF8.self))")
            }
            return data
        }
        let app = try GlassHostService(identity: HostIdentity(devDirectory: nil))
        app.start()
        if let issue = app.issue { throw issue }
        var original = stat()
        var file = stat()
        try Tests.check(lstat(socket, &original) == 0 && original.st_mode & 0o777 == 0o600, "private host socket")
        try Tests.check(lstat(root + "/glass-host.json", &file) == 0 && file.st_mode & 0o777 == 0o600, "private metadata")
        let metadata = try JSONSerialization.jsonObject(with: Data(contentsOf: URL(fileURLWithPath: root + "/glass-host.json"))) as? JSONObject
        try Tests.check(metadata?["socket_path"] as? String == socket && metadata?["pid"] as? Int32 == getpid(), "owner metadata")
        let owner = try GlassHostService(identity: HostIdentity(devDirectory: Tests.build.path))
        owner.start()
        try Tests.check(owner.issue?.code == "HOST_INSTALLATION_MISMATCH" && lstat(socket, &file) == 0
                        && file.st_ino == original.st_ino, "secondary copy cannot replace listener")
        let first = try Client(socket)
        try first.send("host.status")
        let status = try first.receive()
        let tcc = status["tcc"] as? JSONObject
        let caller = status["caller"] as? JSONObject
        let fidelity = status["fidelity"] as? JSONObject
        try Tests.check(tcc?["probed"] as? Bool == true && caller?["transport_authorized"] as? Bool == false
                        && fidelity?["verified"] as? [String] == [], "diagnostics without authorization or fidelity claims")
        let diagnostics = try command("status")
        try Tests.check(diagnostics["peer_trusted"] as? Bool == true && diagnostics["transport_authorized"] as? Bool == false
                        && diagnostics["installation_match"] as? Bool == true,
                        "CLI authenticates diagnostics-only host with matched installation")
        _ = try command("status", bundleOverride: root + "/missing.app", expectFail: "HOST_APP_MISSING")
        try first.send("auth.list", id: 2)
        _ = try first.receive(error: "HOST_ADHOC_UNTRUSTED", id: 2)
        await app.relinquishForRelaunch()
        try Tests.check(lstat(socket, &file) != 0 && errno == ENOENT, "owner removes its socket")
        owner.start(takeover: true)
        if let issue = owner.issue { throw issue }
        func call(_ op: String, _ params: JSONObject = [:], error: String? = nil) throws -> JSONObject {
            let client = try Client(socket)
            try client.send(op, params)
            return try client.receive(error: error)
        }
        let dev = try call("host.status")
        try Tests.check((dev["caller"] as? JSONObject)?["transport_authorized"] as? Bool == true, "explicit development directory")
        _ = try call("auth.list", ["client_version": "0"], error: "HOST_VERSION_MISMATCH")
        let target = try canonicalPath("/usr/bin/true")
        var scope: JSONObject = ["session": "proof", "target_binary": target, "attach_mode": "blackbox",
                                 "sandbox_mode": "none", "ttl_ms": 60_000, "caller_label": "unit test"]
        var forbidden = scope
        forbidden["target_binary"] = owner.identity.host.path
        _ = try call("auth.request", forbidden, error: "HOST_TARGET_FORBIDDEN")
        let control = try Client(socket)
        try control.send("host.status")
        _ = try control.receive()
        try control.send("auth.request", scope.merging(["kind": "timed", "wait_ms": 5000]) { _, rhs in rhs }, id: 2)
        let deadline = scry_glass_engine_now_ns() + 2_000_000_000
        while owner.snapshot().pending.isEmpty && scry_glass_engine_now_ns() < deadline { usleep(1000) }
        guard let pending = owner.snapshot().pending.first else { throw CheckFailure("No pending consent") }
        let simultaneous = try call("host.status")
        try Tests.check((simultaneous["grants"] as? JSONObject)?["pending_count"] as? Int == 1, "status during pending consent")
        owner.decide(pending.id, kind: .timed)
        let approval = try control.receive(id: 2)
        guard let token = approval["auth_token"] as? String, let id = approval["grant_id"] as? String else {
            throw CheckFailure("Missing authorization")
        }
        try control.file.close()
        let listed = try command("grants")
        let grants = listed["grants"] as? [JSONObject]
        try Tests.check(grants?.count == 1 && grants?.first?["grant_id"] as? String == id
                        && grants?.first?["auth_token"] == nil, "control disconnect preserves grant, list omits token")
        scope["evidence_dir"] = root
        scope["opt_in_host_lease"] = true
        scope["non_interactive"] = false
        scope["auth_token"] = NSNull()
        _ = try call("session.open", scope, error: "HOST_AUTH_REQUIRED")
        scope["auth_token"] = token
        if let missing = tcc?["missing"] as? [String], !missing.isEmpty {
            _ = try call("session.open", scope, error: "TCC_PREFLIGHT_DENIED")
            try Tests.check(owner.snapshot().active == nil, "prelaunch refusal with missing TCC leaves host free")
        }
        scope["session"] = "other"
        _ = try call("session.open", scope, error: "HOST_AUTH_SCOPE_MISMATCH")
        let result = try command("revoke", id)
        try Tests.check(result["revoked_count"] as? Int == 1, "revoke one grant")
        scope["session"] = "proof"
        _ = try call("session.open", scope, error: "HOST_AUTH_REVOKED")
        try Tests.check(owner.snapshot().pending.isEmpty, "no reprompt on supplied token")
        guard rename(socket, root + "/old.sock") == 0 else { throw CheckFailure("Moving test socket") }
        try Data().write(to: URL(fileURLWithPath: socket))
        await owner.relinquishForRelaunch()
        try Tests.check(lstat(socket, &file) == 0 && file.st_mode & S_IFMT == S_IFREG, "teardown preserves replacement inode")
    }

    @MainActor static func main() async {
        do {
            try await run()
            print("app host: ad-hoc diagnostics, ownership, consent, token scope and revocation passed; no live session exercised")
        } catch {
            FileHandle.standardError.write(Data("app host: FAIL: \(error)\n".utf8))
            exit(1)
        }
    }
}
#endif
