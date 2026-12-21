#include "scry/core_spatial.h"
#include "test_harness.h"

#include <stdlib.h>

enum { SIDE = 32, STRIDE = SIDE * 4 + 8 };

typedef struct {
    uint8_t bytes[SIDE][STRIDE];
} Raster;

static ScryFrameView raster_view(const Raster *image) {
    return (ScryFrameView){.width = SIDE, .height = SIDE, .stride_bytes = STRIDE,
                           .backing_scale = 2, .rgba = image->bytes[0]};
}

static void paint(Raster *image, int x, int y, int w, int h, uint8_t gray) {
    for (int j = y; j < y + h; ++j) {
        for (int i = x; i < x + w; ++i) {
            uint8_t *p = image->bytes[j] + i * 4;
            p[0] = p[1] = p[2] = gray;
            p[3] = 255;
        }
    }
}

static void oklab_primaries(ScryTestCtx *ctx) {
    ScryOklab black = scry_srgb_to_oklab(0, 0, 0);
    ScryOklab white = scry_srgb_to_oklab(255, 255, 255);
    ScryOklab red = scry_srgb_to_oklab(255, 0, 0);
    ScryOklab green = scry_srgb_to_oklab(0, 255, 0);
    SCRY_CHECK_NEAR(ctx, scry_oklab_delta_e(black, white), 1, 1e-7);
    SCRY_CHECK_NEAR(ctx, scry_oklab_delta_e(white, white), 0, 0);
    SCRY_CHECK_NEAR(ctx, red.L, 0.62795536, 1e-7);
    SCRY_CHECK_NEAR(ctx, red.a, 0.22486306, 1e-7);
    SCRY_CHECK_NEAR(ctx, red.b, 0.12584630, 1e-7);
    SCRY_CHECK_NEAR(ctx, green.L, 0.86643961, 1e-7);
    SCRY_CHECK_NEAR(ctx, green.a, -0.23388757, 1e-7);
    SCRY_CHECK_NEAR(ctx, green.b, 0.17949848, 1e-7);
    SCRY_CHECK_NEAR(ctx, scry_srgb_to_oklab(10, 10, 10).L, cbrt(10.0 / 255 / 12.92), 1e-7);
}

static void edge_spread(ScryTestCtx *ctx) {
    Raster image = {0};
    ScryFrameView frame = raster_view(&image);
    ScryEsfConfig cfg = scry_esf_default_config();
    ScryRect roi = {4, 6, 24, 20};
    ScryEsfResult r;
    ScryFinding f;
    paint(&image, 16, 0, 16, 32, 255);
    SCRY_CHECK(ctx, scry_spatial_measure_esf(&frame, roi, &cfg, &r, &f));
    SCRY_CHECK(ctx, r.edge_found && !r.is_blurry && f.code == SCRY_DEFECT_NONE);
    SCRY_CHECK_NEAR(ctx, r.edge_contrast, 1, 1e-10);
    SCRY_CHECK_NEAR(ctx, r.rise_width_px, 0.8, 1e-10);
    SCRY_CHECK_NEAR(ctx, r.lsf_fwhm_px, 1, 1e-10);
    SCRY_CHECK_NEAR(ctx, r.edge_center_px, 16, 1e-10);
    SCRY_CHECK_NEAR(ctx, r.subpixel_offset, 0, 1e-10);
    paint(&image, 16, 0, 1, 32, 128);
    SCRY_CHECK(ctx, scry_spatial_measure_esf(&frame, roi, &cfg, &r, &f));
    SCRY_CHECK(ctx, r.is_blurry && f.code == SCRY_DEFECT_SUBPIXEL_BLUR);
    SCRY_CHECK(ctx, f.region_pt.x == 2 && f.region_pt.y == 3 && f.region_pt.w == 12);
    SCRY_CHECK_NEAR(ctx, r.rise_width_px, 1.6, 0.001);
    SCRY_CHECK_NEAR(ctx, r.lsf_fwhm_px, 2, 0.01);
    SCRY_CHECK_NEAR(ctx, fabs(r.subpixel_offset), 0.5, 0.005);
    cfg.horizontal_edge = true;
    SCRY_CHECK(ctx, scry_spatial_measure_esf(&frame, roi, &cfg, &r, &f));
    SCRY_CHECK(ctx, !r.edge_found && !r.is_blurry && f.code == SCRY_DEFECT_NONE);
    paint(&image, 0, 0, 32, 32, 255);
    paint(&image, 0, 13, 32, 19, 0);
    paint(&image, 0, 12, 32, 1, 170);
    paint(&image, 0, 13, 32, 1, 85);
    SCRY_CHECK(ctx, scry_spatial_measure_esf(&frame, roi, &cfg, &r, &f));
    SCRY_CHECK(ctx, r.is_blurry && r.edge_found);
    SCRY_CHECK_NEAR(ctx, r.rise_width_px, 2.4, 1e-8);
    SCRY_CHECK_NEAR(ctx, r.edge_center_px, 13, 1e-8);
    paint(&image, 0, 0, 32, 13, 5);
    paint(&image, 0, 13, 32, 19, 0);
    SCRY_CHECK(ctx, scry_spatial_measure_esf(&frame, roi, &cfg, &r, &f));
    SCRY_CHECK(ctx, !r.edge_found && f.code == SCRY_DEFECT_NONE);
    roi.x = -1;
    SCRY_CHECK(ctx, !scry_spatial_measure_esf(&frame, roi, &cfg, &r, &f));
}

static void optical_ink(ScryTestCtx *ctx) {
    Raster image;
    memset(&image, 255, sizeof(image));
    ScryFrameView frame = raster_view(&image);
    ScryRect box = {4, 6, 24, 20};
    ScryInkConfig cfg = scry_ink_default_config();
    ScryInkProfileResult r;
    ScryFinding clip, center;
    SCRY_CHECK(ctx, scry_spatial_analyze_ink(&frame, box, &cfg, &r, &clip, &center));
    SCRY_CHECK(ctx, !r.has_ink && !r.optically_off_center && !r.ink_pixel_count);
    paint(&image, 12, 10, 8, 12, 0);
    SCRY_CHECK(ctx, scry_spatial_analyze_ink(&frame, box, &cfg, &r, &clip, &center));
    SCRY_CHECK(ctx, r.has_ink && r.ink_pixel_count == 96 && r.center_offset_ratio == 0);
    SCRY_CHECK(ctx, r.ink_bbox_px.x == 12 && r.ink_bbox_px.y == 10 && r.ink_bbox_px.w == 8);
    SCRY_CHECK(ctx, !r.clipped_left && !r.clipped_right && !r.clipped_top && !r.clipped_bottom);
    SCRY_CHECK(ctx, clip.code == SCRY_DEFECT_NONE && center.code == SCRY_DEFECT_NONE);
    paint(&image, 4, 6, 24, 20, 255);
    paint(&image, 4, 6, 6, 6, 0);
    SCRY_CHECK(ctx, scry_spatial_analyze_ink(&frame, box, &cfg, &r, &clip, &center));
    SCRY_CHECK(ctx, r.clipped_left && r.clipped_top && !r.clipped_bottom && !r.clipped_right);
    SCRY_CHECK(ctx, r.optically_off_center && clip.code == SCRY_DEFECT_CLIPPED_GLYPH);
    SCRY_CHECK(ctx, center.code == SCRY_DEFECT_ALIGNMENT_DRIFT && center.region_pt.w == 3);
    SCRY_CHECK_NEAR(ctx, r.center_offset_x_px, -9, 0);
    SCRY_CHECK_NEAR(ctx, r.center_offset_y_px, -7, 0);
    paint(&image, 4, 6, 24, 20, 255);
    paint(&image, 21, 19, 6, 6, 0);
    SCRY_CHECK(ctx, scry_spatial_analyze_ink(&frame, box, &cfg, &r, &clip, &center));
    SCRY_CHECK(ctx, !r.clipped_left && !r.clipped_top && r.clipped_bottom && r.clipped_right);
    paint(&image, 5, 7, 1, 1, 0);
    SCRY_CHECK(ctx, scry_spatial_analyze_ink(&frame, box, &cfg, &r, &clip, &center));
    SCRY_CHECK(ctx, r.optically_off_center && r.ink_bbox_px.w == 22 && r.center_offset_x_px > 7);
}

static void semantic_mask(ScryTestCtx *ctx) {
    Raster image;
    memset(&image, 255, sizeof(image));
    paint(&image, 2, 6, 5, 9, 0);
    paint(&image, 10, 16, 4, 5, 0);
    paint(&image, 20, 4, 4, 2, 0);
    paint(&image, 27, 21, 1, 1, 0);
    paint(&image, 22, 21, 1, 1, 0);
    ScryFrameView frame = raster_view(&image);
    ScryInkConfig cfg = scry_ink_default_config();
    ScryRect boxes[] = {{-2, 6, 9, 9}, {10, 16, 4, 5}, {20, 4, 4, 2}};
    ScryUnlabeledInkResult r;
    ScryFinding f;
    SCRY_CHECK(ctx, scry_spatial_detect_unlabeled_ink(&frame, boxes, 1, &cfg, &r, &f));
    SCRY_CHECK(ctx, r.unlabeled_region_count == 2 && r.unlabeled_ink_pixels == 28);
    SCRY_CHECK(ctx, r.largest_unlabeled_px.x == 10 && r.largest_unlabeled_px.h == 5);
    SCRY_CHECK(ctx, f.code == SCRY_DEFECT_UNLABELED_INK && f.region_pt.x == 5 && f.region_pt.y == 8);
    SCRY_CHECK(ctx, scry_spatial_detect_unlabeled_ink(&frame, boxes, 3, &cfg, &r, &f));
    SCRY_CHECK(ctx, r.unlabeled_region_count == 0 && !r.unlabeled_ink_pixels && f.code == SCRY_DEFECT_NONE);
    cfg.min_unlabeled_ink_px = 1;
    SCRY_CHECK(ctx, scry_spatial_detect_unlabeled_ink(&frame, boxes, 3, &cfg, &r, &f));
    SCRY_CHECK(ctx, r.unlabeled_region_count == 2 && r.unlabeled_ink_pixels == 2 && f.code == SCRY_DEFECT_UNLABELED_INK);
    cfg = scry_ink_default_config();
    SCRY_CHECK(ctx, !scry_spatial_detect_unlabeled_ink(&frame, NULL, 1, &cfg, &r, &f));
}

static int clamp_px(int p) {
    return p < 0 ? 0 : p >= SIDE ? SIDE - 1 : p;
}

static double reference_ssim(const Raster *a, const Raster *b, int x, int y) {
    double u = 0, v = 0, xx = 0, yy = 0, xy = 0;
    for (int j = y - 3; j <= y + 3; ++j) {
        for (int i = x - 3; i <= x + 3; ++i) {
            double p = a->bytes[clamp_px(j)][clamp_px(i) * 4] / 255.0;
            double q = b->bytes[clamp_px(j)][clamp_px(i) * 4] / 255.0;
            u += p / 49;
            v += q / 49;
            xx += p * p / 49;
            yy += q * q / 49;
            xy += p * q / 49;
        }
    }
    return ((2 * u * v + 0.0001) / (u * u + v * v + 0.0001)) *
           ((2 * (xy - u * v) + 0.0009) / (xx - u * u + yy - v * v + 0.0009));
}

static void local_perceptual_diff(ScryTestCtx *ctx) {
    Raster a = {0}, b = {0};
    ScryFrameView first = raster_view(&a), second = raster_view(&b);
    ScryPerceptualDiffResult r;
    paint(&a, 0, 0, SIDE, SIDE, 0);
    paint(&a, 11, 6, 5, 20, 255);
    b = a;
    SCRY_CHECK(ctx, scry_spatial_perceptual_diff(&first, &second, 0, NULL, &r));
    SCRY_CHECK(ctx, !r.differing_pixels && r.mean_delta_e == 0 && r.p95_delta_e == 0);
    SCRY_CHECK_NEAR(ctx, r.mean_ssim, 1, 1e-7);
    SCRY_CHECK_NEAR(ctx, r.min_ssim, 1, 1e-7);
    paint(&b, 10, 6, 1, 20, 3);
    SCRY_CHECK(ctx, scry_spatial_perceptual_diff(&first, &second, 0.02, NULL, &r));
    SCRY_CHECK(ctx, r.differing_pixels == 20 && r.p95_delta_e == 0);
    SCRY_CHECK_NEAR(ctx, r.max_delta_e, cbrt(3.0 / 255 / 12.92), 1e-7);
    paint(&a, 10, 6, 1, 20, 80);
    paint(&a, 11, 6, 1, 20, 175);
    paint(&b, 10, 6, 1, 20, 83);
    paint(&b, 11, 6, 1, 20, 172);
    SCRY_CHECK(ctx, scry_spatial_perceptual_diff(&first, &second, 0.02, NULL, &r));
    SCRY_CHECK(ctx, !r.differing_pixels && r.mean_ssim > 0.999 && r.p95_delta_e == 0);
    paint(&a, 10, 6, 1, 20, 0);
    paint(&a, 11, 6, 1, 20, 255);
    paint(&b, 10, 6, 6, 20, 0);
    paint(&b, 0, 0, 6, 6, 255);
    SCRY_CHECK(ctx, scry_spatial_perceptual_diff(&first, &second, 0.02, NULL, &r));
    SCRY_CHECK(ctx, r.differing_pixels == 136 && r.min_ssim < 0.01 && r.mean_ssim < 0.9);
    SCRY_CHECK_NEAR(ctx, r.mean_delta_e, 136.0 / 1024, 1e-7);
    SCRY_CHECK_NEAR(ctx, r.p95_delta_e, 1, 1e-7);
    SCRY_CHECK_NEAR(ctx, r.max_delta_e, 1, 1e-7);
    double sum = 0, minimum = 1;
    for (int y = 0; y < SIDE; ++y) {
        for (int x = 0; x < SIDE; ++x) {
            double ssim = reference_ssim(&a, &b, x, y);
            minimum = fmin(minimum, ssim);
            sum += ssim;
        }
    }
    SCRY_CHECK_NEAR(ctx, r.mean_ssim, sum / (SIDE * SIDE), 0.00001);
    SCRY_CHECK_NEAR(ctx, r.min_ssim, minimum, 0.00001);
    first.width = second.width = first.height = second.height = 1;
    SCRY_CHECK(ctx, scry_spatial_perceptual_diff(&first, &second, 0.02, NULL, &r));
    SCRY_CHECK_NEAR(ctx, r.mean_ssim, 0.0001 / 1.0001, 1e-6);
}

static void delta_map_contract(ScryTestCtx *ctx) {
    Raster a = {0}, b = {0};
    ScryFrameView first = raster_view(&a), second = raster_view(&b);
    ScryPerceptualDiffResult r;
    first.width = second.width = 10;
    first.height = second.height = 2;
    paint(&b, 9, 1, 1, 1, 255);
    paint(&b, 3, 0, 1, 1, 128);
    float data[24];
    for (int i = 0; i < 24; ++i) data[i] = -1;
    ScryFloatMap map = {10, 2, 12, 24, data};
    ScryFloatMap bad[] = {
        {10, 2, 12, 24, NULL}, {11, 2, 12, 24, data}, {10, 3, 12, 36, data},
        {10, 2, 9, 24, data}, {10, 2, 12, 23, data}
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
        SCRY_CHECK(ctx, !scry_spatial_perceptual_diff(&first, &second, 0.1, &bad[i], &r));
    }
    second.width = 11;
    SCRY_CHECK(ctx, !scry_spatial_perceptual_diff(&first, &second, 0.1, &map, &r));
    second.width = 10;
    for (int i = 0; i < 24; ++i) SCRY_CHECK(ctx, data[i] == -1);
    SCRY_CHECK(ctx, scry_spatial_perceptual_diff(&first, &second, 0.1, &map, &r));
    SCRY_CHECK(ctx, data[10] == -1 && data[11] == -1 && data[22] == -1 && data[23] == -1);
    SCRY_CHECK_NEAR(ctx, data[21], 1, 1e-7);
    SCRY_CHECK_NEAR(ctx, data[3], 0.5998708, 1e-6);
    SCRY_CHECK_NEAR(ctx, r.p95_delta_e, 0.5998708, 1e-6);
    SCRY_CHECK(ctx, r.differing_pixels == 2 && data[12] == 0);
}

static void eroded_contrast(ScryTestCtx *ctx) {
    Raster image;
    memset(&image, 255, sizeof(image));
    ScryFrameView frame = raster_view(&image);
    ScryRect roi = {4, 4, 24, 24};
    ScryContrastConfig cfg = scry_contrast_default_config();
    ScryContrastResult r;
    ScryFinding f;
    SCRY_CHECK(ctx, scry_spatial_measure_contrast(&frame, roi, &cfg, &r, &f));
    SCRY_CHECK(ctx, !r.valid && !r.core_fg_pixels && f.code == SCRY_DEFECT_NONE);
    paint(&image, 12, 12, 8, 8, 192);
    paint(&image, 13, 13, 6, 6, 0);
    cfg.erosion_radius_px = 0;
    SCRY_CHECK(ctx, scry_spatial_measure_contrast(&frame, roi, &cfg, &r, &f));
    SCRY_CHECK(ctx, r.valid && r.core_fg_pixels == 64 && r.fg_rgb[0] == 84);
    double naive = r.wcag_ratio;
    cfg.erosion_radius_px = 1;
    SCRY_CHECK(ctx, scry_spatial_measure_contrast(&frame, roi, &cfg, &r, &f));
    SCRY_CHECK(ctx, r.valid && r.core_fg_pixels == 36 && r.ring_bg_pixels == 80);
    SCRY_CHECK(ctx, r.fg_rgb[0] == 0 && r.bg_rgb[0] == 255 && r.wcag_ratio > naive);
    SCRY_CHECK_NEAR(ctx, r.wcag_ratio, 21, 1e-9);
    SCRY_CHECK_NEAR(ctx, r.apca_lc, 106.04067, 1e-5);
    SCRY_CHECK(ctx, !r.fails_wcag && !r.fails_apca && f.code == SCRY_DEFECT_NONE);
    paint(&image, 12, 12, 8, 8, 180);
    SCRY_CHECK(ctx, scry_spatial_measure_contrast(&frame, roi, &cfg, &r, &f));
    SCRY_CHECK(ctx, r.valid && r.fails_wcag && r.fails_apca && f.code == SCRY_DEFECT_LOW_CONTRAST);
    SCRY_CHECK_NEAR(ctx, r.wcag_ratio, 2.07341458, 1e-6);
    SCRY_CHECK_NEAR(ctx, r.apca_lc, 40.5102046, 1e-5);
    cfg.min_wcag_ratio = 2;
    SCRY_CHECK(ctx, scry_spatial_measure_contrast(&frame, roi, &cfg, &r, &f));
    SCRY_CHECK(ctx, !r.fails_wcag && r.fails_apca && f.code == SCRY_DEFECT_LOW_CONTRAST);
    cfg = scry_contrast_default_config();
    paint(&image, 0, 0, 32, 32, 0);
    paint(&image, 12, 12, 8, 8, 255);
    SCRY_CHECK(ctx, scry_spatial_measure_contrast(&frame, roi, &cfg, &r, &f));
    SCRY_CHECK_NEAR(ctx, r.apca_lc, -107.88473, 1e-5);
    SCRY_CHECK(ctx, !r.fails_wcag && !r.fails_apca && f.code == SCRY_DEFECT_NONE);
    paint(&image, 12, 12, 7, 8, 0);
    SCRY_CHECK(ctx, scry_spatial_measure_contrast(&frame, roi, &cfg, &r, &f));
    SCRY_CHECK(ctx, !r.valid && r.core_fg_pixels == 0);
}

static void cvd_simulation(ScryTestCtx *ctx) {
    uint8_t input[] = {60, 110, 220, 49, 255, 255, 255, 122, 1, 2};
    uint8_t expected[][3] = {{60, 110, 220}, {97, 97, 220}, {104, 104, 220},
                              {0, 134, 134}, {115, 115, 115}};
    uint8_t output[12];
    ScryFrameView frame = {.width = 2, .height = 1, .stride_bytes = 10, .backing_scale = 2, .rgba = input};
    for (int mode = SCRY_CVD_NONE; mode <= SCRY_CVD_ACHROMATOPSIA; ++mode) {
        memset(output, 37, sizeof(output));
        SCRY_CHECK(ctx, scry_spatial_simulate_cvd_frame(&frame, mode, output, 12));
        SCRY_CHECK(ctx, !memcmp(output, expected[mode], 3) && output[3] == 49);
        SCRY_CHECK(ctx, !memcmp(output + 4, input + 4, 4));
        SCRY_CHECK(ctx, output[8] == 37 && output[11] == 37);
    }
    SCRY_CHECK(ctx, !scry_spatial_simulate_cvd_frame(&frame, SCRY_CVD_PROTANOPIA, output, 7));
    SCRY_CHECK(ctx, !scry_spatial_simulate_cvd_frame(&frame, (ScryCvdMode)8, output, 12));
    frame.backing_scale = INFINITY;
    SCRY_CHECK(ctx, !scry_spatial_simulate_cvd_frame(&frame, SCRY_CVD_NONE, output, 12));
}

static void color_only_signal(ScryTestCtx *ctx) {
    Raster a = {0}, b = {0};
    ScryFrameView first = raster_view(&a), second = raster_view(&b);
    ScryColorOnlyResult r;
    ScryFinding f;
    paint(&a, 0, 0, SIDE, SIDE, 0);
    paint(&b, 0, 0, SIDE, SIDE, 0);
    for (int y = 0; y < SIDE; ++y) {
        for (int x = 0; x < SIDE; ++x) {
            if ((x - 16) * (x - 16) + (y - 16) * (y - 16) > 49) continue;
            a.bytes[y][4 * x] = 255;
            b.bytes[y][4 * x + 1] = 255;
        }
    }
    SCRY_CHECK(ctx, scry_spatial_check_color_only_signal(&first, &second, 0.05, 0.1, &r, &f));
    SCRY_CHECK(ctx, r.normal_delta_e > 0.05 && r.min_cvd_delta_e < 0.05);
    SCRY_CHECK(ctx, r.worst_mode == SCRY_CVD_DEUTERANOPIA);
    SCRY_CHECK_NEAR(ctx, r.shape_structural_diff, 0, 1e-10);
    SCRY_CHECK(ctx, r.is_color_only_signal && f.code == SCRY_DEFECT_COLOR_ONLY_SIGNAL);
    SCRY_CHECK(ctx, scry_spatial_check_color_only_signal(&first, &second, 0.001, 0.1, &r, &f));
    SCRY_CHECK(ctx, !r.is_color_only_signal && f.code == SCRY_DEFECT_NONE);
    SCRY_CHECK(ctx, scry_spatial_check_color_only_signal(&first, &first, 0.05, 0.1, &r, &f));
    SCRY_CHECK_MSG(ctx, !r.is_color_only_signal && !r.normal_delta_e && !r.shape_structural_diff,
                   "identity: normal=%.16g shape=%.16g", r.normal_delta_e, r.shape_structural_diff);
    paint(&a, 0, 0, SIDE, SIDE, 0);
    paint(&b, 0, 0, SIDE, SIDE, 0);
    for (int y = 5; y < 27; ++y) {
        for (int x = 5; x < 27; ++x) {
            if (abs(x - y) <= 1 || abs(31 - x - y) <= 1) a.bytes[y][4 * x] = 255;
            int check_y = x < 13 ? x + 9 : 35 - x;
            if (abs(y - check_y) <= 1) b.bytes[y][4 * x + 1] = 255;
        }
    }
    SCRY_CHECK(ctx, scry_spatial_check_color_only_signal(&first, &second, 0.2, 0.1, &r, &f));
    SCRY_CHECK(ctx, r.normal_delta_e > 0.02 && r.min_cvd_delta_e < 0.2 && r.shape_structural_diff > 0.5);
    SCRY_CHECK(ctx, !r.is_color_only_signal && f.code == SCRY_DEFECT_NONE);

    paint(&a, 0, 0, SIDE, SIDE, 255);
    paint(&b, 0, 0, SIDE, SIDE, 240);
    SCRY_CHECK(ctx, scry_spatial_check_color_only_signal(&first, &second, 0.05, 0.1, &r, &f));
    SCRY_CHECK(ctx, !r.is_color_only_signal && f.code == SCRY_DEFECT_NONE);

    paint(&a, 0, 0, SIDE, SIDE, 0);
    paint(&b, 0, 0, SIDE, SIDE, 0);
    for (int y = 14; y < 18; ++y) {
        for (int x = 14; x < 18; ++x) {
            a.bytes[y][4 * x] = 255;
            b.bytes[y][4 * x + 1] = 255;
        }
    }
    SCRY_CHECK(ctx, scry_spatial_check_color_only_signal(&first, &second, 0.005, 0.1, &r, &f));
    SCRY_CHECK(ctx, r.normal_delta_e >= 0.005 && r.min_cvd_delta_e < 0.005);
    SCRY_CHECK(ctx, r.is_color_only_signal && f.code == SCRY_DEFECT_COLOR_ONLY_SIGNAL);
}

void scry_run_spatial_dsp_tests(ScryTestCtx *ctx) {
    SCRY_RUN_TEST(ctx, oklab_primaries);
    SCRY_RUN_TEST(ctx, edge_spread);
    SCRY_RUN_TEST(ctx, optical_ink);
    SCRY_RUN_TEST(ctx, semantic_mask);
    SCRY_RUN_TEST(ctx, local_perceptual_diff);
    SCRY_RUN_TEST(ctx, delta_map_contract);
    SCRY_RUN_TEST(ctx, eroded_contrast);
    SCRY_RUN_TEST(ctx, cvd_simulation);
    SCRY_RUN_TEST(ctx, color_only_signal);
}
