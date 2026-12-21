import SwiftUI

@MainActor
final class InspectorModel: ObservableObject {
    @Published var edit: Edit
    @Published var asyncStatus: String
    @Published var status: Status
    @Published var mode = "Idle"
    @Published var diagnostics = false
    @Published var backingScale: Double
    let requestedScale: Double

    init(state: CalibrationStateEngine, requestedScale: Double, backingScale: Double) {
        edit = state.edit
        asyncStatus = state.asyncStatus
        status = state.status
        self.requestedScale = requestedScale
        self.backingScale = backingScale
    }
}

struct CalibrationSwiftUIPane: View {
    @ObservedObject var model: InspectorModel
    let step: () -> Void

    var body: some View {
        VStack(alignment: .leading, spacing: 16) {
            Text("SwiftUI Inspector")
                .font(.title2.bold())
                .accessibilityIdentifier("cal.swiftui.title")
            Divider()
            VStack(alignment: .leading, spacing: 4) {
                HStack(alignment: .firstTextBaseline, spacing: 8) {
                    Text("\(model.edit.counter)")
                        .font(.system(size: 36, weight: .semibold, design: .rounded))
                        .monospacedDigit()
                    Text(model.edit.counter == 1 ? "action" : "actions")
                        .foregroundStyle(.secondary)
                }
                Text(model.asyncStatus)
                    .font(.system(.body, design: .monospaced))
                    .lineLimit(1)
            }
            .accessibilityElement(children: .combine)
            .accessibilityIdentifier("cal.swiftui.counter")
            HStack(spacing: 8) {
                let badge = Color(nsColor: model.status.color.nsColor)
                if model.status.icon == .dot {
                    Circle().fill(badge).frame(width: 14, height: 14)
                } else {
                    Image(systemName: model.status.icon == .check ? "checkmark.circle.fill" : "exclamationmark.triangle.fill")
                        .font(.title3)
                        .symbolRenderingMode(.palette)
                        .foregroundStyle(.white, badge)
                }
                Text(model.status.text).fontWeight(.medium)
            }
            .accessibilityElement(children: .combine)
            .accessibilityIdentifier("cal.swiftui.status")
            VStack(spacing: 8) {
                LabeledContent("Mode", value: model.mode)
                LabeledContent("Value", value: model.edit.value).lineLimit(1)
                if model.diagnostics {
                    LabeledContent("Requested scale", value: model.requestedScale.formatted() + "×")
                    LabeledContent("Window scale", value: model.backingScale.formatted() + "×")
                }
            }
            Spacer(minLength: 0)
            Divider()
            HStack {
                Button("SwiftUI Step", action: step)
                    .buttonStyle(.borderedProminent)
                    .accessibilityIdentifier("cal.swiftui.increment")
                Spacer()
                Toggle("Diagnostics", isOn: $model.diagnostics)
                    .toggleStyle(.switch)
                    .accessibilityIdentifier("cal.swiftui.toggle")
            }
        }
        .padding(24)
        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading)
        .background(.background, in: RoundedRectangle(cornerRadius: 16))
    }
}
