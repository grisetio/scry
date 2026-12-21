#include "scry/core_temporal.h"
#include "test_harness.h"

static ScryFrameView view(uint8_t *pixels, uint32_t width, uint32_t height, uint32_t stride) {
    return (ScryFrameView){.rgba = pixels, .width = width, .height = height,
                           .stride_bytes = stride, .backing_scale = 2};
}

static void flash_tiles(ScryTestCtx *ctx) {
    enum { W = 19, H = 17, STRIDE = 4 * W + 5 };
    uint8_t dark[H * STRIDE] = {0}, light[H * STRIDE] = {0};
    ScryFrameView a = view(dark, W, H, STRIDE), b = view(light, W, H, STRIDE);
    ScryFlashConfig cfg = scry_flash_default_config();
    cfg.tile_size = 16;
    ScryFlashResult r;
    ScryFinding f;
    for (size_t x = 16; x < W; ++x) light[16 * STRIDE + 4 * x] = 255;
    SCRY_CHECK(ctx, scry_temporal_detect_flash(&a, &b, &a, &cfg, &r, &f));
    SCRY_CHECK(ctx, r.detected && r.affected_tiles == 1 && r.worst_tile_x == 1 && r.worst_tile_y == 1);
    SCRY_CHECK_NEAR(ctx, r.max_impulse, 0.2126, 1e-6);
    SCRY_CHECK_NEAR(ctx, r.mean_impulse, 0.2126 / 4, 1e-6);
    SCRY_CHECK(ctx, f.code == SCRY_DEFECT_TRANSIENT_FLASH && r.worst_region_px.w == 3);
    SCRY_CHECK(ctx, f.region_pt.x == 8 && f.region_pt.y == 8 && f.region_pt.w == 1.5 && f.region_pt.h == 0.5);
    memset(light, 255, sizeof(light));
    SCRY_CHECK(ctx, scry_temporal_detect_flash(&b, &a, &b, &cfg, &r, &f));
    SCRY_CHECK(ctx, r.affected_tiles == 4);
    SCRY_CHECK_NEAR(ctx, r.mean_impulse, 1, 1e-6);
    SCRY_CHECK(ctx, scry_temporal_detect_flash(&a, &b, &b, &cfg, &r, &f));
    SCRY_CHECK(ctx, !r.detected && r.max_impulse == 0 && f.code == SCRY_DEFECT_NONE);
    SCRY_CHECK(ctx, scry_temporal_detect_flash(&a, &a, &a, &cfg, &r, NULL));
    SCRY_CHECK(ctx, !r.detected && r.mean_impulse == 0);
    memset(light, 0, sizeof(light));
    uint8_t other[H * STRIDE] = {0};
    ScryFrameView c = view(other, W, H, STRIDE);
    for (size_t y = 0; y < 16; ++y) {
        memset(light + STRIDE * y, 255, 8 * 4);
        memset(other + STRIDE * y, 255, 16 * 4);
    }
    SCRY_CHECK(ctx, scry_temporal_detect_flash(&a, &b, &c, &cfg, &r, NULL));
    SCRY_CHECK_NEAR(ctx, r.max_impulse, 0.5, 1e-6);
    b.stride_bytes = W * 4 - 1;
    SCRY_CHECK(ctx, !scry_temporal_detect_flash(&a, &b, &a, &cfg, &r, NULL));
    b = a;
    b.backing_scale = NAN;
    SCRY_CHECK(ctx, !scry_temporal_detect_flash(&b, &a, &a, &cfg, &r, NULL));
}

static void fill_rgb(uint8_t *pixels, size_t count, uint8_t r, uint8_t g, uint8_t b) {
    for (size_t i = 0; i < count; ++i) {
        pixels[4 * i] = r;
        pixels[4 * i + 1] = g;
        pixels[4 * i + 2] = b;
        pixels[4 * i + 3] = 255;
    }
}

static void flash_requires_recurrence(ScryTestCtx *ctx) {
    enum { W = 32, H = 32, N = W * H };
    static uint8_t black[4 * N], gray[4 * N], white[4 * N], teal[4 * N];
    fill_rgb(black, N, 0, 0, 0);
    fill_rgb(gray, N, 128, 128, 128);
    fill_rgb(white, N, 255, 255, 255);
    fill_rgb(teal, N, 0, 128, 128);
    ScryFrameView k = view(black, W, H, 4 * W), g = view(gray, W, H, 4 * W);
    ScryFrameView w = view(white, W, H, 4 * W), t = view(teal, W, H, 4 * W);
    ScryFlashConfig cfg = scry_flash_default_config();
    ScryFlashResult r;
    ScryFinding f;
    SCRY_CHECK(ctx, scry_temporal_detect_flash(&k, &g, &w, &cfg, &r, &f));
    SCRY_CHECK(ctx, !r.detected && r.affected_tiles == 0 && f.code == SCRY_DEFECT_NONE);
    SCRY_CHECK(ctx, r.max_impulse > cfg.threshold_luma);
    SCRY_CHECK(ctx, scry_temporal_detect_flash(&w, &g, &k, &cfg, &r, &f));
    SCRY_CHECK(ctx, !r.detected && f.code == SCRY_DEFECT_NONE);
    SCRY_CHECK(ctx, scry_temporal_detect_flash(&t, &w, &t, &cfg, &r, &f));
    SCRY_CHECK(ctx, r.detected && r.affected_tiles == 4 && f.code == SCRY_DEFECT_TRANSIENT_FLASH);
    SCRY_CHECK(ctx, f.measured_value >= cfg.threshold_luma && f.region_pt.w == 8 && f.region_pt.h == 8);
    SCRY_CHECK(ctx, scry_temporal_detect_flash(&g, &w, &t, &cfg, &r, &f));
    SCRY_CHECK(ctx, r.detected && f.code == SCRY_DEFECT_TRANSIENT_FLASH);
}

static double texel(int x, int y) {
    uint32_t key = (uint32_t)x * 0x9e3779b9u + (uint32_t)y * 0x85ebca6bu;
    key = (key ^ (key >> 16)) * 0x7feb352du;
    return (key ^ (key >> 15)) & 255;
}

static void shifted_texture(uint8_t *pixels, const ScryFrameView *frame, double dx, double dy) {
    for (uint32_t y = 0; y < frame->height; ++y) {
        for (uint32_t x = 0; x < frame->width; ++x) {
            int u = (int)floor(x - dx), v = (int)floor(y - dy);
            double a = x - dx - u, b = y - dy - v;
            double top = texel(u, v) * (1 - a) + texel(u + 1, v) * a;
            double bottom = texel(u, v + 1) * (1 - a) + texel(u + 1, v + 1) * a;
            uint8_t *p = pixels + y * frame->stride_bytes + 4 * x;
            p[0] = p[1] = p[2] = (uint8_t)lround(top * (1 - b) + bottom * b);
            p[3] = 255;
        }
    }
}

static void phase_shifts(ScryTestCtx *ctx) {
    enum { W = 113, H = 59, STRIDE = 4 * W + 4 };
    uint8_t left[STRIDE * H], right[STRIDE * H];
    ScryFrameView a = view(left, W, H, STRIDE), b = view(right, W, H, STRIDE);
    shifted_texture(left, &a, 0, 0);
    const double shifts[][3] = {{0, 0, 0.001}, {1, 0, 0.01}, {-7, 4, 0.04}, {3.5, -2.25, 0.18}};
    ScryPhaseCorrResult r;
    for (size_t i = 0; i < sizeof(shifts) / sizeof(*shifts); ++i) {
        shifted_texture(right, &b, shifts[i][0], shifts[i][1]);
        SCRY_CHECK(ctx, scry_temporal_phase_correlate(&a, &b, &r));
        SCRY_CHECK(ctx, r.valid && r.peak_confidence > 10);
        SCRY_CHECK_NEAR(ctx, r.dx_px, shifts[i][0], shifts[i][2]);
        SCRY_CHECK_NEAR(ctx, r.dy_px, shifts[i][1], shifts[i][2]);
    }
    memset(right, 79, sizeof(right));
    SCRY_CHECK(ctx, scry_temporal_phase_correlate(&a, &b, &r));
    SCRY_CHECK(ctx, !r.valid && r.dx_px == 0 && r.dy_px == 0 && r.peak_confidence == 0);
    SCRY_CHECK(ctx, scry_temporal_phase_correlate(&b, &b, &r) && !r.valid);
    b.width--;
    SCRY_CHECK(ctx, !scry_temporal_phase_correlate(&a, &b, &r));
}

static void motion_smooth(ScryTestCtx *ctx) {
    ScryKinematicsConfig cfg = scry_kinematics_default_config(120);
    ScryTrajectorySample s[121];
    ScryKinematicsResult r;
    ScryFinding f[2];
    size_t n;
    for (int ease = 0; ease <= 1; ++ease) {
        for (size_t i = 0; i <= 120; ++i) {
            uint64_t ns = i * 1000000000ull / 120;
            double t = ns * 1e-9;
            double q = ease ? t * t * (3 - 2 * t) : t;
            s[i] = (ScryTrajectorySample){ns, q * 300, q * -400};
        }
        SCRY_CHECK(ctx, scry_temporal_analyze_kinematics(s, 121, &cfg, &r, f, 2, &n));
        SCRY_CHECK(ctx, n == 0 && !r.has_jank && !r.has_dropped_vsync);
        SCRY_CHECK_NEAR(ctx, r.max_velocity, ease ? 750 : 500, 0.1);
        SCRY_CHECK_NEAR(ctx, r.max_acceleration, ease ? 2950 : 0, 0.001);
        SCRY_CHECK_NEAR(ctx, r.max_jerk, ease ? 6000 : 0, 0.01);
    }
}

static void motion_anomalies(ScryTestCtx *ctx) {
    ScryKinematicsConfig cfg = scry_kinematics_default_config(100);
    ScryTrajectorySample s[] = {{0, 1, 0}, {10000000, 2, 0}, {25000000, 1, 0}, {45000000, 1, 64}};
    ScryKinematicsResult r;
    ScryFinding f[4];
    size_t n;
    SCRY_CHECK(ctx, scry_temporal_analyze_kinematics(s, 4, &cfg, &r, f, 4, &n));
    SCRY_CHECK(ctx, r.has_jank && r.first_jank_index == 2 && r.sign_reversal_count == 1);
    SCRY_CHECK(ctx, r.teleport_count == 1 && r.worst_frame_interval_ms == 20);
    SCRY_CHECK(ctx, r.has_dropped_vsync && r.first_drop_index == 3 && r.dropped_vsync_count == 1);
    SCRY_CHECK(ctx, n == 3 && f[0].code == SCRY_DEFECT_ANIMATION_JANK &&
                    f[1].code == SCRY_DEFECT_DROPPED_VSYNC && f[2].code == SCRY_DEFECT_ANIMATION_JANK);
    cfg.detect_sign_reversal = false;
    SCRY_CHECK(ctx, scry_temporal_analyze_kinematics(s, 3, &cfg, &r, NULL, 0, &n));
    SCRY_CHECK(ctx, n == 0 && !r.has_jank && !r.has_dropped_vsync);
    ScryTrajectorySample jump[] = {{0, 0, 0}, {10000000, 1, 0}, {20000000, 2, 0}, {30000000, 6, 0}};
    SCRY_CHECK(ctx, scry_temporal_analyze_kinematics(jump, 4, &cfg, &r, f, 4, &n));
    SCRY_CHECK_NEAR(ctx, r.max_jerk, 3000000, 1e-6);
    SCRY_CHECK(ctx, n == 1 && r.first_jank_index == 3 && f[0].code == SCRY_DEFECT_ANIMATION_JANK);
    s[2].display_time_ns = s[1].display_time_ns;
    SCRY_CHECK(ctx, !scry_temporal_analyze_kinematics(s, 4, &cfg, &r, f, 4, &n));
    s[2].display_time_ns--;
    SCRY_CHECK(ctx, !scry_temporal_analyze_kinematics(s, 4, &cfg, &r, f, 4, &n));
}

static void energy_rle(ScryTestCtx *ctx) {
    uint8_t pixels[3][12] = {{0}, {255}, {253}};
    ScryFrameView frames[20];
    for (size_t i = 0; i < 20; ++i) {
        frames[i] = view(pixels[i < 2 ? 0 : 1 + i % 2], 2, 1, 12);
        frames[i].capture_ns = 100 + i * 10;
        frames[i].display_time_ns = 105 + i * 10;
    }
    ScryEnergyConfig cfg = scry_energy_default_config();
    ScryEnergySummary r;
    ScryRleRun runs[2];
    double energy[20];
    ScryFinding f;
    SCRY_CHECK(ctx, scry_temporal_analyze_energy(frames, 20, 111, true, &cfg, energy, 20, runs, 2, &r, &f));
    SCRY_CHECK(ctx, r.rle_run_count == 2 && runs[0].repeat_count == 2 && runs[1].repeat_count == 18);
    SCRY_CHECK(ctx, runs[1].start_frame_index == 2 && runs[1].start_ns == 125 && runs[1].end_ns == 295);
    SCRY_CHECK(ctx, energy[0] == 0 && energy[2] == 0.5 && energy[3] == 0 && r.peak_energy == 0.5);
    SCRY_CHECK_NEAR(ctx, r.mean_energy, 0.5 / 19, 1e-10);
    SCRY_CHECK(ctx, r.is_quiescent && r.quiescent_since_index == 3 && !r.has_uncommanded_churn);
    SCRY_CHECK(ctx, r.has_first_pixel && r.first_change_index == 2 && r.click_to_first_pixel_ns == 14);
    SCRY_CHECK(ctx, f.code == SCRY_DEFECT_NONE);
    frames[2].display_time_ns = 0;
    SCRY_CHECK(ctx, scry_temporal_analyze_energy(frames, 5, 111, false, &cfg, NULL, 0, NULL, 0, &r, NULL));
    SCRY_CHECK(ctx, r.click_to_first_pixel_ns == 9 && !r.is_quiescent);
    SCRY_CHECK(ctx, scry_temporal_analyze_energy(frames, 6, 129, false, &cfg, NULL, 0, NULL, 0, &r, NULL));
    SCRY_CHECK(ctx, !r.has_first_pixel && r.is_quiescent);
    SCRY_CHECK(ctx, !scry_temporal_analyze_energy(frames, 6, 0, false, &cfg, NULL, 0, runs, 1, &r, NULL));
    SCRY_CHECK(ctx, !scry_temporal_analyze_energy(frames, 6, 0, false, &cfg, energy, 5, NULL, 0, &r, NULL));
}

static void idle_churn(ScryTestCtx *ctx) {
    uint8_t dark[4] = {0}, light[4] = {0, 255, 0, 0};
    ScryFrameView frames[5];
    ScryEnergyConfig cfg = scry_energy_default_config();
    ScryEnergySummary r;
    ScryFinding f;
    for (size_t i = 0; i < 5; ++i) {
        frames[i] = view(i % 2 ? dark : light, 1, 1, 4);
        frames[i].capture_ns = i + 1;
    }
    SCRY_CHECK(ctx, scry_temporal_analyze_energy(frames, 5, 0, true, &cfg, NULL, 0, NULL, 0, &r, &f));
    SCRY_CHECK(ctx, r.has_uncommanded_churn && r.churn_frame_count == 4 && f.code == SCRY_DEFECT_VIEW_CHURN);
    SCRY_CHECK(ctx, !r.is_quiescent && r.rle_run_count == 5 && r.mean_energy == 1);
    SCRY_CHECK(ctx, scry_temporal_analyze_energy(frames, 5, 0, false, &cfg, NULL, 0, NULL, 0, &r, &f));
    SCRY_CHECK(ctx, !r.has_uncommanded_churn && f.code == SCRY_DEFECT_NONE);
    for (size_t i = 0; i < 5; ++i) frames[i].rgba = light;
    SCRY_CHECK(ctx, scry_temporal_analyze_energy(frames, 5, 0, true, &cfg, NULL, 0, NULL, 0, &r, &f));
    SCRY_CHECK(ctx, !r.has_uncommanded_churn && !r.has_first_pixel && r.is_quiescent && r.rle_run_count == 1);
    cfg.quiescence_energy_threshold = 0.0;
    SCRY_CHECK(ctx, scry_temporal_analyze_energy(frames, 5, 0, true, &cfg, NULL, 0, NULL, 0, &r, &f));
    SCRY_CHECK(ctx, r.is_quiescent && r.peak_energy == 0.0);
}

static void presentation_gaps(ScryTestCtx *ctx) {
    uint64_t times[] = {2, 10, 70, 77, 100};
    ScryTimelineInterval interval = {20, 60, times, 5};
    ScryTimelineSeparation s;
    SCRY_CHECK(ctx, scry_temporal_separate_timelines(&interval, &s));
    SCRY_CHECK(ctx, !s.optical_proof_valid && s.transient_hidden_in_gap && !s.frames_during_transient);
    SCRY_CHECK(ctx, s.capture_before_ns == 10 && s.capture_after_ns == 70);
    SCRY_CHECK(ctx, s.app_transient_ns == 40 && s.capture_gap_ns == 60 && strstr(s.summary, "no optical proof"));
    interval.app_start_ns = 70;
    interval.app_end_ns = 77;
    SCRY_CHECK(ctx, scry_temporal_separate_timelines(&interval, &s));
    SCRY_CHECK(ctx, s.optical_proof_valid && !s.transient_hidden_in_gap && s.frames_during_transient == 2);
    SCRY_CHECK(ctx, s.capture_before_ns == 70 && s.capture_after_ns == 77 && s.capture_gap_ns == 7);
    interval.app_start_ns = 71;
    interval.app_end_ns = 82;
    SCRY_CHECK(ctx, scry_temporal_separate_timelines(&interval, &s));
    SCRY_CHECK(ctx, s.frames_during_transient == 1 && s.capture_gap_ns == 23);
    interval.presentation_count = 2;
    SCRY_CHECK(ctx, scry_temporal_separate_timelines(&interval, &s));
    SCRY_CHECK(ctx, !s.has_capture_after && !s.transient_hidden_in_gap && !s.optical_proof_valid);
    interval.presentation_count = 0;
    interval.presentation_times_ns = NULL;
    SCRY_CHECK(ctx, scry_temporal_separate_timelines(&interval, &s));
    SCRY_CHECK(ctx, !s.has_capture_before && !s.has_capture_after && !s.optical_proof_valid);
    SCRY_CHECK(ctx, strstr(s.summary, "unobserved") && strstr(s.summary, "no optical proof"));
    interval = (ScryTimelineInterval){10, 10, times, 5};
    SCRY_CHECK(ctx, scry_temporal_separate_timelines(&interval, &s));
    SCRY_CHECK(ctx, s.optical_proof_valid && s.frames_during_transient == 1 && s.app_transient_ns == 0);
    SCRY_CHECK(ctx, s.capture_gap_ns == 0 && strstr(s.summary, "capture gap 0 ns") != NULL);
    interval = (ScryTimelineInterval){2, 1, times, 5};
    SCRY_CHECK(ctx, !scry_temporal_separate_timelines(&interval, &s));
    SCRY_CHECK(ctx, !s.optical_proof_valid);
    interval.app_end_ns = 80;
    times[2] = 4;
    SCRY_CHECK(ctx, !scry_temporal_separate_timelines(&interval, &s));
}

void scry_run_temporal_dsp_tests(ScryTestCtx *ctx) {
    SCRY_RUN_TEST(ctx, flash_tiles);
    SCRY_RUN_TEST(ctx, flash_requires_recurrence);
    SCRY_RUN_TEST(ctx, phase_shifts);
    SCRY_RUN_TEST(ctx, motion_smooth);
    SCRY_RUN_TEST(ctx, motion_anomalies);
    SCRY_RUN_TEST(ctx, energy_rle);
    SCRY_RUN_TEST(ctx, idle_churn);
    SCRY_RUN_TEST(ctx, presentation_gaps);
}
