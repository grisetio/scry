import Foundation

enum DoctorError: Error {
    case unverified
}

struct GlassDoctor: Decodable {
    let v: Int
    let type: String
    let tool: String
    let tcc: [String: Bool]

    static func grants(from data: Data) throws -> Set<Permission> {
        let doctor = try JSONDecoder().decode(Self.self, from: data)
        guard doctor.v == 1, doctor.type == "doctor", doctor.tool == "scry-glassd",
              doctor.tcc["probed"] == true,
              Permission.allCases.allSatisfy({ doctor.tcc[$0.rawValue] != nil }) else {
            throw DoctorError.unverified
        }
        return Set(Permission.allCases.filter { doctor.tcc[$0.rawValue] == true })
    }
}

struct VMDoctor: Decodable, Equatable {
    struct Host: Decodable, Equatable {
        let vzSupported: Bool
        let entitlementChecked: Bool
        let entitlementVirtualization: Bool
        let apfsCloneSupported: Bool
    }

    struct Golden: Decodable, Equatable {
        let dirExists: Bool
        let hasDisk: Bool
        let hasAux: Bool
        let hasHardwareModel: Bool
        let hardwareModelSupported: Bool

        var complete: Bool { dirExists && hasDisk && hasAux && hasHardwareModel }
    }

    struct Slots: Decodable, Equatable {
        let available: Int
    }

    let `protocol`: String
    let version: Int
    let readyColdBoot: Bool
    let host: Host
    let golden: Golden
    let slots: Slots

    static func parse(_ data: Data) throws -> Self {
        let decoder = JSONDecoder()
        decoder.keyDecodingStrategy = .convertFromSnakeCase
        let doctor = try decoder.decode(Self.self, from: data)
        guard doctor.protocol == "scry-vm", doctor.version == 1,
              doctor.slots.available >= 0 else { throw DoctorError.unverified }
        return doctor
    }

    struct Check: Identifiable {
        let id: String
        let title: String
        let passed: Bool
        let failure: String
    }

    var checks: [Check] {
        [
            Check(id: "virtualization", title: "Virtualization", passed: host.vzSupported, failure: "Unsupported"),
            Check(id: "entitlement", title: "Entitlement",
                  passed: host.entitlementChecked && host.entitlementVirtualization,
                  failure: host.entitlementChecked ? "Missing" : "Not verified"),
            Check(id: "apfs", title: "APFS cloning", passed: host.apfsCloneSupported, failure: "Unavailable"),
            Check(id: "golden", title: "Golden image", passed: golden.complete && golden.hardwareModelSupported,
                  failure: golden.complete ? "Incompatible" : (golden.dirExists ? "Incomplete" : "Missing")),
            Check(id: "slot", title: "Free VM slot", passed: slots.available > 0, failure: "None available")
        ]
    }

    var passed: Bool { readyColdBoot && checks.allSatisfy(\.passed) }

    var summary: String {
        if passed { return "Checks passed" }
        if let issue = checks.first(where: { !$0.passed }) {
            return switch issue.id {
            case "golden": golden.complete ? "Incompatible image" : "Needs image"
            case "slot": "Busy"
            default: "Needs setup"
            }
        }
        return "Not ready"
    }

    static func preview(_ state: Preview) -> Self {
        let ready = state == .granted
        return VMDoctor(protocol: "scry-vm", version: 1, readyColdBoot: ready,
                        host: Host(vzSupported: true, entitlementChecked: true,
                                   entitlementVirtualization: true, apfsCloneSupported: true),
                        golden: Golden(dirExists: ready, hasDisk: ready, hasAux: ready,
                                       hasHardwareModel: ready, hardwareModelSupported: ready),
                        slots: Slots(available: 2))
    }
}

enum VMStatus: Equatable {
    case checking
    case unavailable(String)
    case report(VMDoctor)

    var summary: String {
        switch self {
        case .checking: "Checking…"
        case .unavailable(let reason): reason
        case .report(let doctor): doctor.summary
        }
    }

    static func read(_ executable: URL, timeout: TimeInterval = 5) -> Self {
        let process = Process()
        process.executableURL = executable
        process.arguments = ["--doctor", "--json"]
        let output = Pipe()
        process.standardOutput = output
        process.standardInput = FileHandle.nullDevice
        process.standardError = FileHandle.nullDevice
        do {
            try process.run()
        } catch {
            return .unavailable("Can’t start scry-vmd")
        }

        let watchdog = DispatchSource.makeTimerSource(queue: .global(qos: .utility))
        watchdog.schedule(deadline: .now() + timeout)
        watchdog.setEventHandler {
            if process.isRunning { kill(process.processIdentifier, SIGKILL) }
        }
        watchdog.resume()
        defer {
            watchdog.cancel()
            if process.isRunning {
                kill(process.processIdentifier, SIGKILL)
                process.waitUntilExit()
            }
        }

        do {
            var data = Data()
            let limit = 64 * 1024
            while let chunk = try output.fileHandleForReading.read(upToCount: limit + 1 - data.count), !chunk.isEmpty {
                data.append(chunk)
                if data.count > limit { return .unavailable("Report too large") }
            }
            process.waitUntilExit()
            guard process.terminationReason == .exit, process.terminationStatus == 0 else {
                return .unavailable("Check failed")
            }
            return .report(try VMDoctor.parse(data))
        } catch {
            return .unavailable("Invalid report")
        }
    }
}

typealias JSONObject = [String: Any]

struct HostLease: Decodable, Equatable {
    var state = "released"
    var owner = ""
    var expiresInMs: UInt64 = 0
    var tapActive = false
    var tapKeyboardCovered = false
    var tapDemonstrated = false
    var busy: Bool { state == "active" || state == "paused-human-input" || state == "paused_human_input" }

    var json: JSONObject {
        ["state": state.replacingOccurrences(of: "-", with: "_"), "busy": busy, "owner": owner,
         "expires_in_ms": expiresInMs, "tap_active": busy && tapActive,
         "tap_keyboard_covered": busy && tapKeyboardCovered, "tap_demonstrated": busy && tapDemonstrated]
    }
}

struct HostReadiness {
    let signals: ScryGlassHostReadiness
    let grants: Set<Permission>
    let screenLock: String
    let lease: HostLease
    let serviceIssue: HostFailure?
    let blockers: [(dimension: String, failure: HostFailure)]
    let gaps: [String]
    var permissionsReady: Bool { !blockers.contains { $0.dimension == "permissions" } }
    var available: Bool { !blockers.contains { $0.dimension != "permissions" } }
    var summary: String {
        if lease.busy { return "In use" }
        if serviceIssue != nil { return "Needs setup" }
        if screenLock == "locked" { return "Locked" }
        if signals.display_asleep { return "Display asleep" }
        return available ? "Available" : "Unavailable"
    }

    init(_ input: ScryGlassHostReadiness, lease: HostLease = HostLease(), serviceIssue: HostFailure? = nil,
         compatible: Bool = true, rejection: HostFailure? = nil) {
        signals = input
        self.lease = lease
        self.serviceIssue = serviceIssue
        var sample = input
        var result = ScryGlassReadinessVerdict()
        scry_glass_readiness_classify(&sample, &result)
        grants = Set(Permission.allCases.filter { permission in
            switch permission {
            case .accessibility: input.accessibility
            case .screenRecording: input.screen_recording
            case .postEvent: input.post_event
            case .inputMonitoring: input.listen_event
            }
        })
        screenLock = String(cString: result.screen_locked)
        let count = result.blocker_count
        var items = withUnsafeBytes(of: &result.blockers) { bytes in
            bytes.bindMemory(to: ScryGlassReadinessItem.self).prefix(count).map {
                (String(cString: $0.dimension), HostFailure(String(cString: $0.code), String(cString: $0.message)))
            }
        }
        let gapCount = result.gap_count
        gaps = withUnsafeBytes(of: &result.gaps) { bytes in
            bytes.bindMemory(to: UnsafePointer<CChar>?.self).prefix(gapCount).compactMap { $0.map(String.init(cString:)) }
        }
        if let serviceIssue { items.append(("availability", serviceIssue)) }
        if !compatible { items.append(("availability", .version)) }
        if let rejection, rejection != serviceIssue { items.append(("availability", rejection)) }
        if lease.busy { items.append(("availability", .busy)) }
        blockers = items
    }

    static func preview(_ permissions: Set<Permission>, active: Bool = false) -> Self {
        var signals = ScryGlassHostReadiness()
        signals.probed = true
        signals.accessibility = permissions.contains(.accessibility)
        signals.screen_recording = permissions.contains(.screenRecording)
        signals.post_event = permissions.contains(.postEvent)
        signals.listen_event = permissions.contains(.inputMonitoring)
        signals.display_online = true
        signals.display_active = true
        signals.gui_available = true
        signals.on_console = true
        signals.login_done = true
        signals.uid_matches = true
        signals.screen_locked = -1
        return Self(signals, lease: HostLease(state: active ? "active" : "released"))
    }

    var tcc: JSONObject {
        var data: JSONObject = ["probed": signals.probed, "missing": Permission.allCases.filter { !grants.contains($0) }.map(\.rawValue)]
        for permission in Permission.allCases { data[permission.rawValue] = grants.contains(permission) }
        return data
    }

    var display: JSONObject {
        ["display_id": signals.display_id, "online": signals.display_online, "active": signals.display_active,
         "asleep": signals.display_asleep, "nominal_hz": signals.nominal_hz, "refresh_hz": signals.refresh_hz,
         "backing_scale": signals.backing_scale]
    }

    var gui: JSONObject {
        ["available": signals.gui_available, "on_console": signals.on_console, "login_done": signals.login_done,
         "uid_matches": signals.uid_matches, "screen_locked": screenLock, "lock_state_verified": screenLock != "unknown"]
    }

    var json: JSONObject {
        let recovery: String
        switch blockers.first?.failure.code {
        case "TCC_PREFLIGHT_DENIED": recovery = "Open Scry.app, allow the missing permissions and recheck."
        case "HOST_SESSION_LOCKED", "HOST_DISPLAY_UNAVAILABLE": recovery = "Wake the display and unlock the console as this user."
        default: recovery = blockers.first?.failure.message ?? "Request a scoped authorization before starting a session."
        }
        return ["permissions_ready": permissionsReady, "availability_ready": available, "ready_for_session": blockers.isEmpty,
                "blockers": blockers.map { ["code": $0.failure.code, "dimension": $0.dimension, "message": $0.failure.message] },
                "recovery": recovery]
    }

    static var fidelity: JSONObject {
        ["verified": [String](), "unverified": ["geometry", "semantics", "ca_commits", "schedule", "layer_pixels",
                                                "composited_glass", "live_backdrop", "hid_routing", "real_popover",
                                                "statusbar", "modals", "promotion_120hz"]]
    }
}
