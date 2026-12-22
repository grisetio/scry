import Foundation

extension HostReadiness {
    static func sample() -> ScryGlassHostReadiness {
        var signals = ScryGlassHostReadiness()
        scry_glass_engine_query_readiness(&signals)
        return signals
    }

    static func doctor(json: Bool) throws {
        let identity = try HostIdentity(devDirectory: nil)
        let issue = HostFailure("HOST_NOT_RUNNING", "This process is a diagnostic invocation, not a listener. Use scry host status to check the running copy.")
        let rejection = identity.rejection(identity.host, daemonOnly: false)
        let result = HostReadiness(sample(), serviceIssue: issue, rejection: rejection)
        let report = identity.report(result, caller: identity.host, rejection: rejection,
                                     compatible: true, auth: AuthorizationSnapshot())
        if json {
            print(String(decoding: try JSONSerialization.data(withJSONObject: report, options: [.sortedKeys, .withoutEscapingSlashes]), as: UTF8.self))
        } else {
            print("Scry.app \(SCRY_APP_VERSION) · \(identity.context) · \(identity.host.mode)")
            print("\(result.grants.count) of 4 permissions allowed · Screen lock: \(result.screenLock)")
            for blocker in result.blockers { print(blocker.failure) }
            print("No live capabilities verified. Capture, input and target behavior remain unverified.")
        }
    }
}

private extension AuthGrant {
    func json(now: UInt64) -> JSONObject {
        ["grant_id": id, "kind": kind.rawValue, "session": scope.sessionName, "target_binary": scope.targetBinary,
         "attach_mode": scope.attachMode.rawValue, "sandbox_mode": scope.sandboxMode.rawValue, "expires_in_ms": remainingMS(at: now)]
    }
}

private final class ConsentWaiter: @unchecked Sendable {
    private let lock = NSLock()
    private var decision: Result<Approval, HostFailure>?
    private let wake = DispatchSemaphore(value: 0)

    func wait(for request: PendingConsentRequest, store: AuthStore, fd: Int32) throws -> Approval {
        try store.enqueue(request) { [self] result in
            lock.withLock { decision = result }
            wake.signal()
        }
        while wake.wait(timeout: .now() + .milliseconds(50)) == .timedOut {
            var client = pollfd(fd: fd, events: Int16(POLLIN), revents: 0)
            if scry_glass_engine_now_ns() >= request.deadlineNs || poll(&client, 1, 0) > 0 {
                store.decide(request.id, kind: nil)
            }
        }
        return try lock.withLock {
            guard let decision else { throw HostFailure.denied }
            return try decision.get()
        }
    }
}

private final class HostRuntime: @unchecked Sendable {
    let identity: HostIdentity
    let store: AuthStore
    private let lock = NSLock()
    private var active: GlassSession?
    private let sessions = DispatchGroup()

    init(identity: HostIdentity, changed: @escaping @Sendable () -> Void) {
        self.identity = identity
        store = AuthStore(clock: { scry_glass_engine_now_ns() }, changed: changed)
    }

    func cancel(_ reason: HostFailure, matching id: String? = nil) {
        let session = lock.withLock { active }
        if id == nil || session?.grant.id == id { session?.cancel(reason) }
    }

    func shutdown() async {
        store.revoke(nil, shutdown: true)
        cancel(HostFailure("HOST_DISCONNECTED", "Scry is quitting or relaunching."))
        await withCheckedContinuation { continuation in
            sessions.notify(queue: .global(qos: .userInitiated)) { continuation.resume() }
        }
    }

    @discardableResult
    func revoke(_ id: String?) -> (count: Int, active: String?) {
        let result = store.revoke(id)
        if let grant = result.active { cancel(.revoked, matching: grant) }
        return result
    }

    private func lease() throws -> HostLease {
        if let session = lock.withLock({ active }) { return try session.lease() }
        var lease = ScryGlassLease()
        scry_glass_lease_init(&lease, nil)
        let fd = Darwin.open(cString(lease.lock_path), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)
        if fd < 0 && errno == ENOENT { return HostLease() }
        guard fd >= 0 else { throw HostFailure.busy }
        defer { close(fd) }
        var file = stat()
        guard fstat(fd, &file) == 0, file.st_mode & S_IFMT == S_IFREG, file.st_uid == geteuid(),
              file.st_mode & 0o077 == 0 else { throw HostFailure.busy }
        if flock(fd, LOCK_SH | LOCK_NB) != 0 { return HostLease(state: "active") }
        return HostLease()
    }

    func readiness(compatible: Bool = true, rejection: HostFailure? = nil) -> HostReadiness {
        let signals = HostReadiness.sample()
        do {
            return HostReadiness(signals, lease: try lease(), serviceIssue: identity.signingIssue,
                                 compatible: compatible, rejection: rejection)
        } catch {
            return HostReadiness(signals, serviceIssue: HostFailure("HOST_LEASE_BUSY", "Cannot verify the host lease."),
                                 compatible: compatible, rejection: rejection)
        }
    }

    private func list() throws -> JSONObject {
        let state = store.snapshot()
        let current = state.active
        let now = scry_glass_engine_now_ns()
        let active: JSONObject = ["active": current != nil, "session": current?.scope.sessionName ?? "",
                                  "target_binary": current?.scope.targetBinary ?? "", "target_pid": current?.binding?.pid ?? 0,
                                  "grant_id": current?.id ?? "", "lease": try lease().json]
        return ["active_session": active, "grants": state.grants.map { grant in
            var data = grant.json(now: now)
            data["state"] = grant.state.rawValue
            data["requester_identifier"] = grant.request.requester.signingId
            data["caller_label"] = grant.request.callerLabel
            return data
        }]
    }

    private func consent(_ channel: HostChannel, peer: HostPeer, params: HostParameters,
                         scope: GrantScope, ttl: UInt64, inline: Bool) throws -> Approval {
        let kindName = try inline ? "once" : params.text("kind")
        guard let kind = GrantKind(rawValue: kindName) else { throw HostFailure.invalid }
        let waitMS = try params.number(inline ? "auth_wait_ms" : "wait_ms", default: SCRY_GLASS_HOST_AUTH_WAIT_MS)
        guard waitMS > 0 else { throw HostFailure.required }
        let request = PendingConsentRequest(requester: peer.principal, requesterPath: peer.path,
                                            callerLabel: try params.text("caller_label", limit: Int(SCRY_MAX_TEXT), fallback: ""),
                                            scope: scope, kind: kind, ttlMS: ttl,
                                            deadlineNs: scry_glass_engine_now_ns() + min(waitMS, SCRY_GLASS_HOST_MAX_TTL_MS) * 1_000_000,
                                            inline: inline)
        return try ConsentWaiter().wait(for: request, store: store, fd: channel.fd)
    }

    private func open(_ channel: HostChannel, peer: HostPeer, params: HostParameters, scope: GrantScope, ttl: UInt64) throws {
        guard try params.flag("opt_in_host_lease") else {
            throw HostFailure("HOST_LEASE_REQUIRED", "Opt in to the local host lease before starting a session.")
        }
        let evidence = try params.text("evidence_dir")
        guard evidence.hasPrefix("/") else { throw HostFailure.invalid }
        let grant: AuthGrant
        let inline = params.fields["auth_token"] == nil
        if !inline {
            guard let token = params.fields["auth_token"] as? String else { throw HostFailure.required }
            grant = try store.authorized(token: token, scope: scope)
        } else {
            if let blocker = readiness().blockers.first { throw blocker.failure }
            guard try !params.flag("non_interactive", default: false) else { throw HostFailure.required }
            grant = try consent(channel, peer: peer, params: params, scope: scope, ttl: ttl, inline: true).grant
        }
        var claimed = false
        defer {
            if !claimed && inline { store.revoke(grant.id) }
        }
        let sample = readiness()
        if let blocker = sample.blockers.first { throw blocker.failure }
        let current = try HostPeer(fd: channel.fd)
        guard current.identity.pid == peer.identity.pid, current.identity.start_tvsec == peer.identity.start_tvsec,
              current.identity.start_tvusec == peer.identity.start_tvusec,
              identity.rejection(current, daemonOnly: true) == nil else { throw HostFailure.untrusted }
        _ = try identity.target(scope.targetBinary)
        let session = try GlassSession(grant: grant, store: store)
        try lock.withLock {
            guard active == nil else { throw HostFailure.busy }
            try store.claim(grant.id, scope: scope)
            claimed = true
            active = session
            sessions.enter()
        }
        defer {
            lock.withLock {
                store.finish(grant.id)
                active = nil
            }
            sessions.leave()
        }
        session.run(channel, identity: identity, ttl: ttl, evidence: evidence, readiness: sample)
    }

    func handle(_ fd: Int32) {
        let channel = HostChannel(fd)
        do {
            let peer = try HostPeer(fd: fd)
            var request = try channel.read()
            guard peer.identity.euid == identity.host.identity.euid,
                  peer.identity.asid == identity.host.identity.asid else { throw HostFailure.untrusted }
            if request.op == "host.status" {
                let rejected = identity.rejection(peer, daemonOnly: request.params.fields["client_role"] as? String == "daemon")
                let compatible = request.params.compatible
                let sample = readiness(compatible: compatible, rejection: rejected)
                try channel.reply(identity.report(sample, caller: peer, rejection: rejected, compatible: compatible, auth: store.snapshot()))
                do { request = try channel.read() }
                catch let error as HostFailure where error.code == "HOST_DISCONNECTED" { return }
                guard compatible else { throw HostFailure.version }
            }
            let params = request.params
            if let reason = identity.rejection(peer, daemonOnly: request.op == "session.open") { throw reason }
            guard params.compatible else { throw HostFailure.version }
            switch request.op {
            case "auth.list":
                try channel.reply(list())
            case "auth.revoke":
                let all = try params.flag("all", default: false)
                let grantID = try params.text("grant_id", fallback: "")
                guard all == grantID.isEmpty else { throw HostFailure.invalid }
                let result = revoke(all ? nil : grantID)
                if let id = result.active, sessions.wait(timeout: .now() + .seconds(1)) == .timedOut,
                   lock.withLock({ active?.grant.id == id }) {
                    throw HostFailure("HOST_TIMEOUT", "The grant was revoked, but the session is still stopping.")
                }
                try channel.reply(["revoked_count": result.count, "stopped_active_session": result.active != nil])
            case "auth.request", "session.open":
                let scope = try params.scope(identity)
                let ttl = try params.number("ttl_ms", default: SCRY_GLASS_HOST_DEFAULT_TTL_MS)
                guard ttl > 0, ttl <= SCRY_GLASS_HOST_MAX_TTL_MS else { throw HostFailure.invalid }
                if request.op == "session.open" {
                    try open(channel, peer: peer, params: params, scope: scope, ttl: ttl)
                } else {
                    let approval = try consent(channel, peer: peer, params: params, scope: scope, ttl: ttl, inline: false)
                    var data = approval.grant.json(now: scry_glass_engine_now_ns())
                    data["auth_token"] = approval.token
                    do { try channel.reply(data) }
                    catch { revoke(approval.grant.id); throw error }
                }
            default: throw HostFailure.invalid
            }
        } catch let failure as HostFailure {
            channel.fail(failure)
        } catch {
            channel.fail(.disconnected)
        }
    }
}

@MainActor
final class GlassHostService {
    let identity: HostIdentity
    private var socket: HostSocket?
    private var runtime: HostRuntime?
    private(set) var issue: HostFailure?
    var onChange: (@MainActor @Sendable () -> Void)?

    init(identity: HostIdentity) { self.identity = identity }

    func start(takeover: Bool = false) {
        guard socket == nil else { return }
        do {
            let owner = try HostSocket(identity: identity, takeover: takeover)
            let runtime = HostRuntime(identity: identity) { [weak self] in
                Task { @MainActor in self?.onChange?() }
            }
            self.runtime = runtime
            socket = owner
            issue = nil
            owner.serve { runtime.handle($0) }
        } catch let failure as HostFailure {
            issue = failure
        } catch {
            issue = HostFailure("HOST_NOT_RUNNING", "Cannot start the Glass service. \(error.localizedDescription)")
        }
    }

    func readiness() -> HostReadiness {
        runtime?.readiness() ?? HostReadiness(HostReadiness.sample(), serviceIssue: issue ?? .disconnected)
    }

    func snapshot() -> AuthorizationSnapshot { runtime?.store.snapshot() ?? AuthorizationSnapshot() }
    func decide(_ id: UUID, kind: GrantKind?) { runtime?.store.decide(id, kind: kind) }
    func revoke(_ id: String?) { runtime?.revoke(id) }
    func stop(_ reason: HostFailure) { runtime?.cancel(reason) }

    var running: Bool { socket != nil }

    func relinquishForRelaunch() async {
        await runtime?.shutdown()
        socket?.release()
        socket = nil
        runtime = nil
    }
}
