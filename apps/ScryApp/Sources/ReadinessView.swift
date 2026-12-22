import SwiftUI

private extension Color {
    init(rgb: Int) {
        self.init(.sRGB, red: Double(rgb >> 16) / 255, green: Double((rgb >> 8) & 255) / 255,
                  blue: Double(rgb & 255) / 255)
    }
}

private extension Permission {
    var symbol: String {
        switch self {
        case .accessibility: "accessibility"
        case .screenRecording: "display"
        case .postEvent: "cursorarrow.click.2"
        case .inputMonitoring: "keyboard"
        }
    }

    var identifier: String { "permission.\(rawValue)" }
}

private struct AllowButton: ButtonStyle {
    let palette: Palette

    func makeBody(configuration: Configuration) -> some View {
        let shape = RoundedRectangle(cornerRadius: 7, style: .continuous)
        configuration.label
            .font(.body.weight(.medium))
            .foregroundStyle(.white)
            .padding(.horizontal, 10)
            .frame(minWidth: 58, minHeight: 24)
            .background {
                shape.fill(Color(rgb: palette.action))
                    .brightness(configuration.isPressed ? -0.08 : 0)
                    .overlay(shape.strokeBorder(Color(rgb: palette.border)))
            }
            .contentShape(shape)
    }
}

struct ReadinessView: View {
    let model: Companion
    @Environment(\.colorScheme) private var scheme
    @Environment(\.colorSchemeContrast) private var contrast
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @State private var showVM = false

    private var palette: Palette { Palette(dark: scheme == .dark, increasedContrast: contrast == .increased) }
    private var ink: Color { Color(rgb: palette.text) }
    private var detail: Color { Color(rgb: palette.detail) }
    private var border: Color { Color(rgb: palette.border) }
    private var surface: Color { Color(rgb: palette.surface) }
    private var rule: some View { border.frame(height: 1) }
    private var vmIsReport: Bool { if case .report = model.vm { true } else { false } }

    var body: some View {
        VStack(spacing: 0) {
            ScrollViewReader { reader in
                ScrollView {
                    VStack(alignment: .leading, spacing: 0) {
                        header.padding(.bottom, 16)
                        HStack(alignment: .top, spacing: 12) {
                            layout
                            glass
                        }
                        .fixedSize(horizontal: false, vertical: true)
                        if let issue = model.readiness.serviceIssue {
                            Label(issue.message, systemImage: "exclamationmark.circle")
                                .font(.callout.weight(.medium))
                                .fixedSize(horizontal: false, vertical: true)
                                .padding(.top, 12)
                                .accessibilityIdentifier("host.notice")
                        }
                        authorizations
                        sectionTitle("Host permissions")
                        permissionCard
                        sectionTitle("Host service & availability")
                        availability
                    }
                    .frame(maxWidth: 840)
                    .padding(.horizontal, 28)
                    .padding(.top, 12)
                    .padding(.bottom, 18)
                }
                .scrollBounceBehavior(.basedOnSize)
                .onChange(of: model.authorization.pending.first?.id) { _, request in
                    if let request { reader.scrollTo(request) }
                }
            }
            if let message = model.message {
                rule
                Text(message)
                    .foregroundStyle(detail)
                    .font(.callout)
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .padding(.horizontal, 28)
                    .padding(.vertical, 8)
                    .accessibilityIdentifier("scry.notice")
            }
            rule
            footer
        }
        .foregroundStyle(ink)
        .background(Color(rgb: palette.background).ignoresSafeArea())
        .frame(minWidth: 680, minHeight: 470)
        .onChange(of: vmIsReport) { _, isReport in if !isReport { showVM = false } }
        .transaction { if reduceMotion { $0.disablesAnimations = true } }
    }

    private func sectionTitle(_ title: String) -> some View {
        Text(title)
            .font(.title3.weight(.semibold))
            .accessibilityAddTraits(.isHeader)
            .padding(.top, 18)
            .padding(.bottom, 8)
    }

    private func field(_ title: String, _ value: String, _ id: String) -> some View {
        HStack(alignment: .firstTextBaseline, spacing: 10) {
            Text(title).fontWeight(.medium).foregroundStyle(ink).frame(width: 105, alignment: .leading)
            Text(verbatim: value).fixedSize(horizontal: false, vertical: true)
        }
        .font(.callout)
        .accessibilityElement(children: .combine)
        .accessibilityIdentifier(id)
    }

    private func interval(_ ms: UInt64) -> String {
        if ms < 1000 { return "\(ms) ms" }
        let seconds = (ms + 999) / 1000
        if seconds < 60 { return "\(seconds) sec" }
        return seconds % 60 == 0 ? "\(seconds / 60) min" : "\(seconds / 60) min \(seconds % 60) sec"
    }

    private var authorizations: some View {
        let auth = model.authorization
        return VStack(alignment: .leading, spacing: 0) {
            HStack(alignment: .firstTextBaseline) {
                sectionTitle("Local session authorizations")
                Spacer()
                if !auth.pending.isEmpty {
                    Text("\(auth.pending.count) pending").font(.callout.weight(.medium))
                } else if auth.grants.isEmpty && auth.active == nil {
                    Text("No sessions authorized").font(.callout).foregroundStyle(detail)
                        .accessibilityIdentifier("auth.empty")
                }
            }
            VStack(alignment: .leading, spacing: 0) {
                if let request = auth.pending.first {
                    prompt(request)
                }
                if let session = auth.active {
                    if !auth.pending.isEmpty { rule }
                    HStack {
                        VStack(alignment: .leading, spacing: 4) {
                            Label("Active session · \(session.scope.sessionName)", systemImage: "eye.fill")
                                .font(.headline)
                                .accessibilityIdentifier("auth.active")
                            Text(verbatim: session.scope.targetBinary)
                                .fixedSize(horizontal: false, vertical: true)
                                .font(.callout).foregroundStyle(detail)
                            Text("\(session.kind == .once ? "Once" : "Timed") · \(session.scope.attachMode.rawValue) · \(session.scope.sandboxMode.rawValue)")
                                .font(.callout).foregroundStyle(detail)
                        }
                        Spacer()
                        Button("Stop session", action: model.stopSession)
                            .accessibilityIdentifier("auth.stop")
                    }
                    .padding(16)
                }
                ForEach(auth.grants.filter { $0.kind == .timed || $0.state == .approved }) { grant in
                    if auth.active != nil || !auth.pending.isEmpty || grant.id != auth.grants.first?.id { rule }
                    HStack(alignment: .center, spacing: 12) {
                        VStack(alignment: .leading, spacing: 4) {
                            Text(verbatim: grant.scope.sessionName).fontWeight(.medium)
                            Text(verbatim: grant.scope.targetBinary).fixedSize(horizontal: false, vertical: true)
                            Text("\(grant.scope.attachMode.rawValue) · \(grant.scope.sandboxMode.rawValue)")
                                .foregroundStyle(detail)
                        }
                        .font(.callout)
                        Spacer()
                        Text("\(grant.kind == .timed ? "Timed" : "Once") · \(interval(grant.remainingMS(at: model.now))) left")
                            .monospacedDigit().foregroundStyle(detail).font(.callout)
                            .accessibilityIdentifier("auth.remaining.\(grant.id)")
                        Button("Revoke") { model.revoke(grant.id) }
                            .accessibilityLabel("Revoke \(grant.scope.sessionName)")
                            .accessibilityIdentifier("auth.revoke.\(grant.id)")
                    }
                    .padding(16)
                }
            }
            .background(card)
        }
        .accessibilityElement(children: .contain)
        .accessibilityIdentifier("auth.sessions")
    }

    private func prompt(_ request: PendingConsentRequest) -> some View {
        let scope = request.scope
        let ttl = interval(request.ttlMS)
        let timed = request.kind == .timed || request.inline
        return VStack(alignment: .leading, spacing: 7) {
            Label("Allow this app to be tested on your Mac?", systemImage: "hand.raised")
                .font(.headline)
                .accessibilityAddTraits(.isHeader)
            Text("Local Glass can capture your display and send clicks and keystrokes to the target.")
                .fixedSize(horizontal: false, vertical: true).foregroundStyle(detail).font(.callout)
            field("Caller", request.requester.signingId + (request.requester.teamId.isEmpty ? " · Ad hoc" : " · \(request.requester.teamId)"), "auth.caller")
            field("Executable", request.requesterPath, "auth.executable")
            if !request.callerLabel.isEmpty { field("Caller label", request.callerLabel, "auth.label") }
            field("Session", scope.sessionName, "auth.session")
            field("Target", scope.targetBinary, "auth.target")
            field("Mode / Sandbox", "\(scope.attachMode.rawValue) / \(scope.sandboxMode.rawValue)", "auth.mode")
            field("Time limit",
                  request.inline ? "\(ttl). Timed access allows reloads within this session. Use scry host authorize for a reusable token."
                                 : (timed ? "\(ttl). Timed access allows reuse and reloads." : "\(ttl). One process only."),
                  "auth.ttl")
            HStack(spacing: 10) {
                Button("Deny") { model.decide(request.id, kind: nil) }
                    .keyboardShortcut(.cancelAction)
                    .accessibilityIdentifier("auth.deny")
                Spacer()
                if timed {
                    Button("Allow timed · \(ttl)") { model.decide(request.id, kind: .timed) }
                        .accessibilityIdentifier("auth.timed")
                }
                Button("Allow once") { model.decide(request.id, kind: .once) }
                    .buttonStyle(AllowButton(palette: palette))
                    .accessibilityIdentifier("auth.once")
            }
            .padding(.top, 6)
        }
        .padding(16)
        .id(request.id)
        .accessibilityElement(children: .contain)
        .accessibilityIdentifier("auth.pending")
    }

    private var availability: some View {
        let sample = model.readiness
        let signals = sample.signals
        let identity = model.service?.identity
        let launch = identity?.context ?? "launch_services"
        let display = !signals.display_online ? "Offline" : (signals.display_asleep ? "Asleep" : (signals.display_active ? "Awake and active" : "Inactive"))
        let console = signals.gui_available && signals.on_console && signals.login_done && signals.uid_matches
        let signing = identity.map { "\($0.host.mode) · \($0.host.principal.signingId) \($0.host.principal.teamId)" } ?? "Developer ID · Preview"
        return VStack(alignment: .leading, spacing: 8) {
            HStack {
                field("Service", model.service?.running == false ? "Not hosting" : "Running", "host.service")
                    .frame(maxWidth: .infinity, alignment: .leading)
                field("Launch", launch == "launch_services" ? "LaunchServices" : launch.capitalized, "host.launch")
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .help(identity?.evidence ?? "Simulated launch context.")
            }
            if model.service?.identity.devDirectory != nil {
                field("Peer policy", "Development only · Ad-hoc peers allowed", "host.development")
            }
            field("Signing", signing, "host.signing")
            HStack {
                field("Display", display, "host.display").frame(maxWidth: .infinity, alignment: .leading)
                field("Screen lock", sample.screenLock.capitalized, "host.lock").frame(maxWidth: .infinity, alignment: .leading)
            }
            HStack {
                field("Console", console ? "Active" : "Unavailable", "host.console").frame(maxWidth: .infinity, alignment: .leading)
                field("Host lease", sample.lease.state.replacingOccurrences(of: "-", with: " ").capitalized, "host.lease")
                    .frame(maxWidth: .infinity, alignment: .leading)
            }
            rule
            VStack(alignment: .leading, spacing: 4) {
                Text("Open signed Scry.app via LaunchServices to grant Glass permissions and approve its signed CLI’s sessions.")
                    .accessibilityIdentifier("host.attribution")
                Text("These checks don’t verify live capture or input. Only an authorized session can demonstrate them.")
                    .accessibilityIdentifier("host.fidelity")
            }
            .font(.callout).foregroundStyle(detail)
            .fixedSize(horizontal: false, vertical: true)
        }
        .padding(.horizontal, 16)
        .padding(.vertical, 14)
        .background(card)
        .accessibilityElement(children: .contain)
        .accessibilityIdentifier("host.availability")
    }

    private var header: some View {
        HStack(spacing: 10) {
            Image(nsImage: model.icon)
                .resizable()
                .frame(width: 52, height: 52)
                .accessibilityHidden(true)
            Text("Scry")
                .font(.system(size: 28, weight: .semibold))
                .accessibilityAddTraits(.isHeader)
            if model.permissions.preview != nil {
                Text("Preview")
                    .font(.callout.weight(.medium))
                    .foregroundStyle(detail)
                    .accessibilityIdentifier("scry.preview")
                    .help("Simulated permissions and VM checks. No system access is requested.")
            }
            Spacer()
            let checked = model.feedback == .rechecked
            Button(checked ? "Rechecked" : "Recheck", systemImage: checked ? "checkmark" : "arrow.clockwise",
                   action: model.recheck)
                .keyboardShortcut("r")
                .accessibilityIdentifier("scry.recheck")
                .help(model.permissions.preview == nil ? "Check permissions and VM prerequisites." : "Reset this preview.")
        }
    }

    private var card: some View {
        let shape = RoundedRectangle(cornerRadius: 14, style: .continuous)
        return shape.fill(surface).overlay(shape.strokeBorder(border))
    }

    private func status(_ text: String, passed: Bool) -> some View {
        HStack(spacing: 5) {
            Image(systemName: passed ? "checkmark.circle.fill" : "circle.dashed")
                .accessibilityHidden(true)
            Text(text)
        }
        .font(.callout.weight(.medium))
        .foregroundStyle(passed ? Color(rgb: palette.success) : detail)
        .fixedSize()
        .accessibilityElement(children: .combine)
    }

    private var layout: some View {
        let missing = model.installation.missingLayoutTools
        return VStack(alignment: .leading, spacing: 7) {
            Label("Layout", systemImage: "square.stack.3d.up")
                .font(.headline)
                .padding(.bottom, 3)
            status(missing.isEmpty ? "Ready" : "Tools missing", passed: missing.isEmpty)
                .accessibilityIdentifier("stage.layout.status")
            Text(missing.isEmpty ? "No permissions required." : "Missing: \(missing.joined(separator: ", "))")
                .font(.callout)
                .foregroundStyle(detail)
                .fixedSize(horizontal: false, vertical: true)
        }
        .accessibilityElement(children: .contain)
        .accessibilityIdentifier("stage.layout")
        .frame(minWidth: 176, maxWidth: 218, maxHeight: .infinity, alignment: .topLeading)
        .padding(.horizontal, 18)
        .padding(.vertical, 13)
        .background(card)
        .help("--stage layout checks for scry, scryd and libscry_probe.dylib. No test is run.")
    }

    private var glass: some View {
        let permissions = model.permissions
        return VStack(alignment: .leading, spacing: 4) {
            Label("Glass", systemImage: "rectangle.on.rectangle")
                .font(.headline)
                .padding(.bottom, 6)
                .help("--stage glass")
            HStack {
                Text("Host")
                Spacer()
                status("\(permissions.grants.count) of \(Permission.allCases.count) allowed", passed: permissions.complete)
            }
            .accessibilityElement(children: .combine)
            .accessibilityIdentifier("stage.glass.host")
            .help("Host permissions for Scry.app only. No live session is tested.")
            HStack {
                Text("Host service")
                Spacer()
                status(model.readiness.summary, passed: model.readiness.available)
            }
            .accessibilityElement(children: .combine)
            .accessibilityIdentifier("stage.glass.availability")
            vmStatus.frame(minHeight: 24)
        }
        .font(.callout)
        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading)
        .padding(.horizontal, 18)
        .padding(.vertical, 13)
        .background(card)
        .accessibilityElement(children: .contain)
        .accessibilityIdentifier("stage.glass")
    }

    @ViewBuilder private var vmStatus: some View {
        if case .report(let doctor) = model.vm {
            Button { showVM.toggle() } label: {
                HStack {
                    Text("macOS VM")
                    Spacer()
                    status(doctor.summary, passed: doctor.passed)
                    Image(systemName: "chevron.right")
                        .font(.caption.weight(.semibold))
                        .foregroundStyle(detail)
                }
                .frame(minHeight: 24)
                .contentShape(Rectangle())
            }
            .buttonStyle(.plain)
            .accessibilityLabel("macOS VM, \(doctor.summary)")
            .accessibilityValue(showVM ? "Expanded" : "Collapsed")
            .accessibilityHint(showVM ? "Hide VM checks" : "Show VM checks")
            .accessibilityIdentifier("stage.glass.vm")
            .popover(isPresented: $showVM, arrowEdge: .bottom) {
                HostedChecklist(content: vmDetails(doctor))
                    .fixedSize()
            }
        } else {
            HStack {
                Text("macOS VM")
                Spacer()
                status(model.vm.summary, passed: false)
            }
            .accessibilityElement(children: .combine)
            .accessibilityIdentifier("stage.glass.vm")
        }
    }

    private func vmDetails(_ doctor: VMDoctor) -> some View {
        VStack(alignment: .leading, spacing: 12) {
            Text("macOS VM").font(.headline)
            ForEach(doctor.checks) { check in
                HStack {
                    Text(check.title)
                    Spacer()
                    status(check.passed ? "Passed" : check.failure, passed: check.passed)
                }
                .accessibilityElement(children: .combine)
                .accessibilityIdentifier("vm.\(check.id)")
            }
            rule
            Text("Guest boot and app launch aren’t tested.")
                .foregroundStyle(detail)
                .frame(maxWidth: .infinity, alignment: .leading)
                .fixedSize(horizontal: false, vertical: true)
        }
        .font(.callout)
        .foregroundStyle(ink)
        .frame(width: 280)
        .padding(18)
        .background(surface)
    }

    private var compactPermissions: Bool {
        model.permissions.complete && !model.permissions.screenRequested
    }

    private var permissionCard: some View {
        VStack(spacing: 0) {
            if compactPermissions {
                HStack(spacing: 0) {
                    permissionRow(.accessibility)
                    permissionRow(.screenRecording)
                }
                rule.padding(.horizontal, 18)
                HStack(spacing: 0) {
                    permissionRow(.postEvent)
                    permissionRow(.inputMonitoring)
                }
            } else {
                ForEach(Permission.allCases, id: \.self) { permission in
                    if permission != .accessibility { rule.padding(.leading, 54) }
                    permissionRow(permission)
                }
            }
        }
        .background(card)
    }

    private func permissionRow(_ permission: Permission) -> some View {
        let granted = model.permissions.grants.contains(permission)
        return VStack(spacing: 10) {
            HStack(spacing: 12) {
                Image(systemName: permission.symbol)
                    .font(.system(size: 19))
                    .foregroundStyle(detail)
                    .frame(width: 24)
                    .accessibilityHidden(true)
                VStack(alignment: .leading, spacing: 4) {
                    Text(permission.title).font(.body.weight(.semibold))
                        .help(permission.purpose)
                    if !compactPermissions {
                        Text(permission.purpose)
                            .font(.callout)
                            .foregroundStyle(detail)
                            .fixedSize(horizontal: false, vertical: true)
                    }
                }
                Spacer(minLength: 0)
                status(granted ? "Allowed" : "Not allowed", passed: granted)
                    .accessibilityIdentifier("\(permission.identifier).status")
                if !granted {
                    Button("Allow") { model.allow(permission) }
                        .buttonStyle(AllowButton(palette: palette))
                        .disabled(model.requesting)
                        .accessibilityLabel("Allow \(permission.title)")
                        .accessibilityIdentifier("\(permission.identifier).allow")
                    Button("Settings") { model.settings(permission) }
                        .buttonStyle(.bordered)
                        .accessibilityLabel("Settings for \(permission.title)")
                        .accessibilityIdentifier("\(permission.identifier).settings")
                }
            }
            if permission == .screenRecording && model.permissions.screenRequested {
                HStack {
                    Text("After turning on Screen Recording, relaunch Scry to apply the change.")
                        .font(.callout)
                        .fixedSize(horizontal: false, vertical: true)
                        .foregroundStyle(detail)
                        .accessibilityIdentifier("screen.relaunch.note")
                    Spacer()
                    Button("Relaunch", action: model.relaunch)
                        .disabled(model.relaunching)
                        .accessibilityIdentifier("screen.relaunch")
                }
                .padding(.leading, 36)
            }
        }
        .padding(.horizontal, 18)
        .padding(.vertical, 11)
        .accessibilityElement(children: .contain)
        .accessibilityIdentifier(permission.identifier)
    }

    private var footer: some View {
        let path = model.installation.cli?.path ?? "scry executable not found"
        return HStack(spacing: 12) {
            Image(systemName: "terminal").font(.title3).foregroundStyle(detail).accessibilityHidden(true)
            VStack(alignment: .leading, spacing: 4) {
                Text("Command line").font(.body.weight(.semibold))
                Text(path)
                    .font(.system(.callout, design: .monospaced))
                    .foregroundStyle(detail)
                    .lineLimit(1)
                    .truncationMode(.middle)
                    .help(path)
                    .accessibilityIdentifier("cli.path")
            }
            Spacer(minLength: 0)
            if model.installation.pathCommand != nil {
                let copied = model.feedback == .copied
                Button(copied ? "Copied" : "Copy PATH command",
                       systemImage: copied ? "checkmark" : "doc.on.doc", action: model.copyCommand)
                    .fixedSize()
                    .accessibilityIdentifier("cli.copy")
                    .help("Copy an export command for this terminal session.")
            }
        }
        .frame(maxWidth: 840)
        .padding(.horizontal, 28)
        .frame(maxWidth: .infinity)
        .padding(.vertical, 16)
        .background(surface)
        .accessibilityElement(children: .contain)
        .accessibilityIdentifier("cli")
    }
}

private struct HostedChecklist<Content: View>: NSViewRepresentable {
    let content: Content

    func makeNSView(context: Context) -> NSHostingView<Content> {
        NSHostingView(rootView: content)
    }

    func updateNSView(_ view: NSHostingView<Content>, context: Context) {
        view.rootView = content
    }
}
