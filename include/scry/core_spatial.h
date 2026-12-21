#ifndef SCRY_CORE_SPATIAL_H
#define SCRY_CORE_SPATIAL_H

#include "scry/contracts.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    double L;
    double a;
    double b;
} ScryOklab;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t stride_floats;
    size_t capacity_floats;
    float *data;
} ScryFloatMap;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t stride_floats;
    const float *data;
} ScryFloatMapView;

typedef struct {
    double max_rise_px_10_90;
    double min_edge_contrast;
    bool horizontal_edge;
} ScryEsfConfig;

typedef struct {
    bool edge_found;
    double rise_width_px;
    double edge_center_px;
    double subpixel_offset;
    double lsf_fwhm_px;
    double edge_contrast;
    bool is_blurry;
} ScryEsfResult;

typedef struct {
    double bg_delta_threshold;
    uint32_t edge_margin_px;
    double max_center_offset_ratio;
    uint32_t min_unlabeled_ink_px;
} ScryInkConfig;

typedef struct {
    bool has_ink;
    ScryRect ink_bbox_px;
    uint32_t ink_pixel_count;
    bool clipped_top;
    bool clipped_bottom;
    bool clipped_left;
    bool clipped_right;
    double center_offset_x_px;
    double center_offset_y_px;
    double center_offset_ratio;
    bool optically_off_center;
} ScryInkProfileResult;

typedef struct {
    size_t unlabeled_region_count;
    uint32_t unlabeled_ink_pixels;
    ScryRect largest_unlabeled_px;
} ScryUnlabeledInkResult;

typedef struct {
    double mean_delta_e;
    double max_delta_e;
    double p95_delta_e;
    double mean_ssim;
    double min_ssim;
    uint32_t differing_pixels;
} ScryPerceptualDiffResult;

typedef struct {
    double bg_delta_threshold;
    uint32_t erosion_radius_px;
    uint32_t bg_ring_width_px;
    double min_wcag_ratio;
    double min_apca_lc;
} ScryContrastConfig;

typedef struct {
    bool valid;
    double wcag_ratio;
    double apca_lc;
    uint32_t core_fg_pixels;
    uint32_t ring_bg_pixels;
    uint8_t fg_rgb[3];
    uint8_t bg_rgb[3];
    bool fails_wcag;
    bool fails_apca;
} ScryContrastResult;

typedef enum {
    SCRY_CVD_NONE = 0,
    SCRY_CVD_DEUTERANOPIA = 1,
    SCRY_CVD_PROTANOPIA = 2,
    SCRY_CVD_TRITANOPIA = 3,
    SCRY_CVD_ACHROMATOPSIA = 4
} ScryCvdMode;

typedef struct {
    double normal_delta_e;
    double min_cvd_delta_e;
    ScryCvdMode worst_mode;
    double shape_structural_diff;
    bool is_color_only_signal;
} ScryColorOnlyResult;

typedef struct {
    char id[SCRY_MAX_ID];
    ScryRect frame_pt;
    int32_t parent_index;
    bool is_text;
    bool is_truncated;
    bool is_destructive;
    bool is_primary_action;
    double font_size_pt;
    double corner_radius_pt;
} ScryUiNode;

typedef struct {
    double alignment_near_miss_min_pt;
    double alignment_near_miss_max_pt;
    double spacing_grid_pt;
    double spacing_tolerance_pt;
    double min_destructive_gap_pt;
    double min_overlap_area_pt2;
    double clip_tolerance_pt;
} ScryDesignLintConfig;

typedef struct {
    size_t overlap_count;
    size_t ancestor_clip_count;
    size_t truncation_count;
    size_t alignment_near_miss_count;
    size_t spacing_rhythm_violation_count;
    size_t destructive_proximity_count;
    size_t unique_font_sizes;
    size_t unique_corner_radii;
} ScryDesignLintSummary;

typedef struct {
    double x;
    double y;
} ScryPoint;

ScryEsfConfig scry_esf_default_config(void);
ScryInkConfig scry_ink_default_config(void);
ScryContrastConfig scry_contrast_default_config(void);
ScryDesignLintConfig scry_design_lint_default_config(void);

ScryOklab scry_srgb_to_oklab(uint8_t r, uint8_t g, uint8_t b);
double scry_oklab_delta_e(ScryOklab c1, ScryOklab c2);

bool scry_spatial_measure_esf(
    const ScryFrameView *frame,
    ScryRect roi_px,
    const ScryEsfConfig *cfg,
    ScryEsfResult *out_result,
    ScryFinding *out_finding
);

bool scry_spatial_analyze_ink(
    const ScryFrameView *frame,
    ScryRect container_px,
    const ScryInkConfig *cfg,
    ScryInkProfileResult *out_result,
    ScryFinding *out_clip_finding,
    ScryFinding *out_center_finding
);

bool scry_spatial_detect_unlabeled_ink(
    const ScryFrameView *frame,
    const ScryRect *semantic_boxes_px,
    size_t box_count,
    const ScryInkConfig *cfg,
    ScryUnlabeledInkResult *out_result,
    ScryFinding *out_finding
);

bool scry_spatial_perceptual_diff(
    const ScryFrameView *frame_a,
    const ScryFrameView *frame_b,
    double delta_e_threshold,
    ScryFloatMap *out_delta_e_map,
    ScryPerceptualDiffResult *out_result
);

bool scry_spatial_measure_contrast(
    const ScryFrameView *frame,
    ScryRect roi_px,
    const ScryContrastConfig *cfg,
    ScryContrastResult *out_result,
    ScryFinding *out_finding
);

void scry_spatial_simulate_cvd_rgb(
    uint8_t r,
    uint8_t g,
    uint8_t b,
    ScryCvdMode mode,
    uint8_t out_rgb[3]
);

bool scry_spatial_simulate_cvd_frame(
    const ScryFrameView *src,
    ScryCvdMode mode,
    uint8_t *dst_rgba,
    uint32_t dst_stride_bytes
);

bool scry_spatial_check_color_only_signal(
    const ScryFrameView *state_a,
    const ScryFrameView *state_b,
    double min_cvd_delta_e,
    double min_shape_diff,
    ScryColorOnlyResult *out_result,
    ScryFinding *out_finding
);

bool scry_design_lint(
    const ScryUiNode *nodes,
    size_t node_count,
    const ScryDesignLintConfig *cfg,
    ScryFinding *out_findings,
    size_t max_findings,
    size_t *out_finding_count,
    ScryDesignLintSummary *out_summary
);

void scry_design_hit_target_5points(
    ScryRect rect_pt,
    double inset_pt,
    ScryPoint out_points[5]
);

#endif
