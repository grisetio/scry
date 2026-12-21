import CryptoKit
import Foundation
import Security

struct HostFailure: Error, Equatable, CustomStringConvertible {
    let code: String
    let message: String
    var description: String { "\(code): \(message)" }

    init(_ code: String, _ message: String) {
        self.code = code
        self.message = message
    }

    static let denied = Self("HOST_AUTH_DENIED", "The request was declined or timed out. Ask for approval again.")
    static let expired = Self("HOST_AUTH_EXPIRED", "The authorization expired. Request a new one in Scry.")
    static let revoked = Self("HOST_AUTH_REVOKED", "The authorization was revoked in Scry.")
    static let required = Self("HOST_AUTH_REQUIRED", "Request a new authorization for this session and target.")
    static let scope = Self("HOST_AUTH_SCOPE_MISMATCH", "The daemon, session, target, mode and sandbox must match the approval.")
    static let busy = Self("HOST_LEASE_BUSY", "Another session holds the host lease. Stop it before trying again.")
    static let disconnected = Self("HOST_DISCONNECTED", "The local Glass connection closed.")
    static let invalid = Self("INVALID_ARGUMENT", "Invalid local Glass request. Check the operation and parameters.")
    static let version = Self("HOST_VERSION_MISMATCH", "Use the CLI and daemon from this version of Scry.app.")
    static let untrusted = Self("HOST_CALLER_UNTRUSTED", "Use the signed scry and scryd shipped with Scry.app.")
    static let adhoc = Self("HOST_ADHOC_UNTRUSTED", "This ad-hoc build only provides diagnostics. Install a signed copy of Scry.")
}

enum GrantKind: String { case once, timed }
enum GrantState: String { case pending, approved, attached, closed, expired, revoked }
enum AttachMode: String { case greybox, blackbox }
enum SandboxMode: String { case denyDefault = "deny-default", observe, none }

struct Principal: Equatable {
    let signingId: String
    let teamId: String
}

struct GrantScope: Equatable {
    let authorizedDaemon: Principal
    let sessionName: String
    let targetBinary: String
    let attachMode: AttachMode
    let sandboxMode: SandboxMode

    static func == (lhs: Self, rhs: Self) -> Bool {
        lhs.authorizedDaemon == rhs.authorizedDaemon && lhs.sessionName.utf8.elementsEqual(rhs.sessionName.utf8)
            && lhs.targetBinary.utf8.elementsEqual(rhs.targetBinary.utf8)
            && lhs.attachMode == rhs.attachMode && lhs.sandboxMode == rhs.sandboxMode
    }
}

struct PendingConsentRequest: Identifiable {
    let id = UUID()
    let requester: Principal
    let requesterPath: String
    let callerLabel: String
    let scope: GrantScope
    let kind: GrantKind
    let ttlMS: UInt64
    let deadlineNs: UInt64
    let inline: Bool
}

struct TargetIdentity: Equatable {
    let pid: Int32
    let startSec: UInt64
    let startUsec: UInt64
}

struct AuthGrant: Identifiable {
    let grantId: String
    let tokenHash: SHA256.Digest
    let request: PendingConsentRequest
    let kind: GrantKind
    let createdNs: UInt64
    let expiresNs: UInt64
    fileprivate(set) var state: GrantState = .approved
    fileprivate(set) var binding: TargetIdentity?

    var id: String { grantId }
    var scope: GrantScope { request.scope }

    func remainingMS(at now: UInt64) -> UInt64 {
        now < expiresNs ? (expiresNs - now) / 1_000_000 : 0
    }

    func accepts(_ digest: SHA256.Digest) -> Bool {
        tokenHash.withUnsafeBytes { a in
            digest.withUnsafeBytes { b in timingsafe_bcmp(a.baseAddress!, b.baseAddress!, a.count) == 0 }
        }
    }

    func validate(scope: GrantScope, now: UInt64, attached: Bool = false, reload: Bool = false) throws {
        if state == .revoked { throw HostFailure.revoked }
        if state == .expired || now >= expiresNs { throw HostFailure.expired }
        if state == .closed || state == .pending { throw HostFailure.required }
        guard self.scope == scope else { throw HostFailure.scope }
        if reload && kind != .timed {
            throw HostFailure("HOST_AUTH_REQUIRED", "Reload needs timed approval. Allow once covers one process only.")
        }
        guard state == (attached ? .attached : .approved) else { throw HostFailure.busy }
    }
}

struct AuthorizationSnapshot {
    var pending: [PendingConsentRequest] = []
    var grants: [AuthGrant] = []
    var active: AuthGrant?
}

struct Approval {
    let grant: AuthGrant
    let token: String
}

private func randomBytes(_ count: Int) throws -> Data {
    var bytes = Data(count: count)
    let status = bytes.withUnsafeMutableBytes { SecRandomCopyBytes(kSecRandomDefault, count, $0.baseAddress!) }
    guard status == errSecSuccess else { throw HostFailure("HOST_AUTH_DENIED", "Unable to generate a secure grant.") }
    return bytes
}

private extension Data {
    var hex: String { map { String(format: "%02x", $0) }.joined() }
}

final class AuthStore: @unchecked Sendable {
    typealias Decision = @Sendable (Result<Approval, HostFailure>) -> Void
    private let lock = NSLock()
    private let clock: @Sendable () -> UInt64
    private let changed: @Sendable () -> Void
    private var queue: [(request: PendingConsentRequest, respond: Decision)] = []
    private var grants: [AuthGrant] = []
    private var activeID: String?
    private var stopped = false

    init(clock: @escaping @Sendable () -> UInt64, changed: @escaping @Sendable () -> Void = {}) {
        self.clock = clock
        self.changed = changed
    }

    private func expire(at now: UInt64) {
        for i in grants.indices where grants[i].expiresNs <= now {
            if grants[i].state == .approved || grants[i].state == .attached { grants[i].state = .expired }
        }
    }

    func snapshot() -> AuthorizationSnapshot {
        lock.withLock {
            expire(at: clock())
            return AuthorizationSnapshot(pending: queue.map(\.request),
                                         grants: grants.filter { $0.state == .approved || $0.state == .attached },
                                         active: grants.first { $0.id == activeID })
        }
    }

    func enqueue(_ request: PendingConsentRequest, respond: @escaping Decision) throws {
        try lock.withLock {
            guard !stopped else { throw HostFailure.disconnected }
            guard request.ttlMS > 0, request.ttlMS <= SCRY_GLASS_HOST_MAX_TTL_MS,
                  request.deadlineNs > clock(), queue.count < 16 else { throw HostFailure.denied }
            queue.append((request, respond))
        }
        changed()
    }

    func decide(_ id: UUID, kind: GrantKind?) {
        let reply = lock.withLock { () -> (Decision, Result<Approval, HostFailure>)? in
            guard let index = queue.firstIndex(where: { $0.request.id == id }) else { return nil }
            let (request, callback) = queue.remove(at: index)
            let now = clock()
            guard !stopped, let kind, now < request.deadlineNs,
                  kind == .once || request.kind == .timed || request.inline else { return (callback, .failure(.denied)) }
            expire(at: now)
            if grants.count >= 512 {
                guard let old = grants.firstIndex(where: {
                    $0.id != activeID && [.closed, .revoked, .expired].contains($0.state)
                }) else { return (callback, .failure(.denied)) }
                grants.remove(at: old)
            }
            do {
                let bytes = try randomBytes(32)
                let grant = AuthGrant(grantId: try randomBytes(16).hex, tokenHash: SHA256.hash(data: bytes),
                                      request: request, kind: kind, createdNs: now,
                                      expiresNs: now + request.ttlMS * 1_000_000)
                grants.append(grant)
                return (callback, .success(Approval(grant: grant, token: bytes.hex)))
            } catch {
                return (callback, .failure(.denied))
            }
        }
        if let (callback, result) = reply {
            callback(result)
            changed()
        }
    }

    func authorized(token: String, scope: GrantScope) throws -> AuthGrant {
        guard token.utf8.count == 64 else { throw HostFailure.required }
        var bytes = Data()
        var high: UInt8?
        for c in token.utf8 {
            let digit: UInt8
            switch c {
            case 48...57: digit = c - 48
            case 97...102: digit = c - 87
            default: throw HostFailure.required
            }
            if let h = high {
                bytes.append(h << 4 | digit)
                high = nil
            } else {
                high = digit
            }
        }
        let hash = SHA256.hash(data: bytes)
        return try lock.withLock {
            guard !stopped, let grant = grants.first(where: { $0.accepts(hash) }) else { throw HostFailure.required }
            try grant.validate(scope: scope, now: clock())
            return grant
        }
    }

    func claim(_ id: String, scope: GrantScope) throws {
        try lock.withLock {
            guard !stopped, let i = grants.firstIndex(where: { $0.id == id }) else { throw HostFailure.required }
            try grants[i].validate(scope: scope, now: clock())
            guard activeID == nil else { throw HostFailure.busy }
            activeID = id
            grants[i].state = .attached
        }
        changed()
    }

    func validateActive(_ id: String, scope: GrantScope, reload: Bool = false) throws -> UInt64 {
        try lock.withLock {
            guard !stopped, activeID == id, let grant = grants.first(where: { $0.id == id }) else {
                throw HostFailure.revoked
            }
            try grant.validate(scope: scope, now: clock(), attached: true, reload: reload)
            return grant.expiresNs
        }
    }

    func bind(_ target: TargetIdentity?, to id: String) throws {
        try lock.withLock {
            guard !stopped, activeID == id, let i = grants.firstIndex(where: { $0.id == id }) else {
                throw HostFailure.revoked
            }
            try grants[i].validate(scope: grants[i].scope, now: clock(), attached: true)
            grants[i].binding = target
        }
        changed()
    }

    func finish(_ id: String) {
        lock.withLock {
            guard activeID == id, let i = grants.firstIndex(where: { $0.id == id }) else { return }
            activeID = nil
            grants[i].binding = nil
            expire(at: clock())
            if grants[i].state == .attached {
                grants[i].state = (grants[i].kind == .timed && !grants[i].request.inline) ? .approved : .closed
            }
        }
        changed()
    }

    @discardableResult
    func revoke(_ id: String?, shutdown: Bool = false) -> (count: Int, active: String?) {
        var callbacks: [Decision] = []
        let result = lock.withLock { () -> (Int, String?) in
            if shutdown { stopped = true }
            if id == nil {
                callbacks = queue.map(\.respond)
                queue.removeAll()
            }
            expire(at: clock())
            var count = 0
            var active: String?
            for i in grants.indices where id == nil || grants[i].id == id {
                if grants[i].state == .approved || grants[i].state == .attached {
                    grants[i].state = .revoked
                    count += 1
                    if activeID == grants[i].id { active = activeID }
                }
            }
            return (count, active)
        }
        for callback in callbacks { callback(.failure(.denied)) }
        changed()
        return result
    }
}
