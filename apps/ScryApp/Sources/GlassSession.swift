import Foundation

private func sessionGuard(_ context: UnsafeMutableRawPointer?, _ expires: UnsafeMutablePointer<UInt64>?,
                          _ code: UnsafeMutablePointer<CChar>?, _ cc: Int,
                          _ message: UnsafeMutablePointer<CChar>?, _ mc: Int) -> Bool {
    guard let context else { return false }
    let session = Unmanaged<GlassSession>.fromOpaque(context).takeUnretainedValue()
    do {
        expires?.pointee = try session.validate()
        return true
    } catch let failure as HostFailure {
        if let code { strlcpy(code, failure.code, cc) }
        if let message { strlcpy(message, failure.message, mc) }
        return false
    } catch {
        return false
    }
}

final class GlassSession: @unchecked Sendable {
    let grant: AuthGrant
    private let store: AuthStore
    private let engine: OpaquePointer
    private let wakeRead: Int32
    private let wakeWrite: Int32
    private let lock = NSLock()
    private var cancellation: HostFailure?
    private var started = false
    private var ended = false
    private var nextPreflight: UInt64 = 0

    init(grant: AuthGrant, store: AuthStore) throws {
        self.grant = grant
        self.store = store
        var pipeFDs: [Int32] = [-1, -1]
        guard pipe(&pipeFDs) == 0 else { throw HostFailure.disconnected }
        do {
            try closeOnExec(pipeFDs[0], nonblocking: true)
            try closeOnExec(pipeFDs[1], nonblocking: true)
            var config = ScryGlassEngineConfig(embedded_host: true, mode: SCRY_GLASS_MODE_HOST_LEASE,
                                               opt_in_host_lease: true, default_ttl_ms: SCRY_GLASS_HOST_DEFAULT_TTL_MS,
                                               lease_lock_path: nil)
            var error = [CChar](repeating: 0, count: Int(SCRY_MAX_TEXT))
            guard let pointer = scry_glass_engine_create(&config, &error, error.count) else {
                throw HostFailure("HOST_NOT_RUNNING", cString(error))
            }
            engine = pointer
        } catch {
            for fd in pipeFDs { close(fd) }
            throw error
        }
        wakeRead = pipeFDs[0]
        wakeWrite = pipeFDs[1]
    }

    deinit {
        scry_glass_engine_destroy(engine)
        close(wakeRead)
        close(wakeWrite)
    }

    func cancel(_ reason: HostFailure) {
        lock.withLock {
            guard cancellation == nil, !ended else { return }
            cancellation = reason
            scry_glass_engine_cancel(engine, reason.code, reason.message)
            var byte: UInt8 = 1
            _ = write(wakeWrite, &byte, 1)
        }
    }

    func validate() throws -> UInt64 {
        if let failure = lock.withLock({ cancellation }) { throw failure }
        return try store.validateActive(grant.id, scope: grant.scope)
    }

    func lease() throws -> HostLease {
        try lock.withLock {
            guard started, !ended else { return HostLease(state: "active", owner: grant.scope.sessionName) }
            guard let raw = scry_glass_engine_lease_json_alloc(engine) else { throw HostFailure.disconnected }
            defer { free(raw) }
            let decoder = JSONDecoder()
            decoder.keyDecodingStrategy = .convertFromSnakeCase
            return try decoder.decode(HostLease.self, from: Data(bytes: raw, count: strlen(raw)))
        }
    }

    private func checked(_ call: (UnsafeMutablePointer<CChar>, Int, UnsafeMutablePointer<CChar>, Int) -> Int32) throws {
        var code = [CChar](repeating: 0, count: 128)
        var message = [CChar](repeating: 0, count: Int(SCRY_MAX_TEXT))
        guard call(&code, code.count, &message, message.count) == 0 else {
            if let failure = lock.withLock({ cancellation }) { throw failure }
            throw HostFailure(cString(code), cString(message))
        }
        _ = try validate()
    }

    private func probeSocket() throws -> String {
        guard grant.scope.attachMode == .greybox else { return "" }
        var path = [CChar](repeating: 0, count: Int(SCRY_GLASS_HOST_SUN_PATH_CAP))
        guard scry_glass_engine_probe_socket_copy(engine, &path, path.count) == 0 else {
            throw HostFailure("PROBE_BRIDGE_ERROR", "Could not obtain a private probe socket.")
        }
        return cString(path)
    }

    private func attach(_ channel: HostChannel, identity: HostIdentity) throws {
        let request = try channel.read(cancel: wakeRead, timeoutMS: SCRY_GLASS_HOST_AUTH_WAIT_MS)
        guard request.op == "session.attach_target", let pid = Int32(exactly: try request.params.number("pid")),
              let timeout = Int32(exactly: try request.params.number("timeout_ms", default: 5000)),
              (1...60_000).contains(timeout) else { throw HostFailure.invalid }
        let target = grant.scope.targetBinary
        guard !scry_glass_target_is_forbidden(pid, getpid(), target, identity.host.path, nil, identity.bundleID) else {
            throw HostFailure("HOST_TARGET_FORBIDDEN", "The requested process cannot be a Glass target.")
        }
        try checked { code, cc, message, mc in
            scry_glass_engine_attach_target(engine, pid, target, timeout, wakeRead, code, cc, message, mc)
        }
        var path = [CChar](repeating: 0, count: Int(SCRY_MAX_PATH))
        var sec: UInt64 = 0
        var usec: UInt64 = 0
        guard scry_proc_identity(pid, &path, path.count, &sec, &usec) == 0,
              cString(path).utf8.elementsEqual(target.utf8) else { throw HostFailure.scope }
        try store.bind(TargetIdentity(pid: pid, startSec: sec, startUsec: usec), to: grant.id)
        guard let raw = scry_glass_engine_hello_json_alloc(engine) else { throw HostFailure.disconnected }
        defer { free(raw) }
        let hello = Data(bytes: raw, count: strlen(raw))
        guard let object = try JSONSerialization.jsonObject(with: hello) as? JSONObject,
              let enforced = object["sandbox_enforced"] as? Bool else { throw HostFailure.disconnected }
        try channel.reply(["status": "attached", "pid": pid, "attach_mode": grant.scope.attachMode.rawValue,
                           "sandbox_enforced": enforced])
        try channel.send(hello)
    }

    private func reload(_ channel: HostChannel, identity: HostIdentity, requested: Bool) throws -> Bool {
        let request = try channel.read(cancel: wakeRead)
        do {
            guard requested, request.op == "session.begin_reload" else { throw HostFailure.invalid }
            let name = try request.params.text("session", limit: Int(SCRY_MAX_ID), fallback: grant.scope.sessionName)
            let scope = try request.params.scope(identity, session: name)
            _ = try store.validateActive(grant.id, scope: scope, reload: true)
        } catch let failure as HostFailure {
            channel.fail(failure)
            return false
        }
        try checked { code, cc, message, mc in
            scry_glass_engine_begin_reload(engine, nil, grant.expiresNs, code, cc, message, mc)
        }
        try store.bind(nil, to: grant.id)
        try channel.reply(["status": "reload_ready", "probe_socket": try probeSocket()])
        return true
    }

    private func monitor(_ fd: Int32) throws -> DispatchSourceTimer {
        let peer = fcntl(fd, F_DUPFD_CLOEXEC, 0)
        guard peer >= 0 else { throw HostFailure.disconnected }
        let timer = DispatchSource.makeTimerSource(queue: .global(qos: .userInitiated))
        timer.schedule(deadline: .now(), repeating: .milliseconds(50))
        timer.setEventHandler { [weak self] in
            guard let self else { return }
            let now = scry_glass_engine_now_ns()
            if now >= self.grant.expiresNs { self.cancel(.expired); return }
            if now >= self.nextPreflight {
                self.nextPreflight = now + 500_000_000
                let sample = HostReadiness(HostReadiness.sample())
                if let blocker = sample.blockers.first { self.cancel(blocker.failure); return }
            }
            var item = pollfd(fd: peer, events: 0, revents: 0)
            if poll(&item, 1, 0) > 0 { self.cancel(.disconnected) }
        }
        timer.setCancelHandler { close(peer) }
        timer.resume()
        return timer
    }

    func run(_ channel: HostChannel, identity: HostIdentity, ttl: UInt64, evidence: String, readiness: HostReadiness) {
        var terminated = false
        var failure: HostFailure?
        defer {
            var code = [CChar](repeating: 0, count: 128)
            var message = [CChar](repeating: 0, count: Int(SCRY_MAX_TEXT))
            let reason = lock.withLock { () -> HostFailure? in
                ended = true
                if scry_glass_engine_termination_copy(engine, &code, code.count, &message, message.count) {
                    return HostFailure(cString(code), cString(message))
                }
                return cancellation
            }
            scry_glass_engine_end_session(engine)
            if let reason, !terminated {
                try? channel.send(["v": 1, "type": "host_terminated", "reason_code": reason.code, "message": reason.message])
            } else if let failure {
                channel.fail(failure)
            }
        }
        do {
            let watchdog = try monitor(channel.fd)
            defer { watchdog.cancel() }
            let scope = grant.scope
            _ = try validate()
            try checked { code, cc, message, mc in
                scry_glass_engine_begin_session(engine, scope.sessionName, scope.targetBinary, scope.attachMode.rawValue,
                                                scope.sandboxMode.rawValue, nil, evidence, ttl, grant.expiresNs,
                                                code, cc, message, mc)
            }
            lock.withLock { started = true }
            try channel.reply(["status": "ready", "glass_pid": getpid(), "grant_id": grant.id, "grant_kind": grant.kind.rawValue,
                               "probe_socket": try probeSocket(), "lease": try lease().json,
                               "tcc": readiness.tcc, "display": readiness.display])
            try attach(channel, identity: identity)
            while true {
                var requested = false
                let result = scry_glass_engine_serve_session_fd(engine, channel.fd, wakeRead, sessionGuard,
                                                               Unmanaged.passUnretained(self).toOpaque(), &requested)
                if result != SCRY_GLASS_SERVE_CONTROL_PENDING.rawValue {
                    terminated = result == SCRY_GLASS_SERVE_TERMINATED.rawValue
                    return
                }
                if try reload(channel, identity: identity, requested: requested) {
                    try attach(channel, identity: identity)
                }
            }
        } catch let error as HostFailure {
            failure = error
        } catch {
            failure = .disconnected
        }
    }
}
