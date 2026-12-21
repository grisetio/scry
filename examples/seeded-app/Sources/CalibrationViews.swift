import AppKit
import QuartzCore

extension RGB {
    var nsColor: NSColor { NSColor(srgbRed: red, green: green, blue: blue, alpha: 1) }
}

extension NSView {
    func identify(_ id: String) {
        identifier = NSUserInterfaceItemIdentifier(id)
        setAccessibilityIdentifier(id)
        (self as? NSControl)?.cell?.setAccessibilityIdentifier(id)
    }

    func addGroup(_ id: String, frame: NSRect) -> NSView {
        let group = NSView(frame: frame)
        group.identify(id)
        group.setAccessibilityElement(true)
        group.setAccessibilityRole(.group)
        addSubview(group)
        return group
    }

    @discardableResult
    func addLabel(_ id: String, _ text: String, frame: NSRect, size: CGFloat = 13,
                  weight: NSFont.Weight = .regular) -> NSTextField {
        let field = NSTextField(labelWithString: text)
        field.identify(id)
        field.font = .systemFont(ofSize: size, weight: weight)
        field.frame = frame
        addSubview(field)
        return field
    }
}

final class DividerView: NSView {
    func configure(_ plan: Calibration, scale: Double) {
        let divider = plan.divider(scale: scale)
        wantsLayer = true
        frame = divider.rasterize ? divider.frame :
            superview?.backingAlignedRect(divider.frame, options: .alignAllEdgesNearest) ?? divider.frame
        layer?.backgroundColor = RGB(0x374151).nsColor.cgColor
        layer?.contentsScale = scale
        layer?.shouldRasterize = divider.rasterize
        layer?.rasterizationScale = divider.rasterizationScale
    }
}

final class FlashSurface: NSView {
    private let teal = RGB(0x0F766E).nsColor.cgColor
    private let blue = RGB(0x1D4ED8).nsColor.cgColor
    private var observer: CFRunLoopObserver?
    private var fallback: Timer?

    func setSteadyColor(_ alternate: Bool) {
        wantsLayer = true
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        layer?.backgroundColor = alternate ? blue : teal
        CATransaction.commit()
    }

    func flash() {
        guard let layer else { return }
        let white = RGB(0xFFFFFF).nsColor.cgColor
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        layer.backgroundColor = white
        CATransaction.commit()
        CATransaction.flush()

        let animation = CAKeyframeAnimation(keyPath: "backgroundColor")
        animation.calculationMode = .discrete
        animation.values = [teal, white, teal]
        animation.keyTimes = [0.0, 0.33, 0.67, 1.0]
        animation.duration = 0.054
        animation.fillMode = .forwards
        layer.add(animation, forKey: "cal.flash")

        if let observer { CFRunLoopObserverInvalidate(observer) }
        observer = CFRunLoopObserverCreateWithHandler(nil, CFRunLoopActivity.beforeWaiting.rawValue,
                                                     false, 2000002) { [weak self] _, _ in
            MainActor.assumeIsolated { self?.restore() }
        }
        CFRunLoopAddObserver(CFRunLoopGetMain(), observer, .commonModes)
        fallback?.invalidate()
        let timer = Timer(timeInterval: 0.016, target: self, selector: #selector(restore), userInfo: nil, repeats: false)
        RunLoop.main.add(timer, forMode: .common)
        fallback = timer
    }

    @objc private func restore() {
        if let observer { CFRunLoopObserverInvalidate(observer) }
        observer = nil
        fallback?.invalidate()
        fallback = nil
        setSteadyColor(false)
        CATransaction.flush()
    }
}

final class StatusBadge: NSView {
    var status = Status(error: false, colorOnly: false) {
        didSet {
            setAccessibilityLabel(status.text)
            needsDisplay = true
        }
    }

    override func draw(_ dirtyRect: NSRect) {
        status.color.nsColor.setFill()
        switch status.icon {
        case .dot:
            NSBezierPath(ovalIn: bounds.insetBy(dx: 5, dy: 5)).fill()
        case .check:
            NSBezierPath(ovalIn: bounds.insetBy(dx: 2, dy: 2)).fill()
            let mark = NSBezierPath()
            mark.move(to: NSPoint(x: 7, y: 12))
            mark.line(to: NSPoint(x: 11, y: 8))
            mark.line(to: NSPoint(x: 17, y: 16))
            mark.lineCapStyle = .round
            mark.lineJoinStyle = .round
            mark.lineWidth = 2
            NSColor.white.setStroke()
            mark.stroke()
        case .warning:
            let triangle = NSBezierPath()
            triangle.move(to: NSPoint(x: 12, y: 23))
            triangle.line(to: NSPoint(x: 23, y: 3))
            triangle.line(to: NSPoint(x: 1, y: 3))
            triangle.close()
            triangle.fill()
            NSColor.white.setFill()
            NSBezierPath(roundedRect: NSRect(x: 11, y: 10, width: 2, height: 7), xRadius: 1, yRadius: 1).fill()
            NSBezierPath(ovalIn: NSRect(x: 11, y: 6, width: 2, height: 2)).fill()
        }
    }
}

final class PollList: NSView {
    private var labels = [NSTextField]()
    private var leakedViews = [NSView]()

    func rebuild(_ values: [PollRow], withTooltips: Bool) {
        let previous = subviews
        labels = values.enumerated().map { index, value in
            let row = addGroup(value.id, frame: NSRect(x: 0, y: 64 - index * 32, width: 184, height: 32))
            if withTooltips { row.toolTip = value.tooltip }
            let label = row.addLabel("\(value.id).label", value.label,
                                     frame: NSRect(x: 8, y: 8, width: 168, height: 16))
            label.font = .monospacedDigitSystemFont(ofSize: 12, weight: .regular)
            label.lineBreakMode = .byTruncatingTail
            return label
        }
        previous.forEach { $0.removeFromSuperview() }
    }

    func update(_ values: [PollRow], plan: Calibration) {
        if plan.retainView {
            let item = NSView(frame: bounds)
            item.layer = CALayer()
            item.wantsLayer = true
            leakedViews.append(item)
        }
        if plan.replaceRows { rebuild(values, withTooltips: false) }
        for (index, label) in labels.enumerated() {
            if index == 0 && plan.backgroundMutation {
                scry_off_main_mutate_label(label, self, values[index].label)
            } else if !plan.replaceRows {
                label.stringValue = values[index].label
            }
        }
    }
}
