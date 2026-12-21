import AppKit
@preconcurrency import ApplicationServices
import SwiftUI

enum Privacy {
    static func preflight() -> Set<Permission> {
        Set(Permission.allCases.filter { permission in
            switch permission {
            case .accessibility: AXIsProcessTrusted()
            case .screenRecording: CGPreflightScreenCaptureAccess()
            case .postEvent: CGPreflightPostEventAccess()
            case .inputMonitoring: CGPreflightListenEventAccess()
            }
        })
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

    init(preview: Preview?) {
        executable = Bundle.main.executableURL!
        let paths = Installation(executable: executable, preview: preview != nil)
        installation = paths
        permissions = Permissions(preview: preview, preflight: Privacy.preflight)
        vm = preview.map { .report(.preview($0)) } ?? .checking
        icon = NSImage(contentsOf: paths.icon) ?? NSWorkspace.shared.icon(forFile: Bundle.main.bundlePath)
    }

    func setVisible(_ visible: Bool) {
        guard permissions.visible != visible else { return }
        permissions.visible = visible
        if visible {
            refreshPermissions()
        } else {
            confirmation?.cancel()
            feedback = nil
            updateTimer()
        }
    }

    private func updateTimer() {
        guard permissions.shouldPoll else {
            pollTask?.cancel()
            pollTask = nil
            return
        }
        guard pollTask == nil else { return }
        pollTask = Task { [weak self] in
            while !Task.isCancelled {
                do { try await Task.sleep(for: .seconds(2), tolerance: .milliseconds(200)) }
                catch { return }
                guard let self, self.permissions.shouldPoll else { return }
                self.refreshPermissions()
            }
        }
    }

    private func refreshPermissions() {
        var next = permissions
        next.refresh(Privacy.preflight)
        if next.grants != permissions.grants { permissions = next }
        updateTimer()
    }

    func recheck() {
        message = nil
        if permissions.preview != nil {
            permissions.resetPreview()
        } else {
            vm = .checking
            refresh()
        }
        confirm(.rechecked)
    }

    func refresh() {
        guard permissions.preview == nil else { return }
        refreshPermissions()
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
        guard let requested else { return }
        requesting = true
        Privacy.request(requested)
        requesting = false
        refreshPermissions()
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
            do {
                if Bundle.main.bundleURL.pathExtension == "app" {
                    let config = NSWorkspace.OpenConfiguration()
                    config.createsNewApplicationInstance = true
                    _ = try await NSWorkspace.shared.openApplication(at: Bundle.main.bundleURL, configuration: config)
                } else {
                    _ = try Process.run(executable, arguments: [])
                }
                NSApplication.shared.terminate(nil)
            } catch {
                relaunching = false
                message = "Couldn’t relaunch Scry. Quit and reopen the app."
            }
        }
    }
}

@MainActor
final class ScryApplication: NSObject, NSApplicationDelegate, NSWindowDelegate {
    private let model: Companion
    private let window: NSWindow

    init(preview: Preview?) {
        model = Companion(preview: preview)
        window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 732, height: 760),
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
        window.center()
        window.makeKeyAndOrderFront(nil)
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

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }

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
    static let usage = "Scry [--self-check | --list-permissions | --preview-state all-denied|partial|all-granted]"

    @MainActor
    static func main() {
        do {
            switch arguments {
            case ["--self-check"]:
                try SelfCheck.run()
                print("Scry self-check: passed doctor fixtures, permission transitions and Settings URLs")
            case ["--list-permissions"]:
                print(try Permission.report(Privacy.preflight()))
            case ["--help"], ["-h"]:
                print(usage)
            default:
                guard arguments.isEmpty || preview != nil else {
                    FileHandle.standardError.write(Data("usage: \(usage)\n".utf8))
                    exit(2)
                }
                let app = NSApplication.shared
                app.setActivationPolicy(.regular)
                let controller = ScryApplication(preview: preview)
                app.delegate = controller
                withExtendedLifetime(controller) { app.run() }
            }
        } catch {
            FileHandle.standardError.write(Data("Scry: \(error)\n".utf8))
            exit(1)
        }
    }
}
