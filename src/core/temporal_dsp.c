#include "scry/core_temporal.h"

#include <Accelerate/Accelerate.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

ScryFlashConfig scry_flash_default_config(void) {
    return (ScryFlashConfig){.tile_size = 16, .threshold_luma = 0.15};
}

ScryKinematicsConfig scry_kinematics_default_config(double nominal_hz) {
    return (ScryKinematicsConfig){
        .nominal_hz = nominal_hz,
        .drop_period_multiplier = 1.5,
        .max_jerk_px_per_s3 = 2000000,
        .teleport_px = 64,
        .detect_sign_reversal = true
    };
}

ScryEnergyConfig scry_energy_default_config(void) {
    return (ScryEnergyConfig){
        .pixel_diff_threshold = 2.0 / 255,
        .quiescence_energy_threshold = 0.0001,
        .quiescence_min_frames = 3,
        .churn_energy_threshold = 0.01,
        .churn_min_frames = 4
    };
}

static bool valid_frame(const ScryFrameView *f) {
    return f && f->rgba && f->width && f->height && f->stride_bytes >= 4ull * f->width &&
           isfinite(f->backing_scale) && f->backing_scale > 0;
}

static bool matches(const ScryFrameView *f, const ScryFrameView *reference) {
    return valid_frame(f) && f->width == reference->width && f->height == reference->height;
}

static bool unit_interval(double value) {
    return value >= 0 && value <= 1;
}

static void luma_row(const ScryFrameView *frame, size_t y, float *luma, float *scratch) {
    const uint8_t *rgba = frame->rgba + y * frame->stride_bytes;
    size_t width = frame->width;
    const float r = 0.2126f / 255, g = 0.7152f / 255, b = 0.0722f / 255;
    vDSP_vfltu8(rgba, 4, luma, 1, width);
    vDSP_vsmul(luma, 1, &r, luma, 1, width);
    vDSP_vfltu8(rgba + 1, 4, scratch, 1, width);
    vDSP_vsma(scratch, 1, &g, luma, 1, luma, 1, width);
    vDSP_vfltu8(rgba + 2, 4, scratch, 1, width);
    vDSP_vsma(scratch, 1, &b, luma, 1, luma, 1, width);
}

static void abs_diff(const float *a, float *b, size_t length) {
    vDSP_vsub(a, 1, b, 1, b, 1, length);
    vDSP_vabs(b, 1, b, 1, length);
}

bool scry_temporal_detect_flash(
    const ScryFrameView *prev, const ScryFrameView *curr, const ScryFrameView *next,
    const ScryFlashConfig *cfg, ScryFlashResult *out, ScryFinding *finding
) {
    if (!out || !valid_frame(curr) || !matches(prev, curr) || !matches(next, curr) ||
        !cfg || !cfg->tile_size || !unit_interval(cfg->threshold_luma)) {
        return false;
    }
    *out = (ScryFlashResult){0};
    if (finding) *finding = (ScryFinding){0};

    size_t w = curr->width, h = curr->height, tile = cfg->tile_size;
    size_t columns = (w + tile - 1) / tile, rows = (h + tile - 1) / tile;
    if (columns * rows > UINT32_MAX) return false;
    float *work = malloc(5 * w * sizeof(float));
    double *sums = calloc(5 * columns, sizeof(double));
    if (!work || !sums) {
        free(work);
        free(sums);
        return false;
    }
    float *a = work, *b = a + w, *c = b + w, *e = c + w, *scratch = e + w;
    double corroborated_max = 0;
    ScryRect corroborated_region = {0};
    uint32_t corroborated_x = 0, corroborated_y = 0;
    for (size_t y = 0; y < h; y += tile) {
        size_t height = h - y < tile ? h - y : tile;
        for (size_t j = y; j < y + height; ++j) {
            luma_row(prev, j, a, scratch);
            luma_row(curr, j, b, scratch);
            luma_row(next, j, c, scratch);
            vDSP_vsub(a, 1, c, 1, e, 1, w);
            vDSP_vsub(a, 1, b, 1, a, 1, w);
            vDSP_vsub(c, 1, b, 1, c, 1, w);
            vDSP_vabs(e, 1, e, 1, w);
            for (size_t i = 0; i < columns; ++i) {
                size_t x = i * tile;
                size_t width = w - x < tile ? w - x : tile;
                float rise, fall, rise_abs, fall_abs, recurrence;
                vDSP_meanv(a + x, 1, &rise, width);
                vDSP_meanv(c + x, 1, &fall, width);
                vDSP_vabs(a + x, 1, scratch, 1, width);
                vDSP_meanv(scratch, 1, &rise_abs, width);
                vDSP_vabs(c + x, 1, scratch, 1, width);
                vDSP_meanv(scratch, 1, &fall_abs, width);
                vDSP_meanv(e + x, 1, &recurrence, width);
                double *t = sums + 5 * i;
                t[0] += rise_abs;
                t[1] += fall_abs;
                t[2] += rise;
                t[3] += fall;
                t[4] += recurrence;
            }
        }
        for (size_t i = 0; i < columns; ++i) {
            size_t x = i * tile;
            double *t = sums + 5 * i;
            double impulse = fmin(t[0], t[1]) / height;
            double rise = t[2] / height, fall = t[3] / height, recurrence = t[4] / height;
            for (size_t k = 0; k < 5; ++k) t[k] = 0;
            double directional = rise * fall > 0 ? fmin(fabs(rise), fabs(fall)) : 0;
            bool corroborated = impulse > 0 &&
                (directional >= cfg->threshold_luma || recurrence <= 0.5 * impulse);
            ScryRect region = {x, y, w - x < tile ? w - x : tile, height};
            out->mean_impulse += impulse;
            if (corroborated && impulse >= cfg->threshold_luma) ++out->affected_tiles;
            if (impulse > out->max_impulse) {
                out->max_impulse = impulse;
                out->worst_tile_x = (uint32_t)i;
                out->worst_tile_y = (uint32_t)(y / tile);
                out->worst_region_px = region;
            }
            if (corroborated && impulse >= cfg->threshold_luma && impulse > corroborated_max) {
                corroborated_max = impulse;
                corroborated_x = (uint32_t)i;
                corroborated_y = (uint32_t)(y / tile);
                corroborated_region = region;
            }
        }
    }
    free(sums);
    free(work);
    out->mean_impulse /= columns * rows;
    out->detected = out->affected_tiles > 0;
    if (out->detected) {
        out->worst_tile_x = corroborated_x;
        out->worst_tile_y = corroborated_y;
        out->worst_region_px = corroborated_region;
    }
    if (finding && out->detected) {
        ScryRect r = out->worst_region_px;
        double s = curr->backing_scale;
        finding->code = SCRY_DEFECT_TRANSIENT_FLASH;
        finding->severity = SCRY_SEVERITY_FAIL;
        finding->region_pt = (ScryRect){r.x / s, r.y / s, r.w / s, r.h / s};
        finding->measured_value = corroborated_max;
        finding->threshold_value = cfg->threshold_luma;
        snprintf(finding->summary, sizeof(finding->summary),
                 "Transient flash in %u tiles, peak luma impulse %.4f",
                 out->affected_tiles, corroborated_max);
    }
    return true;
}

static unsigned fft_log2(size_t length) {
    unsigned bits = 2;
    while (((size_t)1 << bits) < length) ++bits;
    return bits;
}

static bool window_plane(const ScryFrameView *frame, float *plane, size_t stride,
                         const float *wx, const float *wy, float *scratch) {
    double sum = 0;
    float low = INFINITY, high = -INFINITY;
    for (size_t y = 0; y < frame->height; ++y) {
        float *row = plane + stride * y;
        float mean, lo, hi;
        luma_row(frame, y, row, scratch);
        vDSP_meanv(row, 1, &mean, frame->width);
        vDSP_minv(row, 1, &lo, frame->width);
        vDSP_maxv(row, 1, &hi, frame->width);
        low = fminf(low, lo);
        high = fmaxf(high, hi);
        sum += mean;
    }
    if (high - low < 1e-6f) return false;
    float offset = (float)(-sum / frame->height);
    for (size_t y = 0; y < frame->height; ++y) {
        float *row = plane + stride * y;
        vDSP_vsadd(row, 1, &offset, row, 1, frame->width);
        vDSP_vmul(row, 1, wx, 1, row, 1, frame->width);
        vDSP_vsmul(row, 1, wy + y, row, 1, frame->width);
    }
    return true;
}

static double peak_shift(size_t index, size_t period, const double profile[3]) {
    double curvature = 2 * profile[1] - profile[0] - profile[2];
    double offset = curvature > 0 ? 0.5 * (profile[2] - profile[0]) / curvature : 0;
    return -remainder(index + fmax(-0.5, fmin(0.5, offset)), period);
}

bool scry_temporal_phase_correlate(
    const ScryFrameView *a, const ScryFrameView *b, ScryPhaseCorrResult *out
) {
    if (!out || !valid_frame(a) || !matches(b, a)) return false;
    *out = (ScryPhaseCorrResult){0};
    if (a->width < 2 || a->height < 2) return true;
    unsigned lx = fft_log2(a->width), ly = fft_log2(a->height);
    if (lx + ly >= 32) return false;
    size_t w = (size_t)1 << lx, h = (size_t)1 << ly, n = w * h;
    float *work = calloc(4 * n + 2 * w + h, sizeof(float));
    if (!work) return false;
    DSPSplitComplex fa = {work, work + n}, fb = {work + 2 * n, work + 3 * n};
    float *wx = work + 4 * n, *wy = wx + w, *scratch = wy + h;
    vDSP_hann_window(wx, a->width, vDSP_HANN_DENORM);
    vDSP_hann_window(wy, a->height, vDSP_HANN_DENORM);
    if (!window_plane(a, fa.realp, w, wx, wy, scratch) ||
        !window_plane(b, fb.realp, w, wx, wy, scratch)) {
        free(work);
        return true;
    }

    FFTSetup setup = vDSP_create_fftsetup(lx > ly ? lx : ly, kFFTRadix2);
    if (!setup) {
        free(work);
        return false;
    }
    vDSP_fft2d_zip(setup, &fa, 1, w, lx, ly, FFT_FORWARD);
    vDSP_fft2d_zip(setup, &fb, 1, w, lx, ly, FFT_FORWARD);
    vDSP_zvmul(&fb, 1, &fa, 1, &fa, 1, n, -1);
    float *mag = fb.realp;
    const float eps = 1e-10f;
    vDSP_zvabs(&fa, 1, mag, 1, n);
    vDSP_vsadd(mag, 1, &eps, mag, 1, n);
    vDSP_vdiv(mag, 1, fa.realp, 1, fa.realp, 1, n);
    vDSP_vdiv(mag, 1, fa.imagp, 1, fa.imagp, 1, n);
    vDSP_fft2d_zip(setup, &fa, 1, w, lx, ly, FFT_INVERSE);
    vDSP_destroy_fftsetup(setup);

    const float *corr = fa.realp;
    float peak, rms;
    vDSP_Length index;
    vDSP_maxvi(corr, 1, &peak, &index, n);
    vDSP_rmsqv(corr, 1, &rms, n);
    if (rms > 0 && peak > 0) {
        size_t x = index % w, y = index / w;
        double horizontal[3] = {0}, vertical[3] = {0};
        for (size_t j = 0; j < 3; ++j) {
            size_t row = ((y + h + j - 1) % h) * w;
            for (size_t i = 0; i < 3; ++i) {
                double value = corr[row + (x + w + i - 1) % w];
                horizontal[i] += j == 1 ? 2 * value : value;
                vertical[j] += i == 1 ? 2 * value : value;
            }
        }
        out->dx_px = peak_shift(x, w, horizontal);
        out->dy_px = peak_shift(y, h, vertical);
        out->peak_confidence = peak / rms;
        out->valid = true;
    }
    free(work);
    return true;
}

static bool positive(double x) {
    return isfinite(x) && x > 0;
}

static void record_motion(ScryFinding *findings, size_t capacity, size_t *written,
                          size_t index, ScryDefectCode code, const char *reason,
                          double measured, double limit) {
    if (*written == capacity) return;
    ScryFinding *f = &findings[(*written)++];
    *f = (ScryFinding){.code = code, .severity = SCRY_SEVERITY_FAIL,
                       .measured_value = measured, .threshold_value = limit};
    snprintf(f->summary, sizeof(f->summary), "Frame %zu: %s (%.6g, limit %.6g)",
             index, reason, measured, limit);
}

bool scry_temporal_analyze_kinematics(
    const ScryTrajectorySample *samples, size_t count, const ScryKinematicsConfig *cfg,
    ScryKinematicsResult *out, ScryFinding *findings, size_t capacity, size_t *finding_count
) {
    if (!samples || count < 2 || !out || !cfg || !positive(cfg->nominal_hz) ||
        !positive(cfg->drop_period_multiplier) || !positive(cfg->max_jerk_px_per_s3) ||
        !positive(cfg->teleport_px) || (capacity && !findings)) return false;
    for (size_t i = 0; i < count; ++i) {
        if (!isfinite(samples[i].x) || !isfinite(samples[i].y) ||
            (i && samples[i].display_time_ns <= samples[i - 1].display_time_ns)) return false;
    }

    *out = (ScryKinematicsResult){.first_jank_index = SIZE_MAX, .first_drop_index = SIZE_MAX};
    size_t written = 0;
    double drop_ns = cfg->drop_period_multiplier * 1e9 / cfg->nominal_hz;
    double vx = 0, vy = 0, ax = 0, ay = 0;
    for (size_t i = 1; i < count; ++i) {
        const ScryTrajectorySample *s = &samples[i];
        uint64_t dt = s->display_time_ns - samples[i - 1].display_time_ns;
        out->worst_frame_interval_ms = fmax(out->worst_frame_interval_ms, dt * 1e-6);
        if (dt > drop_ns) {
            if (!out->has_dropped_vsync) out->first_drop_index = i;
            out->has_dropped_vsync = true;
            ++out->dropped_vsync_count;
            record_motion(findings, capacity, &written, i, SCRY_DEFECT_DROPPED_VSYNC,
                          "dropped vsync, interval ms", dt * 1e-6, drop_ns * 1e-6);
        }

        double dx = s->x - samples[i - 1].x, dy = s->y - samples[i - 1].y;
        double distance = hypot(dx, dy), scale = 1e9 / dt;
        double ux = dx * scale, uy = dy * scale;
        double speed = hypot(ux, uy), dot = vx * ux + vy * uy;
        bool reversal = cfg->detect_sign_reversal && dot < 0 && speed > 1e-6 && hypot(vx, vy) > 1e-6;
        out->max_velocity = fmax(out->max_velocity, speed);
        double jerk = 0;
        if (i >= 2) {
            double rate = 2e9 / (s->display_time_ns - samples[i - 2].display_time_ns);
            double bx = (ux - vx) * rate, by = (uy - vy) * rate;
            out->max_acceleration = fmax(out->max_acceleration, hypot(bx, by));
            if (i >= 3) {
                jerk = hypot(bx - ax, by - ay) * 3e9 /
                       (s->display_time_ns - samples[i - 3].display_time_ns);
                out->max_jerk = fmax(out->max_jerk, jerk);
            }
            ax = bx;
            ay = by;
        }
        vx = ux;
        vy = uy;

        bool teleport = distance >= cfg->teleport_px;
        out->teleport_count += teleport;
        out->sign_reversal_count += reversal;
        if (teleport || reversal || jerk >= cfg->max_jerk_px_per_s3) {
            if (!out->has_jank) out->first_jank_index = i;
            out->has_jank = true;
            record_motion(findings, capacity, &written, i, SCRY_DEFECT_ANIMATION_JANK,
                          teleport ? "teleport px" : reversal ? "velocity reversal, dot product" : "jerk px/s^3",
                          teleport ? distance : reversal ? dot : jerk,
                          teleport ? cfg->teleport_px : reversal ? 0 : cfg->max_jerk_px_per_s3);
        }
    }
    if (finding_count) *finding_count = written;
    return true;
}

static uint64_t frame_time(const ScryFrameView *frame) {
    return frame->display_time_ns ? frame->display_time_ns : frame->capture_ns;
}

static double change_energy(const ScryFrameView *a, const ScryFrameView *b, double threshold,
                            float *work) {
    size_t changed = 0, channels = 4ull * a->width;
    float *diff = work + channels;
    for (size_t y = 0; y < a->height; ++y) {
        vDSP_vfltu8(a->rgba + y * a->stride_bytes, 1, work, 1, channels);
        vDSP_vfltu8(b->rgba + y * b->stride_bytes, 1, diff, 1, channels);
        abs_diff(work, diff, channels);
        for (size_t i = 0; i < channels; i += 4) {
            changed += diff[i] > threshold || diff[i + 1] > threshold ||
                       diff[i + 2] > threshold || diff[i + 3] > threshold;
        }
    }
    return (double)changed / ((size_t)a->width * a->height);
}

bool scry_temporal_analyze_energy(
    const ScryFrameView *frames, size_t count, uint64_t trigger_ns, bool idle,
    const ScryEnergyConfig *cfg, double *energies, size_t max_energies, ScryRleRun *runs,
    size_t max_runs, ScryEnergySummary *out, ScryFinding *finding
) {
    if (!count || count > UINT32_MAX || !frames || !out || !cfg ||
        !unit_interval(cfg->pixel_diff_threshold) || !unit_interval(cfg->quiescence_energy_threshold) ||
        !unit_interval(cfg->churn_energy_threshold) || !cfg->quiescence_min_frames ||
        !cfg->churn_min_frames || (energies ? max_energies < count : max_energies != 0) ||
        (!runs && max_runs)) return false;
    for (size_t i = 0; i < count; ++i) {
        if (!matches(&frames[i], frames) ||
            (i && frame_time(&frames[i]) < frame_time(&frames[i - 1]))) return false;
    }
    float *work = malloc(8ull * frames->width * sizeof(float));
    if (!work) return false;
    *out = (ScryEnergySummary){.first_change_index = SIZE_MAX, .quiescent_since_index = SIZE_MAX};
    if (finding) *finding = (ScryFinding){0};
    size_t quiet = 0;
    for (size_t i = 0; i < count; ++i) {
        uint64_t time = frame_time(&frames[i]);
        double e = i ? change_energy(&frames[i - 1], &frames[i], 255 * cfg->pixel_diff_threshold, work) : 0;
        if (energies) energies[i] = e;
        out->peak_energy = fmax(out->peak_energy, e);
        out->mean_energy += e;
        if (i == 0 || e > 0) {
            if (runs && out->rle_run_count == max_runs) {
                free(work);
                return false;
            }
            if (runs) runs[out->rle_run_count] = (ScryRleRun){i, 1, time, time};
            ++out->rle_run_count;
        } else if (runs) {
            ScryRleRun *run = &runs[out->rle_run_count - 1];
            ++run->repeat_count;
            run->end_ns = time;
        }
        if (!i) continue;
        if (e > 0 && !out->has_first_pixel && time >= trigger_ns) {
            out->has_first_pixel = true;
            out->first_change_index = i;
            out->click_to_first_pixel_ns = time - trigger_ns;
        }
        quiet = e <= cfg->quiescence_energy_threshold ? quiet + 1 : 0;
        if (idle && e > cfg->churn_energy_threshold) ++out->churn_frame_count;
    }
    free(work);
    if (count > 1) out->mean_energy /= count - 1;
    out->is_quiescent = quiet >= cfg->quiescence_min_frames;
    if (out->is_quiescent) out->quiescent_since_index = count - quiet;
    out->has_uncommanded_churn = out->churn_frame_count >= cfg->churn_min_frames;
    if (out->has_uncommanded_churn && finding) {
        finding->code = SCRY_DEFECT_VIEW_CHURN;
        finding->severity = SCRY_SEVERITY_WARN;
        finding->measured_value = out->churn_frame_count;
        finding->threshold_value = cfg->churn_min_frames;
        snprintf(finding->summary, sizeof(finding->summary),
                 "%zu idle changes above %.4f energy", out->churn_frame_count,
                 cfg->churn_energy_threshold);
    }
    return true;
}

bool scry_temporal_separate_timelines(const ScryTimelineInterval *interval, ScryTimelineSeparation *out) {
    if (!out) return false;
    *out = (ScryTimelineSeparation){0};
    if (!interval || interval->app_end_ns < interval->app_start_ns ||
        (!interval->presentation_times_ns && interval->presentation_count)) return false;
    uint64_t start = interval->app_start_ns, end = interval->app_end_ns;
    ScryTimelineSeparation sep = {.app_transient_ns = end - start};
    const uint64_t *times = interval->presentation_times_ns;
    for (size_t i = 0; i < interval->presentation_count; ++i) {
        uint64_t t = times[i];
        if (i && t <= times[i - 1]) return false;
        if (t <= start) {
            sep.has_capture_before = true;
            sep.capture_before_ns = t;
        }
        if (t >= end && !sep.has_capture_after) {
            sep.has_capture_after = true;
            sep.capture_after_ns = t;
        }
        if (t >= start && t <= end) ++sep.frames_during_transient;
        if (i && t > start && times[i - 1] < end && t - times[i - 1] > sep.capture_gap_ns) {
            sep.capture_gap_ns = t - times[i - 1];
        }
    }
    sep.optical_proof_valid = sep.frames_during_transient > 0;
    sep.transient_hidden_in_gap = !sep.optical_proof_valid && sep.has_capture_before && sep.has_capture_after;
    const char *evidence = sep.optical_proof_valid ? "optical proof limited to captured frames" :
                           sep.transient_hidden_in_gap ? "hidden in capture gap, no optical proof" :
                           "missing enclosing captures, no optical proof";
    char gap[32] = "unobserved";
    if (sep.capture_gap_ns || sep.frames_during_transient > 0) {
        snprintf(gap, sizeof(gap), "%" PRIu64 " ns", sep.capture_gap_ns);
    }
    snprintf(sep.summary, sizeof(sep.summary),
             "App transient %" PRIu64 " ns, capture gap %s, %zu frames during transient: %s",
             sep.app_transient_ns, gap, sep.frames_during_transient, evidence);
    *out = sep;
    return true;
}
