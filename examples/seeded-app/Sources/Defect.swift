enum Defect: String, CaseIterable {
    case subpixelBlur = "subpixel-blur"
    case oneFrameFlash = "one-frame-flash"
    case siblingOverlap = "sibling-overlap"
    case lowContrast = "low-contrast"
    case clippedDescender = "clipped-descender"
    case mainThreadStall = "main-thread-stall"
    case viewLeak = "view-leak"
    case viewChurn = "view-churn"
    case offMainUI = "off-main-ui"
    case colorOnlyStatus = "color-only-status"
    case modalTrackingRace = "modal-tracking-race"
    case staleAsyncReply = "stale-async-reply"
    case brokenUndo = "broken-undo"

    private typealias Code = (name: String, code: ScryDefectCode)
    private typealias Spec = (target: String, summary: String, primary: Code, secondary: [Code])

    private var spec: Spec {
        let reversal: Code = ("SCRY_DEFECT_STATE_REVERSAL", SCRY_DEFECT_STATE_REVERSAL)
        switch self {
        case .subpixelBlur:
            return ("cal.divider.hairline", "Offset the half-height divider by half a pixel and rasterize below native scale.",
                    ("SCRY_DEFECT_SUBPIXEL_BLUR", SCRY_DEFECT_SUBPIXEL_BLUR), [])
        case .oneFrameFlash:
            return ("cal.flash.surface", "Insert a white frame between two teal frames on Apply Action.",
                    ("SCRY_DEFECT_TRANSIENT_FLASH", SCRY_DEFECT_TRANSIENT_FLASH), [])
        case .siblingOverlap:
            return ("cal.action.secondary", "Overlap Refresh and Apply Action by two points.",
                    ("SCRY_DEFECT_SIBLING_OVERLAP", SCRY_DEFECT_SIBLING_OVERLAP), [])
        case .lowContrast:
            return ("cal.contrast.label", "Reduce banner text contrast to 3.22:1.",
                    ("SCRY_DEFECT_LOW_CONTRAST", SCRY_DEFECT_LOW_CONTRAST), [])
        case .clippedDescender:
            return ("cal.descender.label", "Mask the bottom of the glyph probe at its baseline.",
                    ("SCRY_DEFECT_CLIPPED_GLYPH", SCRY_DEFECT_CLIPPED_GLYPH),
                    [("SCRY_DEFECT_ANCESTOR_CLIP", SCRY_DEFECT_ANCESTOR_CLIP)])
        case .mainThreadStall:
            return ("cal.action.primary", "Block the main thread for 25 ms before applying.",
                    ("SCRY_DEFECT_MAIN_THREAD_STALL", SCRY_DEFECT_MAIN_THREAD_STALL), [])
        case .viewLeak:
            return ("cal.poll.list", "Retain a new layer-backed view on every poll.",
                    ("SCRY_DEFECT_RESOURCE_LEAK", SCRY_DEFECT_RESOURCE_LEAK), [])
        case .viewChurn:
            return ("cal.poll.list", "Replace all poll rows and drop their tooltips.",
                    ("SCRY_DEFECT_VIEW_CHURN", SCRY_DEFECT_VIEW_CHURN),
                    [("SCRY_DEFECT_TOOLTIP_DROP", SCRY_DEFECT_TOOLTIP_DROP)])
        case .offMainUI:
            return ("cal.poll.list", "Mutate an AppKit label and invalidate its view on a worker queue.",
                    ("SCRY_DEFECT_MAIN_THREAD_VIOLATION", SCRY_DEFECT_MAIN_THREAD_VIOLATION), [])
        case .colorOnlyStatus:
            return ("cal.status.indicator", "Distinguish status states only by circle color.",
                    ("SCRY_DEFECT_COLOR_ONLY_SIGNAL", SCRY_DEFECT_COLOR_ONLY_SIGNAL), [])
        case .modalTrackingRace:
            return ("cal.action.modal", "Move the primary button and rebuild rows while the alert is modal.",
                    ("SCRY_DEFECT_TARGET_MOVED_RACE", SCRY_DEFECT_TARGET_MOVED_RACE),
                    [("SCRY_DEFECT_MODAL_DEADLOCK", SCRY_DEFECT_MODAL_DEADLOCK), reversal])
        case .staleAsyncReply:
            return ("cal.async.status", "Let a delayed older reply overwrite a newer value.", reversal, [])
        case .brokenUndo:
            return ("cal.action.undo", "Drop restoration of the previous field and counter.",
                    ("SCRY_DEFECT_NO_EFFECT", SCRY_DEFECT_NO_EFFECT), [reversal])
        }
    }

    static var catalog: [String: Any] {
        let entries = allCases.enumerated().map { index, defect -> [String: Any] in
            let spec = defect.spec
            return [
                "id": index + 1, "slug": defect.rawValue, "target_id": spec.target, "summary": spec.summary,
                "primary_code": spec.primary.name, "primary_code_value": spec.primary.code.rawValue,
                "secondary_codes": spec.secondary.map { $0.name },
                "secondary_code_values": spec.secondary.map { $0.code.rawValue }
            ]
        }
        return ["app": "seeded-app", "schema_version": 1, "clean_mode": "clean", "defects": entries]
    }
}
