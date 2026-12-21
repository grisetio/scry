#ifndef SCRY_CORE_TEMPORAL_H
#define SCRY_CORE_TEMPORAL_H

#include "scry/contracts.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t tile_size;
    double threshold_luma;
} ScryFlashConfig;

typedef struct {
    bool detected;
    double max_impulse;
    double mean_impulse;
    uint32_t worst_tile_x;
    uint32_t worst_tile_y;
    uint32_t affected_tiles;
    ScryRect worst_region_px;
} ScryFlashResult;

typedef struct {
    double dx_px;
    double dy_px;
    double peak_confidence;
    bool valid;
} ScryPhaseCorrResult;

typedef struct {
    uint64_t display_time_ns;
    double x;
    double y;
} ScryTrajectorySample;

typedef struct {
    double nominal_hz;
    double drop_period_multiplier;
    double max_jerk_px_per_s3;
    double teleport_px;
    bool detect_sign_reversal;
} ScryKinematicsConfig;

typedef struct {
    double max_velocity;
    double max_acceleration;
    double max_jerk;
    size_t dropped_vsync_count;
    size_t sign_reversal_count;
    size_t teleport_count;
    size_t first_drop_index;
    size_t first_jank_index;
    double worst_frame_interval_ms;
    bool has_jank;
    bool has_dropped_vsync;
} ScryKinematicsResult;

typedef struct {
    double pixel_diff_threshold;
    double quiescence_energy_threshold;
    uint32_t quiescence_min_frames;
    double churn_energy_threshold;
    uint32_t churn_min_frames;
} ScryEnergyConfig;

typedef struct {
    size_t start_frame_index;
    uint32_t repeat_count;
    uint64_t start_ns;
    uint64_t end_ns;
} ScryRleRun;

typedef struct {
    double peak_energy;
    double mean_energy;
    size_t first_change_index;
    uint64_t click_to_first_pixel_ns;
    bool has_first_pixel;
    bool is_quiescent;
    size_t quiescent_since_index;
    bool has_uncommanded_churn;
    size_t churn_frame_count;
    size_t rle_run_count;
} ScryEnergySummary;

typedef struct {
    uint64_t app_start_ns;
    uint64_t app_end_ns;
    const uint64_t *presentation_times_ns;
    size_t presentation_count;
} ScryTimelineInterval;

typedef struct {
    uint64_t app_transient_ns;
    uint64_t capture_before_ns;
    uint64_t capture_after_ns;
    uint64_t capture_gap_ns;
    size_t frames_during_transient;
    bool has_capture_before;
    bool has_capture_after;
    bool optical_proof_valid;
    bool transient_hidden_in_gap;
    char summary[SCRY_MAX_TEXT];
} ScryTimelineSeparation;

ScryFlashConfig scry_flash_default_config(void);
ScryKinematicsConfig scry_kinematics_default_config(double nominal_hz);
ScryEnergyConfig scry_energy_default_config(void);

bool scry_temporal_detect_flash(
    const ScryFrameView *prev_frame,
    const ScryFrameView *curr_frame,
    const ScryFrameView *next_frame,
    const ScryFlashConfig *cfg,
    ScryFlashResult *out_result,
    ScryFinding *out_finding
);

bool scry_temporal_phase_correlate(
    const ScryFrameView *frame_a,
    const ScryFrameView *frame_b,
    ScryPhaseCorrResult *out_result
);

bool scry_temporal_analyze_kinematics(
    const ScryTrajectorySample *samples,
    size_t count,
    const ScryKinematicsConfig *cfg,
    ScryKinematicsResult *out_result,
    ScryFinding *out_findings,
    size_t max_findings,
    size_t *out_finding_count
);

bool scry_temporal_analyze_energy(
    const ScryFrameView *frames,
    size_t frame_count,
    uint64_t action_trigger_ns,
    bool action_is_idle,
    const ScryEnergyConfig *cfg,
    double *out_energies,
    size_t max_energies,
    ScryRleRun *out_runs,
    size_t max_runs,
    ScryEnergySummary *out_summary,
    ScryFinding *out_churn_finding
);

bool scry_temporal_separate_timelines(
    const ScryTimelineInterval *interval,
    ScryTimelineSeparation *out_sep
);

#endif
