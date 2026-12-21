import Foundation

struct CheckFailure: Error, CustomStringConvertible {
    let description: String

    init(_ description: String) { self.description = description }
}

enum SelfCheck {
    static func run() throws {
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
