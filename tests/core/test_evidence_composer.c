#include "scry/core_evidence.h"
#include "test_harness.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void scry_test_make_temp_png_path(char *buf, size_t buf_size, const char *tag) {
    snprintf(buf, buf_size, "/tmp/scry_evidence_test_%ld_%s.png", (long)getpid(), tag);
}

static void scry_test_fill_solid(
    ScryImageBuffer *buf,
    uint8_t r,
    uint8_t g,
    uint8_t b,
    uint8_t a
) {
    for (uint32_t y = 0u; y < buf->height; ++y) {
        uint8_t *row = buf->rgba + (size_t)y * (size_t)buf->stride_bytes;
        for (uint32_t x = 0u; x < buf->width; ++x) {
            row[x * 4u + 0u] = r;
            row[x * 4u + 1u] = g;
            row[x * 4u + 2u] = b;
            row[x * 4u + 3u] = a;
        }
    }
}

static void scry_test_set_pixel(
    ScryImageBuffer *buf,
    uint32_t x,
    uint32_t y,
    uint8_t r,
    uint8_t g,
    uint8_t b,
    uint8_t a
) {
    uint8_t *p = buf->rgba + (size_t)y * (size_t)buf->stride_bytes + (size_t)x * 4u;
    p[0] = r;
    p[1] = g;
    p[2] = b;
    p[3] = a;
}

static const uint8_t *scry_test_get_pixel(const ScryImageBuffer *buf, uint32_t x, uint32_t y) {
    return buf->rgba + (size_t)y * (size_t)buf->stride_bytes + (size_t)x * 4u;
}

static bool scry_test_region_matches_frame(
    const ScryImageBuffer *sheet,
    uint32_t ox,
    uint32_t oy,
    const ScryFrameView *expected
) {
    if (ox + expected->width > sheet->width || oy + expected->height > sheet->height) {
        return false;
    }
    for (uint32_t y = 0u; y < expected->height; ++y) {
        const uint8_t *sr = sheet->rgba + (size_t)(oy + y) * (size_t)sheet->stride_bytes + (size_t)ox * 4u;
        const uint8_t *er = expected->rgba + (size_t)y * (size_t)expected->stride_bytes;
        if (memcmp(sr, er, (size_t)expected->width * 4u) != 0) {
            return false;
        }
    }
    return true;
}

static void test_image_buffer_alloc_and_overflow(ScryTestCtx *ctx) {
    ScryImageBuffer buf;
    SCRY_CHECK(ctx, scry_image_buffer_alloc(16u, 12u, &buf));
    SCRY_CHECK(ctx, buf.width == 16u);
    SCRY_CHECK(ctx, buf.height == 12u);
    SCRY_CHECK(ctx, buf.stride_bytes == 64u);
    SCRY_CHECK(ctx, buf.rgba != NULL);

    bool all_zero = true;
    for (size_t i = 0u; i < (size_t)buf.stride_bytes * (size_t)buf.height; ++i) {
        if (buf.rgba[i] != 0u) {
            all_zero = false;
            break;
        }
    }
    SCRY_CHECK(ctx, all_zero);

    ScryFrameView view = scry_image_buffer_as_view(&buf, 2.0);
    SCRY_CHECK(ctx, view.width == 16u);
    SCRY_CHECK(ctx, view.height == 12u);
    SCRY_CHECK(ctx, view.stride_bytes == 64u);
    SCRY_CHECK(ctx, view.rgba == buf.rgba);
    SCRY_CHECK_NEAR(ctx, view.backing_scale, 2.0, 1e-9);

    ScryFrameView fallback_view = scry_image_buffer_as_view(&buf, -1.0);
    SCRY_CHECK_NEAR(ctx, fallback_view.backing_scale, 1.0, 1e-9);

    scry_image_buffer_free(&buf);
    SCRY_CHECK(ctx, buf.rgba == NULL && buf.width == 0u && buf.height == 0u);
    scry_image_buffer_free(&buf);
    scry_image_buffer_free(NULL);

    ScryImageBuffer bad;
    SCRY_CHECK(ctx, !scry_image_buffer_alloc(0u, 10u, &bad));
    SCRY_CHECK(ctx, !scry_image_buffer_alloc(10u, 0u, &bad));
    SCRY_CHECK(ctx, !scry_image_buffer_alloc(10u, 10u, NULL));
    SCRY_CHECK(ctx, !scry_image_buffer_alloc(0x40000001u, 1u, &bad));
    SCRY_CHECK(ctx, !scry_image_buffer_alloc(0x20000000u, 0x20000000u, &bad));
}

static void test_png_roundtrip_and_signature(ScryTestCtx *ctx) {
    uint32_t w = 23u;
    uint32_t h = 17u;
    uint32_t stride = w * 4u + 16u;
    uint8_t *raw = (uint8_t *)malloc((size_t)stride * (size_t)h);
    SCRY_CHECK(ctx, raw != NULL);
    if (raw == NULL) {
        return;
    }
    memset(raw, 0xAA, (size_t)stride * (size_t)h);
    for (uint32_t y = 0u; y < h; ++y) {
        uint8_t *row = raw + (size_t)y * (size_t)stride;
        for (uint32_t x = 0u; x < w; ++x) {
            row[x * 4u + 0u] = (uint8_t)((x * 11u + 7u) & 0xFFu);
            row[x * 4u + 1u] = (uint8_t)((y * 13u + 19u) & 0xFFu);
            row[x * 4u + 2u] = (uint8_t)(((x + y) * 7u + 31u) & 0xFFu);
            row[x * 4u + 3u] = 255u;
        }
    }
    raw[0u] = 250u;
    raw[1u] = 10u;
    raw[2u] = 20u;
    raw[3u] = 255u;
    raw[(size_t)(h - 1u) * (size_t)stride + (size_t)(w - 1u) * 4u + 0u] = 15u;
    raw[(size_t)(h - 1u) * (size_t)stride + (size_t)(w - 1u) * 4u + 1u] = 240u;
    raw[(size_t)(h - 1u) * (size_t)stride + (size_t)(w - 1u) * 4u + 2u] = 80u;
    raw[(size_t)(h - 1u) * (size_t)stride + (size_t)(w - 1u) * 4u + 3u] = 255u;
    raw[(size_t)5u * (size_t)stride + (size_t)5u * 4u + 0u] = 200u;
    raw[(size_t)5u * (size_t)stride + (size_t)5u * 4u + 1u] = 100u;
    raw[(size_t)5u * (size_t)stride + (size_t)5u * 4u + 2u] = 50u;
    raw[(size_t)5u * (size_t)stride + (size_t)5u * 4u + 3u] = 128u;

    ScryFrameView view;
    memset(&view, 0, sizeof(view));
    view.width = w;
    view.height = h;
    view.stride_bytes = stride;
    view.backing_scale = 2.0;
    view.rgba = raw;

    char path[256];
    scry_test_make_temp_png_path(path, sizeof(path), "roundtrip");
    SCRY_CHECK(ctx, scry_evidence_write_png(&view, path));

    FILE *fp = fopen(path, "rb");
    SCRY_CHECK(ctx, fp != NULL);
    if (fp != NULL) {
        uint8_t sig[8];
        static const uint8_t k_png_sig[8] = {0x89u, 0x50u, 0x4Eu, 0x47u, 0x0Du, 0x0Au, 0x1Au, 0x0Au};
        size_t nread = fread(sig, 1u, sizeof(sig), fp);
        fclose(fp);
        SCRY_CHECK(ctx, nread == 8u && memcmp(sig, k_png_sig, sizeof(sig)) == 0);
    }

    ScryImageBuffer decoded;
    SCRY_CHECK(ctx, scry_evidence_read_png(path, &decoded));
    SCRY_CHECK(ctx, decoded.width == w && decoded.height == h);
    if (decoded.rgba != NULL && decoded.width == w && decoded.height == h) {
        bool all_exact = true;
        for (uint32_t y = 0u; y < h; ++y) {
            const uint8_t *orig_row = raw + (size_t)y * (size_t)stride;
            const uint8_t *dec_row = decoded.rgba + (size_t)y * (size_t)decoded.stride_bytes;
            if (memcmp(orig_row, dec_row, (size_t)w * 4u) != 0) {
                all_exact = false;
                break;
            }
        }
        SCRY_CHECK(ctx, all_exact);
    }
    scry_image_buffer_free(&decoded);
    remove(path);
    free(raw);

    ScryImageBuffer missing;
    SCRY_CHECK(ctx, !scry_evidence_read_png("/tmp/scry_nonexistent_file_999999.png", &missing));
}

static void test_filmstrip_composer(ScryTestCtx *ctx) {
    ScryImageBuffer f0;
    ScryImageBuffer f1;
    ScryImageBuffer f2;
    SCRY_CHECK(ctx, scry_image_buffer_alloc(48u, 24u, &f0));
    SCRY_CHECK(ctx, scry_image_buffer_alloc(48u, 32u, &f1));
    SCRY_CHECK(ctx, scry_image_buffer_alloc(48u, 24u, &f2));
    scry_test_fill_solid(&f0, 30u, 90u, 180u, 255u);
    scry_test_fill_solid(&f1, 180u, 60u, 40u, 255u);
    scry_test_fill_solid(&f2, 40u, 160u, 80u, 255u);
    scry_test_set_pixel(&f0, 0u, 0u, 255u, 255u, 0u, 255u);
    scry_test_set_pixel(&f1, 47u, 31u, 0u, 255u, 255u, 255u);
    scry_test_set_pixel(&f2, 24u, 12u, 255u, 0u, 255u, 255u);

    ScryFilmstripItem items_with_badge[3];
    memset(items_with_badge, 0, sizeof(items_with_badge));
    items_with_badge[0].frame = scry_image_buffer_as_view(&f0, 2.0);
    items_with_badge[0].repeat_count = 1u;
    items_with_badge[1].frame = scry_image_buffer_as_view(&f1, 2.0);
    items_with_badge[1].repeat_count = 18u;
    snprintf(items_with_badge[1].label, sizeof(items_with_badge[1].label), "HOLD");
    items_with_badge[2].frame = scry_image_buffer_as_view(&f2, 2.0);
    items_with_badge[2].repeat_count = 1u;
    snprintf(items_with_badge[2].label, sizeof(items_with_badge[2].label), "END");

    ScryFilmstripItem items_no_badge[3];
    memcpy(items_no_badge, items_with_badge, sizeof(items_no_badge));
    items_no_badge[1].repeat_count = 1u;

    char path[256];
    scry_test_make_temp_png_path(path, sizeof(path), "filmstrip");

    ScryImageBuffer strip_badge;
    ScryImageBuffer strip_plain;
    SCRY_CHECK(ctx, scry_evidence_compose_filmstrip(items_with_badge, 3u, 4u, path, &strip_badge));
    SCRY_CHECK(ctx, scry_evidence_compose_filmstrip(items_no_badge, 3u, 4u, NULL, &strip_plain));

    SCRY_CHECK(ctx, strip_badge.width == 152u);
    SCRY_CHECK(ctx, strip_badge.height == 52u);
    SCRY_CHECK(ctx, scry_test_region_matches_frame(&strip_badge, 0u, 20u, &items_with_badge[0].frame));
    SCRY_CHECK(ctx, scry_test_region_matches_frame(&strip_badge, 52u, 20u, &items_with_badge[1].frame));
    SCRY_CHECK(ctx, scry_test_region_matches_frame(&strip_badge, 104u, 20u, &items_with_badge[2].frame));

    uint32_t tile1_header_diffs = 0u;
    uint32_t tile0_header_diffs = 0u;
    for (uint32_t y = 0u; y < 20u; ++y) {
        for (uint32_t x = 52u; x < 100u; ++x) {
            const uint8_t *pa = scry_test_get_pixel(&strip_badge, x, y);
            const uint8_t *pb = scry_test_get_pixel(&strip_plain, x, y);
            if (memcmp(pa, pb, 4u) != 0) {
                tile1_header_diffs += 1u;
            }
        }
        for (uint32_t x = 0u; x < 48u; ++x) {
            const uint8_t *pa = scry_test_get_pixel(&strip_badge, x, y);
            const uint8_t *pb = scry_test_get_pixel(&strip_plain, x, y);
            if (memcmp(pa, pb, 4u) != 0) {
                tile0_header_diffs += 1u;
            }
        }
    }
    SCRY_CHECK(ctx, tile1_header_diffs > 20u);
    SCRY_CHECK(ctx, tile0_header_diffs == 0u);

    ScryImageBuffer reloaded;
    SCRY_CHECK(ctx, scry_evidence_read_png(path, &reloaded));
    SCRY_CHECK(ctx, reloaded.width == strip_badge.width && reloaded.height == strip_badge.height);
    if (reloaded.rgba != NULL && reloaded.width == strip_badge.width && reloaded.height == strip_badge.height) {
        SCRY_CHECK(
            ctx,
            memcmp(reloaded.rgba, strip_badge.rgba, (size_t)strip_badge.stride_bytes * (size_t)strip_badge.height) == 0
        );
    }
    scry_image_buffer_free(&reloaded);
    remove(path);

    scry_image_buffer_free(&strip_badge);
    scry_image_buffer_free(&strip_plain);
    scry_image_buffer_free(&f0);
    scry_image_buffer_free(&f1);
    scry_image_buffer_free(&f2);

    ScryImageBuffer narrow;
    SCRY_CHECK(ctx, scry_image_buffer_alloc(18u, 18u, &narrow));
    scry_test_fill_solid(&narrow, 40u, 90u, 150u, 255u);
    scry_test_set_pixel(&narrow, 17u, 17u, 250u, 20u, 30u, 255u);
    ScryFilmstripItem narrow_x14;
    ScryFilmstripItem narrow_x10;
    memset(&narrow_x14, 0, sizeof(narrow_x14));
    narrow_x14.frame = scry_image_buffer_as_view(&narrow, 1.0);
    narrow_x14.repeat_count = 14u;
    narrow_x10 = narrow_x14;
    narrow_x10.repeat_count = 10u;
    ScryImageBuffer strip_x14;
    ScryImageBuffer strip_x10;
    SCRY_CHECK(ctx, scry_evidence_compose_filmstrip(&narrow_x14, 1u, 0u, NULL, &strip_x14));
    SCRY_CHECK(ctx, scry_evidence_compose_filmstrip(&narrow_x10, 1u, 0u, NULL, &strip_x10));
    SCRY_CHECK(ctx, strip_x14.width == 29u && strip_x14.height == 38u);
    SCRY_CHECK(ctx, strip_x10.width == 29u && strip_x10.height == 38u);
    SCRY_CHECK(ctx, scry_test_region_matches_frame(&strip_x14, 0u, 20u, &narrow_x14.frame));
    uint32_t digit_diffs = 0u;
    for (uint32_t y = 0u; y < 20u; ++y) {
        for (uint32_t x = 0u; x < strip_x14.width; ++x) {
            if (memcmp(scry_test_get_pixel(&strip_x14, x, y), scry_test_get_pixel(&strip_x10, x, y), 4u) != 0) {
                digit_diffs += 1u;
            }
        }
    }
    SCRY_CHECK(ctx, digit_diffs >= 5u);
    scry_image_buffer_free(&strip_x14);
    scry_image_buffer_free(&strip_x10);
    scry_image_buffer_free(&narrow);
}

static void test_loupe_composer_4x_and_8x(ScryTestCtx *ctx) {
    ScryImageBuffer src;
    SCRY_CHECK(ctx, scry_image_buffer_alloc(16u, 16u, &src));
    for (uint32_t y = 0u; y < 16u; ++y) {
        for (uint32_t x = 0u; x < 16u; ++x) {
            scry_test_set_pixel(
                &src,
                x,
                y,
                (uint8_t)(x * 16u + 5u),
                (uint8_t)(y * 16u + 7u),
                (uint8_t)(((x + y) * 8u) & 0xFFu),
                255u
            );
        }
    }
    ScryFrameView view = scry_image_buffer_as_view(&src, 1.0);
    ScryRect crop = {4.0, 3.0, 5.0, 4.0};

    ScryImageBuffer loupe4;
    SCRY_CHECK(ctx, scry_evidence_compose_loupe(&view, crop, 4u, false, false, NULL, &loupe4));
    SCRY_CHECK(ctx, loupe4.width == 20u && loupe4.height == 16u);
    bool exact_blocks = true;
    for (uint32_t cy = 0u; cy < 4u; ++cy) {
        for (uint32_t cx = 0u; cx < 5u; ++cx) {
            const uint8_t *expected = scry_test_get_pixel(&src, 4u + cx, 3u + cy);
            for (uint32_t dy = 0u; dy < 4u; ++dy) {
                for (uint32_t dx = 0u; dx < 4u; ++dx) {
                    const uint8_t *got = scry_test_get_pixel(&loupe4, cx * 4u + dx, cy * 4u + dy);
                    if (memcmp(got, expected, 4u) != 0) {
                        exact_blocks = false;
                    }
                }
            }
        }
    }
    SCRY_CHECK(ctx, exact_blocks);

    ScryImageBuffer loupe4_grid;
    SCRY_CHECK(ctx, scry_evidence_compose_loupe(&view, crop, 4u, true, false, NULL, &loupe4_grid));
    SCRY_CHECK(ctx, loupe4_grid.width == 20u && loupe4_grid.height == 16u);
    uint32_t grid_diffs = 0u;
    bool interiors_intact = true;
    for (uint32_t y = 0u; y < 16u; ++y) {
        for (uint32_t x = 0u; x < 20u; ++x) {
            const uint8_t *p_plain = scry_test_get_pixel(&loupe4, x, y);
            const uint8_t *p_grid = scry_test_get_pixel(&loupe4_grid, x, y);
            bool on_boundary = ((x > 0u && (x % 4u) == 0u) || (y > 0u && (y % 4u) == 0u));
            if (on_boundary) {
                if (memcmp(p_plain, p_grid, 4u) != 0) {
                    grid_diffs += 1u;
                }
            } else if (memcmp(p_plain, p_grid, 4u) != 0) {
                interiors_intact = false;
            }
        }
    }
    SCRY_CHECK(ctx, grid_diffs > 0u);
    SCRY_CHECK(ctx, interiors_intact);

    char path[256];
    scry_test_make_temp_png_path(path, sizeof(path), "loupe8");
    ScryImageBuffer loupe8;
    SCRY_CHECK(ctx, scry_evidence_compose_loupe(&view, crop, 8u, true, true, path, &loupe8));
    SCRY_CHECK(ctx, loupe8.width > 40u && loupe8.height > 32u);
    uint32_t ruler_left = loupe8.width - 40u;
    uint32_t ruler_top = loupe8.height - 32u;
    const uint8_t *center_px = scry_test_get_pixel(&loupe8, ruler_left + 2u * 8u + 4u, ruler_top + 1u * 8u + 4u);
    const uint8_t *src_px = scry_test_get_pixel(&src, 6u, 4u);
    SCRY_CHECK(ctx, memcmp(center_px, src_px, 4u) == 0);

    ScryImageBuffer reloaded;
    SCRY_CHECK(ctx, scry_evidence_read_png(path, &reloaded));
    SCRY_CHECK(ctx, reloaded.width == loupe8.width && reloaded.height == loupe8.height);
    scry_image_buffer_free(&reloaded);
    remove(path);

    ScryRect clamped_crop = {-2.2, 1.3, 4.0, 3.0};
    ScryImageBuffer loupe_clamped;
    SCRY_CHECK(ctx, scry_evidence_compose_loupe(&view, clamped_crop, 4u, false, false, NULL, &loupe_clamped));
    SCRY_CHECK(ctx, loupe_clamped.width == 8u && loupe_clamped.height == 16u);

    scry_image_buffer_free(&loupe_clamped);
    scry_image_buffer_free(&loupe8);
    scry_image_buffer_free(&loupe4_grid);
    scry_image_buffer_free(&loupe4);
    scry_image_buffer_free(&src);
}

static void test_3up_diff_composer(ScryTestCtx *ctx) {
    uint32_t w = 32u;
    uint32_t h = 24u;
    ScryImageBuffer before_buf;
    ScryImageBuffer after_buf;
    SCRY_CHECK(ctx, scry_image_buffer_alloc(w, h, &before_buf));
    SCRY_CHECK(ctx, scry_image_buffer_alloc(w, h, &after_buf));
    scry_test_fill_solid(&before_buf, 30u, 60u, 110u, 255u);
    scry_test_fill_solid(&after_buf, 30u, 60u, 110u, 255u);

    ScryFrameView before_v = scry_image_buffer_as_view(&before_buf, 1.0);
    ScryFrameView after_same_v = scry_image_buffer_as_view(&after_buf, 1.0);

    ScryImageBuffer diff_same;
    SCRY_CHECK(ctx, scry_evidence_compose_3up_diff(&before_v, &after_same_v, NULL, 0.0, NULL, &diff_same));
    SCRY_CHECK(ctx, diff_same.width == 3u * w + 2u && diff_same.height == 20u + h);
    uint32_t panel2_x = 2u * w + 2u;
    bool same_all_dark = true;
    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            const uint8_t *p = scry_test_get_pixel(&diff_same, panel2_x + x, 20u + y);
            if (p[0] > 8u || p[1] > 8u || p[2] > 16u) {
                same_all_dark = false;
            }
        }
    }
    SCRY_CHECK(ctx, same_all_dark);
    scry_image_buffer_free(&diff_same);

    for (uint32_t y = 8u; y < 16u; ++y) {
        for (uint32_t x = 10u; x < 20u; ++x) {
            scry_test_set_pixel(&after_buf, x, y, 250u, 180u, 20u, 255u);
        }
    }
    ScryFrameView after_v = scry_image_buffer_as_view(&after_buf, 1.0);

    ScryImageBuffer diff_fallback;
    SCRY_CHECK(ctx, scry_evidence_compose_3up_diff(&before_v, &after_v, NULL, 0.25, NULL, &diff_fallback));
    SCRY_CHECK(ctx, scry_test_region_matches_frame(&diff_fallback, 0u, 20u, &before_v));
    SCRY_CHECK(ctx, scry_test_region_matches_frame(&diff_fallback, w + 1u, 20u, &after_v));
    const uint8_t *cold_px = scry_test_get_pixel(&diff_fallback, panel2_x + 2u, 20u + 2u);
    const uint8_t *hot_px = scry_test_get_pixel(&diff_fallback, panel2_x + 14u, 20u + 12u);
    SCRY_CHECK(ctx, cold_px[0] <= 8u && cold_px[1] <= 8u && cold_px[2] <= 16u);
    SCRY_CHECK(ctx, ((uint32_t)hot_px[0] + (uint32_t)hot_px[1] + (uint32_t)hot_px[2]) > 350u);
    scry_image_buffer_free(&diff_fallback);

    uint32_t map_stride = w + 4u;
    float *de_data = (float *)calloc((size_t)map_stride * (size_t)h, sizeof(float));
    SCRY_CHECK(ctx, de_data != NULL);
    if (de_data != NULL) {
        for (uint32_t y = 0u; y < h; ++y) {
            for (uint32_t x = w / 2u; x < w; ++x) {
                de_data[(size_t)y * (size_t)map_stride + (size_t)x] = 0.5f;
            }
        }
        ScryFloatMapView map_view;
        map_view.width = w;
        map_view.height = h;
        map_view.stride_floats = map_stride;
        map_view.data = de_data;

        char path[256];
        scry_test_make_temp_png_path(path, sizeof(path), "3up");
        ScryImageBuffer diff_map;
        SCRY_CHECK(ctx, scry_evidence_compose_3up_diff(&before_v, &after_v, &map_view, 0.25, path, &diff_map));
        const uint8_t *left_px = scry_test_get_pixel(&diff_map, panel2_x + 4u, 20u + 10u);
        const uint8_t *right_px = scry_test_get_pixel(&diff_map, panel2_x + 24u, 20u + 10u);
        SCRY_CHECK(ctx, left_px[0] <= 8u && left_px[1] <= 8u && left_px[2] <= 16u);
        SCRY_CHECK(ctx, right_px[0] >= 240u && right_px[1] >= 240u);

        ScryImageBuffer reloaded;
        SCRY_CHECK(ctx, scry_evidence_read_png(path, &reloaded));
        SCRY_CHECK(ctx, reloaded.width == diff_map.width && reloaded.height == diff_map.height);
        scry_image_buffer_free(&reloaded);
        remove(path);
        scry_image_buffer_free(&diff_map);

        ScryFloatMapView bad_w = map_view;
        bad_w.width = w - 1u;
        SCRY_CHECK(ctx, !scry_evidence_compose_3up_diff(&before_v, &after_v, &bad_w, 0.25, NULL, NULL));

        ScryFloatMapView bad_h = map_view;
        bad_h.height = h + 1u;
        SCRY_CHECK(ctx, !scry_evidence_compose_3up_diff(&before_v, &after_v, &bad_h, 0.25, NULL, NULL));

        ScryFloatMapView bad_stride = map_view;
        bad_stride.stride_floats = w - 1u;
        SCRY_CHECK(ctx, !scry_evidence_compose_3up_diff(&before_v, &after_v, &bad_stride, 0.25, NULL, NULL));

        ScryFloatMapView bad_data = map_view;
        bad_data.data = NULL;
        SCRY_CHECK(ctx, !scry_evidence_compose_3up_diff(&before_v, &after_v, &bad_data, 0.25, NULL, NULL));

        free(de_data);
    }

    scry_image_buffer_free(&before_buf);
    scry_image_buffer_free(&after_buf);
}

static void test_matrix_composer(ScryTestCtx *ctx) {
    static const uint32_t k_dims[6][2] = {
        {20u, 16u}, {32u, 12u}, {16u, 24u},
        {28u, 20u}, {18u, 18u}, {24u, 14u}
    };
    ScryImageBuffer bufs[6];
    ScryFrameView tiles[6];
    for (size_t i = 0u; i < 6u; ++i) {
        SCRY_CHECK(ctx, scry_image_buffer_alloc(k_dims[i][0], k_dims[i][1], &bufs[i]));
        scry_test_fill_solid(
            &bufs[i],
            (uint8_t)(40u + i * 35u),
            (uint8_t)(200u - i * 25u),
            (uint8_t)(70u + i * 20u),
            255u
        );
        scry_test_set_pixel(&bufs[i], k_dims[i][0] - 1u, k_dims[i][1] - 1u, 255u, 255u, 255u, 255u);
        tiles[i] = scry_image_buffer_as_view(&bufs[i], 2.0);
    }

    const char *row_labels[2] = {"LIGHT", "DARK"};
    const char *col_labels[3] = {"1X", "2X", "RTL"};
    ScryMatrixSpec spec;
    spec.rows = 2u;
    spec.cols = 3u;
    spec.row_labels = row_labels;
    spec.col_labels = col_labels;
    spec.tiles = tiles;
    spec.gap_px = 6u;

    char path[256];
    scry_test_make_temp_png_path(path, sizeof(path), "matrix");
    ScryImageBuffer sheet;
    SCRY_CHECK(ctx, scry_evidence_compose_matrix(&spec, path, &sheet));

    uint32_t cell_w = 32u;
    uint32_t cell_h = 24u;
    uint32_t grid_w = 3u * cell_w + 2u * spec.gap_px;
    uint32_t grid_h = 2u * cell_h + 1u * spec.gap_px;
    SCRY_CHECK(ctx, sheet.width > grid_w);
    SCRY_CHECK(ctx, sheet.height > grid_h);
    uint32_t row_hdr_w = sheet.width - grid_w;
    uint32_t col_hdr_h = sheet.height - grid_h;

    for (uint32_t r = 0u; r < 2u; ++r) {
        for (uint32_t c = 0u; c < 3u; ++c) {
            uint32_t cx = row_hdr_w + c * (cell_w + spec.gap_px);
            uint32_t cy = col_hdr_h + r * (cell_h + spec.gap_px);
            SCRY_CHECK(ctx, scry_test_region_matches_frame(&sheet, cx, cy, &tiles[r * 3u + c]));
        }
    }

    ScryImageBuffer reloaded;
    SCRY_CHECK(ctx, scry_evidence_read_png(path, &reloaded));
    SCRY_CHECK(ctx, reloaded.width == sheet.width && reloaded.height == sheet.height);
    if (reloaded.rgba != NULL && reloaded.width == sheet.width && reloaded.height == sheet.height) {
        SCRY_CHECK(ctx, memcmp(reloaded.rgba, sheet.rgba, (size_t)sheet.stride_bytes * (size_t)sheet.height) == 0);
    }
    scry_image_buffer_free(&reloaded);
    remove(path);
    scry_image_buffer_free(&sheet);

    ScryMatrixSpec plain_spec = spec;
    plain_spec.row_labels = NULL;
    plain_spec.col_labels = NULL;
    ScryImageBuffer plain_sheet;
    SCRY_CHECK(ctx, scry_evidence_compose_matrix(&plain_spec, NULL, &plain_sheet));
    SCRY_CHECK(ctx, plain_sheet.width == grid_w && plain_sheet.height == grid_h);
    scry_image_buffer_free(&plain_sheet);

    for (size_t i = 0u; i < 6u; ++i) {
        scry_image_buffer_free(&bufs[i]);
    }
}

static void test_invalid_inputs(ScryTestCtx *ctx) {
    ScryImageBuffer small;
    ScryImageBuffer other;
    SCRY_CHECK(ctx, scry_image_buffer_alloc(8u, 8u, &small));
    SCRY_CHECK(ctx, scry_image_buffer_alloc(10u, 8u, &other));
    ScryFrameView small_v = scry_image_buffer_as_view(&small, 1.0);
    ScryFrameView other_v = scry_image_buffer_as_view(&other, 1.0);

    ScryFrameView bad_stride = small_v;
    bad_stride.stride_bytes = small_v.width * 4u - 4u;

    ScryFilmstripItem bad_item;
    memset(&bad_item, 0, sizeof(bad_item));
    bad_item.frame = bad_stride;
    SCRY_CHECK(ctx, !scry_evidence_compose_filmstrip(NULL, 1u, 0u, NULL, NULL));
    SCRY_CHECK(ctx, !scry_evidence_compose_filmstrip(&bad_item, 0u, 0u, NULL, NULL));
    SCRY_CHECK(ctx, !scry_evidence_compose_filmstrip(&bad_item, 1u, 0u, NULL, NULL));

    ScryRect good_crop = {0.0, 0.0, 4.0, 4.0};
    ScryRect empty_crop = {0.0, 0.0, 0.0, 4.0};
    ScryRect oob_crop = {10.0, 10.0, 4.0, 4.0};
    ScryRect nan_crop = {NAN, 0.0, 4.0, 4.0};
    SCRY_CHECK(ctx, !scry_evidence_compose_loupe(NULL, good_crop, 4u, false, false, NULL, NULL));
    SCRY_CHECK(ctx, !scry_evidence_compose_loupe(&small_v, good_crop, 0u, false, false, NULL, NULL));
    SCRY_CHECK(ctx, !scry_evidence_compose_loupe(&small_v, good_crop, 33u, false, false, NULL, NULL));
    SCRY_CHECK(ctx, !scry_evidence_compose_loupe(&small_v, empty_crop, 4u, false, false, NULL, NULL));
    SCRY_CHECK(ctx, !scry_evidence_compose_loupe(&small_v, oob_crop, 4u, false, false, NULL, NULL));
    SCRY_CHECK(ctx, !scry_evidence_compose_loupe(&small_v, nan_crop, 4u, false, false, NULL, NULL));

    SCRY_CHECK(ctx, !scry_evidence_compose_3up_diff(NULL, &small_v, NULL, 0.25, NULL, NULL));
    SCRY_CHECK(ctx, !scry_evidence_compose_3up_diff(&small_v, &other_v, NULL, 0.25, NULL, NULL));
    SCRY_CHECK(ctx, !scry_evidence_compose_3up_diff(&bad_stride, &small_v, NULL, 0.25, NULL, NULL));

    ScryMatrixSpec bad_matrix;
    memset(&bad_matrix, 0, sizeof(bad_matrix));
    SCRY_CHECK(ctx, !scry_evidence_compose_matrix(NULL, NULL, NULL));
    SCRY_CHECK(ctx, !scry_evidence_compose_matrix(&bad_matrix, NULL, NULL));
    bad_matrix.rows = 1u;
    bad_matrix.cols = 1u;
    bad_matrix.tiles = &bad_stride;
    SCRY_CHECK(ctx, !scry_evidence_compose_matrix(&bad_matrix, NULL, NULL));

    ScryImageBuffer unused_out;
    SCRY_CHECK(ctx, !scry_evidence_write_png(NULL, "/tmp/scry_should_not_exist.png"));
    SCRY_CHECK(ctx, !scry_evidence_write_png(&small_v, NULL));
    SCRY_CHECK(ctx, !scry_evidence_write_png(&small_v, ""));
    SCRY_CHECK(ctx, !scry_evidence_write_png(&small_v, "/nonexistent_scry_dir_999999/out.png"));
    SCRY_CHECK(ctx, !scry_evidence_read_png(NULL, &unused_out));
    SCRY_CHECK(ctx, !scry_evidence_read_png("", &unused_out));
    SCRY_CHECK(ctx, !scry_evidence_read_png("/tmp/scry_should_not_exist.png", NULL));

    scry_image_buffer_free(&small);
    scry_image_buffer_free(&other);
}

void scry_run_evidence_composer_tests(ScryTestCtx *ctx) {
    SCRY_RUN_TEST(ctx, test_image_buffer_alloc_and_overflow);
    SCRY_RUN_TEST(ctx, test_png_roundtrip_and_signature);
    SCRY_RUN_TEST(ctx, test_filmstrip_composer);
    SCRY_RUN_TEST(ctx, test_loupe_composer_4x_and_8x);
    SCRY_RUN_TEST(ctx, test_3up_diff_composer);
    SCRY_RUN_TEST(ctx, test_matrix_composer);
    SCRY_RUN_TEST(ctx, test_invalid_inputs);
}
