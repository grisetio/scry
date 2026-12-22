import AppKit
@preconcurrency import ApplicationServices
import SwiftUI

enum Privacy {
    static func preflight() -> Set<Permission> {
        HostReadiness(HostReadiness.sample()).grants
    }

    @MainActor
    static func request(_ permission: Permission) {
        switch permission {
        case .accessibility:
            let key = kAXTrustedCheckOptionPrompt.takeUnretainedValue() as String
            _ = AXIsProcessTrustedWithOptions([key: true] as CFDictionary)
        case .screenRecording: _ = CGRequestScreenCaptureAccess()
        case .postEvent: _ = CGRequestPostEventAccess()
        case .inputMonitoring: _ = CGRequestListenEventAccess()
        }
    }
}

@MainActor @Observable
final class Companion {
    enum Feedback { case copied, rechecked }

    private(set) var permissions: Permissions
    private(set) var installation: Installation
    private(set) var vm: VMStatus
    private(set) var message: String?
    private(set) var feedback: Feedback?
    private(set) var requesting = false
    private(set) var relaunching = false
    let icon: NSImage
    private let executable: URL
    @ObservationIgnored private var checkingVM = false
    @ObservationIgnored private var pollTask: Task<Void, Never>?
    @ObservationIgnored private var confirmation: Task<Void, Never>?

    let service: GlassHostService?
    private(set) var readiness: HostReadiness
    private(set) var authorization = AuthorizationSnapshot()
    private(set) var now: UInt64 = 0
    @ObservationIgnored private var simulated: AuthStore?
    @ObservationIgnored var statusChanged: (() -> Void)?
    @ObservationIgnored var consentApproved: (() -> Void)?

    init(preview: Preview?, service: GlassHostService?) {
        self.service = service
        executable = Bundle.main.executableURL!
        let paths = Installation(executable: executable, preview: preview != nil)
        installation = paths
        let sample = preview.map { HostReadiness.preview($0.grants) } ?? service!.readiness()
        readiness = sample
        permissions = Permissions(preview: preview) { sample.grants }
        vm = preview.map { .report(.preview($0)) } ?? .checking
        icon = NSImage(contentsOf: paths.icon) ?? NSWorkspace.shared.icon(forFile: Bundle.main.bundlePath)
        resetSimulation()
    }

    private func resetSimulation() {
        guard let preview = permissions.preview else { return }
        let store = AuthStore(clock: { 0 })
        simulated = store
        if preview == .pending || preview == .active {
            let daemon = Principal(signingId: "io.griset.scry.scryd", teamId: "Preview")
            let scope = GrantScope(authorizedDaemon: daemon, sessionName: "Inspector", targetBinary: "/Applications/Example.app/Contents/MacOS/Example",
                                   attachMode: .greybox, sandboxMode: .denyDefault)
            let request = PendingConsentRequest(requester: daemon, requesterPath: "/Applications/Scry.app/Contents/MacOS/scryd",
                                                callerLabel: "Example", scope: scope, kind: preview == .active ? .timed : .once,
                                                ttlMS: 300_000, deadlineNs: 60_000_000_000, inline: preview != .active)
            do {
                try store.enqueue(request) { _ in }
                if preview == .active {
                    store.decide(request.id, kind: .timed)
                    guard let grant = store.snapshot().grants.first else { throw HostFailure.denied }
                    try store.claim(grant.id, scope: scope)
                    try store.bind(TargetIdentity(pid: 2048, startSec: 1, startUsec: 0), to: grant.id)
                }
            } catch { message = "Couldn’t load the preview. \(error)" }
        }
        refreshHost()
    }

    func decide(_ id: UUID, kind: GrantKind?) {
        service?.decide(id, kind: kind)
        simulated?.decide(id, kind: kind)
        refreshHost()
        if kind != nil && permissions.preview == nil && authorization.pending.isEmpty {
            consentApproved?()
        }
    }

    func revoke(_ id: String?) {
        service?.revoke(id)
        if let result = simulated?.revoke(id), let active = result.active { simulated?.finish(active) }
        refreshHost()
    }

    func stopSession() {
        service?.stop(HostFailure("SESSION_CANCELLED", "The user stopped the session in Scry."))
        if let active = authorization.active { simulated?.finish(active.id) }
        refreshHost()
    }

    func setVisible(_ visible: Bool) {
        guard permissions.visible != visible else { return }
        permissions.visible = visible
        if visible {
            refreshHost()
        } else {
            confirmation?.cancel()
            feedback = nil
            updateTimer()
        }
    }

    private func updateTimer() {
        guard permissions.visible, service != nil else {
            pollTask?.cancel()
            pollTask = nil
            return
        }
        guard pollTask == nil else { return }
        pollTask = Task { [weak self] in
            while !Task.isCancelled {
                let interval = self?.authorization.grants.isEmpty == false ? 1 : (self?.permissions.shouldPoll == true ? 2 : 5)
                do { try await Task.sleep(for: .seconds(interval), tolerance: .milliseconds(100)) }
                catch { return }
                guard let self, self.permissions.visible else { return }
                self.refreshHost()
            }
        }
    }

    func refreshHost() {
        if let service {
            now = scry_glass_engine_now_ns()
            authorization = service.snapshot()
            readiness = service.readiness()
            let observed = readiness.grants
            permissions.refresh { observed }
        } else if let simulated {
            authorization = simulated.snapshot()
            readiness = .preview(permissions.grants, active: authorization.active != nil)
        }
        statusChanged?()
        updateTimer()
    }

    func recheck() {
        message = nil
        if permissions.preview != nil {
            permissions.resetPreview()
            resetSimulation()
        } else {
            if !relaunching { service?.start() }
            vm = .checking
            refresh()
        }
        confirm(.rechecked)
    }

    func refresh() {
        guard permissions.preview == nil else { return }
        refreshHost()
        installation = Installation(executable: executable)
        guard !checkingVM else { return }
        guard let helper = installation.vm else {
            vm = .unavailable("No scry-vmd")
            return
        }
        checkingVM = true
        DispatchQueue.global(qos: .utility).async { [weak self] in
            let result = VMStatus.read(helper)
            Task { @MainActor [weak self] in
                self?.vm = result
                self?.checkingVM = false
            }
        }
    }

    func allow(_ permission: Permission) {
        guard !requesting else { return }
        message = nil
        var requested: Permission?
        permissions.request(permission) { requested = $0 }
        guard let requested else { refreshHost(); return }
        requesting = true
        Privacy.request(requested)
        requesting = false
        refreshHost()
    }

    func settings(_ permission: Permission) {
        guard permissions.preview == nil else {
            message = "Preview only. System Settings stays closed."
            return
        }
        message = NSWorkspace.shared.open(permission.settingsURL)
            ? nil : "Couldn’t open System Settings. Open Privacy & Security manually."
    }

    func copyCommand() {
        guard permissions.preview == nil else {
            message = "Preview only. The clipboard hasn’t changed."
            return
        }
        guard let command = installation.pathCommand else { return }
        message = nil
        let pasteboard = NSPasteboard.general
        pasteboard.clearContents()
        guard pasteboard.setString(command, forType: .string) else {
            feedback = nil
            message = "Couldn’t copy the command. Try again."
            return
        }
        confirm(.copied)
    }

    private func confirm(_ value: Feedback) {
        confirmation?.cancel()
        feedback = value
        confirmation = Task { [weak self] in
            do { try await Task.sleep(for: .seconds(2)) } catch { return }
            self?.feedback = nil
        }
    }

    func relaunch() {
        guard permissions.preview == nil else {
            message = "Preview only. Scry won’t relaunch."
            return
        }
        guard !relaunching else { return }
        relaunching = true
        Task {
            await service?.relinquishForRelaunch()
            do {
                if Bundle.main.bundleURL.pathExtension == "app" {
                    let config = NSWorkspace.OpenConfiguration()
                    config.createsNewApplicationInstance = true
                    config.arguments = ["--takeover"]
                    _ = try await NSWorkspace.shared.openApplication(at: Bundle.main.bundleURL, configuration: config)
                } else {
                    _ = try Process.run(executable, arguments: ["--takeover"])
                }
                NSApplication.shared.terminate(nil)
            } catch {
                service?.start()
                refreshHost()
                relaunching = false
                message = "Couldn’t relaunch Scry. Quit and reopen the app."
            }
        }
    }
}

@MainActor
final class ScryApplication: NSObject, NSApplicationDelegate, NSWindowDelegate, NSMenuDelegate {
    private let model: Companion
    private let window: NSWindow

    private let background: Bool
    private let takeover: Bool
    private var statusItem: NSStatusItem?

    init(preview: Preview?, service: GlassHostService?, background: Bool, takeover: Bool = false) {
        self.background = background
        self.takeover = takeover
        model = Companion(preview: preview, service: service)
        window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 764, height: 932),
                          styleMask: [.titled, .closable, .miniaturizable, .resizable, .fullSizeContentView],
                          backing: .buffered, defer: false)
        super.init()
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        NSApp.applicationIconImage = model.icon
        NSApp.mainMenu = mainMenu()
        window.title = "Scry"
        window.titleVisibility = .hidden
        window.titlebarAppearsTransparent = true
        window.setAccessibilityIdentifier("scry.window")
        window.isReleasedWhenClosed = false
        window.delegate = self
        let host = NSHostingView(rootView: ReadinessView(model: model))
        host.sizingOptions = []
        window.contentView = host
        window.contentMinSize = NSSize(width: 680, height: 470)
        window.setContentSize(NSSize(width: 764, height: 932))
        window.center()
        if let service = model.service {
            installStatusItem()
            model.statusChanged = { [weak self] in self?.updateStatus() }
            model.consentApproved = { [weak self] in self?.hideWindow() }
            service.onChange = { [weak self] in
                guard let self else { return }
                let previous = self.model.authorization.pending.first?.id
                let hadActive = self.model.authorization.active != nil
                self.model.refreshHost()
                if let id = self.model.authorization.pending.first?.id, id != previous {
                    self.openWindow()
                } else if !hadActive && self.model.authorization.active != nil && self.model.authorization.pending.isEmpty {
                    self.hideWindow()
                }
            }
            let workspace = NSWorkspace.shared.notificationCenter
            for name in [NSWorkspace.willSleepNotification, NSWorkspace.screensDidSleepNotification, NSWorkspace.sessionDidResignActiveNotification] {
                workspace.addObserver(self, selector: #selector(interrupted(_:)), name: name, object: nil)
            }
            DistributedNotificationCenter.default().addObserver(self, selector: #selector(interrupted(_:)),
                                                                 name: Notification.Name("com.apple.screenIsLocked"), object: nil,
                                                                 suspensionBehavior: .deliverImmediately)
            service.start(takeover: takeover)
        }
        model.refreshHost()
        if !background || !model.permissions.complete || model.service?.issue != nil || !model.authorization.pending.isEmpty {
            window.makeKeyAndOrderFront(nil)
        }
        model.setVisible(window.isVisible && window.occlusionState.contains(.visible))
        model.refresh()
    }

    func applicationDidBecomeActive(_ notification: Notification) {
        model.refresh()
    }

    func windowDidChangeOcclusionState(_ notification: Notification) {
        model.setVisible(window.isVisible && window.occlusionState.contains(.visible))
    }

    func windowWillClose(_ notification: Notification) {
        model.setVisible(false)
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { model.permissions.preview != nil }

    func applicationShouldHandleReopen(_ sender: NSApplication, hasVisibleWindows flag: Bool) -> Bool {
        openWindow()
        return false
    }

    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
        guard let service = model.service, service.running else { return .terminateNow }
        Task {
            await service.relinquishForRelaunch()
            sender.reply(toApplicationShouldTerminate: true)
        }
        return .terminateLater
    }

    func applicationWillTerminate(_ notification: Notification) {
        model.service?.stop(.disconnected)
        if let statusItem { NSStatusBar.system.removeStatusItem(statusItem) }
    }

    @objc private func interrupted(_ note: Notification) {
        let sleep = note.name == NSWorkspace.willSleepNotification || note.name == NSWorkspace.screensDidSleepNotification
        model.service?.stop(HostFailure(sleep ? "HOST_DISPLAY_UNAVAILABLE" : "HOST_SESSION_LOCKED",
                                        sleep ? "The display went to sleep." : "The console session is no longer active."))
    }

    @objc private func openWindow() {
        if window.isMiniaturized { window.deminiaturize(nil) }
        window.makeKeyAndOrderFront(nil)
        NSApp.activate()
    }

    private func hideWindow() {
        window.orderOut(nil)
        model.setVisible(false)
        NSApp.deactivate()
    }

    @objc private func stopActive() { model.stopSession() }
    @objc private func revokeAll() { model.revoke(nil) }

    private var status: (String, String) {
        if !model.authorization.pending.isEmpty { return ("Pending Consent", "person.crop.circle.badge.questionmark") }
        if model.authorization.active != nil { return ("Active Session", "eye.fill") }
        if !model.readiness.blockers.isEmpty { return ("Setup Needed", "exclamationmark.circle") }
        return ("Idle", "eye")
    }

    private func installStatusItem() {
        let item = NSStatusBar.system.statusItem(withLength: NSStatusItem.squareLength)
        item.menu = NSMenu(title: "Scry")
        item.menu?.delegate = self
        statusItem = item
        updateStatus()
    }

    private func updateStatus() {
        guard let button = statusItem?.button else { return }
        let (title, symbol) = status
        button.image = NSImage(systemSymbolName: symbol, accessibilityDescription: "Scry: \(title)")
        button.toolTip = "Scry: \(title)"
        button.setAccessibilityLabel("Scry: \(title)")
    }

    func menuNeedsUpdate(_ menu: NSMenu) {
        model.refreshHost()
        menu.removeAllItems()
        menu.addItem(withTitle: "Scry · \(status.0)", action: nil, keyEquivalent: "")
        menu.addItem(.separator())
        menu.addItem(withTitle: "Open Scry", action: #selector(openWindow), keyEquivalent: "").target = self
        if model.authorization.active != nil {
            menu.addItem(withTitle: "Stop Active Session", action: #selector(stopActive), keyEquivalent: "").target = self
        }
        if !model.authorization.grants.isEmpty {
            menu.addItem(withTitle: "Revoke All Grants", action: #selector(revokeAll), keyEquivalent: "").target = self
        }
        menu.addItem(.separator())
        menu.addItem(withTitle: "Quit Scry", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")
    }

    private func mainMenu() -> NSMenu {
        let bar = NSMenu()
        let app = NSMenu(title: "Scry")
        bar.addItem(withTitle: "Scry", action: nil, keyEquivalent: "").submenu = app
        app.addItem(withTitle: "About Scry", action: #selector(NSApplication.orderFrontStandardAboutPanel(_:)), keyEquivalent: "")
        app.addItem(.separator())
        app.addItem(withTitle: "Hide Scry", action: #selector(NSApplication.hide(_:)), keyEquivalent: "h")
        app.addItem(withTitle: "Hide Others", action: #selector(NSApplication.hideOtherApplications(_:)),
                    keyEquivalent: "h").keyEquivalentModifierMask = [.command, .option]
        app.addItem(withTitle: "Show All", action: #selector(NSApplication.unhideAllApplications(_:)), keyEquivalent: "")
        app.addItem(.separator())
        app.addItem(withTitle: "Quit Scry", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")
        let menu = NSMenu(title: "Window")
        bar.addItem(withTitle: "Window", action: nil, keyEquivalent: "").submenu = menu
        menu.addItem(withTitle: "Minimize", action: #selector(NSWindow.performMiniaturize(_:)), keyEquivalent: "m")
        menu.addItem(withTitle: "Zoom", action: #selector(NSWindow.performZoom(_:)), keyEquivalent: "")
        menu.addItem(withTitle: "Close", action: #selector(NSWindow.performClose(_:)), keyEquivalent: "w")
        for item in app.items + menu.items {
            if let action = item.action {
                let name = NSStringFromSelector(action).trimmingCharacters(in: CharacterSet(charactersIn: ":"))
                item.setAccessibilityIdentifier("scry.menu.\(name)")
            }
        }
        NSApp.windowsMenu = menu
        return bar
    }
}

@main
enum Entry {
    static let arguments = Array(CommandLine.arguments.dropFirst())
    static let preview = arguments.count == 2 && arguments.first == "--preview-state"
        ? Preview(rawValue: arguments[1]) : nil
    static let usage = """
    Scry [--background] [--takeover] [--dev-allow-adhoc-peer-dir <directory>]
           Scry --self-check | --list-permissions | --version | --doctor [--json]
           Scry --preview-state \(Preview.allCases.map(\.rawValue).joined(separator: "|"))
    """

    static func invalid() -> Never {
        FileHandle.standardError.write(Data("usage: \(usage)\n".utf8))
        exit(2)
    }

    @MainActor
    static func main() {
        do {
            switch arguments {
            case ["--version"]:
                print(SCRY_APP_VERSION)
            case ["--doctor"], ["--doctor", "--json"]:
                try HostReadiness.doctor(json: arguments.contains("--json"))
            case ["--self-check"]:
                try SelfCheck.run()
                print("Scry self-check: passed doctor, permissions, authorization and readiness checks")
            case ["--list-permissions"]:
                print(try Permission.report(Privacy.preflight()))
            case ["--help"], ["-h"]:
                print(usage)
            default:
                var background = false
                var takeover = false
                var directory: String?
                var service: GlassHostService?
                if preview == nil {
                    var args = arguments.makeIterator()
                    while let flag = args.next() {
                        switch flag {
                        case "--background" where !background: background = true
                        case "--takeover" where !takeover: takeover = true
                        case "--dev-allow-adhoc-peer-dir" where directory == nil:
                            guard let path = args.next(), path.hasPrefix("/") else { invalid() }
                            directory = path
                        default: invalid()
                        }
                    }
                    service = try GlassHostService(identity: HostIdentity(devDirectory: directory))
                }
                let app = NSApplication.shared
                app.setActivationPolicy(.regular)
                let controller = ScryApplication(preview: preview, service: service, background: background, takeover: takeover)
                app.delegate = controller
                withExtendedLifetime(controller) { app.run() }
            }
        } catch {
            FileHandle.standardError.write(Data("Scry: \(error)\n".utf8))
            exit(1)
        }
    }
}
