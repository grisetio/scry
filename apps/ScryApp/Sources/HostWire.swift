import Foundation

func cString<T>(_ value: T) -> String {
    withUnsafeBytes(of: value) { bytes in
        String(decoding: bytes.prefix { $0 != 0 }, as: UTF8.self)
    }
}

func canonicalPath(_ path: String) throws -> String {
    guard path.hasPrefix("/"), !path.utf8.contains(0), let raw = realpath(path, nil) else { throw HostFailure.invalid }
    defer { free(raw) }
    guard let canonical = String(validatingCString: raw) else { throw HostFailure.invalid }
    return canonical
}

struct HostPeer {
    let identity: ScryPeerIdentity
    var path: String { cString(identity.path) }
    var principal: Principal { Principal(signingId: cString(identity.signing_id), teamId: cString(identity.team_id)) }
    var mode: String { identity.signature_valid ? (identity.is_adhoc ? "ad-hoc" : "developer-id") : "unsigned" }

    init(fd: Int32? = nil) throws {
        var peer = ScryPeerIdentity()
        let status = fd.map { scry_peer_inspect_fd($0, &peer) } ?? scry_peer_inspect_self(&peer)
        guard status == 0 else { throw HostFailure.untrusted }
        identity = peer
    }

    func matches(_ expected: Principal) -> Bool {
        var peer = identity
        return scry_peer_matches_signed(&peer, expected.signingId, expected.teamId, nil, 0)
    }

    var signing: JSONObject {
        ["valid": identity.signature_valid, "mode": mode, "identifier": principal.signingId, "team_id": principal.teamId,
         "hardened_runtime": identity.hardened_runtime, "anchor_apple_generic": identity.anchor_apple_generic]
    }

    func caller(rejection: HostFailure?) -> JSONObject {
        ["pid": identity.pid, "path": path, "signing_valid": identity.signature_valid, "signing_mode": mode,
         "identifier": principal.signingId, "team_id": principal.teamId, "transport_authorized": rejection == nil,
         "reject_reason": rejection?.code ?? ""]
    }
}

struct HostIdentity {
    let host: HostPeer
    let devDirectory: String?
    let bundleID = Bundle.main.bundleIdentifier ?? SCRY_DEFAULT_BUNDLE_ID
    let appPath = Bundle.main.bundleURL.resolvingSymlinksInPath().path
    let context: String
    let evidence: String

    init(devDirectory: String?) throws {
        host = try HostPeer()
        if let devDirectory {
            var info = stat()
            guard host.identity.is_adhoc, host.identity.signature_valid,
                  let directory = try? canonicalPath(devDirectory), directory != "/",
                  stat(directory, &info) == 0, info.st_mode & S_IFMT == S_IFDIR else {
                throw HostFailure("INVALID_ARGUMENT", "The development peer directory requires an ad-hoc host and a valid directory.")
            }
            self.devDirectory = directory
        } else {
            self.devDirectory = nil
        }
        let parent = getppid()
        let service = getenv("XPC_SERVICE_NAME").map { String(cString: $0) } ?? ""
        let application = service.hasPrefix("application.")
        let missing = service.isEmpty || service == "0"
        if application && parent == 1 { context = "launch_services" }
        else if missing && parent != 1 { context = "direct" }
        else { context = "unknown" }
        let hint = application ? "application.*" : (missing ? "absent or 0" : "other")
        evidence = "Parent PID \(parent), XPC_SERVICE_NAME \(hint). Live TCC preflights in the executing process are authoritative."
    }

    var daemon: Principal { Principal(signingId: bundleID + ".scryd", teamId: host.principal.teamId) }

    var signingIssue: HostFailure? {
        guard host.identity.signature_valid else { return .untrusted }
        if host.identity.is_adhoc { return devDirectory == nil ? .adhoc : nil }
        guard !host.principal.teamId.isEmpty, host.matches(Principal(signingId: bundleID, teamId: host.principal.teamId))
        else { return .untrusted }
        return nil
    }

    func rejection(_ peer: HostPeer, daemonOnly: Bool) -> HostFailure? {
        guard peer.identity.euid == host.identity.euid, peer.identity.asid == host.identity.asid else { return .untrusted }
        if let issue = signingIssue { return issue }
        if let devDirectory {
            guard peer.identity.signature_valid, let path = try? canonicalPath(peer.path),
                  path.utf8.starts(with: (devDirectory + "/").utf8) else { return .untrusted }
            let name = URL(fileURLWithPath: path).lastPathComponent
            return name == "scryd" || (!daemonOnly && name == "scry") ? nil : .untrusted
        }
        let cli = Principal(signingId: bundleID + ".scry", teamId: host.principal.teamId)
        return peer.matches(daemon) || (!daemonOnly && peer.matches(cli)) ? nil : .untrusted
    }

    func target(_ path: String) throws -> String {
        let target = try canonicalPath(path)
        var file = stat()
        guard path.utf8.elementsEqual(target.utf8), target.utf8.count < SCRY_MAX_PATH, stat(target, &file) == 0,
              file.st_mode & S_IFMT == S_IFREG, access(target, X_OK) == 0 else { throw HostFailure.invalid }
        let enclosing = URL(fileURLWithPath: target).deletingLastPathComponent()
        let bundle = enclosing.path.hasSuffix("/Contents/MacOS")
            ? Bundle(url: enclosing.deletingLastPathComponent().deletingLastPathComponent())?.bundleIdentifier : nil
        if let reason = scry_glass_target_path_forbidden_reason(target, host.path) {
            throw HostFailure("HOST_TARGET_FORBIDDEN", String(cString: reason))
        }
        if let bundle, bundle == bundleID || bundle.hasPrefix(bundleID + ".") {
            throw HostFailure("HOST_TARGET_FORBIDDEN", "Scry cannot target itself or one of its components.")
        }
        return target
    }

    var metadata: JSONObject {
        ["pid": host.identity.pid, "bundle_id": bundleID, "app_path": appPath, "app_version": SCRY_APP_VERSION,
         "protocol_version": SCRY_GLASS_HOST_PROTOCOL_VERSION, "launch_context": context, "signing": host.signing]
    }

    func report(_ readiness: HostReadiness, caller: HostPeer, rejection: HostFailure?, compatible: Bool,
                auth: AuthorizationSnapshot) -> JSONObject {
        var data = metadata
        data["version_compatible"] = compatible
        data["host_owner"] = "Scry.app"
        data["executable_path"] = host.path
        data["recommended_cli_path"] = Installation(executable: URL(fileURLWithPath: host.path)).cli?.path ?? ""
        data["launch_context_evidence"] = evidence
        data["caller"] = caller.caller(rejection: rejection)
        data["tcc"] = readiness.tcc
        data["display"] = readiness.display
        data["gui_session"] = readiness.gui
        data["lease"] = readiness.lease.json
        data["grants"] = ["active_count": auth.grants.count, "pending_count": auth.pending.count]
        data["readiness"] = readiness.json
        data["unverified_gaps"] = readiness.gaps
        data["fidelity"] = HostReadiness.fidelity
        return data
    }
}

struct HostParameters {
    let fields: JSONObject

    func text(_ key: String, limit: Int = Int(SCRY_MAX_PATH), fallback: String? = nil) throws -> String {
        if fields[key] == nil, let fallback { return fallback }
        guard let value = fields[key] as? String, value.utf8.count < limit, !value.isEmpty || fallback != nil,
              value.rangeOfCharacter(from: .controlCharacters) == nil,
              value.rangeOfCharacter(from: .newlines) == nil else { throw HostFailure.invalid }
        return value
    }

    func number(_ key: String, default defaultValue: UInt64? = nil) throws -> UInt64 {
        if fields[key] == nil, let defaultValue { return defaultValue }
        guard let value = fields[key] as? NSNumber, CFGetTypeID(value) != CFBooleanGetTypeID(),
              let result = UInt64(value.stringValue) else { throw HostFailure.invalid }
        return result
    }

    func flag(_ key: String, default defaultValue: Bool? = nil) throws -> Bool {
        if fields[key] == nil, let defaultValue { return defaultValue }
        guard let value = fields[key] as? NSNumber, CFGetTypeID(value) == CFBooleanGetTypeID() else {
            throw HostFailure.invalid
        }
        return value.boolValue
    }

    var compatible: Bool {
        (try? number("protocol_version")) == UInt64(SCRY_GLASS_HOST_PROTOCOL_VERSION)
            && (try? text("client_version")) == SCRY_APP_VERSION
    }

    func scope(_ identity: HostIdentity, session: String? = nil) throws -> GrantScope {
        let name = try session ?? text("session", limit: Int(SCRY_MAX_ID))
        guard let mode = try AttachMode(rawValue: text("attach_mode")),
              let sandbox = try SandboxMode(rawValue: text("sandbox_mode")),
              mode == .greybox || sandbox == .none else { throw HostFailure.invalid }
        return GrantScope(authorizedDaemon: identity.daemon, sessionName: name,
                          targetBinary: try identity.target(text("target_binary")), attachMode: mode, sandboxMode: sandbox)
    }
}

struct HostRequest {
    let id: UInt64
    let op: String
    let params: HostParameters
}

final class HostChannel {
    let fd: Int32
    private var replyID: UInt64 = 0

    init(_ fd: Int32) { self.fd = fd }

    func read(cancel: Int32 = -1, timeoutMS: UInt64 = 5000) throws -> HostRequest {
        let deadline = scry_glass_engine_now_ns() + timeoutMS * 1_000_000
        var line = Data()
        var bytes = [UInt8](repeating: 0, count: 8192)
        while true {
            let now = scry_glass_engine_now_ns()
            guard now < deadline else { throw HostFailure("HOST_DISCONNECTED", "Timed out waiting for a control frame.") }
            var polls = [pollfd(fd: fd, events: Int16(POLLIN), revents: 0), pollfd(fd: cancel, events: Int16(POLLIN), revents: 0)]
            let rc = poll(&polls, cancel < 0 ? 1 : 2, Int32((deadline - now) / 1_000_000 + 1))
            if rc < 0 && errno == EINTR { continue }
            guard rc > 0, polls[1].revents == 0 else { throw HostFailure.disconnected }
            let n = recv(fd, &bytes, bytes.count, MSG_PEEK)
            if n < 0 && errno == EINTR { continue }
            guard n > 0 else { throw HostFailure.disconnected }
            let newline = bytes.prefix(n).firstIndex(of: 10)
            let count = recv(fd, &bytes, newline.map { $0 + 1 } ?? n, 0)
            if count < 0 && errno == EINTR { continue }
            guard count > 0 else { throw HostFailure.disconnected }
            guard line.count + count <= ScryHostMaxLineBytes else { throw HostFailure.invalid }
            line.append(bytes, count: count)
            if bytes[count - 1] == 10 { break }
        }
        guard let object = try? JSONSerialization.jsonObject(with: line) as? JSONObject else { throw HostFailure.invalid }
        let envelope = HostParameters(fields: object)
        replyID = try envelope.number("id")
        guard try envelope.number("v") == 1 else { throw HostFailure.version }
        guard let params = object["params"] as? JSONObject else { throw HostFailure.invalid }
        return HostRequest(id: replyID, op: try envelope.text("op"), params: HostParameters(fields: params))
    }

    func send(_ line: Data) throws {
        guard line.count < ScryHostMaxLineBytes else { throw HostFailure.invalid }
        let frame = line + [10]
        try frame.withUnsafeBytes { bytes in
            var sent = 0
            while sent < bytes.count {
                let n = Darwin.send(fd, bytes.baseAddress!.advanced(by: sent), bytes.count - sent, 0)
                if n < 0 && errno == EINTR { continue }
                guard n > 0 else { throw HostFailure.disconnected }
                sent += n
            }
        }
    }

    func send(_ object: JSONObject) throws {
        try send(JSONSerialization.data(withJSONObject: object, options: [.withoutEscapingSlashes]))
    }

    func reply(_ data: JSONObject) throws {
        try send(["v": 1, "id": replyID, "ok": true, "data": data, "error": NSNull()])
    }

    func fail(_ error: HostFailure) {
        try? send(["v": 1, "id": replyID, "ok": false, "data": NSNull(),
                   "error": ["code": error.code, "message": error.message]])
    }
}

func cString(_ value: [CChar]) -> String {
    value.withUnsafeBufferPointer { String(cString: $0.baseAddress!) }
}
