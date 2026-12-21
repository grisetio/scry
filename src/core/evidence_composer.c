#include "scry/core_evidence.h"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SCRY_MAX_ALLOC_BYTES ((size_t)1024u * 1024u * 1024u)
#define SCRY_FILMSTRIP_HEADER_H 20u
#define SCRY_DIFF_HEADER_H 20u
#define SCRY_DIFF_SEP_W 1u
#define SCRY_LOUPE_RULER_TOP 20u
#define SCRY_LOUPE_RULER_LEFT 36u
#define SCRY_MATRIX_COL_HEADER_H 22u

static const uint8_t k_font_5x7[95][7] = {
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
    {0x04, 0x04, 0x04, 0x04, 0x04, 0x00, 0x04},
    {0x0A, 0x0A, 0x0A, 0x00, 0x00, 0x00, 0x00},
    {0x0A, 0x0A, 0x1F, 0x0A, 0x1F, 0x0A, 0x0A},
    {0x04, 0x0F, 0x14, 0x0E, 0x05, 0x1E, 0x04},
    {0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03},
    {0x0C, 0x12, 0x14, 0x08, 0x15, 0x12, 0x0D},
    {0x06, 0x04, 0x08, 0x00, 0x00, 0x00, 0x00},
    {0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02},
    {0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08},
    {0x00, 0x04, 0x15, 0x0E, 0x15, 0x04, 0x00},
    {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00},
    {0x00, 0x00, 0x00, 0x00, 0x06, 0x04, 0x08},
    {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00},
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0x06},
    {0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x00},
    {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E},
    {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},
    {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F},
    {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E},
    {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02},
    {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},
    {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E},
    {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},
    {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E},
    {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},
    {0x00, 0x06, 0x06, 0x00, 0x06, 0x06, 0x00},
    {0x00, 0x06, 0x06, 0x00, 0x06, 0x04, 0x08},
    {0x02, 0x04, 0x08, 0x10, 0x08, 0x04, 0x02},
    {0x00, 0x00, 0x1F, 0x00, 0x1F, 0x00, 0x00},
    {0x08, 0x04, 0x02, 0x01, 0x02, 0x04, 0x08},
    {0x0E, 0x11, 0x01, 0x02, 0x04, 0x00, 0x04},
    {0x0E, 0x11, 0x01, 0x0D, 0x15, 0x15, 0x0E},
    {0x0E, 0x11, 0x11, 0x11, 0x1F, 0x11, 0x11},
    {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E},
    {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E},
    {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C},
    {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F},
    {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10},
    {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F},
    {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11},
    {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E},
    {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C},
    {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11},
    {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F},
    {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11},
    {0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11},
    {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E},
    {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10},
    {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D},
    {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11},
    {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E},
    {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04},
    {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E},
    {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04},
    {0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11},
    {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11},
    {0x11, 0x11, 0x11, 0x0A, 0x04, 0x04, 0x04},
    {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F},
    {0x0E, 0x08, 0x08, 0x08, 0x08, 0x08, 0x0E},
    {0x00, 0x10, 0x08, 0x04, 0x02, 0x01, 0x00},
    {0x0E, 0x02, 0x02, 0x02, 0x02, 0x02, 0x0E},
    {0x04, 0x0A, 0x11, 0x00, 0x00, 0x00, 0x00},
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F},
    {0x08, 0x04, 0x02, 0x00, 0x00, 0x00, 0x00},
    {0x00, 0x00, 0x0E, 0x01, 0x0F, 0x11, 0x0F},
    {0x10, 0x10, 0x16, 0x19, 0x11, 0x11, 0x1E},
    {0x00, 0x00, 0x0E, 0x10, 0x10, 0x11, 0x0E},
    {0x01, 0x01, 0x0D, 0x13, 0x11, 0x11, 0x0F},
    {0x00, 0x00, 0x0E, 0x11, 0x1F, 0x10, 0x0E},
    {0x06, 0x09, 0x08, 0x1C, 0x08, 0x08, 0x08},
    {0x00, 0x00, 0x0F, 0x11, 0x0F, 0x01, 0x0E},
    {0x10, 0x10, 0x16, 0x19, 0x11, 0x11, 0x11},
    {0x04, 0x00, 0x0C, 0x04, 0x04, 0x04, 0x0E},
    {0x02, 0x00, 0x06, 0x02, 0x02, 0x12, 0x0C},
    {0x10, 0x10, 0x12, 0x14, 0x18, 0x14, 0x12},
    {0x0C, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E},
    {0x00, 0x00, 0x1A, 0x15, 0x15, 0x11, 0x11},
    {0x00, 0x00, 0x16, 0x19, 0x11, 0x11, 0x11},
    {0x00, 0x00, 0x0E, 0x11, 0x11, 0x11, 0x0E},
    {0x00, 0x00, 0x1E, 0x11, 0x1E, 0x10, 0x10},
    {0x00, 0x00, 0x0D, 0x13, 0x0F, 0x01, 0x01},
    {0x00, 0x00, 0x16, 0x19, 0x10, 0x10, 0x10},
    {0x00, 0x00, 0x0E, 0x10, 0x0E, 0x01, 0x1E},
    {0x08, 0x08, 0x1C, 0x08, 0x08, 0x09, 0x06},
    {0x00, 0x00, 0x11, 0x11, 0x11, 0x13, 0x0D},
    {0x00, 0x00, 0x11, 0x11, 0x11, 0x0A, 0x04},
    {0x00, 0x00, 0x11, 0x11, 0x15, 0x15, 0x0A},
    {0x00, 0x00, 0x11, 0x0A, 0x04, 0x0A, 0x11},
    {0x00, 0x00, 0x11, 0x11, 0x0F, 0x01, 0x0E},
    {0x00, 0x00, 0x1F, 0x02, 0x04, 0x08, 0x1F},
    {0x02, 0x04, 0x04, 0x08, 0x04, 0x04, 0x02},
    {0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04},
    {0x08, 0x04, 0x04, 0x02, 0x04, 0x04, 0x08},
    {0x00, 0x00, 0x08, 0x15, 0x02, 0x00, 0x00}
};

typedef struct {
    double t;
    uint8_t r;
    uint8_t g;
    uint8_t b;
} ScryColormapStop;

static const ScryColormapStop k_inferno_stops[] = {
    {0.000, 0, 0, 4},
    {0.125, 27, 12, 65},
    {0.250, 74, 12, 107},
    {0.375, 120, 28, 109},
    {0.500, 165, 44, 96},
    {0.625, 207, 68, 70},
    {0.750, 237, 105, 37},
    {0.875, 251, 155, 6},
    {1.000, 252, 255, 164}
};

static bool scry_add_u32_checked(uint32_t a, uint32_t b, uint32_t *out) {
    if (a > UINT32_MAX - b) {
        return false;
    }
    *out = a + b;
    return true;
}

static bool scry_mul_u32_checked(uint32_t a, uint32_t b, uint32_t *out) {
    if (a != 0u && b > UINT32_MAX / a) {
        return false;
    }
    *out = a * b;
    return true;
}

static bool scry_validate_frame(const ScryFrameView *frame) {
    if (frame == NULL || frame->rgba == NULL) {
        return false;
    }
    if (frame->width == 0u || frame->height == 0u) {
        return false;
    }
    if (frame->width > UINT32_MAX / 4u) {
        return false;
    }
    if (frame->stride_bytes < frame->width * 4u) {
        return false;
    }
    if ((size_t)frame->height > SIZE_MAX / (size_t)frame->stride_bytes) {
        return false;
    }
    return true;
}

static CGColorSpaceRef scry_create_srgb_colorspace(void) {
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (cs == NULL) {
        cs = CGColorSpaceCreateDeviceRGB();
    }
    return cs;
}

static void scry_put_pixel(
    ScryImageBuffer *dst,
    int32_t x,
    int32_t y,
    uint8_t r,
    uint8_t g,
    uint8_t b,
    uint8_t a
) {
    if (x < 0 || y < 0) {
        return;
    }
    if ((uint32_t)x >= dst->width || (uint32_t)y >= dst->height) {
        return;
    }
    uint8_t *p = dst->rgba + (size_t)(uint32_t)y * (size_t)dst->stride_bytes + (size_t)(uint32_t)x * 4u;
    p[0] = r;
    p[1] = g;
    p[2] = b;
    p[3] = a;
}

static void scry_blend_grid_pixel(ScryImageBuffer *dst, uint32_t x, uint32_t y) {
    if (x >= dst->width || y >= dst->height) {
        return;
    }
    uint8_t *p = dst->rgba + (size_t)y * (size_t)dst->stride_bytes + (size_t)x * 4u;
    uint32_t luma = (uint32_t)p[0] * 299u + (uint32_t)p[1] * 587u + (uint32_t)p[2] * 114u;
    uint32_t target = (luma > 128000u) ? 0u : 255u;
    p[0] = (uint8_t)(((uint32_t)p[0] * 165u + target * 90u + 127u) / 255u);
    p[1] = (uint8_t)(((uint32_t)p[1] * 165u + target * 90u + 127u) / 255u);
    p[2] = (uint8_t)(((uint32_t)p[2] * 165u + target * 90u + 127u) / 255u);
    p[3] = 255u;
}

static void scry_fill_rect(
    ScryImageBuffer *dst,
    int32_t x,
    int32_t y,
    int32_t w,
    int32_t h,
    uint8_t r,
    uint8_t g,
    uint8_t b,
    uint8_t a
) {
    if (w <= 0 || h <= 0) {
        return;
    }
    int64_t x0 = (int64_t)x;
    int64_t y0 = (int64_t)y;
    int64_t x1 = x0 + (int64_t)w;
    int64_t y1 = y0 + (int64_t)h;
    if (x0 < 0) {
        x0 = 0;
    }
    if (y0 < 0) {
        y0 = 0;
    }
    if (x1 > (int64_t)dst->width) {
        x1 = (int64_t)dst->width;
    }
    if (y1 > (int64_t)dst->height) {
        y1 = (int64_t)dst->height;
    }
    if (x0 >= x1 || y0 >= y1) {
        return;
    }
    for (int64_t py = y0; py < y1; ++py) {
        uint8_t *row = dst->rgba + (size_t)py * (size_t)dst->stride_bytes + (size_t)x0 * 4u;
        for (int64_t px = x0; px < x1; ++px) {
            row[0] = r;
            row[1] = g;
            row[2] = b;
            row[3] = a;
            row += 4;
        }
    }
}

static void scry_blit_frame_1to1(
    ScryImageBuffer *dst,
    uint32_t dst_x,
    uint32_t dst_y,
    const ScryFrameView *src
) {
    size_t row_bytes = (size_t)src->width * 4u;
    for (uint32_t sy = 0u; sy < src->height; ++sy) {
        const uint8_t *src_row = src->rgba + (size_t)sy * (size_t)src->stride_bytes;
        uint8_t *dst_row = dst->rgba
            + (size_t)(dst_y + sy) * (size_t)dst->stride_bytes
            + (size_t)dst_x * 4u;
        memcpy(dst_row, src_row, row_bytes);
    }
}

static uint32_t scry_measure_text_width(const char *text) {
    if (text == NULL || text[0] == '\0') {
        return 0u;
    }
    size_t len = strlen(text);
    if (len > (size_t)(UINT32_MAX / 6u)) {
        return UINT32_MAX;
    }
    return (uint32_t)(len * 6u - 1u);
}

static void scry_draw_text(
    ScryImageBuffer *dst,
    int32_t x,
    int32_t y,
    const char *text,
    uint8_t r,
    uint8_t g,
    uint8_t b,
    uint8_t a,
    int32_t max_x
) {
    if (text == NULL) {
        return;
    }
    int32_t pen_x = x;
    for (const char *p = text; *p != '\0'; ++p) {
        unsigned char ch = (unsigned char)*p;
        if (pen_x >= max_x) {
            break;
        }
        uint32_t idx = (ch >= 32u && ch <= 126u) ? (uint32_t)(ch - 32u) : (uint32_t)('?' - 32u);
        const uint8_t *glyph = k_font_5x7[idx];
        for (int32_t row = 0; row < 7; ++row) {
            uint8_t bits = glyph[row];
            for (int32_t col = 0; col < 5; ++col) {
                if ((bits & (uint8_t)(1u << (4 - col))) != 0u) {
                    int32_t px = pen_x + col;
                    if (px < max_x) {
                        scry_put_pixel(dst, px, y + row, r, g, b, a);
                    }
                }
            }
        }
        pen_x += 6;
    }
}

static void scry_inferno_color(double t, uint8_t out_rgb[3]) {
    if (!isfinite(t) || t <= 0.0) {
        out_rgb[0] = k_inferno_stops[0].r;
        out_rgb[1] = k_inferno_stops[0].g;
        out_rgb[2] = k_inferno_stops[0].b;
        return;
    }
    size_t count = sizeof(k_inferno_stops) / sizeof(k_inferno_stops[0]);
    if (t >= 1.0) {
        out_rgb[0] = k_inferno_stops[count - 1u].r;
        out_rgb[1] = k_inferno_stops[count - 1u].g;
        out_rgb[2] = k_inferno_stops[count - 1u].b;
        return;
    }
    for (size_t i = 0u; i + 1u < count; ++i) {
        if (t <= k_inferno_stops[i + 1u].t) {
            double span = k_inferno_stops[i + 1u].t - k_inferno_stops[i].t;
            double frac = (span > 0.0) ? ((t - k_inferno_stops[i].t) / span) : 0.0;
            double r = (double)k_inferno_stops[i].r + frac * ((double)k_inferno_stops[i + 1u].r - (double)k_inferno_stops[i].r);
            double g = (double)k_inferno_stops[i].g + frac * ((double)k_inferno_stops[i + 1u].g - (double)k_inferno_stops[i].g);
            double b = (double)k_inferno_stops[i].b + frac * ((double)k_inferno_stops[i + 1u].b - (double)k_inferno_stops[i].b);
            out_rgb[0] = (uint8_t)lround(r);
            out_rgb[1] = (uint8_t)lround(g);
            out_rgb[2] = (uint8_t)lround(b);
            return;
        }
    }
    out_rgb[0] = k_inferno_stops[count - 1u].r;
    out_rgb[1] = k_inferno_stops[count - 1u].g;
    out_rgb[2] = k_inferno_stops[count - 1u].b;
}

static bool scry_finalize_output(
    ScryImageBuffer *canvas,
    const char *out_png_path,
    ScryImageBuffer *out_image
) {
    if (out_png_path != NULL) {
        ScryFrameView view = scry_image_buffer_as_view(canvas, 1.0);
        if (!scry_evidence_write_png(&view, out_png_path)) {
            scry_image_buffer_free(canvas);
            return false;
        }
    }
    if (out_image != NULL) {
        *out_image = *canvas;
        memset(canvas, 0, sizeof(*canvas));
    } else {
        scry_image_buffer_free(canvas);
    }
    return true;
}

static uint32_t scry_choose_ruler_step(uint32_t scale, uint32_t min_px_spacing) {
    static const uint32_t k_steps[] = {
        1u, 2u, 4u, 5u, 8u, 10u, 16u, 20u, 25u, 32u, 50u, 64u, 100u, 200u, 250u, 500u, 1000u
    };
    size_t n = sizeof(k_steps) / sizeof(k_steps[0]);
    for (size_t i = 0u; i < n; ++i) {
        if ((uint64_t)k_steps[i] * (uint64_t)scale >= (uint64_t)min_px_spacing) {
            return k_steps[i];
        }
    }
    return 1000u;
}

bool scry_image_buffer_alloc(uint32_t width, uint32_t height, ScryImageBuffer *out_buf) {
    if (out_buf == NULL) {
        return false;
    }
    memset(out_buf, 0, sizeof(*out_buf));
    if (width == 0u || height == 0u) {
        return false;
    }
    if (width > UINT32_MAX / 4u) {
        return false;
    }
    uint32_t stride = width * 4u;
    if ((size_t)height > SIZE_MAX / (size_t)stride) {
        return false;
    }
    size_t total_bytes = (size_t)stride * (size_t)height;
    if (total_bytes == 0u || total_bytes > SCRY_MAX_ALLOC_BYTES) {
        return false;
    }
    uint8_t *rgba = (uint8_t *)calloc(1u, total_bytes);
    if (rgba == NULL) {
        return false;
    }
    out_buf->width = width;
    out_buf->height = height;
    out_buf->stride_bytes = stride;
    out_buf->rgba = rgba;
    return true;
}

void scry_image_buffer_free(ScryImageBuffer *buf) {
    if (buf == NULL) {
        return;
    }
    free(buf->rgba);
    memset(buf, 0, sizeof(*buf));
}

ScryFrameView scry_image_buffer_as_view(const ScryImageBuffer *buf, double backing_scale) {
    ScryFrameView view;
    memset(&view, 0, sizeof(view));
    if (buf == NULL || buf->rgba == NULL || buf->width == 0u || buf->height == 0u) {
        return view;
    }
    view.width = buf->width;
    view.height = buf->height;
    view.stride_bytes = buf->stride_bytes;
    view.backing_scale = (isfinite(backing_scale) && backing_scale > 0.0) ? backing_scale : 1.0;
    view.capture_ns = 0u;
    view.display_time_ns = 0u;
    view.rgba = buf->rgba;
    return view;
}

bool scry_evidence_write_png(const ScryFrameView *frame, const char *png_path) {
    if (!scry_validate_frame(frame) || png_path == NULL || png_path[0] == '\0') {
        return false;
    }
    size_t total_bytes = (size_t)frame->stride_bytes * (size_t)frame->height;
    CGColorSpaceRef cs = scry_create_srgb_colorspace();
    if (cs == NULL) {
        return false;
    }
    CGDataProviderRef provider = CGDataProviderCreateWithData(NULL, frame->rgba, total_bytes, NULL);
    if (provider == NULL) {
        CGColorSpaceRelease(cs);
        return false;
    }
    CGBitmapInfo bitmap_info = (CGBitmapInfo)kCGImageAlphaLast | (CGBitmapInfo)kCGBitmapByteOrder32Big;
    CGImageRef image = CGImageCreate(
        (size_t)frame->width,
        (size_t)frame->height,
        8u,
        32u,
        (size_t)frame->stride_bytes,
        cs,
        bitmap_info,
        provider,
        NULL,
        false,
        kCGRenderingIntentDefault
    );
    if (image == NULL) {
        CGDataProviderRelease(provider);
        CGColorSpaceRelease(cs);
        return false;
    }
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(
        kCFAllocatorDefault,
        (const UInt8 *)png_path,
        (CFIndex)strlen(png_path),
        false
    );
    if (url == NULL) {
        CGImageRelease(image);
        CGDataProviderRelease(provider);
        CGColorSpaceRelease(cs);
        return false;
    }
    CGImageDestinationRef dest = CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1u, NULL);
    bool ok = false;
    if (dest != NULL) {
        CGImageDestinationAddImage(dest, image, NULL);
        ok = CGImageDestinationFinalize(dest);
        CFRelease(dest);
    }
    CFRelease(url);
    CGImageRelease(image);
    CGDataProviderRelease(provider);
    CGColorSpaceRelease(cs);
    return ok;
}

static bool scry_try_copy_exact_srgb_straight_rgba(CGImageRef image, ScryImageBuffer *dst) {
    if (CGImageGetBitsPerComponent(image) != 8u || CGImageGetBitsPerPixel(image) != 32u) {
        return false;
    }
    CGImageAlphaInfo alpha_info = CGImageGetAlphaInfo(image);
    if (alpha_info != kCGImageAlphaLast) {
        return false;
    }
    CGBitmapInfo byte_order = CGImageGetBitmapInfo(image) & kCGBitmapByteOrderMask;
    if (byte_order != kCGBitmapByteOrderDefault && byte_order != kCGBitmapByteOrder32Big) {
        return false;
    }
    CGColorSpaceRef img_cs = CGImageGetColorSpace(image);
    if (img_cs == NULL) {
        return false;
    }
    CFStringRef cs_name = CGColorSpaceGetName(img_cs);
    if (cs_name == NULL || !CFEqual(cs_name, kCGColorSpaceSRGB)) {
        return false;
    }
    CGDataProviderRef provider = CGImageGetDataProvider(image);
    if (provider == NULL) {
        return false;
    }
    CFDataRef raw = CGDataProviderCopyData(provider);
    if (raw == NULL) {
        return false;
    }
    size_t src_stride = CGImageGetBytesPerRow(image);
    size_t row_bytes = (size_t)dst->width * 4u;
    CFIndex raw_len = CFDataGetLength(raw);
    bool copied = false;
    if (src_stride >= row_bytes && raw_len >= 0
        && (size_t)dst->height <= SIZE_MAX / src_stride
        && (size_t)raw_len >= (size_t)dst->height * src_stride) {
        const uint8_t *src_bytes = CFDataGetBytePtr(raw);
        for (uint32_t y = 0u; y < dst->height; ++y) {
            memcpy(
                dst->rgba + (size_t)y * (size_t)dst->stride_bytes,
                src_bytes + (size_t)y * src_stride,
                row_bytes
            );
        }
        copied = true;
    }
    CFRelease(raw);
    return copied;
}

bool scry_evidence_read_png(const char *png_path, ScryImageBuffer *out_buf) {
    if (out_buf == NULL) {
        return false;
    }
    memset(out_buf, 0, sizeof(*out_buf));
    if (png_path == NULL || png_path[0] == '\0') {
        return false;
    }
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(
        kCFAllocatorDefault,
        (const UInt8 *)png_path,
        (CFIndex)strlen(png_path),
        false
    );
    if (url == NULL) {
        return false;
    }
    CGImageSourceRef src = CGImageSourceCreateWithURL(url, NULL);
    CFRelease(url);
    if (src == NULL) {
        return false;
    }
    CGImageRef image = CGImageSourceCreateImageAtIndex(src, 0u, NULL);
    CFRelease(src);
    if (image == NULL) {
        return false;
    }
    size_t w = CGImageGetWidth(image);
    size_t h = CGImageGetHeight(image);
    if (w == 0u || h == 0u || w > UINT32_MAX || h > UINT32_MAX) {
        CGImageRelease(image);
        return false;
    }
    ScryImageBuffer tmp;
    if (!scry_image_buffer_alloc((uint32_t)w, (uint32_t)h, &tmp)) {
        CGImageRelease(image);
        return false;
    }
    if (scry_try_copy_exact_srgb_straight_rgba(image, &tmp)) {
        CGImageRelease(image);
        *out_buf = tmp;
        return true;
    }
    CGColorSpaceRef cs = scry_create_srgb_colorspace();
    if (cs == NULL) {
        scry_image_buffer_free(&tmp);
        CGImageRelease(image);
        return false;
    }
    CGBitmapInfo bitmap_info = (CGBitmapInfo)kCGImageAlphaPremultipliedLast | (CGBitmapInfo)kCGBitmapByteOrder32Big;
    CGContextRef ctx = CGBitmapContextCreate(
        tmp.rgba,
        w,
        h,
        8u,
        (size_t)tmp.stride_bytes,
        cs,
        bitmap_info
    );
    CGColorSpaceRelease(cs);
    if (ctx == NULL) {
        scry_image_buffer_free(&tmp);
        CGImageRelease(image);
        return false;
    }
    CGContextSetBlendMode(ctx, kCGBlendModeCopy);
    CGContextDrawImage(ctx, CGRectMake(0.0, 0.0, (CGFloat)w, (CGFloat)h), image);
    CGContextRelease(ctx);
    CGImageRelease(image);
    for (uint32_t y = 0u; y < tmp.height; ++y) {
        uint8_t *row = tmp.rgba + (size_t)y * (size_t)tmp.stride_bytes;
        for (uint32_t x = 0u; x < tmp.width; ++x) {
            uint8_t *p = row + (size_t)x * 4u;
            uint8_t a = p[3];
            if (a > 0u && a < 255u) {
                uint32_t r = ((uint32_t)p[0] * 255u + (uint32_t)a / 2u) / (uint32_t)a;
                uint32_t g = ((uint32_t)p[1] * 255u + (uint32_t)a / 2u) / (uint32_t)a;
                uint32_t b = ((uint32_t)p[2] * 255u + (uint32_t)a / 2u) / (uint32_t)a;
                p[0] = (uint8_t)(r > 255u ? 255u : r);
                p[1] = (uint8_t)(g > 255u ? 255u : g);
                p[2] = (uint8_t)(b > 255u ? 255u : b);
            }
        }
    }
    *out_buf = tmp;
    return true;
}

bool scry_evidence_compose_filmstrip(
    const ScryFilmstripItem *items,
    size_t item_count,
    uint32_t gap_px,
    const char *out_png_path,
    ScryImageBuffer *out_image
) {
    if (out_image != NULL) {
        memset(out_image, 0, sizeof(*out_image));
    }
    if (items == NULL || item_count == 0u) {
        return false;
    }
    uint32_t total_w = 0u;
    uint32_t max_h = 0u;
    for (size_t i = 0u; i < item_count; ++i) {
        if (!scry_validate_frame(&items[i].frame)) {
            return false;
        }
        uint32_t col_w = items[i].frame.width;
        if (items[i].repeat_count > 1u) {
            char badge[32];
            snprintf(badge, sizeof(badge), "x%u", items[i].repeat_count);
            uint32_t min_badge_w = scry_measure_text_width(badge) + 12u;
            if (min_badge_w > col_w) {
                col_w = min_badge_w;
            }
        }
        if (i > 0u) {
            if (!scry_add_u32_checked(total_w, gap_px, &total_w)) {
                return false;
            }
        }
        if (!scry_add_u32_checked(total_w, col_w, &total_w)) {
            return false;
        }
        if (items[i].frame.height > max_h) {
            max_h = items[i].frame.height;
        }
    }
    uint32_t total_h = 0u;
    if (!scry_add_u32_checked(SCRY_FILMSTRIP_HEADER_H, max_h, &total_h)) {
        return false;
    }
    ScryImageBuffer canvas;
    if (!scry_image_buffer_alloc(total_w, total_h, &canvas)) {
        return false;
    }
    scry_fill_rect(&canvas, 0, 0, (int32_t)total_w, (int32_t)total_h, 24u, 26u, 32u, 255u);
    uint32_t cursor_x = 0u;
    for (size_t i = 0u; i < item_count; ++i) {
        const ScryFilmstripItem *item = &items[i];
        uint32_t tile_w = item->frame.width;
        char badge[32];
        uint32_t pill_w = 0u;
        if (item->repeat_count > 1u) {
            snprintf(badge, sizeof(badge), "x%u", item->repeat_count);
            pill_w = scry_measure_text_width(badge) + 8u;
            if (pill_w + 4u > tile_w) {
                tile_w = pill_w + 4u;
            }
        }
        scry_fill_rect(
            &canvas,
            (int32_t)cursor_x,
            0,
            (int32_t)tile_w,
            (int32_t)(SCRY_FILMSTRIP_HEADER_H - 1u),
            34u,
            38u,
            46u,
            255u
        );
        scry_fill_rect(
            &canvas,
            (int32_t)cursor_x,
            (int32_t)(SCRY_FILMSTRIP_HEADER_H - 1u),
            (int32_t)tile_w,
            1,
            68u,
            74u,
            88u,
            255u
        );
        char fallback_label[32];
        const char *label = item->label;
        if (label[0] == '\0') {
            snprintf(fallback_label, sizeof(fallback_label), "F%zu", i);
            label = fallback_label;
        }
        int32_t label_max_x = (int32_t)(cursor_x + tile_w) - 2;
        if (item->repeat_count > 1u) {
            int32_t pill_x = (int32_t)(cursor_x + tile_w - pill_w - 2u);
            scry_fill_rect(&canvas, pill_x, 3, (int32_t)pill_w, 13, 245u, 166u, 35u, 255u);
            scry_fill_rect(&canvas, pill_x + 1, 4, (int32_t)pill_w - 2, 11, 16u, 18u, 24u, 255u);
            scry_draw_text(
                &canvas,
                pill_x + 4,
                6,
                badge,
                255u,
                224u,
                128u,
                255u,
                pill_x + (int32_t)pill_w - 1
            );
            label_max_x = pill_x - 2;
        }
        if (label_max_x > (int32_t)cursor_x + 4) {
            scry_draw_text(
                &canvas,
                (int32_t)cursor_x + 4,
                6,
                label,
                236u,
                240u,
                248u,
                255u,
                label_max_x
            );
        }
        scry_blit_frame_1to1(&canvas, cursor_x, SCRY_FILMSTRIP_HEADER_H, &item->frame);
        if (i + 1u < item_count) {
            cursor_x += tile_w + gap_px;
        }
    }
    return scry_finalize_output(&canvas, out_png_path, out_image);
}

bool scry_evidence_compose_loupe(
    const ScryFrameView *frame,
    ScryRect crop_px,
    uint32_t scale,
    bool draw_grid,
    bool draw_ruler,
    const char *out_png_path,
    ScryImageBuffer *out_image
) {
    if (out_image != NULL) {
        memset(out_image, 0, sizeof(*out_image));
    }
    if (!scry_validate_frame(frame) || scale < 1u || scale > 32u) {
        return false;
    }
    if (!isfinite(crop_px.x) || !isfinite(crop_px.y) || !isfinite(crop_px.w) || !isfinite(crop_px.h)) {
        return false;
    }
    if (crop_px.w <= 0.0 || crop_px.h <= 0.0) {
        return false;
    }
    double x0_d = floor(crop_px.x);
    double y0_d = floor(crop_px.y);
    double x1_d = ceil(crop_px.x + crop_px.w);
    double y1_d = ceil(crop_px.y + crop_px.h);
    if (x1_d <= 0.0 || y1_d <= 0.0 || x0_d >= (double)frame->width || y0_d >= (double)frame->height) {
        return false;
    }
    uint32_t x0 = (x0_d < 0.0) ? 0u : (uint32_t)x0_d;
    uint32_t y0 = (y0_d < 0.0) ? 0u : (uint32_t)y0_d;
    uint32_t x1 = (x1_d > (double)frame->width) ? frame->width : (uint32_t)x1_d;
    uint32_t y1 = (y1_d > (double)frame->height) ? frame->height : (uint32_t)y1_d;
    if (x1 <= x0 || y1 <= y0) {
        return false;
    }
    uint32_t crop_w = x1 - x0;
    uint32_t crop_h = y1 - y0;
    uint32_t zoom_w = 0u;
    uint32_t zoom_h = 0u;
    if (!scry_mul_u32_checked(crop_w, scale, &zoom_w) || !scry_mul_u32_checked(crop_h, scale, &zoom_h)) {
        return false;
    }
    uint32_t ruler_left = draw_ruler ? SCRY_LOUPE_RULER_LEFT : 0u;
    uint32_t ruler_top = draw_ruler ? SCRY_LOUPE_RULER_TOP : 0u;
    uint32_t total_w = 0u;
    uint32_t total_h = 0u;
    if (!scry_add_u32_checked(ruler_left, zoom_w, &total_w)
        || !scry_add_u32_checked(ruler_top, zoom_h, &total_h)) {
        return false;
    }
    ScryImageBuffer canvas;
    if (!scry_image_buffer_alloc(total_w, total_h, &canvas)) {
        return false;
    }
    if (draw_ruler) {
        scry_fill_rect(&canvas, 0, 0, (int32_t)total_w, (int32_t)ruler_top, 30u, 34u, 42u, 255u);
        scry_fill_rect(&canvas, 0, 0, (int32_t)ruler_left, (int32_t)total_h, 30u, 34u, 42u, 255u);
        scry_fill_rect(&canvas, 0, (int32_t)(ruler_top - 1u), (int32_t)total_w, 1, 78u, 86u, 102u, 255u);
        scry_fill_rect(&canvas, (int32_t)(ruler_left - 1u), 0, 1, (int32_t)total_h, 78u, 86u, 102u, 255u);
        char scale_lbl[16];
        snprintf(scale_lbl, sizeof(scale_lbl), "%ux", scale);
        scry_draw_text(&canvas, 4, 6, scale_lbl, 245u, 196u, 96u, 255u, (int32_t)(ruler_left - 2u));
    }
    for (uint32_t cy = 0u; cy < crop_h; ++cy) {
        const uint8_t *src_row = frame->rgba + (size_t)(y0 + cy) * (size_t)frame->stride_bytes;
        uint32_t dst_y0 = ruler_top + cy * scale;
        for (uint32_t cx = 0u; cx < crop_w; ++cx) {
            const uint8_t *sp = src_row + (size_t)(x0 + cx) * 4u;
            uint32_t dst_x0 = ruler_left + cx * scale;
            for (uint32_t dy = 0u; dy < scale; ++dy) {
                uint8_t *dst_row = canvas.rgba
                    + (size_t)(dst_y0 + dy) * (size_t)canvas.stride_bytes
                    + (size_t)dst_x0 * 4u;
                for (uint32_t dx = 0u; dx < scale; ++dx) {
                    dst_row[0] = sp[0];
                    dst_row[1] = sp[1];
                    dst_row[2] = sp[2];
                    dst_row[3] = sp[3];
                    dst_row += 4;
                }
            }
        }
    }
    if (draw_grid && scale >= 4u) {
        for (uint32_t cx = 1u; cx < crop_w; ++cx) {
            uint32_t gx = ruler_left + cx * scale;
            for (uint32_t y = ruler_top; y < total_h; ++y) {
                scry_blend_grid_pixel(&canvas, gx, y);
            }
        }
        for (uint32_t cy = 1u; cy < crop_h; ++cy) {
            uint32_t gy = ruler_top + cy * scale;
            for (uint32_t x = ruler_left; x < total_w; ++x) {
                if ((x - ruler_left) % scale == 0u && x > ruler_left) {
                    continue;
                }
                scry_blend_grid_pixel(&canvas, x, gy);
            }
        }
    }
    if (draw_ruler) {
        uint32_t step_x = scry_choose_ruler_step(scale, 30u);
        uint32_t step_y = scry_choose_ruler_step(scale, 12u);
        for (uint32_t cx = 0u; cx < crop_w; ++cx) {
            uint32_t px = ruler_left + cx * scale;
            bool major = (cx % step_x == 0u);
            if (major) {
                scry_fill_rect(&canvas, (int32_t)px, (int32_t)(ruler_top - 6u), 1, 5, 190u, 200u, 218u, 255u);
                char num[16];
                snprintf(num, sizeof(num), "%u", x0 + cx);
                scry_draw_text(&canvas, (int32_t)px + 2, 4, num, 196u, 206u, 224u, 255u, (int32_t)total_w - 1);
            } else if (scale >= 4u) {
                scry_fill_rect(&canvas, (int32_t)px, (int32_t)(ruler_top - 4u), 1, 3, 112u, 122u, 140u, 255u);
            }
        }
        for (uint32_t cy = 0u; cy < crop_h; ++cy) {
            uint32_t py = ruler_top + cy * scale;
            bool major = (cy % step_y == 0u);
            if (major) {
                scry_fill_rect(&canvas, (int32_t)(ruler_left - 6u), (int32_t)py, 5, 1, 190u, 200u, 218u, 255u);
                char num[16];
                snprintf(num, sizeof(num), "%u", y0 + cy);
                uint32_t tw = scry_measure_text_width(num);
                int32_t tx = ((int32_t)ruler_left - 8) - (int32_t)tw;
                if (tx < 2) {
                    tx = 2;
                }
                scry_draw_text(&canvas, tx, (int32_t)py + 1, num, 196u, 206u, 224u, 255u, (int32_t)(ruler_left - 7u));
            } else if (scale >= 4u) {
                scry_fill_rect(&canvas, (int32_t)(ruler_left - 4u), (int32_t)py, 3, 1, 112u, 122u, 140u, 255u);
            }
        }
    }
    return scry_finalize_output(&canvas, out_png_path, out_image);
}

bool scry_evidence_compose_3up_diff(
    const ScryFrameView *before_frame,
    const ScryFrameView *after_frame,
    const ScryFloatMapView *delta_e_map,
    double max_delta_e_scale,
    const char *out_png_path,
    ScryImageBuffer *out_image
) {
    if (out_image != NULL) {
        memset(out_image, 0, sizeof(*out_image));
    }
    if (!scry_validate_frame(before_frame) || !scry_validate_frame(after_frame)) {
        return false;
    }
    if (before_frame->width != after_frame->width || before_frame->height != after_frame->height) {
        return false;
    }
    uint32_t w = before_frame->width;
    uint32_t h = before_frame->height;
    if (delta_e_map != NULL) {
        if (delta_e_map->data == NULL
            || delta_e_map->width != w
            || delta_e_map->height != h
            || delta_e_map->stride_floats < w
            || (size_t)delta_e_map->height > SIZE_MAX / (size_t)delta_e_map->stride_floats) {
            return false;
        }
    }
    double de_scale = (isfinite(max_delta_e_scale) && max_delta_e_scale > 0.0) ? max_delta_e_scale : 0.25;
    uint32_t panels_w = 0u;
    uint32_t total_w = 0u;
    uint32_t total_h = 0u;
    if (!scry_mul_u32_checked(w, 3u, &panels_w)
        || !scry_add_u32_checked(panels_w, 2u * SCRY_DIFF_SEP_W, &total_w)
        || !scry_add_u32_checked(SCRY_DIFF_HEADER_H, h, &total_h)) {
        return false;
    }
    ScryImageBuffer canvas;
    if (!scry_image_buffer_alloc(total_w, total_h, &canvas)) {
        return false;
    }
    scry_fill_rect(&canvas, 0, 0, (int32_t)total_w, (int32_t)total_h, 24u, 26u, 32u, 255u);
    scry_fill_rect(&canvas, 0, 0, (int32_t)total_w, (int32_t)(SCRY_DIFF_HEADER_H - 1u), 34u, 38u, 46u, 255u);
    scry_fill_rect(&canvas, 0, (int32_t)(SCRY_DIFF_HEADER_H - 1u), (int32_t)total_w, 1, 68u, 74u, 88u, 255u);
    uint32_t x0 = 0u;
    uint32_t sep0 = w;
    uint32_t x1 = w + SCRY_DIFF_SEP_W;
    uint32_t sep1 = x1 + w;
    uint32_t x2 = sep1 + SCRY_DIFF_SEP_W;
    scry_fill_rect(&canvas, (int32_t)sep0, 0, (int32_t)SCRY_DIFF_SEP_W, (int32_t)total_h, 68u, 74u, 88u, 255u);
    scry_fill_rect(&canvas, (int32_t)sep1, 0, (int32_t)SCRY_DIFF_SEP_W, (int32_t)total_h, 68u, 74u, 88u, 255u);
    scry_draw_text(&canvas, (int32_t)x0 + 4, 6, "BEFORE", 236u, 240u, 248u, 255u, (int32_t)(x0 + w) - 2);
    scry_draw_text(&canvas, (int32_t)x1 + 4, 6, "AFTER", 236u, 240u, 248u, 255u, (int32_t)(x1 + w) - 2);
    scry_draw_text(&canvas, (int32_t)x2 + 4, 6, "OKLAB DE", 236u, 240u, 248u, 255u, (int32_t)(x2 + w) - 2);
    scry_blit_frame_1to1(&canvas, x0, SCRY_DIFF_HEADER_H, before_frame);
    scry_blit_frame_1to1(&canvas, x1, SCRY_DIFF_HEADER_H, after_frame);
    for (uint32_t y = 0u; y < h; ++y) {
        const uint8_t *b_row = before_frame->rgba + (size_t)y * (size_t)before_frame->stride_bytes;
        const uint8_t *a_row = after_frame->rgba + (size_t)y * (size_t)after_frame->stride_bytes;
        const float *de_row = (delta_e_map != NULL)
            ? (delta_e_map->data + (size_t)y * (size_t)delta_e_map->stride_floats)
            : NULL;
        uint8_t *dst_row = canvas.rgba
            + (size_t)(SCRY_DIFF_HEADER_H + y) * (size_t)canvas.stride_bytes
            + (size_t)x2 * 4u;
        for (uint32_t x = 0u; x < w; ++x) {
            double de = 0.0;
            if (de_row != NULL) {
                de = (double)de_row[x];
            } else {
                const uint8_t *bp = b_row + (size_t)x * 4u;
                const uint8_t *ap = a_row + (size_t)x * 4u;
                ScryOklab lab0 = scry_srgb_to_oklab(bp[0], bp[1], bp[2]);
                ScryOklab lab1 = scry_srgb_to_oklab(ap[0], ap[1], ap[2]);
                de = scry_oklab_delta_e(lab0, lab1);
            }
            if (!isfinite(de) || de < 0.0) {
                de = 0.0;
            }
            double t = de / de_scale;
            if (t > 1.0) {
                t = 1.0;
            }
            uint8_t rgb[3];
            scry_inferno_color(t, rgb);
            dst_row[0] = rgb[0];
            dst_row[1] = rgb[1];
            dst_row[2] = rgb[2];
            dst_row[3] = 255u;
            dst_row += 4;
        }
    }
    return scry_finalize_output(&canvas, out_png_path, out_image);
}

bool scry_evidence_compose_matrix(
    const ScryMatrixSpec *spec,
    const char *out_png_path,
    ScryImageBuffer *out_image
) {
    if (out_image != NULL) {
        memset(out_image, 0, sizeof(*out_image));
    }
    if (spec == NULL || spec->rows == 0u || spec->cols == 0u || spec->tiles == NULL) {
        return false;
    }
    if ((size_t)spec->rows > SIZE_MAX / (size_t)spec->cols) {
        return false;
    }
    size_t tile_count = (size_t)spec->rows * (size_t)spec->cols;
    uint32_t cell_w = 0u;
    uint32_t cell_h = 0u;
    for (size_t i = 0u; i < tile_count; ++i) {
        if (!scry_validate_frame(&spec->tiles[i])) {
            return false;
        }
        if (spec->tiles[i].width > cell_w) {
            cell_w = spec->tiles[i].width;
        }
        if (spec->tiles[i].height > cell_h) {
            cell_h = spec->tiles[i].height;
        }
    }
    uint32_t col_header_h = (spec->col_labels != NULL) ? SCRY_MATRIX_COL_HEADER_H : 0u;
    uint32_t row_header_w = 0u;
    if (spec->row_labels != NULL) {
        uint32_t max_lbl_w = 0u;
        for (uint32_t r = 0u; r < spec->rows; ++r) {
            if (spec->row_labels[r] != NULL) {
                uint32_t lw = scry_measure_text_width(spec->row_labels[r]);
                if (lw > max_lbl_w) {
                    max_lbl_w = lw;
                }
            }
        }
        if (max_lbl_w > 188u) {
            max_lbl_w = 188u;
        }
        row_header_w = max_lbl_w + 12u;
        if (row_header_w < 48u) {
            row_header_w = 48u;
        }
    }
    uint32_t cells_w = 0u;
    uint32_t gaps_w = 0u;
    uint32_t grid_w = 0u;
    uint32_t total_w = 0u;
    uint32_t cells_h = 0u;
    uint32_t gaps_h = 0u;
    uint32_t grid_h = 0u;
    uint32_t total_h = 0u;
    if (!scry_mul_u32_checked(spec->cols, cell_w, &cells_w)
        || !scry_mul_u32_checked(spec->cols - 1u, spec->gap_px, &gaps_w)
        || !scry_add_u32_checked(cells_w, gaps_w, &grid_w)
        || !scry_add_u32_checked(row_header_w, grid_w, &total_w)
        || !scry_mul_u32_checked(spec->rows, cell_h, &cells_h)
        || !scry_mul_u32_checked(spec->rows - 1u, spec->gap_px, &gaps_h)
        || !scry_add_u32_checked(cells_h, gaps_h, &grid_h)
        || !scry_add_u32_checked(col_header_h, grid_h, &total_h)) {
        return false;
    }
    ScryImageBuffer canvas;
    if (!scry_image_buffer_alloc(total_w, total_h, &canvas)) {
        return false;
    }
    scry_fill_rect(&canvas, 0, 0, (int32_t)total_w, (int32_t)total_h, 24u, 26u, 32u, 255u);
    if (col_header_h > 0u) {
        scry_fill_rect(&canvas, 0, 0, (int32_t)total_w, (int32_t)(col_header_h - 1u), 34u, 38u, 46u, 255u);
        scry_fill_rect(&canvas, 0, (int32_t)(col_header_h - 1u), (int32_t)total_w, 1, 68u, 74u, 88u, 255u);
        for (uint32_t c = 0u; c < spec->cols; ++c) {
            if (spec->col_labels[c] != NULL) {
                uint32_t cx = row_header_w + c * (cell_w + spec->gap_px);
                scry_draw_text(
                    &canvas,
                    (int32_t)cx + 4,
                    7,
                    spec->col_labels[c],
                    236u,
                    240u,
                    248u,
                    255u,
                    (int32_t)(cx + cell_w) - 2
                );
            }
        }
    }
    if (row_header_w > 0u) {
        scry_fill_rect(
            &canvas,
            0,
            (int32_t)col_header_h,
            (int32_t)(row_header_w - 1u),
            (int32_t)(total_h - col_header_h),
            34u,
            38u,
            46u,
            255u
        );
        scry_fill_rect(&canvas, (int32_t)(row_header_w - 1u), 0, 1, (int32_t)total_h, 68u, 74u, 88u, 255u);
        for (uint32_t r = 0u; r < spec->rows; ++r) {
            if (spec->row_labels[r] != NULL) {
                uint32_t cy = col_header_h + r * (cell_h + spec->gap_px);
                uint32_t text_y = cy + ((cell_h >= 7u) ? ((cell_h - 7u) / 2u) : 0u);
                scry_draw_text(
                    &canvas,
                    6,
                    (int32_t)text_y,
                    spec->row_labels[r],
                    236u,
                    240u,
                    248u,
                    255u,
                    (int32_t)(row_header_w - 4u)
                );
            }
        }
    }
    for (uint32_t r = 0u; r < spec->rows; ++r) {
        uint32_t cy = col_header_h + r * (cell_h + spec->gap_px);
        for (uint32_t c = 0u; c < spec->cols; ++c) {
            uint32_t cx = row_header_w + c * (cell_w + spec->gap_px);
            const ScryFrameView *tile = &spec->tiles[(size_t)r * (size_t)spec->cols + (size_t)c];
            scry_fill_rect(&canvas, (int32_t)cx, (int32_t)cy, (int32_t)cell_w, (int32_t)cell_h, 18u, 20u, 26u, 255u);
            scry_blit_frame_1to1(&canvas, cx, cy, tile);
        }
    }
    return scry_finalize_output(&canvas, out_png_path, out_image);
}
