#include "scry/core_causal.h"

#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SCRY_CAP_COUNT 12u
#define SCRY_CAP_ALL ((1u << SCRY_CAP_COUNT) - 1u)

#define SCRY_CAPS_PROBE \
    (SCRY_CAP_GEOMETRY | SCRY_CAP_SEMANTICS | SCRY_CAP_CA_COMMITS | SCRY_CAP_SCHEDULE | SCRY_CAP_LAYER_PIXELS | \
     SCRY_CAP_MODALS)

#define SCRY_CAPS_GLASS_ONLY \
    (SCRY_CAP_COMPOSITED_GLASS | SCRY_CAP_LIVE_BACKDROP | SCRY_CAP_HID_ROUTING | SCRY_CAP_REAL_POPOVER | \
     SCRY_CAP_STATUSBAR | SCRY_CAP_PROMOTION_120HZ)

#define SCRY_CAPS_COMPOSITED (SCRY_CAP_COMPOSITED_GLASS | SCRY_CAP_LIVE_BACKDROP)

const char *scry_stage_name(ScryStage stage) {
    switch (stage) {
    case SCRY_STAGE_LAYOUT:
        return "layout";
    case SCRY_STAGE_GLASS_VM:
        return "glass-vm";
    case SCRY_STAGE_GLASS_HOST:
        return "glass-host";
    }
    return "unknown";
}

const char *scry_input_path_name(ScryInputPath path) {
    switch (path) {
    case SCRY_INPUT_IN_PROCESS:
        return "in-process";
    case SCRY_INPUT_HID:
        return "hid";
    }
    return "unknown";
}

const char *scry_capture_path_name(ScryCapturePath path) {
    switch (path) {
    case SCRY_CAPTURE_LAYER:
        return "layer";
    case SCRY_CAPTURE_SCSTREAM_SELF:
        return "scstream";
    case SCRY_CAPTURE_DISPLAY_60:
        return "display@60";
    case SCRY_CAPTURE_DISPLAY_120:
        return "display@120";
    }
    return "unknown";
}

const char *scry_time_source_name(ScryTimeSource source) {
    switch (source) {
    case SCRY_TIME_VIRTUAL:
        return "virtual";
    case SCRY_TIME_WALL:
        return "wall";
    }
    return "unknown";
}

const char *scry_defect_code_name(ScryDefectCode code) {
    switch (code) {
    case SCRY_DEFECT_NONE:
        return "NONE";
    case SCRY_DEFECT_NO_EFFECT:
        return "NO_EFFECT";
    case SCRY_DEFECT_OCCLUDED_TARGET:
        return "OCCLUDED_TARGET";
    case SCRY_DEFECT_STALE_TARGET:
        return "STALE_TARGET";
    case SCRY_DEFECT_TARGET_MOVED_RACE:
        return "TARGET_MOVED_RACE";
    case SCRY_DEFECT_IDENTITY_CHANGE:
        return "IDENTITY_CHANGE";
    case SCRY_DEFECT_STATE_REVERSAL:
        return "STATE_REVERSAL";
    case SCRY_DEFECT_TRANSIENT_FLASH:
        return "TRANSIENT_FLASH";
    case SCRY_DEFECT_LAYOUT_THRASH:
        return "LAYOUT_THRASH";
    case SCRY_DEFECT_SIBLING_OVERLAP:
        return "SIBLING_OVERLAP";
    case SCRY_DEFECT_ANCESTOR_CLIP:
        return "ANCESTOR_CLIP";
    case SCRY_DEFECT_TEXT_TRUNCATION:
        return "TEXT_TRUNCATION";
    case SCRY_DEFECT_CLIPPED_GLYPH:
        return "CLIPPED_GLYPH";
    case SCRY_DEFECT_SUBPIXEL_BLUR:
        return "SUBPIXEL_BLUR";
    case SCRY_DEFECT_ALIGNMENT_DRIFT:
        return "ALIGNMENT_DRIFT";
    case SCRY_DEFECT_SPACING_RHYTHM:
        return "SPACING_RHYTHM";
    case SCRY_DEFECT_LOW_CONTRAST:
        return "LOW_CONTRAST";
    case SCRY_DEFECT_COLOR_ONLY_SIGNAL:
        return "COLOR_ONLY_SIGNAL";
    case SCRY_DEFECT_UNLABELED_INK:
        return "UNLABELED_INK";
    case SCRY_DEFECT_VIEW_CHURN:
        return "VIEW_CHURN";
    case SCRY_DEFECT_TOOLTIP_DROP:
        return "TOOLTIP_DROP";
    case SCRY_DEFECT_FOCUS_LOSS:
        return "FOCUS_LOSS";
    case SCRY_DEFECT_MAIN_THREAD_STALL:
        return "MAIN_THREAD_STALL";
    case SCRY_DEFECT_ANIMATION_JANK:
        return "ANIMATION_JANK";
    case SCRY_DEFECT_DROPPED_VSYNC:
        return "DROPPED_VSYNC";
    case SCRY_DEFECT_MODAL_DEADLOCK:
        return "MODAL_DEADLOCK";
    case SCRY_DEFECT_AMBIGUOUS_LAYOUT:
        return "AMBIGUOUS_LAYOUT";
    case SCRY_DEFECT_RESOURCE_LEAK:
        return "RESOURCE_LEAK";
    case SCRY_DEFECT_ENERGY_WAKEUP:
        return "ENERGY_WAKEUP";
    case SCRY_DEFECT_MAIN_THREAD_VIOLATION:
        return "MAIN_THREAD_VIOLATION";
    case SCRY_DEFECT_DENIED_EFFECT:
        return "DENIED_EFFECT";
    case SCRY_DEFECT_STAGE_DIVERGENCE:
        return "STAGE_DIVERGENCE";
    }
    return "UNKNOWN";
}

const char *scry_severity_name(ScrySeverity severity) {
    switch (severity) {
    case SCRY_SEVERITY_INFO:
        return "INFO";
    case SCRY_SEVERITY_WARN:
        return "WARN";
    case SCRY_SEVERITY_FAIL:
        return "FAIL";
    }
    return "UNKNOWN";
}

const char *scry_capability_name(ScryCapabilityFlags flag) {
    switch (flag) {
    case SCRY_CAP_NONE:
        return "none";
    case SCRY_CAP_GEOMETRY:
        return "geometry";
    case SCRY_CAP_SEMANTICS:
        return "semantics";
    case SCRY_CAP_CA_COMMITS:
        return "ca_commits";
    case SCRY_CAP_SCHEDULE:
        return "schedule";
    case SCRY_CAP_LAYER_PIXELS:
        return "layer_pixels";
    case SCRY_CAP_COMPOSITED_GLASS:
        return "composited_glass";
    case SCRY_CAP_LIVE_BACKDROP:
        return "live_backdrop";
    case SCRY_CAP_HID_ROUTING:
        return "hid_routing";
    case SCRY_CAP_REAL_POPOVER:
        return "real_popover";
    case SCRY_CAP_STATUSBAR:
        return "statusbar";
    case SCRY_CAP_MODALS:
        return "modals";
    case SCRY_CAP_PROMOTION_120HZ:
        return "promotion_120hz";
    }
    return "unknown";
}

uint32_t scry_defect_required_caps(ScryDefectCode code) {
    switch (code) {
    case SCRY_DEFECT_NONE:
        return SCRY_CAP_NONE;
    case SCRY_DEFECT_NO_EFFECT:
        return SCRY_CAP_SEMANTICS | SCRY_CAP_SCHEDULE;
    case SCRY_DEFECT_OCCLUDED_TARGET:
        return SCRY_CAP_GEOMETRY | SCRY_CAP_SEMANTICS;
    case SCRY_DEFECT_STALE_TARGET:
        return SCRY_CAP_SEMANTICS;
    case SCRY_DEFECT_TARGET_MOVED_RACE:
        return SCRY_CAP_GEOMETRY | SCRY_CAP_SCHEDULE;
    case SCRY_DEFECT_IDENTITY_CHANGE:
        return SCRY_CAP_SEMANTICS;
    case SCRY_DEFECT_STATE_REVERSAL:
        return SCRY_CAP_SEMANTICS | SCRY_CAP_SCHEDULE;
    case SCRY_DEFECT_TRANSIENT_FLASH:
        return SCRY_CAP_LAYER_PIXELS | SCRY_CAP_CA_COMMITS;
    case SCRY_DEFECT_LAYOUT_THRASH:
        return SCRY_CAP_GEOMETRY | SCRY_CAP_CA_COMMITS;
    case SCRY_DEFECT_SIBLING_OVERLAP:
    case SCRY_DEFECT_ANCESTOR_CLIP:
    case SCRY_DEFECT_TEXT_TRUNCATION:
    case SCRY_DEFECT_ALIGNMENT_DRIFT:
    case SCRY_DEFECT_SPACING_RHYTHM:
    case SCRY_DEFECT_AMBIGUOUS_LAYOUT:
        return SCRY_CAP_GEOMETRY;
    case SCRY_DEFECT_CLIPPED_GLYPH:
    case SCRY_DEFECT_SUBPIXEL_BLUR:
    case SCRY_DEFECT_LOW_CONTRAST:
    case SCRY_DEFECT_COLOR_ONLY_SIGNAL:
        return SCRY_CAP_LAYER_PIXELS;
    case SCRY_DEFECT_UNLABELED_INK:
        return SCRY_CAP_LAYER_PIXELS | SCRY_CAP_SEMANTICS;
    case SCRY_DEFECT_VIEW_CHURN:
        return SCRY_CAP_CA_COMMITS;
    case SCRY_DEFECT_TOOLTIP_DROP:
        return SCRY_CAP_SEMANTICS | SCRY_CAP_SCHEDULE;
    case SCRY_DEFECT_FOCUS_LOSS:
        return SCRY_CAP_SEMANTICS;
    case SCRY_DEFECT_MAIN_THREAD_STALL:
        return SCRY_CAP_SCHEDULE;
    case SCRY_DEFECT_ANIMATION_JANK:
        return SCRY_CAP_CA_COMMITS;
    case SCRY_DEFECT_DROPPED_VSYNC:
        return SCRY_CAP_CA_COMMITS | SCRY_CAP_COMPOSITED_GLASS;
    case SCRY_DEFECT_MODAL_DEADLOCK:
        return SCRY_CAP_MODALS;
    case SCRY_DEFECT_RESOURCE_LEAK:
        return SCRY_CAP_SCHEDULE;
    case SCRY_DEFECT_ENERGY_WAKEUP:
        return SCRY_CAP_SCHEDULE;
    case SCRY_DEFECT_MAIN_THREAD_VIOLATION:
        return SCRY_CAP_SCHEDULE;
    case SCRY_DEFECT_DENIED_EFFECT:
        return SCRY_CAP_SCHEDULE;
    case SCRY_DEFECT_STAGE_DIVERGENCE:
        return SCRY_CAP_NONE;
    }
    return SCRY_CAP_NONE;
}

static bool scry_stage_valid(ScryStage stage) {
    return stage == SCRY_STAGE_LAYOUT || stage == SCRY_STAGE_GLASS_VM || stage == SCRY_STAGE_GLASS_HOST;
}

static bool scry_stage_is_glass(ScryStage stage) {
    return stage == SCRY_STAGE_GLASS_VM || stage == SCRY_STAGE_GLASS_HOST;
}

static bool scry_display_capture(ScryCapturePath capture_path) {
    return capture_path == SCRY_CAPTURE_DISPLAY_60 || capture_path == SCRY_CAPTURE_DISPLAY_120;
}

static bool scry_promotion_observable(ScryCapturePath capture_path, ScryTimeSource time_source, uint32_t nominal_hz) {
    return capture_path == SCRY_CAPTURE_DISPLAY_120 && time_source == SCRY_TIME_WALL && nominal_hz >= 120u;
}

ScryFidelityLedger scry_fidelity_default_for_stage(
    ScryStage stage,
    ScryCapturePath capture_path,
    ScryTimeSource time_source,
    double backing_scale,
    uint32_t nominal_hz
) {
    ScryFidelityLedger ledger;
    memset(&ledger, 0, sizeof(ledger));
    ledger.stage = stage;
    ledger.capture_path = capture_path;
    ledger.time_source = time_source;
    ledger.backing_scale = backing_scale;
    ledger.nominal_hz = nominal_hz;
    uint32_t verified = SCRY_CAP_NONE;
    if (stage == SCRY_STAGE_LAYOUT) {
        ledger.input_path = SCRY_INPUT_IN_PROCESS;
        verified = SCRY_CAPS_PROBE;
    } else if (scry_stage_is_glass(stage)) {
        ledger.input_path = SCRY_INPUT_HID;
        verified = SCRY_CAPS_PROBE | SCRY_CAP_HID_ROUTING | SCRY_CAP_REAL_POPOVER | SCRY_CAP_STATUSBAR;
        if (scry_display_capture(capture_path) && time_source == SCRY_TIME_WALL) {
            verified |= SCRY_CAPS_COMPOSITED;
        }
        if (scry_promotion_observable(capture_path, time_source, nominal_hz)) {
            verified |= SCRY_CAP_PROMOTION_120HZ;
        }
    } else {
        ledger.input_path = SCRY_INPUT_IN_PROCESS;
    }
    ledger.verified_mask = verified;
    ledger.unverified_mask = SCRY_CAP_ALL & ~verified;
    return ledger;
}

bool scry_fidelity_is_consistent(const ScryFidelityLedger *ledger) {
    if (ledger == NULL || !scry_stage_valid(ledger->stage)) {
        return false;
    }
    if (ledger->input_path != SCRY_INPUT_IN_PROCESS && ledger->input_path != SCRY_INPUT_HID) {
        return false;
    }
    if ((unsigned)ledger->capture_path > (unsigned)SCRY_CAPTURE_DISPLAY_120) {
        return false;
    }
    if (ledger->time_source != SCRY_TIME_VIRTUAL && ledger->time_source != SCRY_TIME_WALL) {
        return false;
    }
    if (!isfinite(ledger->backing_scale) || ledger->backing_scale <= 0.0 || ledger->nominal_hz == 0) {
        return false;
    }
    uint32_t v = ledger->verified_mask;
    uint32_t u = ledger->unverified_mask;
    if ((v & u) != 0 || (v | u) != SCRY_CAP_ALL) {
        return false;
    }
    bool glass = scry_stage_is_glass(ledger->stage);
    if (glass != (ledger->input_path == SCRY_INPUT_HID)) {
        return false;
    }
    if (!glass && (v & SCRY_CAPS_GLASS_ONLY) != 0) {
        return false;
    }
    if ((v & SCRY_CAP_HID_ROUTING) != 0 && ledger->input_path != SCRY_INPUT_HID) {
        return false;
    }
    if ((v & SCRY_CAPS_COMPOSITED) != 0 &&
        (!scry_display_capture(ledger->capture_path) || ledger->time_source != SCRY_TIME_WALL)) {
        return false;
    }
    if ((v & SCRY_CAP_PROMOTION_120HZ) != 0 &&
        !scry_promotion_observable(ledger->capture_path, ledger->time_source, ledger->nominal_hz)) {
        return false;
    }
    return true;
}

bool scry_fidelity_is_verified(const ScryFidelityLedger *ledger, uint32_t required_caps) {
    if (ledger == NULL || !scry_fidelity_is_consistent(ledger)) {
        return false;
    }
    return (required_caps & ~SCRY_CAP_ALL) == 0 && (ledger->verified_mask & required_caps) == required_caps;
}

uint32_t scry_fidelity_missing_caps(const ScryFidelityLedger *ledger, uint32_t required_caps) {
    if (ledger == NULL) {
        return required_caps;
    }
    if (!scry_fidelity_is_consistent(ledger)) {
        return required_caps;
    }
    return required_caps & ~ledger->verified_mask;
}

typedef struct {
    char *buf;
    size_t size;
    size_t len;
} ScryOut;

static void scry_out_appendf(ScryOut *out, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *dst = NULL;
    size_t avail = 0;
    if (out->buf != NULL && out->len < out->size) {
        dst = out->buf + out->len;
        avail = out->size - out->len;
    }
    int n = vsnprintf(dst, avail, fmt, ap);
    va_end(ap);
    if (n > 0) {
        out->len += (size_t)n;
    }
}

static void scry_out_init(ScryOut *out, char *buf, size_t size) {
    out->buf = (size == 0) ? NULL : buf;
    out->size = (buf == NULL) ? 0 : size;
    out->len = 0;
    if (out->buf != NULL) {
        out->buf[0] = '\0';
    }
}

static void scry_out_cap_list(ScryOut *out, uint32_t mask) {
    bool first = true;
    for (uint32_t bit = 0; bit < SCRY_CAP_COUNT; ++bit) {
        uint32_t flag = 1u << bit;
        if ((mask & flag) == 0) {
            continue;
        }
        scry_out_appendf(out, "%s%s", first ? "" : ",", scry_capability_name((ScryCapabilityFlags)flag));
        first = false;
    }
}

static const char *scry_stamp_stage(ScryStage stage) {
    return scry_stage_is_glass(stage) ? "glass" : (stage == SCRY_STAGE_LAYOUT ? "layout" : "unknown");
}

static const char *scry_stamp_host(ScryStage stage) {
    return stage == SCRY_STAGE_GLASS_VM ? "vm" : "local";
}

static void scry_out_stamp(ScryOut *out, const ScryFidelityLedger *ledger) {
    scry_out_appendf(
        out,
        "[stage=%s | input=%s | capture=%s | time=%s | host=%s] verified=[",
        scry_stamp_stage(ledger->stage),
        scry_input_path_name(ledger->input_path),
        scry_capture_path_name(ledger->capture_path),
        scry_time_source_name(ledger->time_source),
        scry_stamp_host(ledger->stage)
    );
    scry_out_cap_list(out, ledger->verified_mask & SCRY_CAP_ALL);
    scry_out_appendf(out, "] unverified=[");
    scry_out_cap_list(out, ledger->unverified_mask & SCRY_CAP_ALL);
    scry_out_appendf(out, "]");
    if (!scry_fidelity_is_consistent(ledger)) {
        scry_out_appendf(out, " INCONSISTENT");
    }
}

size_t scry_fidelity_format_stamp(const ScryFidelityLedger *ledger, char *buf, size_t buf_size) {
    ScryOut out;
    scry_out_init(&out, buf, buf_size);
    if (ledger == NULL) {
        return 0;
    }
    scry_out_stamp(&out, ledger);
    return out.len;
}

static const char *scry_cap_requirement(uint32_t flag) {
    switch (flag) {
    case SCRY_CAP_GEOMETRY:
    case SCRY_CAP_SEMANTICS:
    case SCRY_CAP_CA_COMMITS:
    case SCRY_CAP_SCHEDULE:
    case SCRY_CAP_LAYER_PIXELS:
    case SCRY_CAP_MODALS:
        return "requires attached in-process probe";
    case SCRY_CAP_COMPOSITED_GLASS:
    case SCRY_CAP_LIVE_BACKDROP:
        return "requires stage=glass with scstream or display capture";
    case SCRY_CAP_HID_ROUTING:
        return "requires stage=glass input=hid";
    case SCRY_CAP_REAL_POPOVER:
    case SCRY_CAP_STATUSBAR:
        return "requires stage=glass WindowServer session";
    case SCRY_CAP_PROMOTION_120HZ:
        return "requires stage=glass capture=display@120 nominal_hz>=120";
    default:
        return "unknown capability";
    }
}

size_t scry_fidelity_format_verdict_table(
    const ScryFidelityLedger *ledger,
    uint32_t requested_caps,
    char *buf,
    size_t buf_size
) {
    ScryOut out;
    scry_out_init(&out, buf, buf_size);
    if (ledger == NULL) {
        return 0;
    }
    bool consistent = scry_fidelity_is_consistent(ledger);
    scry_out_appendf(&out, "fidelity ");
    scry_out_stamp(&out, ledger);
    scry_out_appendf(&out, "\n%-18s %-10s %s\n", "claim", "verdict", "evidence");
    size_t requested = 0;
    size_t verified = 0;
    for (uint32_t bit = 0; bit < SCRY_CAP_COUNT; ++bit) {
        uint32_t flag = 1u << bit;
        if ((requested_caps & flag) == 0) {
            continue;
        }
        requested += 1;
        bool ok = consistent && (ledger->verified_mask & flag) != 0;
        const char *name = scry_capability_name((ScryCapabilityFlags)flag);
        if (ok) {
            verified += 1;
            scry_out_appendf(
                &out,
                "%-18s %-10s observed via stage=%s input=%s capture=%s time=%s\n",
                name,
                "VERIFIED",
                scry_stamp_stage(ledger->stage),
                scry_input_path_name(ledger->input_path),
                scry_capture_path_name(ledger->capture_path),
                scry_time_source_name(ledger->time_source)
            );
        } else if (!consistent) {
            scry_out_appendf(&out, "%-18s %-10s ledger inconsistent, no claim accepted\n", name, "UNVERIFIED");
        } else if ((ledger->unverified_mask & flag) == 0) {
            scry_out_appendf(&out, "%-18s %-10s not recorded in ledger\n", name, "UNVERIFIED");
        } else {
            scry_out_appendf(&out, "%-18s %-10s %s\n", name, "UNVERIFIED", scry_cap_requirement(flag));
        }
    }
    uint32_t unknown = requested_caps & ~SCRY_CAP_ALL;
    if (unknown != 0) {
        scry_out_appendf(&out, "%-18s %-10s unknown capability bits 0x%x\n", "unknown", "UNVERIFIED", unknown);
    }
    scry_out_appendf(&out, "verdict: %zu/%zu requested capabilities verified", verified, requested);
    if (unknown != 0) {
        scry_out_appendf(&out, ", unknown bits rejected");
    }
    scry_out_appendf(&out, "\n");
    return out.len;
}

static int scry_bounded_len(const char *s, size_t cap) {
    size_t n = 0;
    while (n < cap && s[n] != '\0') {
        ++n;
    }
    return (int)n;
}

static bool scry_finding_comparable(const ScryFinding *f, uint32_t overlap) {
    if (f->code == SCRY_DEFECT_NONE || f->code == SCRY_DEFECT_STAGE_DIVERGENCE) {
        return false;
    }
    if ((unsigned)f->code > (unsigned)SCRY_DEFECT_STAGE_DIVERGENCE) {
        return false;
    }
    uint32_t req = scry_defect_required_caps(f->code);
    return (req & overlap) == req;
}

static bool scry_bounded_str_equal(const char *a, size_t a_cap, const char *b, size_t b_cap) {
    int la = scry_bounded_len(a, a_cap);
    int lb = scry_bounded_len(b, b_cap);
    return la == lb && memcmp(a, b, (size_t)la) == 0;
}

static bool scry_keys_equal(const ScryFinding *a, const ScryFinding *b) {
    if (a->code != b->code) {
        return false;
    }
    if (!scry_bounded_str_equal(a->target_id, sizeof(a->target_id), b->target_id, sizeof(b->target_id))) {
        return false;
    }
    if (!scry_bounded_str_equal(a->ivar_name, sizeof(a->ivar_name), b->ivar_name, sizeof(b->ivar_name))) {
        return false;
    }
    return scry_bounded_str_equal(a->source_loc, sizeof(a->source_loc), b->source_loc, sizeof(b->source_loc));
}

static bool scry_snapshot_has_code(const ScryStageSnapshot *snap, ScryDefectCode code, uint32_t overlap) {
    for (size_t i = 0; i < snap->finding_count; ++i) {
        const ScryFinding *g = &snap->findings[i];
        if (scry_finding_comparable(g, overlap) && g->code == code) {
            return true;
        }
    }
    return false;
}

static bool scry_match_findings(
    const ScryStageSnapshot *layout_snap,
    const ScryStageSnapshot *glass_snap,
    uint32_t overlap,
    uint32_t *out_layout_only_mask,
    uint32_t *out_glass_only_mask,
    size_t *out_layout_unmatched,
    size_t *out_glass_unmatched,
    const ScryFinding **out_first_layout,
    const ScryFinding **out_first_glass
) {
    *out_layout_only_mask = 0;
    *out_glass_only_mask = 0;
    *out_layout_unmatched = 0;
    *out_glass_unmatched = 0;
    *out_first_layout = NULL;
    *out_first_glass = NULL;

    unsigned char *glass_used = NULL;
    if (glass_snap->finding_count > 0) {
        glass_used = calloc(glass_snap->finding_count, 1);
        if (glass_used == NULL) {
            return false;
        }
    }

    for (size_t i = 0; i < layout_snap->finding_count; ++i) {
        const ScryFinding *f = &layout_snap->findings[i];
        if (!scry_finding_comparable(f, overlap)) {
            continue;
        }
        bool matched = false;
        for (size_t j = 0; j < glass_snap->finding_count; ++j) {
            if (glass_used[j]) {
                continue;
            }
            const ScryFinding *g = &glass_snap->findings[j];
            if (scry_finding_comparable(g, overlap) && scry_keys_equal(f, g)) {
                glass_used[j] = 1;
                matched = true;
                break;
            }
        }
        if (!matched) {
            *out_layout_unmatched += 1;
            if (*out_first_layout == NULL) {
                *out_first_layout = f;
            }
            if (!scry_snapshot_has_code(glass_snap, f->code, overlap)) {
                *out_layout_only_mask |= 1u << (uint32_t)f->code;
            }
        }
    }

    for (size_t j = 0; j < glass_snap->finding_count; ++j) {
        if (glass_used != NULL && glass_used[j]) {
            continue;
        }
        const ScryFinding *g = &glass_snap->findings[j];
        if (!scry_finding_comparable(g, overlap)) {
            continue;
        }
        *out_glass_unmatched += 1;
        if (*out_first_glass == NULL) {
            *out_first_glass = g;
        }
        if (!scry_snapshot_has_code(layout_snap, g->code, overlap)) {
            *out_glass_only_mask |= 1u << (uint32_t)g->code;
        }
    }

    free(glass_used);
    return true;
}

bool scry_fidelity_compare_stages(
    const ScryStageSnapshot *layout_snap,
    const ScryStageSnapshot *glass_snap,
    double metric_tolerance,
    ScryStageCompareResult *out_result,
    ScryFinding *out_finding
) {
    if (layout_snap == NULL || glass_snap == NULL || out_result == NULL) {
        return false;
    }
    if ((layout_snap->finding_count > 0 && layout_snap->findings == NULL) ||
        (glass_snap->finding_count > 0 && glass_snap->findings == NULL)) {
        return false;
    }
    if (!isfinite(metric_tolerance) || metric_tolerance < 0.0) {
        return false;
    }
    memset(out_result, 0, sizeof(*out_result));
    if (out_finding != NULL) {
        memset(out_finding, 0, sizeof(*out_finding));
    }
    uint32_t overlap = layout_snap->verified_mask & glass_snap->verified_mask & SCRY_CAP_ALL;
    out_result->overlap_verified_mask = overlap;
    if (overlap == 0) {
        out_result->status = SCRY_STAGE_COMPARE_INCOMPARABLE;
        return true;
    }

    if ((overlap & SCRY_CAP_SEMANTICS) != 0) {
        out_result->semantic_mismatch = layout_snap->semantic_hash != glass_snap->semantic_hash;
    }
    if ((overlap & (SCRY_CAP_SCHEDULE | SCRY_CAP_CA_COMMITS)) != 0 &&
        (layout_snap->event_trace_hash != 0 || glass_snap->event_trace_hash != 0)) {
        out_result->trace_mismatch = layout_snap->event_trace_hash != glass_snap->event_trace_hash;
    }

    size_t layout_unmatched = 0;
    size_t glass_unmatched = 0;
    const ScryFinding *first_layout = NULL;
    const ScryFinding *first_glass = NULL;
    if (!scry_match_findings(
            layout_snap,
            glass_snap,
            overlap,
            &out_result->layout_only_defect_mask,
            &out_result->glass_only_defect_mask,
            &layout_unmatched,
            &glass_unmatched,
            &first_layout,
            &first_glass
        )) {
        return false;
    }
    out_result->finding_identity_mismatch = layout_unmatched > 0 || glass_unmatched > 0;

    double a = layout_snap->primary_metric;
    double b = glass_snap->primary_metric;
    bool a_nan = isnan(a);
    bool b_nan = isnan(b);
    if (a_nan && b_nan) {
        out_result->metric_delta = 0.0;
    } else if (a_nan || b_nan) {
        out_result->metric_delta = NAN;
        out_result->metric_mismatch = true;
    } else if (a == b) {
        out_result->metric_delta = 0.0;
    } else {
        double delta = fabs(a - b);
        out_result->metric_delta = delta;
        out_result->metric_mismatch = !(delta <= metric_tolerance);
    }

    bool diverged = out_result->semantic_mismatch || out_result->trace_mismatch ||
                    out_result->finding_identity_mismatch || out_result->metric_mismatch;
    out_result->status = diverged ? SCRY_STAGE_COMPARE_DIVERGED : SCRY_STAGE_COMPARE_AGREE;
    if (!diverged || out_finding == NULL) {
        return true;
    }

    out_finding->code = SCRY_DEFECT_STAGE_DIVERGENCE;
    out_finding->severity = SCRY_SEVERITY_FAIL;
    out_finding->action_id = layout_snap->action_id;
    out_finding->measured_value = out_result->metric_delta;
    out_finding->threshold_value = metric_tolerance;
    const ScryFinding *witness = first_layout != NULL ? first_layout : first_glass;
    if (witness != NULL) {
        int tl = scry_bounded_len(witness->target_id, sizeof(out_finding->target_id) - 1u);
        memcpy(out_finding->target_id, witness->target_id, (size_t)tl);
        out_finding->target_id[tl] = '\0';
    }
    ScryOut out;
    scry_out_init(&out, out_finding->summary, sizeof(out_finding->summary));
    scry_out_appendf(
        &out,
        "%s vs %s diverged on",
        scry_stage_name(layout_snap->stage),
        scry_stage_name(glass_snap->stage)
    );
    if (out_result->semantic_mismatch) {
        scry_out_appendf(&out, " semantics(0x%08x!=0x%08x)", layout_snap->semantic_hash, glass_snap->semantic_hash);
    }
    if (out_result->trace_mismatch) {
        scry_out_appendf(&out, " trace");
    }
    if (out_result->finding_identity_mismatch) {
        scry_out_appendf(&out, " findings(%zu layout-only, %zu glass-only", layout_unmatched, glass_unmatched);
        if (first_layout != NULL) {
            scry_out_appendf(
                &out,
                ", e.g. %s@%.*s",
                scry_defect_code_name(first_layout->code),
                scry_bounded_len(first_layout->target_id, sizeof(first_layout->target_id)),
                first_layout->target_id
            );
        } else if (first_glass != NULL) {
            scry_out_appendf(
                &out,
                ", e.g. %s@%.*s",
                scry_defect_code_name(first_glass->code),
                scry_bounded_len(first_glass->target_id, sizeof(first_glass->target_id)),
                first_glass->target_id
            );
        }
        scry_out_appendf(&out, ")");
    }
    if (out_result->metric_mismatch) {
        if (isnan(out_result->metric_delta)) {
            scry_out_appendf(&out, " metric(NaN on one stage)");
        } else {
            scry_out_appendf(&out, " metric(|delta|=%.6g>tol=%.6g)", out_result->metric_delta, metric_tolerance);
        }
    }
    scry_out_appendf(&out, "; compared caps=0x%03x", overlap);
    return true;
}
