import Foundation

struct RGB: Equatable {
    let red: Double
    let green: Double
    let blue: Double

    init(_ hex: Int) {
        red = Double(hex >> 16) / 255
        green = Double(hex >> 8 & 255) / 255
        blue = Double(hex & 255) / 255
    }

    var luminance: Double {
        func linear(_ channel: Double) -> Double {
            channel <= 0.04045 ? channel / 12.92 : pow((channel + 0.055) / 1.055, 2.4)
        }
        return 0.2126 * linear(red) + 0.7152 * linear(green) + 0.0722 * linear(blue)
    }

    func contrast(with other: RGB) -> Double {
        let a = luminance
        let b = other.luminance
        return (max(a, b) + 0.05) / (min(a, b) + 0.05)
    }
}

struct Status: Equatable {
    enum Icon { case check, warning, dot }

    let text: String
    let icon: Icon
    let color: RGB

    init(error: Bool, colorOnly: Bool) {
        if colorOnly {
            text = "Status"
            icon = .dot
            color = RGB(error ? 0xB84A39 : 0x5D7A32)
        } else {
            text = error ? "Status: Error" : "Status: OK"
            icon = error ? .warning : .check
            color = RGB(error ? 0xB91C1C : 0x15803D)
        }
    }
}

struct Calibration {
    let defects: Set<Defect>

    struct Divider {
        let frame: CGRect
        let rasterize: Bool
        let rasterizationScale: Double
    }

    func divider(scale: Double) -> Divider {
        let blur = defects.contains(.subpixelBlur)
        return Divider(
            frame: CGRect(x: 16, y: 448 + (blur ? 0.5 / scale : 0), width: 688, height: blur ? 0.5 : 1),
            rasterize: blur, rasterizationScale: blur ? max(0.5, scale * 0.5) : scale)
    }

    let primary = CGRect(x: 16, y: 392, width: 136, height: 32)
    var secondary: CGRect {
        CGRect(x: defects.contains(.siblingOverlap) ? primary.maxX - 2 : 168, y: 392, width: 112, height: 32)
    }

    let banner = RGB(0xD8E2EC)
    var ink: RGB { RGB(defects.contains(.lowContrast) ? 0x6C7D8F : 0x111827) }

    var descenderContainer: CGRect {
        let clip = defects.contains(.clippedDescender)
        return CGRect(x: 16, y: clip ? 304 : 296, width: 344, height: clip ? 14 : 28)
    }
    var baseline: CGFloat { 304 - descenderContainer.minY }

    var flash: Bool { defects.contains(.oneFrameFlash) }
    var stallMicroseconds: UInt32 { defects.contains(.mainThreadStall) ? 25_000 : 0 }
    var retainView: Bool { defects.contains(.viewLeak) }
    var replaceRows: Bool { defects.contains(.viewChurn) }
    var backgroundMutation: Bool { defects.contains(.offMainUI) }
    var modalShift: CGFloat { defects.contains(.modalTrackingRace) ? 24 : 0 }
}

struct Edit: Equatable {
    let counter: Int
    let value: String
}

final class CalibrationStateEngine {
    let calibration: Calibration
    let undoManager = UndoManager()
    private(set) var edit = Edit(counter: 0, value: "item-0")
    private(set) var appliedSeq = 0
    private(set) var appliedValue = "idle"
    private(set) var pollTick = 0
    private(set) var rows = PollRow.rows(at: 0)
    var modalActive = false
    var statusError = false

    init(_ defects: Set<Defect>) {
        calibration = Calibration(defects: defects)
        undoManager.groupsByEvent = false
    }

    var status: Status {
        Status(error: statusError, colorOnly: calibration.defects.contains(.colorOnlyStatus))
    }

    var asyncStatus: String { "Async seq=\(appliedSeq) value=\(appliedValue)" }
    var pollAllowed: Bool { !modalActive || calibration.modalShift != 0 }

    func applyAction() {
        let next = edit.counter + 1
        replace(Edit(counter: next, value: "item-\(next)"))
    }

    func enter(_ value: String) {
        replace(Edit(counter: edit.counter, value: value))
    }

    private func replace(_ next: Edit) {
        let prior = edit
        guard prior != next else { return }
        let group = !undoManager.isUndoing && !undoManager.isRedoing
        if group { undoManager.beginUndoGrouping() }
        undoManager.registerUndo(withTarget: self) { engine in
            if !engine.calibration.defects.contains(.brokenUndo) {
                engine.replace(prior)
            }
        }
        edit = next
        if group { undoManager.endUndoGrouping() }
    }

    @discardableResult
    func receive(_ reply: WorldReply) -> Bool {
        switch reply {
        case let .state(seq, value):
            guard seq >= appliedSeq || calibration.defects.contains(.staleAsyncReply) else { return false }
            appliedSeq = seq
            appliedValue = value
        case let .poll(tick, values):
            guard pollAllowed, tick > pollTick else { return false }
            pollTick = tick
            rows = values
        }
        return true
    }
}
