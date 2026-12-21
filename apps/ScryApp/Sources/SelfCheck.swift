import CryptoKit
import Foundation

struct CheckFailure: Error, CustomStringConvertible {
    let description: String

    init(_ description: String) { self.description = description }
}

enum SelfCheck {
    static let daemon = Principal(signingId: "io.griset.scry.scryd", teamId: "TEST")
    static let scope = GrantScope(authorizedDaemon: daemon, sessionName: "Example", targetBinary: "/example",
                                  attachMode: .greybox, sandboxMode: .denyDefault)

    static func request(_ kind: GrantKind) -> PendingConsentRequest {
        PendingConsentRequest(requester: Principal(signingId: "io.griset.scry.scry", teamId: "TEST"),
                              requesterPath: "/tools/scry", callerLabel: "Example", scope: scope,
                              kind: kind, ttlMS: 1000, deadlineNs: 10_000_000_000, inline: false)
    }

    private final class Response: @unchecked Sendable {
        private let lock = NSLock()
        private var value: Result<Approval, HostFailure>?

        func receive(_ result: Result<Approval, HostFailure>) {
            lock.withLock { value = result }
        }

        func approval() throws -> Approval {
            try lock.withLock {
                guard let value else { throw CheckFailure("Missing approval") }
                return try value.get()
            }
        }
    }

    static func approve(_ store: AuthStore, kind: GrantKind) throws -> Approval {
        let response = Response()
        let input = request(kind)
        try store.enqueue(input, respond: response.receive)
        guard store.snapshot().pending.first?.id == input.id else { throw CheckFailure("Missing consent request") }
        store.decide(input.id, kind: kind)
        return try response.approval()
    }

    private static func authorization() throws {
        let store = AuthStore(clock: { 100 })
        for kind in [GrantKind.once, .timed] {
            let approval = try approve(store, kind: kind)
            let grant = try store.authorized(token: approval.token, scope: scope)
            let token = Array(approval.token.utf8)
            let raw = Data(stride(from: 0, to: token.count, by: 2).compactMap {
                UInt8(String(decoding: token[$0...($0 + 1)], as: UTF8.self), radix: 16)
            })
            guard grant.id.count == 32, raw.count == 32, grant.accepts(SHA256.hash(data: raw)),
                  grant.request.requester != grant.scope.authorizedDaemon, grant.scope.authorizedDaemon == daemon,
                  grant.state == .approved else { throw CheckFailure("Token hash or dual principal") }
            try store.claim(grant.id, scope: scope)
            let reload = try? store.validateActive(grant.id, scope: scope, reload: true)
            guard (reload != nil) == (kind == .timed) else { throw CheckFailure("Reload policy") }
            store.finish(grant.id)
            let reusable = try? store.authorized(token: approval.token, scope: scope)
            guard (reusable != nil) == (kind == .timed) else { throw CheckFailure("Disconnect policy") }
        }
        let ready = HostReadiness.preview(Set(Permission.allCases))
        var locked = ready.signals
        locked.screen_locked = 1
        guard ready.available, ready.permissionsReady, ready.screenLock == "unknown", !ready.gaps.isEmpty,
              !HostReadiness(locked).available, !HostReadiness.preview([]).permissionsReady else {
            throw CheckFailure("Host availability and permissions")
        }
    }

    static func run() throws {
        try authorization()
        let vm = """
        {"protocol":"scry-vm","version":1,"ready_cold_boot":true,"slots":{"available":1},
         "host":{"vz_supported":true,"entitlement_checked":true,"entitlement_virtualization":true,"apfs_clone_supported":true},
         "golden":{"dir_exists":true,"has_disk":true,"has_aux":true,"has_hardware_model":true,"hardware_model_supported":true}}
        """
        guard try VMDoctor.parse(Data(vm.utf8)).passed else { throw CheckFailure("VM doctor") }
        let glass = """
        {"v":1,"type":"doctor","tool":"scry-glassd","ok":false,
         "tcc":{"accessibility":true,"screen_recording":false,"post_event":true,"listen_event":false,"probed":true}}
        """
        let grants = try GlassDoctor.grants(from: Data(glass.utf8))
        guard grants == [.accessibility, .postEvent] else { throw CheckFailure("Glass doctor") }
        var state = Permissions(preview: nil) { grants }
        guard !state.shouldPoll else { throw CheckFailure("Polling a hidden window") }
        state.visible = true
        var requests: [Permission] = []
        for permission in Permission.allCases {
            state.request(permission) { requests.append($0) }
        }
        guard state.shouldPoll, state.screenRequested, state.grants == grants,
              requests == [.screenRecording, .inputMonitoring] else { throw CheckFailure("Permission requests") }
        state.refresh { Set(Permission.allCases) }
        guard state.complete, !state.shouldPoll else { throw CheckFailure("Polling after grants") }
        let panes = ["Accessibility", "ScreenCapture", "Accessibility", "ListenEvent"]
        guard Permission.allCases.map(\.settingsURL.absoluteString) == panes.map({
            "x-apple.systempreferences:com.apple.preference.security?Privacy_\($0)"
        }) else { throw CheckFailure("Privacy settings URLs") }
    }
}
