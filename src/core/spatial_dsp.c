#include "scry/core_spatial.h"

#include <Accelerate/Accelerate.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

ScryEsfConfig scry_esf_default_config(void) {
    return (ScryEsfConfig){.max_rise_px_10_90 = 1.25, .min_edge_contrast = 0.1};
}

ScryInkConfig scry_ink_default_config(void) {
    return (ScryInkConfig){.bg_delta_threshold = 0.08, .edge_margin_px = 1,
                           .max_center_offset_ratio = 0.1, .min_unlabeled_ink_px = 8};
}

ScryContrastConfig scry_contrast_default_config(void) {
    return (ScryContrastConfig){.bg_delta_threshold = 0.08, .erosion_radius_px = 1,
                                .bg_ring_width_px = 2, .min_wcag_ratio = 4.5, .min_apca_lc = 60};
}

static bool nonnegative(double x) {
    return isfinite(x) && x >= 0;
}

static bool valid_frame(const ScryFrameView *f) {
    return f && f->rgba && f->width && f->height && f->stride_bytes >= 4ull * f->width &&
           (size_t)f->width * f->height <= UINT32_MAX &&
           isfinite(f->backing_scale) && f->backing_scale > 0;
}

static bool matching_frames(const ScryFrameView *a, const ScryFrameView *b) {
    return valid_frame(a) && valid_frame(b) && a->width == b->width && a->height == b->height;
}

typedef struct {
    size_t x, y, w, h;
} PixelRect;

static bool finite_rect(ScryRect r) {
    return isfinite(r.x) && isfinite(r.y) && nonnegative(r.w) && nonnegative(r.h) &&
           isfinite(r.x + r.w) && isfinite(r.y + r.h);
}

static bool roi_bounds(const ScryFrameView *f, ScryRect r, PixelRect *bounds) {
    if (!valid_frame(f) || !finite_rect(r) || r.x < 0 || r.y < 0 || r.w == 0 || r.h == 0 ||
        r.x + r.w > f->width || r.y + r.h > f->height) return false;
    size_t x = (size_t)floor(r.x), y = (size_t)floor(r.y);
    *bounds = (PixelRect){x, y, (size_t)ceil(r.x + r.w) - x, (size_t)ceil(r.y + r.h) - y};
    return bounds->w && bounds->h;
}

static const uint8_t *pixel(const ScryFrameView *frame, size_t x, size_t y) {
    return frame->rgba + y * frame->stride_bytes + x * 4;
}

static double luma(const uint8_t *p) {
    return (0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2]) / 255;
}

static void report(ScryFinding *finding, ScryDefectCode code, const ScryFrameView *frame,
                   ScryRect region, double measured, double limit, const char *description) {
    double s = frame->backing_scale;
    *finding = (ScryFinding){
        .code = code, .severity = SCRY_SEVERITY_FAIL,
        .region_pt = {region.x / s, region.y / s, region.w / s, region.h / s},
        .measured_value = measured, .threshold_value = limit
    };
    snprintf(finding->summary, sizeof(finding->summary), "%s: %.5g (threshold %.5g)",
             description, measured, limit);
}

static double linear(uint8_t channel) {
    double x = channel / 255.0;
    return x <= 0.04045 ? x / 12.92 : pow((x + 0.055) / 1.055, 2.4);
}

ScryOklab scry_srgb_to_oklab(uint8_t red, uint8_t green, uint8_t blue) {
    double r = linear(red), g = linear(green), b = linear(blue);
    double l = cbrt(0.4122214708 * r + 0.5363325363 * g + 0.0514459929 * b);
    double m = cbrt(0.2119034982 * r + 0.6806995451 * g + 0.1073969566 * b);
    double s = cbrt(0.0883024619 * r + 0.2817188376 * g + 0.6299787005 * b);
    return (ScryOklab){
        0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * s,
        1.9779984951 * l - 2.4285922050 * m + 0.4505937099 * s,
        0.0259040371 * l + 0.7827717662 * m - 0.8086757660 * s
    };
}

double scry_oklab_delta_e(ScryOklab x, ScryOklab y) {
    double dl = x.L - y.L, da = x.a - y.a, db = x.b - y.b;
    return sqrt(dl * dl + da * da + db * db);
}

static double pixel_delta_e(const uint8_t *a, const uint8_t *b) {
    if (!memcmp(a, b, 3)) return 0;
    return scry_oklab_delta_e(scry_srgb_to_oklab(a[0], a[1], a[2]),
                              scry_srgb_to_oklab(b[0], b[1], b[2]));
}

static double crossing(const double *profile, size_t low, size_t high, double fraction) {
    double step = profile[high] - profile[low];
    double target = profile[low] + fraction * step;
    size_t i = low;
    while (i + 1 < high && (target - profile[i + 1]) * step > 0) ++i;
    return i + 0.5 + (target - profile[i]) / (profile[i + 1] - profile[i]);
}

static double half_width(const double *lsf, size_t n, size_t peak, int direction) {
    double sign = copysign(1, lsf[peak]);
    double half = 0.5 * sign * lsf[peak];
    size_t i = peak;
    double next = 0;
    while ((direction > 0 && i + 1 < n) || (direction < 0 && i > 0)) {
        next = sign * lsf[i + direction];
        if (next < half) break;
        i += direction;
        next = 0;
    }
    double current = sign * lsf[i];
    return fabs((double)i - peak) + (current - half) / (current - next);
}

bool scry_spatial_measure_esf(
    const ScryFrameView *frame, ScryRect roi, const ScryEsfConfig *cfg,
    ScryEsfResult *out, ScryFinding *finding
) {
    PixelRect r;
    if (!cfg || !out || !roi_bounds(frame, roi, &r) || !nonnegative(cfg->min_edge_contrast) ||
        !nonnegative(cfg->max_rise_px_10_90)) return false;
    *out = (ScryEsfResult){0};
    if (finding) *finding = (ScryFinding){0};
    size_t n = cfg->horizontal_edge ? r.h : r.w;
    if (n < 2) return true;
    double *profile = calloc(2 * n, sizeof(double));
    if (!profile) return false;
    double *lsf = profile + n;
    for (size_t y = 0; y < r.h; ++y) {
        for (size_t x = 0; x < r.w; ++x) {
            profile[cfg->horizontal_edge ? y : x] += luma(pixel(frame, r.x + x, r.y + y));
        }
    }
    double samples = cfg->horizontal_edge ? r.w : r.h;
    vDSP_vsdivD(profile, 1, &samples, profile, 1, n);
    vDSP_vsubD(profile, 1, profile + 1, 1, lsf, 1, n - 1);
    vDSP_Length peak;
    double amplitude;
    vDSP_maxmgviD(lsf, 1, &amplitude, &peak, n - 1);
    size_t start = peak, end = peak + 1;
    while (start && lsf[start - 1] * lsf[peak] > 0) --start;
    while (end + 1 < n && lsf[end] * lsf[peak] > 0) ++end;
    out->edge_contrast = fabs(profile[end] - profile[start]);
    if (amplitude > 0 && out->edge_contrast >= cfg->min_edge_contrast) {
        out->edge_found = true;
        out->rise_width_px = crossing(profile, start, end, 0.9) - crossing(profile, start, end, 0.1);
        out->edge_center_px = (cfg->horizontal_edge ? r.y : r.x) + crossing(profile, start, end, 0.5);
        out->subpixel_offset = out->edge_center_px - round(out->edge_center_px);
        out->lsf_fwhm_px = half_width(lsf, n - 1, peak, -1) + half_width(lsf, n - 1, peak, 1);
        out->is_blurry = out->rise_width_px > cfg->max_rise_px_10_90;
        if (out->is_blurry && finding) {
            report(finding, SCRY_DEFECT_SUBPIXEL_BLUR, frame, roi, out->rise_width_px,
                   cfg->max_rise_px_10_90, "Blurry edge, 10%-90% rise in px");
        }
    }
    free(profile);
    return true;
}

static void border_median(const ScryFrameView *frame, PixelRect r, double rgb[3]) {
    uint32_t hist[3][256] = {0};
    size_t count = 0;
    for (size_t y = 0; y < r.h; ++y) {
        size_t step = y && y + 1 < r.h && r.w > 1 ? r.w - 1 : 1;
        for (size_t x = 0; x < r.w; x += step) {
            const uint8_t *p = pixel(frame, r.x + x, r.y + y);
            for (size_t c = 0; c < 3; ++c) ++hist[c][p[c]];
            ++count;
        }
    }
    for (size_t c = 0; c < 3; ++c) {
        size_t cumulative = 0;
        for (size_t v = 0; v < 256; ++v) {
            cumulative += hist[c][v];
            if (cumulative > count / 2) {
                rgb[c] = v;
                break;
            }
        }
    }
}

static uint8_t *ink_mask(const ScryFrameView *frame, PixelRect r, double threshold) {
    uint8_t *mask = malloc(r.w * r.h);
    if (!mask) return NULL;
    double bg[3];
    border_median(frame, r, bg);
    double radius = threshold * 255;
    for (size_t y = 0; y < r.h; ++y) {
        for (size_t x = 0; x < r.w; ++x) {
            const uint8_t *p = pixel(frame, r.x + x, r.y + y);
            double dr = p[0] - bg[0], dg = p[1] - bg[1], db = p[2] - bg[2];
            mask[y * r.w + x] = dr * dr + dg * dg + db * db > radius * radius ? 255 : 0;
        }
    }
    return mask;
}

typedef struct {
    size_t first, last;
    double offset;
} Projection;

static Projection measure_projection(const uint32_t *bins, size_t n, uint32_t count) {
    Projection p = {.first = n};
    double sum = 0;
    for (size_t i = 0; i < n; ++i) {
        if (!bins[i]) continue;
        if (i < p.first) p.first = i;
        p.last = i;
        sum += (i + 0.5) * bins[i];
    }
    p.offset = sum / count - 0.5 * n;
    return p;
}

bool scry_spatial_analyze_ink(
    const ScryFrameView *frame, ScryRect container, const ScryInkConfig *cfg,
    ScryInkProfileResult *out, ScryFinding *clip, ScryFinding *center
) {
    PixelRect r;
    if (!cfg || !out || !roi_bounds(frame, container, &r) ||
        !nonnegative(cfg->bg_delta_threshold) || !nonnegative(cfg->max_center_offset_ratio)) return false;
    *out = (ScryInkProfileResult){0};
    if (clip) *clip = (ScryFinding){0};
    if (center) *center = (ScryFinding){0};
    uint8_t *mask = ink_mask(frame, r, cfg->bg_delta_threshold);
    uint32_t *bins = calloc(r.w + r.h, sizeof(uint32_t));
    if (!mask || !bins) {
        free(mask);
        free(bins);
        return false;
    }
    for (size_t y = 0; y < r.h; ++y) {
        for (size_t x = 0; x < r.w; ++x) {
            if (!mask[y * r.w + x]) continue;
            ++bins[x];
            ++bins[r.w + y];
            ++out->ink_pixel_count;
        }
    }
    free(mask);
    if (!out->ink_pixel_count) {
        free(bins);
        return true;
    }
    Projection x = measure_projection(bins, r.w, out->ink_pixel_count);
    Projection y = measure_projection(bins + r.w, r.h, out->ink_pixel_count);
    free(bins);
    out->has_ink = true;
    out->ink_bbox_px = (ScryRect){r.x + x.first, r.y + y.first,
                                  x.last - x.first + 1, y.last - y.first + 1};
    out->center_offset_x_px = x.offset;
    out->center_offset_y_px = y.offset;
    out->center_offset_ratio = hypot(x.offset / r.w, y.offset / r.h);
    out->optically_off_center = out->center_offset_ratio > cfg->max_center_offset_ratio;
    size_t right = r.w - x.last - 1, bottom = r.h - y.last - 1;
    out->clipped_top = y.first <= cfg->edge_margin_px;
    out->clipped_bottom = bottom <= cfg->edge_margin_px;
    out->clipped_left = x.first <= cfg->edge_margin_px;
    out->clipped_right = right <= cfg->edge_margin_px;
    double margin = fmin(fmin(x.first, right), fmin(y.first, bottom));
    if (clip && margin <= cfg->edge_margin_px) {
        report(clip, SCRY_DEFECT_CLIPPED_GLYPH, frame, out->ink_bbox_px, margin,
               cfg->edge_margin_px, "Ink at container edge, clearance in px");
    }
    if (center && out->optically_off_center) {
        report(center, SCRY_DEFECT_ALIGNMENT_DRIFT, frame, out->ink_bbox_px, out->center_offset_ratio,
               cfg->max_center_offset_ratio, "Optical center offset ratio");
    }
    return true;
}

static void mask_box(uint8_t *mask, size_t w, size_t h, ScryRect box) {
    if (!box.w || !box.h) return;
    size_t left = (size_t)fmin(w, fmax(0, floor(box.x)));
    size_t right = (size_t)fmin(w, fmax(0, ceil(box.x + box.w)));
    size_t top = (size_t)fmin(h, fmax(0, floor(box.y)));
    size_t bottom = (size_t)fmin(h, fmax(0, ceil(box.y + box.h)));
    for (size_t y = top; y < bottom; ++y) memset(mask + y * w + left, 0, right - left);
}

static size_t connected_ink(uint8_t *mask, size_t w, size_t h, size_t seed,
                            uint32_t *queue, ScryRect *box) {
    size_t count = 1, left = w, top = h, right = 0, bottom = 0;
    queue[0] = (uint32_t)seed;
    mask[seed] = 0;
    for (size_t i = 0; i < count; ++i) {
        size_t x = queue[i] % w, y = queue[i] / w;
        if (x < left) left = x;
        if (x > right) right = x;
        if (y < top) top = y;
        if (y > bottom) bottom = y;
        for (size_t yy = y ? y - 1 : 0; yy <= y + 1 && yy < h; ++yy) {
            for (size_t xx = x ? x - 1 : 0; xx <= x + 1 && xx < w; ++xx) {
                size_t neighbor = yy * w + xx;
                if (!mask[neighbor]) continue;
                mask[neighbor] = 0;
                queue[count++] = (uint32_t)neighbor;
            }
        }
    }
    *box = (ScryRect){left, top, right - left + 1, bottom - top + 1};
    return count;
}

bool scry_spatial_detect_unlabeled_ink(
    const ScryFrameView *frame, const ScryRect *boxes, size_t box_count, const ScryInkConfig *cfg,
    ScryUnlabeledInkResult *out, ScryFinding *finding
) {
    if (!valid_frame(frame) || !cfg || !out || (box_count && !boxes) ||
        !nonnegative(cfg->bg_delta_threshold) || !cfg->min_unlabeled_ink_px) return false;
    for (size_t i = 0; i < box_count; ++i) {
        if (!finite_rect(boxes[i])) return false;
    }
    *out = (ScryUnlabeledInkResult){0};
    if (finding) *finding = (ScryFinding){0};
    size_t w = frame->width, h = frame->height;
    uint8_t *mask = ink_mask(frame, (PixelRect){0, 0, w, h}, cfg->bg_delta_threshold);
    if (!mask) return false;
    for (size_t i = 0; i < box_count; ++i) mask_box(mask, w, h, boxes[i]);
    uint32_t *queue = malloc(w * h * sizeof(uint32_t));
    if (!queue) {
        free(mask);
        return false;
    }
    size_t largest = 0;
    for (size_t i = 0; i < w * h; ++i) {
        if (!mask[i]) continue;
        ScryRect box;
        size_t count = connected_ink(mask, w, h, i, queue, &box);
        if (count < cfg->min_unlabeled_ink_px) continue;
        ++out->unlabeled_region_count;
        out->unlabeled_ink_pixels += (uint32_t)count;
        if (count > largest) {
            largest = count;
            out->largest_unlabeled_px = box;
        }
    }
    free(queue);
    free(mask);
    if (finding && largest) {
        report(finding, SCRY_DEFECT_UNLABELED_INK, frame, out->largest_unlabeled_px,
               largest, cfg->min_unlabeled_ink_px, "Unlabeled connected ink in px");
    }
    return true;
}

static bool local_mean(float *src, float *dst, size_t w, size_t h) {
    vImage_Buffer in = {src, h, w, w * sizeof(float)};
    vImage_Buffer out = {dst, h, w, w * sizeof(float)};
    const float box[7] = {1.f/7, 1.f/7, 1.f/7, 1.f/7, 1.f/7, 1.f/7, 1.f/7};
    return vImageSepConvolve_PlanarF(&in, &out, NULL, 0, 0, box, 7, box, 7,
                                     0, 0, kvImageEdgeExtend) == kvImageNoError;
}

static bool local_ssim(float *x, float *y, size_t w, size_t h, ScryPerceptualDiffResult *out) {
    size_t n = w * h;
    float *work = malloc(5 * n * sizeof(float));
    if (!work) return false;
    float *mx = work, *my = mx + n, *xx = my + n, *yy = xx + n, *xy = yy + n;
    vDSP_vmul(x, 1, y, 1, xx, 1, n);
    bool ok = local_mean(x, mx, w, h) && local_mean(y, my, w, h) && local_mean(xx, xy, w, h);
    vDSP_vsq(x, 1, x, 1, n);
    vDSP_vsq(y, 1, y, 1, n);
    if (!ok || !local_mean(x, xx, w, h) || !local_mean(y, yy, w, h)) {
        free(work);
        return false;
    }
    const double c1 = 0.01 * 0.01, c2 = 0.03 * 0.03;
    double sum = 0, minimum = 1;
    for (size_t i = 0; i < n; ++i) {
        double a = mx[i], b = my[i];
        double va = fmax(0, xx[i] - a * a), vb = fmax(0, yy[i] - b * b);
        double bound = sqrt(va * vb);
        double cov = fmin(bound, fmax(-bound, xy[i] - a * b));
        double similarity = (2 * a * b + c1) * (2 * cov + c2) /
                            ((a * a + b * b + c1) * (va + vb + c2));
        sum += similarity;
        minimum = fmin(minimum, similarity);
    }
    free(work);
    out->mean_ssim = sum / n;
    out->min_ssim = minimum;
    return true;
}

bool scry_spatial_perceptual_diff(
    const ScryFrameView *a, const ScryFrameView *b, double threshold,
    ScryFloatMap *map, ScryPerceptualDiffResult *out
) {
    if (!out || !matching_frames(a, b) || !nonnegative(threshold)) return false;
    size_t w = a->width, h = a->height, n = w * h;
    if (map && (!map->data || map->width != w || map->height != h || map->stride_floats < w ||
                map->capacity_floats < h * map->stride_floats ||
                h * map->stride_floats > SIZE_MAX / sizeof(float))) return false;
    *out = (ScryPerceptualDiffResult){0};
    double *deltas = malloc(n * sizeof(double));
    float *planes = malloc(2 * n * sizeof(float));
    if (!planes || !deltas) {
        free(deltas);
        free(planes);
        return false;
    }
    for (size_t y = 0; y < h; ++y) {
        for (size_t x = 0; x < w; ++x) {
            const uint8_t *p = pixel(a, x, y), *q = pixel(b, x, y);
            size_t i = y * w + x;
            double d = pixel_delta_e(p, q);
            deltas[i] = d;
            if (map) map->data[y * map->stride_floats + x] = (float)d;
            if (d > threshold) ++out->differing_pixels;
            planes[i] = (float)luma(p);
            planes[i + n] = (float)luma(q);
        }
    }
    vDSP_meanvD(deltas, 1, &out->mean_delta_e, n);
    vDSP_vsortD(deltas, n, 1);
    out->max_delta_e = deltas[n - 1];
    out->p95_delta_e = deltas[n - n / 20 - 1];
    free(deltas);
    bool ok = local_ssim(planes, planes + n, w, h, out);
    free(planes);
    return ok;
}

static bool morphology(PixelRect r, uint8_t *mask, uint8_t *dst, size_t radius, bool erode) {
    if (!radius) {
        memcpy(dst, mask, r.w * r.h);
        return true;
    }
    size_t kw = 2 * (radius < r.w ? radius : r.w - 1) + 1;
    size_t kh = 2 * (radius < r.h ? radius : r.h - 1) + 1;
    uint8_t *kernel = calloc(kw * kh, 1);
    if (!kernel) return false;
    vImage_Buffer in = {mask, r.h, r.w, r.w}, out = {dst, r.h, r.w, r.w};
    vImage_Error err = erode ?
        vImageErode_Planar8(&in, &out, 0, 0, kernel, kh, kw, kvImageNoFlags) :
        vImageDilate_Planar8(&in, &out, 0, 0, kernel, kh, kw, kvImageNoFlags);
    free(kernel);
    return err == kvImageNoError;
}

static uint32_t mask_average(const ScryFrameView *frame, PixelRect r, const uint8_t *include,
                             const uint8_t *exclude, uint8_t rgb[3]) {
    uint64_t sums[3] = {0};
    uint32_t count = 0;
    for (size_t y = 0; y < r.h; ++y) {
        for (size_t x = 0; x < r.w; ++x) {
            size_t i = y * r.w + x;
            if (!include[i] || (exclude && exclude[i])) continue;
            const uint8_t *p = pixel(frame, r.x + x, r.y + y);
            for (size_t c = 0; c < 3; ++c) sums[c] += p[c];
            ++count;
        }
    }
    if (count) {
        for (size_t c = 0; c < 3; ++c) rgb[c] = (uint8_t)((sums[c] + count / 2) / count);
    }
    return count;
}

static double luminance(const uint8_t rgb[3]) {
    return 0.2126 * linear(rgb[0]) + 0.7152 * linear(rgb[1]) + 0.0722 * linear(rgb[2]);
}

static double apca_luminance(const uint8_t rgb[3]) {
    double y = 0.2126729 * pow(rgb[0] / 255.0, 2.4) +
               0.7151522 * pow(rgb[1] / 255.0, 2.4) +
               0.0721750 * pow(rgb[2] / 255.0, 2.4);
    return y >= 0.022 ? y : y + pow(0.022 - y, 1.414);
}

static double apca_contrast(const uint8_t fg[3], const uint8_t bg[3]) {
    double text = apca_luminance(fg), background = apca_luminance(bg);
    if (fabs(background - text) < 0.0005) return 0;
    if (background > text) {
        double sapc = 1.14 * (pow(background, 0.56) - pow(text, 0.57));
        return sapc < 0.1 ? 0 : (sapc - 0.027) * 100;
    }
    double sapc = 1.14 * (pow(background, 0.65) - pow(text, 0.62));
    return sapc > -0.1 ? 0 : (sapc + 0.027) * 100;
}

bool scry_spatial_measure_contrast(
    const ScryFrameView *frame, ScryRect roi, const ScryContrastConfig *cfg,
    ScryContrastResult *out, ScryFinding *finding
) {
    PixelRect r;
    if (!out || !cfg || !roi_bounds(frame, roi, &r) || !nonnegative(cfg->bg_delta_threshold) ||
        !nonnegative(cfg->min_wcag_ratio) || !nonnegative(cfg->min_apca_lc) || !cfg->bg_ring_width_px) {
        return false;
    }
    *out = (ScryContrastResult){0};
    if (finding) *finding = (ScryFinding){0};
    uint8_t *mask = ink_mask(frame, r, cfg->bg_delta_threshold);
    uint8_t *filtered = malloc(r.w * r.h);
    bool ok = mask && filtered && morphology(r, mask, filtered, cfg->erosion_radius_px, true);
    if (ok) {
        out->core_fg_pixels = mask_average(frame, r, filtered, NULL, out->fg_rgb);
        ok = morphology(r, mask, filtered, cfg->bg_ring_width_px, false);
    }
    if (ok) out->ring_bg_pixels = mask_average(frame, r, filtered, mask, out->bg_rgb);
    free(mask);
    free(filtered);
    if (!ok) return false;
    if (!out->core_fg_pixels || !out->ring_bg_pixels) return true;
    out->valid = true;
    double fg = luminance(out->fg_rgb), bg = luminance(out->bg_rgb);
    out->wcag_ratio = (fmax(fg, bg) + 0.05) / (fmin(fg, bg) + 0.05);
    out->apca_lc = apca_contrast(out->fg_rgb, out->bg_rgb);
    out->fails_wcag = out->wcag_ratio < cfg->min_wcag_ratio;
    out->fails_apca = fabs(out->apca_lc) < cfg->min_apca_lc;
    if (finding && (out->fails_wcag || out->fails_apca)) {
        report(finding, SCRY_DEFECT_LOW_CONTRAST, frame, roi,
               out->fails_wcag ? out->wcag_ratio : fabs(out->apca_lc),
               out->fails_wcag ? cfg->min_wcag_ratio : cfg->min_apca_lc,
               out->fails_wcag ? "Low WCAG contrast ratio" : "Low APCA contrast magnitude");
    }
    return true;
}

static uint8_t srgb_byte(double linear_value) {
    double x = fmax(0, fmin(1, linear_value));
    return (uint8_t)lround(255 * (x <= 0.0031308 ? 12.92 * x : 1.055 * pow(x, 1 / 2.4) - 0.055));
}

void scry_spatial_simulate_cvd_rgb(
    uint8_t red, uint8_t green, uint8_t blue, ScryCvdMode mode, uint8_t rgb[3]
) {
    if (!rgb) return;
    if (mode == SCRY_CVD_NONE || mode > SCRY_CVD_ACHROMATOPSIA || mode < SCRY_CVD_NONE) {
        rgb[0] = red;
        rgb[1] = green;
        rgb[2] = blue;
        return;
    }
    double r = linear(red), g = linear(green), b = linear(blue);
    if (mode == SCRY_CVD_ACHROMATOPSIA) {
        rgb[0] = rgb[1] = rgb[2] = srgb_byte(0.2126 * r + 0.7152 * g + 0.0722 * b);
        return;
    }

    double l = 0.31397088230 * r + 0.63945334232 * g + 0.04658535913 * b;
    double m = 0.15171701048 * r + 0.74819222960 * g + 0.10002011092 * b;
    double s = 0.01775625376 * r + 0.10946593280 * g + 0.87275928544 * b;
    if (mode == SCRY_CVD_DEUTERANOPIA) m = 0.93523980078 * l + 0.06468178554 * s;
    if (mode == SCRY_CVD_PROTANOPIA) l = 1.06924448592 * m - 0.06916064253 * s;
    if (mode == SCRY_CVD_TRITANOPIA) s = -0.82573509976 * l + 1.82585348013 * m;
    rgb[0] = srgb_byte(5.43175886283 * l - 4.67835499613 * m + 0.24621811751 * s);
    rgb[1] = srgb_byte(-1.10519975638 * l + 2.31125196216 * m - 0.20588214076 * s);
    rgb[2] = srgb_byte(0.02811088228 * l - 0.19470808998 * m + 1.16660479722 * s);
}

bool scry_spatial_simulate_cvd_frame(
    const ScryFrameView *src, ScryCvdMode mode, uint8_t *dst, uint32_t stride
) {
    if (!valid_frame(src) || !dst || stride < 4ull * src->width ||
        mode < SCRY_CVD_NONE || mode > SCRY_CVD_ACHROMATOPSIA) return false;
    for (size_t y = 0; y < src->height; ++y) {
        for (size_t x = 0; x < src->width; ++x) {
            const uint8_t *p = pixel(src, x, y);
            uint8_t *q = dst + y * stride + x * 4;
            scry_spatial_simulate_cvd_rgb(p[0], p[1], p[2], mode, q);
            q[3] = p[3];
        }
    }
    return true;
}

typedef struct {
    double aa, ab, bb;
} EdgeSimilarity;

static void add_edge(EdgeSimilarity *edges, double a, double b) {
    a = fabs(a);
    b = fabs(b);
    edges->aa += a * a;
    edges->ab += a * b;
    edges->bb += b * b;
}

bool scry_spatial_check_color_only_signal(
    const ScryFrameView *a, const ScryFrameView *b, double min_delta, double min_shape,
    ScryColorOnlyResult *out, ScryFinding *finding
) {
    if (!out || !matching_frames(a, b) || !nonnegative(min_delta) || !nonnegative(min_shape)) return false;
    *out = (ScryColorOnlyResult){.min_cvd_delta_e = INFINITY};
    if (finding) *finding = (ScryFinding){0};
    double deltas[SCRY_CVD_ACHROMATOPSIA + 1] = {0};
    EdgeSimilarity edges = {0};
    for (size_t y = 0; y < a->height; ++y) {
        for (size_t x = 0; x < a->width; ++x) {
            const uint8_t *p = pixel(a, x, y), *q = pixel(b, x, y);
            if (x) add_edge(&edges, luma(p) - luma(p - 4), luma(q) - luma(q - 4));
            if (y) add_edge(&edges, luma(p) - luma(p - a->stride_bytes),
                            luma(q) - luma(q - b->stride_bytes));
            if (!memcmp(p, q, 3)) continue;
            deltas[SCRY_CVD_NONE] += pixel_delta_e(p, q);
            for (int mode = SCRY_CVD_DEUTERANOPIA; mode <= SCRY_CVD_ACHROMATOPSIA; ++mode) {
                uint8_t lhs[3], rhs[3];
                scry_spatial_simulate_cvd_rgb(p[0], p[1], p[2], mode, lhs);
                scry_spatial_simulate_cvd_rgb(q[0], q[1], q[2], mode, rhs);
                deltas[mode] += pixel_delta_e(lhs, rhs);
            }
        }
    }
    size_t n = (size_t)a->width * a->height;
    out->normal_delta_e = deltas[SCRY_CVD_NONE] / n;
    if (out->normal_delta_e == 0) {
        out->min_cvd_delta_e = 0;
        return true;
    }
    for (int mode = SCRY_CVD_DEUTERANOPIA; mode <= SCRY_CVD_ACHROMATOPSIA; ++mode) {
        double d = deltas[mode] / n;
        if (d < out->min_cvd_delta_e) {
            out->min_cvd_delta_e = d;
            out->worst_mode = (ScryCvdMode)mode;
        }
    }
    if (edges.aa && edges.bb) {
        out->shape_structural_diff = fmax(0, 1 - edges.ab / sqrt(edges.aa * edges.bb));
    } else {
        out->shape_structural_diff = edges.aa || edges.bb ? 1 : 0;
    }
    out->is_color_only_signal = out->normal_delta_e >= min_delta && out->min_cvd_delta_e < min_delta &&
                                out->shape_structural_diff < min_shape;
    if (out->is_color_only_signal && finding) {
        report(finding, SCRY_DEFECT_COLOR_ONLY_SIGNAL, a, (ScryRect){0, 0, a->width, a->height},
               out->min_cvd_delta_e, min_delta, "Color-only signal, minimum simulated OKLab delta");
    }
    return true;
}
