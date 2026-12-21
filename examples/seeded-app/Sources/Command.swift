import Foundation

struct Failure: Error, CustomStringConvertible {
    let description: String

    init(_ reason: String) {
        description = reason
    }
}

func diagnostic(_ message: String) {
    FileHandle.standardError.write(Data("seeded-app: \(message)\n".utf8))
}

struct Options {
    enum Command: String {
        case launch, help = "--help", list = "--list-defects", check = "--self-check"
    }

    var command = Command.launch
    var defects = [Defect]()
    var checkAll = false
    var worldSocket: String?
    var backingScale = 2.0
    var offscreen = false
    var pollIntervalMS = 250
    var modalTimeoutMS = 0
    var verbose = false

    static let usage = """
    Usage: seeded-app [--mode clean | --defect SLUG ... | --defects SLUG,...] [options]
           seeded-app --list-defects | --help
           seeded-app --self-check [--all | --mode clean | --defect SLUG ... | --defects SLUG,...] [options]

      --world-socket PATH    Unix JSON-line RPC, 1...103 UTF-8 bytes
      --backing-scale N      Requested scale, 1...4 (default 2)
      --offscreen            Order transparent windows without activating
      --poll-interval-ms N   Periodic polling, 20...5000 (default 250)
      --modal-timeout-ms N   Abort the alert after 1...30000 ms (default 0, no timeout)
      --verbose              Write diagnostics to stderr

    Environment defaults: SCRY_CALIBRATION_DEFECTS, SCRY_CALIBRATION_WORLD_SOCKET
    Launch defaults to clean. Self-check defaults to all cases. These checks do not run UI oracles.
    """

    init() throws {
        var args = CommandLine.arguments.dropFirst().makeIterator()
        var clean = false
        var slugs = [String]()

        func environment(_ key: String) -> String? {
            getenv(key).map { String(cString: $0) }
        }

        func value(_ flag: String) throws -> String {
            guard let next = args.next(), !next.hasPrefix("--") else {
                throw Failure("\(flag) requires a value")
            }
            return next
        }

        func number(_ flag: String, _ range: ClosedRange<Int>) throws -> Int {
            guard let n = Int(try value(flag)), range.contains(n) else {
                throw Failure("\(flag) requires an integer in \(range)")
            }
            return n
        }

        while let flag = args.next() {
            switch flag {
            case "--mode":
                guard try value(flag) == "clean" else { throw Failure("--mode must be clean") }
                clean = true
            case "--defect":
                slugs.append(try value(flag))
            case "--defects":
                slugs += try value(flag).components(separatedBy: ",")
            case "--world-socket":
                worldSocket = try value(flag)
            case "--backing-scale":
                guard let scale = Double(try value(flag)), scale.isFinite, (1...4).contains(scale) else {
                    throw Failure("--backing-scale requires a finite number in 1.0...4.0")
                }
                backingScale = scale
            case "--poll-interval-ms":
                pollIntervalMS = try number(flag, 20...5000)
            case "--modal-timeout-ms":
                modalTimeoutMS = try number(flag, 0...30000)
            case "--offscreen": offscreen = true
            case "--verbose": verbose = true
            case "--all": checkAll = true
            default:
                guard let selected = Command(rawValue: flag), selected != .launch else {
                    throw Failure("unknown option: \(flag)")
                }
                guard command == .launch || command == selected else {
                    throw Failure("choose only one of --help, --list-defects or --self-check")
                }
                command = selected
            }
        }
        guard !checkAll || command == .check else { throw Failure("--all requires --self-check") }
        guard !(checkAll && (clean || !slugs.isEmpty)) else {
            throw Failure("--all cannot be combined with --mode clean, --defect, or --defects")
        }
        guard !clean || slugs.isEmpty else {
            throw Failure("--mode clean cannot be combined with --defect or --defects")
        }
        if command != .help && command != .list {
            if !clean, slugs.isEmpty, let fallback = environment("SCRY_CALIBRATION_DEFECTS"), !fallback.isEmpty {
                slugs = fallback.components(separatedBy: ",")
            }
            if worldSocket == nil, let fallback = environment("SCRY_CALIBRATION_WORLD_SOCKET"), !fallback.isEmpty {
                worldSocket = fallback
            }
        }
        let selected = try Set(slugs.map { slug in
            guard let defect = Defect(rawValue: slug) else {
                throw Failure(slug.isEmpty ? "empty defect slug" : "unknown defect: \(slug)")
            }
            return defect
        })
        defects = Defect.allCases.filter(selected.contains)
        if command == .check && !clean && defects.isEmpty { checkAll = true }
        if let worldSocket, !(1..<104).contains(worldSocket.utf8.count) {
            throw Failure("--world-socket requires a path of 1...103 UTF-8 bytes")
        }
    }
}

@main
struct SeededApp {
    @MainActor
    static func main() {
        let options: Options
        do {
            options = try Options()
        } catch {
            diagnostic("\(error). See --help.")
            exit(2)
        }
        if options.verbose {
            let slugs = options.defects.map(\.rawValue).joined(separator: ",")
            let mode = options.checkAll ? "all" : (slugs.isEmpty ? "clean" : slugs)
            diagnostic("mode=\(mode) requested_backing_scale=\(options.backingScale)")
        }
        switch options.command {
        case .help:
            print(Options.usage)
        case .list:
            writeJSON(Defect.catalog)
        case .check:
            let report = SelfCheck(options: options).run()
            writeJSON(report)
            if report["passed"] as? Bool != true { exit(1) }
        case .launch:
            CalibrationController.launch(options)
        }
    }

    static func writeJSON(_ object: [String: Any]) {
        do {
            let data = try JSONSerialization.data(withJSONObject: object, options: [.sortedKeys])
            print(String(decoding: data, as: UTF8.self))
        } catch {
            diagnostic("cannot encode report: \(error)")
            exit(1)
        }
    }
}
