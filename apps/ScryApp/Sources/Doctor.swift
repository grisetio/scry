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
