#include "scry/core_causal.h"
#include "scry/glass.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

enum {
    EV_GEOMETRY = 0,
    EV_SEMANTICS,
    EV_HID,
    EV_LAYER,
    EV_COMPOSITED,
    EV_BACKDROP,
    EV_POPOVER,
    EV_STATUSBAR,
    EV_MODALS,
    EV_PROMOTION,
    EV_PROBE,
    EV_PROBE_CA,
    EV_PROBE_SCHEDULE,
    EV_COUNT
};

static bool g_verbose = false;
static uint64_t g_ledgers = 0;
static uint64_t g_failures = 0;
static uint64_t g_reported = 0;

static void apply_evidence(ScryGlassFidelityInput *in, uint32_t ev)
{
    in->ax_geometry_observed = (ev >> EV_GEOMETRY) & 1u;
    in->ax_semantics_observed = (ev >> EV_SEMANTICS) & 1u;
    in->hid_routing_observed = (ev >> EV_HID) & 1u;
    in->layer_pixels_observed = (ev >> EV_LAYER) & 1u;
    in->composited_glass_observed = (ev >> EV_COMPOSITED) & 1u;
    in->live_backdrop_observed = (ev >> EV_BACKDROP) & 1u;
    in->real_popover_observed = (ev >> EV_POPOVER) & 1u;
    in->statusbar_observed = (ev >> EV_STATUSBAR) & 1u;
    in->modals_observed = (ev >> EV_MODALS) & 1u;
    in->promotion_120hz_measured = (ev >> EV_PROMOTION) & 1u;
    in->probe_connected = (ev >> EV_PROBE) & 1u;
    in->probe_ca_commits_observed = (ev >> EV_PROBE_CA) & 1u;
    in->probe_schedule_observed = (ev >> EV_PROBE_SCHEDULE) & 1u;
}

static uint32_t evidence_cap(uint32_t cap, const ScryGlassFidelityInput *in)
{
    switch (cap) {
    case SCRY_CAP_GEOMETRY:
        return in->ax_geometry_observed;
    case SCRY_CAP_SEMANTICS:
        return in->ax_semantics_observed;
    case SCRY_CAP_CA_COMMITS:
        return in->probe_connected && in->probe_ca_commits_observed;
    case SCRY_CAP_SCHEDULE:
        return in->probe_connected && in->probe_schedule_observed;
    case SCRY_CAP_LAYER_PIXELS:
        return in->layer_pixels_observed;
    case SCRY_CAP_COMPOSITED_GLASS:
        return in->composited_glass_observed;
    case SCRY_CAP_LIVE_BACKDROP:
        return in->live_backdrop_observed;
    case SCRY_CAP_HID_ROUTING:
        return in->hid_routing_observed;
    case SCRY_CAP_REAL_POPOVER:
        return in->real_popover_observed;
    case SCRY_CAP_STATUSBAR:
        return in->statusbar_observed;
    case SCRY_CAP_MODALS:
        return in->modals_observed;
    case SCRY_CAP_PROMOTION_120HZ:
        return in->promotion_120hz_measured;
    }
    return 0;
}

static void report(const ScryGlassFidelityInput *in, const ScryFidelityLedger *l, const char *why)
{
    g_failures++;
    if (g_reported++ >= 20) return;
    fprintf(stderr,
            "FAIL %s: mode=%d attach=%d time=%d hz=%u scale=%g tcc[ax=%d post=%d screen=%d listen=%d] "
            "ev[geo=%d sem=%d hid=%d layer=%d comp=%d back=%d pop=%d status=%d modal=%d promo=%d probe=%d ca=%d sched=%d] "
            "-> stage=%d input=%d capture=%d time=%d verified=0x%03x unverified=0x%03x scale=%g hz=%u\n",
            why, in->mode, in->attach_mode, in->time_source, in->nominal_hz, in->backing_scale, in->tcc.accessibility,
            in->tcc.post_event, in->tcc.screen_recording, in->tcc.listen_event, in->ax_geometry_observed,
            in->ax_semantics_observed, in->hid_routing_observed, in->layer_pixels_observed, in->composited_glass_observed,
            in->live_backdrop_observed, in->real_popover_observed, in->statusbar_observed, in->modals_observed,
            in->promotion_120hz_measured, in->probe_connected, in->probe_ca_commits_observed, in->probe_schedule_observed,
            l->stage, l->input_path, l->capture_path, l->time_source, l->verified_mask, l->unverified_mask,
            l->backing_scale, l->nominal_hz);
}

static void conform(const ScryGlassFidelityInput *in)
{
    const uint32_t pixel = SCRY_CAP_LAYER_PIXELS | SCRY_CAP_COMPOSITED_GLASS | SCRY_CAP_LIVE_BACKDROP | SCRY_CAP_REAL_POPOVER |
                           SCRY_CAP_STATUSBAR | SCRY_CAP_PROMOTION_120HZ;
    const uint32_t wall_only = SCRY_CAP_COMPOSITED_GLASS | SCRY_CAP_LIVE_BACKDROP | SCRY_CAP_PROMOTION_120HZ;
    const uint32_t probe_only = SCRY_CAP_CA_COMMITS | SCRY_CAP_SCHEDULE;
    ScryFidelityLedger l = scry_glass_compute_fidelity(in);
    g_ledgers++;
    uint32_t v = l.verified_mask;
    bool valid_hz = in->nominal_hz > 0;
    bool valid_scale = isfinite(in->backing_scale) && in->backing_scale > 0.0;
    bool valid_time = in->time_source == SCRY_TIME_VIRTUAL || in->time_source == SCRY_TIME_WALL;
    uint32_t hz = valid_hz ? in->nominal_hz : 60u;
    if (!scry_fidelity_is_consistent(&l)) report(in, &l, "scry_fidelity_is_consistent");
    if ((v & l.unverified_mask) != 0 || (v | l.unverified_mask) != SCRY_GLASS_CAP_ALL) report(in, &l, "mask partition");
    if (l.stage != (in->mode == SCRY_GLASS_MODE_VM_GUEST ? SCRY_STAGE_GLASS_VM : SCRY_STAGE_GLASS_HOST)) report(in, &l, "stage");
    if (l.input_path != SCRY_INPUT_HID) report(in, &l, "input path");
    if (l.nominal_hz != hz) report(in, &l, "nominal hz");
    if (l.capture_path != (hz >= 120u ? SCRY_CAPTURE_DISPLAY_120 : SCRY_CAPTURE_DISPLAY_60)) report(in, &l, "capture path");
    if (l.backing_scale != (valid_scale ? in->backing_scale : 1.0)) report(in, &l, "backing scale");
    if (l.time_source != (valid_time ? in->time_source : SCRY_TIME_WALL)) report(in, &l, "time source");
    if (in->attach_mode != SCRY_GLASS_ATTACH_GREYBOX) {
        if ((v & probe_only) != 0) report(in, &l, "black-box verified ca_commits/schedule");
        if ((v & ~(uint32_t)SCRY_GLASS_CAP_BLACKBOX_CEILING_120) != 0) report(in, &l, "black-box ceiling 120");
        if (hz < 120u && (v & ~(uint32_t)SCRY_GLASS_CAP_BLACKBOX_CEILING_60) != 0) report(in, &l, "black-box ceiling 60");
    }
    if (!in->probe_connected && (v & probe_only) != 0) report(in, &l, "probe caps without probe");
    if (l.time_source == SCRY_TIME_VIRTUAL && (v & wall_only) != 0) report(in, &l, "virtual time verified wall-only cap");
    if (!in->tcc.screen_recording && (v & pixel) != 0) report(in, &l, "pixels without screen recording");
    if (!in->tcc.post_event && (v & SCRY_CAP_HID_ROUTING) != 0) report(in, &l, "hid routing without post_event");
    if (hz < 120u && (v & SCRY_CAP_PROMOTION_120HZ) != 0) report(in, &l, "promotion below 120 Hz");
    for (uint32_t bit = 1; bit <= SCRY_CAP_PROMOTION_120HZ; bit <<= 1) {
        if ((v & bit) && !evidence_cap(bit, in)) report(in, &l, "verified without evidence");
    }
    bool full_tcc = in->tcc.accessibility && in->tcc.post_event && in->tcc.screen_recording && in->tcc.listen_event;
    bool all_evidence = in->ax_geometry_observed && in->ax_semantics_observed && in->hid_routing_observed &&
                        in->layer_pixels_observed && in->composited_glass_observed && in->live_backdrop_observed &&
                        in->real_popover_observed && in->statusbar_observed && in->modals_observed &&
                        in->promotion_120hz_measured && in->probe_connected && in->probe_ca_commits_observed &&
                        in->probe_schedule_observed;
    if (full_tcc && all_evidence && l.time_source == SCRY_TIME_WALL && hz >= 120u) {
        uint32_t expect = in->attach_mode == SCRY_GLASS_ATTACH_GREYBOX ? SCRY_GLASS_CAP_ALL : SCRY_GLASS_CAP_BLACKBOX_CEILING_120;
        if (v != expect) report(in, &l, "complete evidence did not verify the full ceiling");
    }
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--verbose") || !strcmp(argv[i], "-v")) {
            g_verbose = true;
        } else {
            fprintf(stderr, "usage: %s [--verbose]\n", argv[0]);
            return 2;
        }
    }
    const ScryGlassMode modes[] = {SCRY_GLASS_MODE_VM_GUEST, SCRY_GLASS_MODE_HOST_LEASE};
    const ScryGlassAttachMode attaches[] = {SCRY_GLASS_ATTACH_BLACKBOX, SCRY_GLASS_ATTACH_GREYBOX};
    const ScryTimeSource times[] = {SCRY_TIME_VIRTUAL, SCRY_TIME_WALL};
    const uint32_t hzs[] = {60u, 120u};
    for (size_t m = 0; m < 2; m++) {
        for (size_t a = 0; a < 2; a++) {
            for (size_t t = 0; t < 2; t++) {
                for (size_t h = 0; h < 2; h++) {
                    for (uint32_t tcc = 0; tcc < 16; tcc++) {
                        for (uint32_t ev = 0; ev < (1u << EV_COUNT); ev++) {
                            ScryGlassFidelityInput in;
                            memset(&in, 0, sizeof(in));
                            in.mode = modes[m];
                            in.attach_mode = attaches[a];
                            in.time_source = times[t];
                            in.nominal_hz = hzs[h];
                            in.backing_scale = 2.0;
                            in.tcc.accessibility = tcc & 1u;
                            in.tcc.post_event = (tcc >> 1) & 1u;
                            in.tcc.screen_recording = (tcc >> 2) & 1u;
                            in.tcc.listen_event = (tcc >> 3) & 1u;
                            in.tcc.probed = true;
                            apply_evidence(&in, ev);
                            conform(&in);
                        }
                    }
                }
            }
        }
    }
    uint64_t exhaustive = g_ledgers;
    const int edge_times[] = {SCRY_TIME_VIRTUAL, SCRY_TIME_WALL, 7};
    const uint32_t edge_hz[] = {0u, 1u, 30u, 59u, 119u, 120u, 144u, 240u};
    const double edge_scales[] = {1.0, 2.0, 3.0, 0.0, -1.0, NAN, INFINITY};
    const uint32_t edge_ev[] = {0u, (1u << EV_COUNT) - 1u, (1u << EV_PROMOTION), (1u << EV_COMPOSITED) | (1u << EV_BACKDROP),
                                (1u << EV_PROBE) | (1u << EV_PROBE_CA) | (1u << EV_PROBE_SCHEDULE),
                                (1u << EV_PROBE_CA) | (1u << EV_PROBE_SCHEDULE), (1u << EV_HID)};
    for (size_t m = 0; m < 2; m++) {
        for (size_t a = 0; a < 3; a++) {
            for (size_t t = 0; t < sizeof(edge_times) / sizeof(edge_times[0]); t++) {
                for (size_t h = 0; h < sizeof(edge_hz) / sizeof(edge_hz[0]); h++) {
                    for (size_t s = 0; s < sizeof(edge_scales) / sizeof(edge_scales[0]); s++) {
                        for (uint32_t tcc = 0; tcc < 16; tcc++) {
                            for (size_t e = 0; e < sizeof(edge_ev) / sizeof(edge_ev[0]); e++) {
                                ScryGlassFidelityInput in;
                                memset(&in, 0, sizeof(in));
                                in.mode = modes[m];
                                in.attach_mode = a < 2 ? attaches[a] : (ScryGlassAttachMode)5;
                                in.time_source = (ScryTimeSource)edge_times[t];
                                in.nominal_hz = edge_hz[h];
                                in.backing_scale = edge_scales[s];
                                in.tcc.accessibility = tcc & 1u;
                                in.tcc.post_event = (tcc >> 1) & 1u;
                                in.tcc.screen_recording = (tcc >> 2) & 1u;
                                in.tcc.listen_event = (tcc >> 3) & 1u;
                                apply_evidence(&in, edge_ev[e]);
                                conform(&in);
                            }
                        }
                    }
                }
            }
        }
    }
    ScryFidelityLedger null_ledger = scry_glass_compute_fidelity(NULL);
    g_ledgers++;
    if (!scry_fidelity_is_consistent(&null_ledger) || null_ledger.verified_mask != 0) {
        g_failures++;
        fprintf(stderr, "FAIL NULL input ledger: consistent=%d verified=0x%03x\n", scry_fidelity_is_consistent(&null_ledger), null_ledger.verified_mask);
    }
    if (g_verbose) {
        printf("ok   exhaustive matrix   %" PRIu64 " ledgers (2 modes x 2 attach x 2 time x 2 hz x 16 tcc x %u evidence)\n", exhaustive, 1u << EV_COUNT);
        printf("ok   edge matrix         %" PRIu64 " ledgers (invalid time/hz/scale/attach)\n", g_ledgers - exhaustive - 1);
    }
    if (g_reported > 20) fprintf(stderr, "... %" PRIu64 " further failures suppressed\n", g_reported - 20);
    printf("fidelity conformance: %" PRIu64 " ledgers, %" PRIu64 " failures\n", g_ledgers, g_failures);
    return g_failures == 0 ? 0 : 1;
}
