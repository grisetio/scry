import Foundation

enum Permission: String, CaseIterable {
    case accessibility
    case screenRecording = "screen_recording"
    case postEvent = "post_event"
    case inputMonitoring = "listen_event"

    var title: String {
        switch self {
        case .accessibility: "Accessibility"
        case .screenRecording: "Screen Recording"
        case .postEvent: "Post Event"
        case .inputMonitoring: "Input Monitoring"
        }
    }

    var purpose: String {
        switch self {
        case .accessibility: "Reads controls, labels and values in the app."
        case .screenRecording: "Captures the display at 60 or 120 Hz."
        case .postEvent: "Sends clicks and keystrokes to the app."
        case .inputMonitoring: "Pauses tests when you move the mouse or type."
        }
    }

    var settingsURL: URL {
        let pane = switch self {
        case .accessibility, .postEvent: "Accessibility"
        case .screenRecording: "ScreenCapture"
        case .inputMonitoring: "ListenEvent"
        }
        return URL(string: "x-apple.systempreferences:com.apple.preference.security?Privacy_\(pane)")!
    }

    static func report(_ grants: Set<Self>) throws -> String {
        var result = Dictionary(uniqueKeysWithValues: allCases.map { ($0.rawValue, grants.contains($0)) })
        result["probed"] = true
        let data = try JSONSerialization.data(withJSONObject: result, options: .sortedKeys)
        return String(decoding: data, as: UTF8.self)
    }
}

enum Preview: String, CaseIterable {
    case denied = "all-denied"
    case partial
    case granted = "all-granted"
    case pending = "consent-pending"
    case active = "session-active"

    var grants: Set<Permission> {
        switch self {
        case .denied: []
        case .partial: [.accessibility, .postEvent]
        case .granted, .pending, .active: Set(Permission.allCases)
        }
    }
}

struct Permissions {
    let preview: Preview?
    private(set) var grants: Set<Permission>
    private(set) var screenRequested = false
    var visible = false

    init(preview: Preview?, preflight: () -> Set<Permission>) {
        self.preview = preview
        grants = preview?.grants ?? preflight()
    }

    var complete: Bool { grants.count == Permission.allCases.count }
    var shouldPoll: Bool { visible && !complete && preview == nil }

    mutating func refresh(_ preflight: () -> Set<Permission>) {
        if preview == nil { grants = preflight() }
    }

    mutating func resetPreview() {
        guard let preview else { return }
        grants = preview.grants
        screenRequested = false
    }

    mutating func request(_ permission: Permission, using prompt: (Permission) -> Void) {
        guard !grants.contains(permission) else { return }
        if permission == .screenRecording { screenRequested = true }
        if preview != nil {
            grants.insert(permission)
        } else {
            prompt(permission)
        }
    }
}

struct Installation {
    let cli: URL?
    let missingLayoutTools: [String]
    let vm: URL?
    let icon: URL

    init(executable: URL, preview: Bool = false) {
        let binary = executable.resolvingSymlinksInPath()
        let directory = binary.deletingLastPathComponent()
        let resources = directory.path.hasSuffix("/Contents/MacOS")
            ? directory.deletingLastPathComponent().appendingPathComponent("Resources") : directory
        icon = resources.appendingPathComponent("AppIcon.icns")
        if preview {
            cli = URL(fileURLWithPath: "/Applications/Scry.app/Contents/MacOS/scry")
            missingLayoutTools = []
            vm = nil
            return
        }

        let repository = directory.path.hasSuffix("/apps/ScryApp/build")
            ? directory.deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
            : nil
        let files = FileManager.default
        let ownID = try? binary.resourceValues(forKeys: [.fileResourceIdentifierKey]).fileResourceIdentifier
        func find(_ name: String, fallback: String? = nil, library: Bool = false) -> URL? {
            let sibling = directory.appendingPathComponent(name)
            let local = fallback.flatMap { repository?.appendingPathComponent($0) }
            let lib = library ? directory.deletingLastPathComponent().appendingPathComponent("lib/\(name)") : nil
            return [sibling, lib, local].compactMap { $0 }.first { url in
                guard let attributes = try? url.resourceValues(forKeys: [.isRegularFileKey, .fileResourceIdentifierKey]),
                      attributes.isRegularFile == true, let id = attributes.fileResourceIdentifier,
                      let ownID, !id.isEqual(ownID) else { return false }
                return library ? files.isReadableFile(atPath: url.path) : files.isExecutableFile(atPath: url.path)
            }
        }
        cli = find("scry", fallback: "build/scry")
        let daemon = find("scryd", fallback: "build/scryd")
        let probe = find("libscry_probe.dylib", fallback: "src/probe/build/libscry_probe.dylib", library: true)
        missingLayoutTools = [cli == nil ? "scry" : nil, daemon == nil ? "scryd" : nil,
                              probe == nil ? "libscry_probe.dylib" : nil].compactMap { $0 }
        vm = find("scry-vmd")
    }

    var pathCommand: String? {
        guard let directory = cli?.deletingLastPathComponent().path,
              !directory.contains(":"), directory.rangeOfCharacter(from: .controlCharacters) == nil else { return nil }
        let quoted = directory.replacingOccurrences(of: "'", with: "'\\''")
        return "export PATH='\(quoted)':\"$PATH\""
    }
}
