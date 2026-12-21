import AppKit
import SwiftUI

private final class CalibrationWindow: NSWindow {
    var offscreen = false

    override func constrainFrameRect(_ frameRect: NSRect, to screen: NSScreen?) -> NSRect {
        offscreen ? frameRect : super.constrainFrameRect(frameRect, to: screen)
    }
}

@MainActor
final class CalibrationController: NSObject, NSApplicationDelegate, NSWindowDelegate, NSTextFieldDelegate {
    private let options: Options
    private let state: CalibrationStateEngine
    private let inspector: InspectorModel
    private var plan: Calibration { state.calibration }
    private let content = NSView(frame: NSRect(x: 0, y: 0, width: 720, height: 520))
    private let window: CalibrationWindow
    private let divider = DividerView()
    private let tile = FlashSurface(frame: NSRect(x: 296, y: 384, width: 64, height: 44))
    private let badge = StatusBadge(frame: NSRect(x: 8, y: 4, width: 24, height: 24))
    private let field = NSTextField()
    private let list = PollList(frame: NSRect(x: 16, y: 16, width: 184, height: 96))
    private var primary: NSButton!
    private var undo: NSButton!
    private var redo: NSButton!
    private var statusText: NSTextField!
    private var asyncText: NSTextField!
    private var modalAlert: NSAlert?
    private var pollTimer: Timer?
    private var nextID = 0
    private var nextSequence = 0
    private var nextTick = 0
    private var pollPending = false

    static func launch(_ options: Options) {
        let app = NSApplication.shared
        app.setActivationPolicy(options.offscreen ? .accessory : .regular)
        let controller = CalibrationController(options)
        app.delegate = controller
        withExtendedLifetime(controller) { app.run() }
    }

    private init(_ options: Options) {
        self.options = options
        state = CalibrationStateEngine(Set(options.defects))
        window = CalibrationWindow(contentRect: content.bounds, styleMask: [.titled, .closable, .miniaturizable],
                                   backing: .buffered, defer: false)
        window.offscreen = options.offscreen
        inspector = InspectorModel(state: state, requestedScale: options.backingScale,
                                   backingScale: window.backingScaleFactor)
        super.init()
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        window.title = "Scry Calibration"
        window.identifier = NSUserInterfaceItemIdentifier("cal.window")
        window.setAccessibilityIdentifier("cal.window")
        window.isReleasedWhenClosed = false
        window.delegate = self
        window.contentView = content
        buildHeader()
        buildProbes()
        buildControls()
        let pane = CalibrationSwiftUIPane(model: inspector) { [weak self] in self?.applyAction() }
        let host = NSHostingView(rootView: pane)
        host.identify("cal.swiftui.host")
        host.sizingOptions = []
        host.frame = NSRect(x: 376, y: 16, width: 328, height: 416)
        content.addSubview(host)
        if options.offscreen {
            orderOffscreen(window)
        } else {
            window.center()
            window.makeKeyAndOrderFront(nil)
            NSApp.activate()
        }
        updateScale()
        window.makeFirstResponder(nil)
        modalAlert = prepareModalAlert()
        pollTimer = commonTimer(milliseconds: options.pollIntervalMS, action: #selector(timerPoll), repeats: true)
    }

    private func orderOffscreen(_ target: NSWindow) {
        target.alphaValue = 0
        target.setFrameOrigin(NSPoint(x: -20000, y: -20000))
        target.orderFrontRegardless()
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }

    func windowWillClose(_ notification: Notification) {
        pollTimer?.invalidate()
    }

    func windowDidChangeBackingProperties(_ notification: Notification) {
        updateScale()
    }

    private func updateScale() {
        let scale = window.backingScaleFactor
        inspector.backingScale = scale
        divider.configure(plan, scale: scale)
        if options.verbose { diagnostic("window_backing_scale=\(scale)") }
    }

    @discardableResult
    private func button(_ id: String, _ title: String, _ action: Selector, _ frame: NSRect,
                        in parent: NSView? = nil) -> NSButton {
        let control = NSButton(title: title, target: self, action: action)
        control.identify(id)
        control.frame = frame
        (parent ?? content).addSubview(control)
        return control
    }

    private func buildHeader() {
        content.addLabel("cal.header.title", "Scry Calibration", frame: NSRect(x: 16, y: 464, width: 344, height: 32),
                         size: 23, weight: .bold)
        let modes = NSSegmentedControl(labels: ["Idle", "Sync", "Audit"], trackingMode: .selectOne,
                                       target: self, action: #selector(selectMode))
        modes.identify("cal.toolbar.mode")
        modes.segmentDistribution = .fillEqually
        modes.frame = NSRect(x: 464, y: 464, width: 240, height: 32)
        modes.selectedSegment = 0
        content.addSubview(modes)
        divider.identify("cal.divider.hairline")
        divider.setAccessibilityElement(true)
        divider.setAccessibilityRole(.splitter)
        divider.setAccessibilityLabel("Header divider")
        content.addSubview(divider)
    }

    private func buildProbes() {
        primary = button("cal.action.primary", "Apply Action", #selector(applyAction), plan.primary)
        button("cal.action.secondary", "Refresh", #selector(pollNow), plan.secondary)
        tile.identify("cal.flash.surface")
        tile.setAccessibilityElement(true)
        tile.setAccessibilityRole(.image)
        tile.setAccessibilityLabel("Action color")
        tile.setSteadyColor(false)
        tile.layer?.cornerRadius = 8
        content.addSubview(tile)

        let banner = content.addGroup("cal.contrast.banner", frame: NSRect(x: 16, y: 336, width: 344, height: 40))
        banner.wantsLayer = true
        banner.layer?.backgroundColor = plan.banner.nsColor.cgColor
        banner.layer?.cornerRadius = 8
        let label = banner.addLabel("cal.contrast.label", "Calibration telemetry nominal",
                                    frame: NSRect(x: 16, y: 10, width: 312, height: 20), size: 15, weight: .semibold)
        label.textColor = plan.ink.nsColor

        let probe = content.addGroup("cal.descender.container", frame: plan.descenderContainer)
        probe.wantsLayer = true
        probe.layer?.masksToBounds = true
        probe.clipsToBounds = true
        let glyphs = probe.addLabel("cal.descender.label", "Typography glyph probe: gypqj",
                                    frame: NSRect(x: 0, y: 0, width: 344, height: 20), size: 16)
        glyphs.setFrameOrigin(NSPoint(x: 0, y: (plan.baseline - glyphs.lastBaselineOffsetFromBottom).rounded()))

        let status = content.addGroup("cal.status.indicator", frame: NSRect(x: 16, y: 256, width: 344, height: 32))
        badge.identify("cal.status.badge")
        badge.setAccessibilityElement(true)
        badge.setAccessibilityRole(.image)
        badge.status = state.status
        status.addSubview(badge)
        statusText = status.addLabel("cal.status.text", state.status.text,
                                     frame: NSRect(x: 40, y: 6, width: 152, height: 20), size: 14, weight: .medium)
        button("cal.status.toggle", "Toggle Status", #selector(toggleStatus),
               NSRect(x: 200, y: 0, width: 144, height: 32), in: status)
    }

    private func buildControls() {
        field.identify("cal.input.value")
        field.setAccessibilityLabel("Value")
        field.controlSize = .large
        field.frame = NSRect(x: 16, y: 216, width: 184, height: 32)
        field.delegate = self
        content.addSubview(field)
        undo = button("cal.action.undo", "Undo", #selector(undoAction), NSRect(x: 208, y: 216, width: 72, height: 32))
        redo = button("cal.action.redo", "Redo", #selector(redoAction), NSRect(x: 288, y: 216, width: 72, height: 32))
        showEdit()

        asyncText = content.addLabel("cal.async.status", state.asyncStatus,
                                     frame: NSRect(x: 16, y: 184, width: 344, height: 20))
        asyncText.font = .monospacedSystemFont(ofSize: 13, weight: .regular)
        button("cal.action.async_slow", "Request Slow", #selector(slow), NSRect(x: 16, y: 144, width: 168, height: 32))
        button("cal.action.async_fast", "Request Fast", #selector(fast), NSRect(x: 192, y: 144, width: 168, height: 32))

        list.identify("cal.poll.list")
        list.setAccessibilityElement(true)
        list.setAccessibilityRole(.group)
        list.rebuild(state.rows, withTooltips: true)
        content.addSubview(list)
        button("cal.action.poll", "Poll Now", #selector(pollNow), NSRect(x: 216, y: 72, width: 144, height: 32))
        button("cal.action.modal", "Open Modal", #selector(openModal), NSRect(x: 216, y: 24, width: 144, height: 32))
    }

    @objc private func selectMode(_ sender: NSSegmentedControl) {
        if let label = sender.label(forSegment: sender.selectedSegment) { inspector.mode = label }
    }

    @objc private func toggleStatus() {
        state.statusError.toggle()
        badge.status = state.status
        statusText.stringValue = state.status.text
        inspector.status = state.status
    }

    @objc private func applyAction() {
        if plan.stallMicroseconds > 0 { usleep(plan.stallMicroseconds) }
        if field.currentEditor() != nil { window.makeFirstResponder(nil) }
        state.applyAction()
        showEdit()
        if plan.flash { tile.flash() }
    }

    private func showEdit() {
        field.stringValue = state.edit.value
        inspector.edit = state.edit
        updateHistoryButtons()
        if !plan.flash { tile.setSteadyColor(!state.edit.counter.isMultiple(of: 2)) }
    }

    private func updateHistoryButtons() {
        let editing = field.stringValue != state.edit.value
        undo.isEnabled = editing || state.undoManager.canUndo
        redo.isEnabled = !editing && state.undoManager.canRedo
    }

    func controlTextDidChange(_ notification: Notification) {
        updateHistoryButtons()
    }

    func controlTextDidEndEditing(_ notification: Notification) {
        state.enter(field.stringValue)
        showEdit()
    }

    @objc private func undoAction() {
        window.makeFirstResponder(nil)
        state.undoManager.undo()
        showEdit()
    }

    @objc private func redoAction() {
        window.makeFirstResponder(nil)
        state.undoManager.redo()
        showEdit()
    }

    @objc private func slow() { request(.slow) }
    @objc private func fast() { request(.fast) }

    private func request(_ kind: WorldRequest.Kind) {
        nextSequence += 1
        send(.state(seq: nextSequence, kind: kind))
    }

    @objc private func timerPoll() {
        guard state.pollAllowed, !pollPending else { return }
        nextTick += 1
        pollPending = true
        send(.poll(tick: nextTick))
    }

    @objc private func pollNow() {
        guard state.pollAllowed else { return }
        nextTick += 1
        pollPending = true
        send(.poll(tick: nextTick))
    }

    private func send(_ request: WorldRequest) {
        guard let path = options.worldSocket else {
            if case let .state(_, kind) = request {
                DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(kind.delayMS)) { [weak self] in
                    self?.receive(request.localReply)
                }
            } else {
                receive(request.localReply)
            }
            return
        }
        nextID += 1
        let id = nextID
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            let result = Result { try WorldSocket(path: path).exchange([(id, request)], timeoutSeconds: 30) }
            DispatchQueue.main.async { [weak self] in
                switch result {
                case let .success(replies):
                    for reply in replies { self?.receive(reply) }
                case let .failure(error):
                    if case .poll = request { self?.pollPending = false }
                    diagnostic("request \(id): \(error)")
                }
            }
        }
    }

    private func receive(_ reply: WorldReply) {
        if case .poll = reply { pollPending = false }
        guard state.receive(reply) else { return }
        switch reply {
        case .state:
            asyncText.stringValue = state.asyncStatus
            inspector.asyncStatus = state.asyncStatus
        case .poll:
            list.update(state.rows, plan: plan)
        }
    }

    private func commonTimer(milliseconds: Int, action: Selector, repeats: Bool = false) -> Timer {
        let timer = Timer(timeInterval: Double(milliseconds) / 1000, target: self, selector: action,
                          userInfo: nil, repeats: repeats)
        RunLoop.main.add(timer, forMode: .common)
        RunLoop.main.add(timer, forMode: .modalPanel)
        return timer
    }

    private func prepareModalAlert() -> NSAlert {
        let alert = NSAlert()
        alert.messageText = "Confirm calibration"
        alert.informativeText = "Apply the current calibration action?"
        alert.addButton(withTitle: "Confirm")
        alert.addButton(withTitle: "Cancel")
        alert.layout()
        if options.offscreen {
            alert.window.styleMask.remove(.titled)
            orderOffscreen(alert.window)
            alert.window.orderOut(nil)
        }
        return alert
    }

    @objc private func openModal() {
        guard !state.modalActive else { return }
        state.modalActive = true
        let alert = modalAlert ?? prepareModalAlert()
        modalAlert = alert
        if options.offscreen {
            orderOffscreen(alert.window)
        }
        let race = plan.modalShift == 0 ? nil : commonTimer(milliseconds: 1, action: #selector(moveTarget))
        let timeout = options.modalTimeoutMS == 0 ? nil :
            commonTimer(milliseconds: options.modalTimeoutMS, action: #selector(abortModal))
        let response = alert.runModal()
        timeout?.invalidate()
        race?.invalidate()
        state.modalActive = false
        alert.window.orderOut(nil)
        if response == .alertFirstButtonReturn { applyAction() }
    }

    @objc private func moveTarget() {
        guard state.modalActive else { return }
        primary.frame = plan.primary.offsetBy(dx: plan.modalShift, dy: 0)
        primary.title = "Moved Target"
        list.rebuild(state.rows, withTooltips: !plan.replaceRows)
    }

    @objc private func abortModal() {
        if state.modalActive { NSApp.abortModal() }
    }
}
