import AppKit
import SwiftUI
import ApplicationServices

final class Counter: ObservableObject {
    @Published var value = 0
}

struct ProbeView: View {
    @ObservedObject var counter: Counter

    var body: some View {
        VStack(spacing: 18) {
            Text("Swift count \(counter.value)")
                .accessibilityIdentifier("swift-label")
            Button("Swift increment") { counter.value += 1 }
                .accessibilityIdentifier("swift-increment")
            Button("Swift reset") { counter.value = 0 }
                .accessibilityIdentifier("swift-reset")
        }
        .frame(width: 340, height: 220)
    }
}

@main
@MainActor
final class SwiftHost: NSObject, NSApplicationDelegate {
    private var window: NSWindow?

    static func main() {
        print("preflight accessibility=\(AXIsProcessTrusted() ? 1 : 0) screen_capture=\(CGPreflightScreenCaptureAccess() ? 1 : 0)")
        let app = NSApplication.shared
        app.setActivationPolicy(.accessory)
        let host = SwiftHost()
        app.delegate = host
        withExtendedLifetime(host) { app.run() }
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        let host = NSHostingView(rootView: ProbeView(counter: Counter()))
        let w = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 340, height: 220),
                         styleMask: [.titled], backing: .buffered, defer: false)
        w.title = "Probe SwiftUI"
        w.contentView = host
        window = w
        w.makeKeyAndOrderFront(nil)
    }
}
