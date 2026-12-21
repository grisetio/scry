import Foundation

struct SelfCheck {
    let options: Options

    func run() -> [String: Any] {
        let cases: [Defect?]
        let mode: String
        if options.checkAll {
            mode = "all"
            cases = [nil] + Defect.allCases.map { $0 }
        } else if options.defects.isEmpty {
            mode = "clean"
            cases = [nil]
        } else {
            mode = "defect"
            cases = options.defects.map { $0 }
        }
        let slow = WorldRequest.state(seq: 1, kind: .slow)
        let fast = WorldRequest.state(seq: 2, kind: .fast)
        let poll = WorldRequest.poll(tick: 1)
        let exchange = Result<[WorldReply], Error> {
            if let path = options.worldSocket {
                return try WorldSocket(path: path).exchange([(1, slow), (2, fast), (3, poll)])
            }
            return [fast.localReply, slow.localReply, poll.localReply]
        }
        if options.verbose { diagnostic("reply stream: \(exchange)") }

        let checks = cases.map { check($0, exchange) }
        return [
            "app": "seeded-app", "schema_version": 1, "mode": mode,
            "requested_backing_scale": options.backingScale, "window_server_touched": false,
            "runtime_oracles_verified": false, "world_socket_tested": options.worldSocket != nil,
            "passed": checks.allSatisfy { $0["passed"] as? Bool == true }, "checks": checks
        ]
    }

    private func check(_ defect: Defect?, _ exchange: Result<[WorldReply], Error>) -> [String: Any] {
        let state = CalibrationStateEngine(defect.map { [$0] } ?? [])
        let plan = state.calibration
        var failures = [String]()
        func expect(_ condition: Bool, _ description: String) {
            if !condition { failures.append(description) }
        }

        let scale = options.backingScale
        let divider = plan.divider(scale: scale)
        let offset = (divider.frame.minY - 448) * scale
        let blur = defect == .subpixelBlur
        expect(abs(offset - (blur ? 0.5 : 0)) < 1e-8 && divider.frame.height == (blur ? 0.5 : 1)
            && divider.rasterize == blur && divider.rasterizationScale == (blur ? scale / 2 : scale),
            "unexpected divider geometry or raster scale")
        let gap = plan.secondary.minX - plan.primary.maxX
        expect(gap == (defect == .siblingOverlap ? -2 : 16), "unexpected horizontal gap")
        let contrast = plan.ink.contrast(with: plan.banner)
        expect(abs(contrast - (defect == .lowContrast ? 3.2227 : 13.5240)) < 0.00005, "incorrect WCAG ratio")
        let clipped = defect == .clippedDescender
        expect(plan.baseline == (clipped ? 0 : 8) && plan.descenderContainer.height == (clipped ? 14 : 28),
               "unexpected descender clearance")
        expect(plan.flash == (defect == .oneFrameFlash), "unexpected flash policy")
        expect(plan.stallMicroseconds == (defect == .mainThreadStall ? 25_000 : 0), "unexpected stall duration")
        expect(plan.retainView == (defect == .viewLeak) && plan.replaceRows == (defect == .viewChurn)
            && plan.backgroundMutation == (defect == .offMainUI), "incorrect polling policy")

        let normal = state.status
        state.statusError.toggle()
        let error = state.status
        let hueOnly = defect == .colorOnlyStatus
        expect((normal.text == error.text) == hueOnly && (normal.icon == error.icon) == hueOnly
            && normal.color != error.color, "unexpected status cues")
        if hueOnly {
            expect(normal.color.contrast(with: error.color) < 1.06, "status luminances differ too much")
        }

        state.enter("prior value")
        let before = state.edit
        state.applyAction()
        let after = state.edit
        state.undoManager.undo()
        let undone = state.edit
        let broken = defect == .brokenUndo
        expect(after == Edit(counter: 1, value: "item-1") && undone == (broken ? after : before)
            && state.undoManager.canRedo == !broken, "unexpected undo result")
        if state.undoManager.canRedo { state.undoManager.redo() }
        expect(state.edit == after, "redo did not restore the action")

        do {
            for reply in try exchange.get() { state.receive(reply) }
            let stale = defect == .staleAsyncReply
            expect(state.appliedSeq == (stale ? 1 : 2) && state.appliedValue == (stale ? "slow-1" : "fast-2"),
                   stale ? "expected slow-1 to overwrite fast-2; check reply order" : "expected fast-2 to win")
            expect(state.pollTick == 1 && state.rows.count == 3, "missing poll tick or rows")
        } catch {
            failures.append("\(error)")
        }
        var metrics: [String: Any] = [
            "applied_seq": state.appliedSeq, "applied_value": state.appliedValue,
            "poll_tick": state.pollTick, "poll_row_count": state.pollTick == 0 ? 0 : state.rows.count
        ]

        state.modalActive = true
        let polled = state.receive(WorldRequest.poll(tick: 2).localReply)
        let race = defect == .modalTrackingRace
        expect(polled == race && plan.modalShift == (race ? 24 : 0), "unexpected modal mutation policy")
        state.modalActive = false
        expect(state.receive(WorldRequest.poll(tick: 3).localReply), "polling did not resume")

        switch defect {
        case .subpixelBlur: metrics["offset_px"] = offset
        case .oneFrameFlash: metrics["flash_enabled"] = plan.flash
        case .siblingOverlap: metrics["overlap_pt"] = -gap
        case .lowContrast, nil: metrics["contrast_ratio"] = contrast
        case .clippedDescender: metrics["baseline_inset_pt"] = plan.baseline
        case .mainThreadStall: metrics["planned_stall_us"] = plan.stallMicroseconds
        case .viewLeak: metrics["retain_view_per_poll"] = plan.retainView
        case .viewChurn: metrics["replace_rows"] = plan.replaceRows
        case .offMainUI: metrics["background_mutation"] = plan.backgroundMutation
        case .colorOnlyStatus: metrics["status_contrast"] = normal.color.contrast(with: error.color)
        case .modalTrackingRace: metrics["poll_during_modal"] = polled
        case .staleAsyncReply: break
        case .brokenUndo: metrics["after_undo"] = undone.value
        }
        return [
            "case": defect?.rawValue ?? "clean", "passed": failures.isEmpty, "metrics": metrics,
            "detail": failures.isEmpty ? "Model and configuration verified; UI not exercised." : failures.joined(separator: "; ")
        ]
    }
}
