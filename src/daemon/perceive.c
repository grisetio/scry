#include "daemon.h"
#include "scry/core.h"

#include <math.h>

#define MATRIX_MAX 32
#define LEAK_SAMPLES 6
#define ENERGY_FRAMES 6

void image_release(Image *image) {
    free(image->pixels);
    free(image->bytes);
    *image = (Image){0};
}

bool image_load(Action *a, Image *image, const char *path, json_t *frame) {
    image->bytes = read_artifact(path, FRAME_LIMIT, &image->length);
    if (!image->bytes) {
        reject(a, "FRAME_READ", "Expected a readable, nonempty image up to 128 MiB: %s", path ? path : "");
        return false;
    }
    ScryFrameView *view = &image->view;
    view->backing_scale = number(frame, "backing_scale", 1);
    view->capture_ns = (uint64_t)integer(frame, "capture_ns", 0);
    view->display_time_ns = (uint64_t)integer(frame, "display_time_ns", 0);
    const char *format = str(frame, "format", "png");
    json_int_t width = integer(frame, "width", 0), height = integer(frame, "height", 0);
    json_int_t stride = integer(frame, "stride_bytes", 0);
    if (eq(format, "png")) image->pixels = decode_png(image->bytes, image->length, view);
    else if ((eq(format, "rgba") || eq(format, "rgba8")) && width > 0 && height > 0 &&
             width <= FRAME_LIMIT / 4 && height <= FRAME_LIMIT / 4 && stride >= width * 4 &&
             stride <= FRAME_LIMIT && (size_t)stride * height == image->length) {
        view->width = (uint32_t)width;
        view->height = (uint32_t)height;
        view->stride_bytes = (uint32_t)stride;
        view->rgba = image->bytes;
    }
    if (!view->rgba || (frame && (width != view->width || height != view->height ||
        view->backing_scale <= 0 || integer(frame, "image_rev", -1) < 0 ||
        integer(frame, "capture_ns", 0) < 0 || integer(frame, "display_time_ns", 0) < 0))) {
        reject(a, "INVALID_FRAME", "Unsupported, damaged or inconsistent %s frame: %s", format, path);
        image_release(image);
        return false;
    }
    return true;
}

bool evidence_path(Session *s, char *out, size_t size, const char *tag, const char *suffix) {
    static unsigned serial;
    if (!s->evidence[0]) return false;
    int n = snprintf(out, size, "%s/%s-%u%s", s->evidence, tag, ++serial, suffix);
    return n > 0 && (size_t)n < size;
}

static void forgive(Action *a, const char *gap) {
    if (!a->error) return;
    json_t *gaps = GET(a->data, "evidence_gaps");
    if (!json_is_array(gaps)) {
        gaps = json_array();
        PUT(a->data, "evidence_gaps", gaps);
    }
    json_array_append_new(gaps, json_pack("{s:s,s:O}", "evidence", gap, "error", a->error));
    json_decref(a->error);
    a->error = NULL;
}

json_t *snapshot_frame(Action *a, Image *image, const char *tag) {
    Session *s = a->s;
    char path[SCRY_MAX_PATH], name[64];
    snprintf(name, sizeof(name), "a%llu-%s", (unsigned long long)a->id, tag);
    if (a->error || s->look == UNSUPPORTED || !evidence_path(s, path, sizeof(path), name, ".png")) return NULL;
    json_t *params = json_pack("{s:s}", "out_path", path);
    json_t *data = probe_optional(a, SCRY_PROBE_OP_LOOK, params);
    json_decref(params);
    if (!data) return NULL;
    json_t *frame = GET(data, "frame");
    const char *file = str(frame, "path", "");
    json_t *meta = NULL;
    if (json_is_object(frame)) PUT(frame, "window_number", json_integer(integer(data, "window_number", 0)));
    if (*file == '/' && image_load(a, image, file, frame)) {
        meta = json_incref(frame);
        observe(s, SCRY_CAP_LAYER_PIXELS);
    } else forgive(a, tag);
    json_decref(data);
    return meta;
}

static uint32_t pixel(double value, uint32_t limit) {
    return (uint32_t)fmin(limit, fmax(0, value));
}

static bool region(const ScryFrameView *v, const ScryElementSnapshot *e, uint32_t *x, uint32_t *y,
                   uint32_t *right, uint32_t *bottom) {
    ScryRect r = e->frame_pt;
    *x = pixel(floor(r.x * v->backing_scale), v->width);
    *y = pixel(floor(r.y * v->backing_scale), v->height);
    *right = pixel(ceil((r.x + r.w) * v->backing_scale), v->width);
    *bottom = pixel(ceil((r.y + r.h) * v->backing_scale), v->height);
    return *right > *x && *bottom > *y;
}

static void annotate(Action *a, Image *image) {
    ScryFrameView *v = &image->view;
    uint8_t *pixels = image->pixels ? image->pixels : image->bytes;
    json_t *boxes = json_array();
    PUT(a->data, "annotations", boxes);
    for (size_t i = 0; i < a->s->live.count; i++) {
        const ScryElementSnapshot *e = &a->s->live.items[i];
        uint32_t x, y, end_x, end_y;
        if (!e->visible || !region(v, e, &x, &y, &end_x, &end_y)) continue;
        json_array_append_new(boxes, json_pack("{s:s,s:o}", "ref", e->ref, "frame", rect_json(e->frame_pt)));
        const uint8_t color[] = {255, 56, 90, 255};
        for (uint32_t j = x; j < end_x; j++) {
            memcpy(pixels + y * v->stride_bytes + j * 4, color, 4);
            memcpy(pixels + (end_y - 1) * v->stride_bytes + j * 4, color, 4);
        }
        for (uint32_t j = y; j < end_y; j++) {
            memcpy(pixels + j * v->stride_bytes + x * 4, color, 4);
            memcpy(pixels + j * v->stride_bytes + (end_x - 1) * 4, color, 4);
        }
    }
}

static bool crop(Action *a, Image *image, const ScryElementSnapshot *e, unsigned scale, bool grid) {
    ScryFrameView *v = &image->view;
    uint32_t x, y, end_x, end_y;
    if (!region(v, e, &x, &y, &end_x, &end_y) ||
        (uint64_t)(end_x - x) * (end_y - y) * scale * scale > FRAME_LIMIT / 4) {
        reject(a, "INVALID_REGION", "Empty or oversized crop for %s", e->ref);
        return false;
    }
    uint32_t width = (end_x - x) * scale, height = (end_y - y) * scale;
    uint8_t *out = malloc((size_t)width * height * 4);
    if (!out) {
        reject(a, "FRAME_MEMORY", "Cannot allocate crop");
        return false;
    }
    for (uint32_t j = 0; j < height; j++) {
        const uint8_t *row = v->rgba + (y + j / scale) * v->stride_bytes;
        for (uint32_t k = 0; k < width; k++) {
            uint8_t *dst = out + ((size_t)j * width + k) * 4;
            memcpy(dst, row + (x + k / scale) * 4, 4);
            if (grid && (!(j % scale) || !(k % scale))) {
                for (int c = 0; c < 3; c++) dst[c] /= 2;
            }
        }
    }
    free(image->pixels);
    image->pixels = out;
    v->rgba = out;
    v->width = width;
    v->height = height;
    v->stride_bytes = width * 4;
    return true;
}

static bool loupe(Action *a, Image *image, const ScryElementSnapshot *e, unsigned scale, bool grid,
                  const char *path) {
    const ScryOracleHooks *hooks = scry_oracle_get_hooks();
    ScryFrameView *v = &image->view;
    uint32_t x, y, end_x, end_y;
    if (hooks == scry_oracle_builtin_hooks() || !hooks->compose_evidence ||
        !region(v, e, &x, &y, &end_x, &end_y)) return false;
    ScryRect roi = {x, y, end_x - x, end_y - y};
    char kind[32];
    snprintf(kind, sizeof(kind), "loupe:%u%s", scale, grid ? ":grid" : "");
    if (hooks->compose_evidence(hooks->ctx, kind, path, v, 1, &roi)) return false;
    Image composed = {0};
    if (!image_load(a, &composed, path, NULL)) {
        forgive(a, "loupe");
        return false;
    }
    image_release(image);
    *image = composed;
    return true;
}

static bool write_frame(Action *a, Image *image, json_t *frame, const char *out, bool render) {
    char path[SCRY_MAX_PATH];
    if (!out) {
        if (!render) return true;
        if (!evidence_path(a->s, path, sizeof(path), a->cmd, ".png")) {
            if (snprintf(path, sizeof(path), "%s/frames/frame-XXXXXX.png", a->s->isolated ? state_dir : a->s->dir) >=
                (int)sizeof(path) || !ensure_parent(path)) return false;
            int fd = mkstemps(path, 4);
            if (fd < 0) return false;
            close(fd);
        }
        out = path;
    }
    if (!ensure_parent(out)) return false;
    bool ok = render ? write_png(out, &image->view) : write_artifact(out, image->bytes, image->length);
    if (!ok) return false;
    PUT(frame, "path", json_string(out));
    if (render) {
        PUT(frame, "format", json_string("png"));
        PUT(frame, "width", json_integer(image->view.width));
        PUT(frame, "height", json_integer(image->view.height));
        PUT(frame, "stride_bytes", json_integer(image->view.stride_bytes));
    }
    return true;
}

static json_t *look(Action *a, json_t *matrix, Image *image, int64_t *window) {
    Session *s = a->s;
    char path[SCRY_MAX_PATH];
    json_t *request = json_object();
    if (evidence_path(s, path, sizeof(path), "look", ".png")) PUT(request, "out_path", json_string(path));
    if (matrix) json_object_set(request, "matrix", matrix);
    json_t *data = probe_call(a, SCRY_PROBE_OP_LOOK, request);
    json_decref(request);
    if (!data) {
        if (eq(str(a->error, "code", ""), "UNSUPPORTED") || eq(str(a->error, "code", ""), "UNKNOWN_OP"))
            s->look = UNSUPPORTED;
        return NULL;
    }
    s->look = SUPPORTED;
    json_t *frame = json_incref(GET(data, "frame"));
    const char *file = str(frame, "path", "");
    if (matrix && !json_equal(matrix, GET(data, "matrix")))
        reject(a, "MATRIX_UNAVAILABLE", "Probe did not confirm the requested matrix variant");
    else if (*file != '/' || strlen(file) >= SCRY_MAX_PATH || !str(frame, "format", NULL))
        reject(a, "INVALID_FRAME", "look requires an absolute frame path and format");
    else if (image_load(a, image, file, frame)) {
        if (!matrix) {
            s->image_rev = (uint64_t)integer(frame, "image_rev", (json_int_t)s->image_rev);
            s->ledger.backing_scale = image->view.backing_scale;
        }
        observe(s, SCRY_CAP_LAYER_PIXELS);
        if (window) *window = integer(data, "window_number", 0);
        if (matrix && GET(data, "note")) PUT(frame, "note", json_incref(GET(data, "note")));
        if (matrix) PUT(frame, "matrix_applied", json_boolean(!GET(data, "matrix_applied") ||
                                                              flag(data, "matrix_applied")));
    }
    json_decref(data);
    if (a->error) {
        json_decref(frame);
        image_release(image);
        return NULL;
    }
    return frame;
}

json_t *capture(Action *a, json_t *params) {
    Session *s = a->s;
    const char *ref = str(params, "ref", NULL);
    const ScryElementSnapshot *e = ref ? lookup(&s->live, ref) : NULL;
    bool zoom = eq(a->cmd, "zoom"), mark = flag(params, "annotate");
    json_int_t scale = zoom ? integer(params, "scale", 4) : 1;
    if ((ref && !e) || (zoom && (!e || (scale != 4 && scale != 8)))) {
        reject(a, "INVALID_ARGUMENT", "Expected a live reference and 4x or 8x zoom");
        return NULL;
    }
    Image img = {0};
    int64_t window = 0;
    json_t *frame = look(a, NULL, &img, &window);
    if (!frame) return NULL;
    analyze_frame(a, &img.view, window, zoom);
    if (mark) annotate(a, &img);
    bool render = mark || e;
    const char *out = str(params, "out", NULL);
    if (e) {
        char path[SCRY_MAX_PATH] = "";
        if (!out && evidence_path(s, path, sizeof(path), zoom ? "zoom" : "crop", ".png")) out = path;
        bool composed = zoom && out && loupe(a, &img, e, (unsigned)scale, flag(params, "grid"), out);
        PUT(a->data, "region_pt", rect_json(e->frame_pt));
        PUT(a->data, "magnification", json_integer(scale));
        PUT(a->data, "target", json_string(e->identifier[0] ? e->identifier : e->ref));
        PUT(a->data, "composed_by_core", json_boolean(composed));
        if (composed) {
            render = false;
            PUT(frame, "path", json_string(out));
            PUT(frame, "format", json_string("png"));
            PUT(frame, "width", json_integer(img.view.width));
            PUT(frame, "height", json_integer(img.view.height));
            PUT(frame, "stride_bytes", json_integer(img.view.stride_bytes));
            out = NULL;
        } else crop(a, &img, e, (unsigned)scale, zoom && flag(params, "grid"));
        if (!composed && !render) out = NULL;
        if (!a->error && (render || out) && !write_frame(a, &img, frame, out, render))
            reject(a, "FRAME_WRITE", "Cannot save frame: %s", strerror(errno));
    } else if (!a->error && (render || out) && !write_frame(a, &img, frame, out, render))
        reject(a, "FRAME_WRITE", "Cannot save frame: %s", strerror(errno));
    image_release(&img);
    if (a->error) {
        json_decref(frame);
        return NULL;
    }
    return frame;
}

static void diff(Action *a) {
    Image left = {0}, right = {0};
    const ScryOracleHooks *hooks = scry_oracle_get_hooks();
    if (image_load(a, &left, str(a->args, "a", ""), NULL) && image_load(a, &right, str(a->args, "b", ""), NULL)) {
        ScryDiffMetrics m = {0};
        if (!hooks->diff_frames || hooks->diff_frames(hooks->ctx, &left.view, &right.view, &m))
            reject(a, "DIFF_FAILED", "Cannot compare frames; equal dimensions are required");
        else {
            PUT(a->data, "changed_pixel_ratio", json_real(m.changed_pixel_ratio));
            PUT(a->data, "computed_by_core", json_boolean(m.computed_by_core));
            json_t *gaps = json_array();
            if (m.perceptual_valid) {
                PUT(a->data, "local_ssim", json_real(m.local_ssim));
                PUT(a->data, "oklab_delta_e", json_real(m.oklab_delta_e));
            } else {
                json_array_append_new(gaps, json_string("local_ssim"));
                json_array_append_new(gaps, json_string("oklab_delta_e"));
            }
            if (m.flow_valid) {
                PUT(a->data, "flow_dx", json_real(m.flow_dx));
                PUT(a->data, "flow_dy", json_real(m.flow_dy));
            } else json_array_append_new(gaps, json_string("flow"));
            json_array_append_new(gaps, json_string("flash"));
            PUT(a->data, "unverified", gaps);
            char path[SCRY_MAX_PATH];
            const char *out = str(a->args, "out", NULL);
            if (!out && evidence_path(a->s, path, sizeof(path), "diff", ".png")) out = path;
            ScryFrameView views[] = {left.view, right.view};
            if (out && m.computed_by_core && hooks->compose_evidence &&
                !hooks->compose_evidence(hooks->ctx, "diff3", out, views, 2, NULL))
                PUT(a->data, "path", json_string(out));
            snprintf(a->summary, sizeof(a->summary), "diff: %.4f%% changed (%s)", m.changed_pixel_ratio * 100,
                     m.computed_by_core ? "core perceptual" : "exact RGBA only; perceptual metrics unavailable");
        }
    }
    image_release(&left);
    image_release(&right);
}

static void measure(Action *a) {
    const Tree *tree = &a->s->live;
    const ScryElementSnapshot *first = lookup(tree, str(a->args, "ref", NULL));
    const ScryElementSnapshot *second = lookup(tree, str(a->args, "ref2", NULL));
    if (!first || (GET(a->args, "ref2") && !second)) {
        reject(a, "NO_TARGET", "Expected one or two live references");
        return;
    }
    ScryRect r = first->frame_pt;
    PUT(a->data, "frame", rect_json(r));
    PUT(a->data, "unit", json_string("pt"));
    snprintf(a->summary, sizeof(a->summary), "%s: %.2f x %.2f pt", first->ref, r.w, r.h);
    if (second) {
        ScryRect t = second->frame_pt;
        double dx = (t.x + t.w / 2) - (r.x + r.w / 2), dy = (t.y + t.h / 2) - (r.y + r.h / 2);
        double gap_x = fmax(t.x - (r.x + r.w), r.x - (t.x + t.w));
        double gap_y = fmax(t.y - (r.y + r.h), r.y - (t.y + t.h));
        PUT(a->data, "frame2", rect_json(t));
        PUT(a->data, "dx", json_real(dx));
        PUT(a->data, "dy", json_real(dy));
        PUT(a->data, "distance", json_real(hypot(dx, dy)));
        PUT(a->data, "gap_x", json_real(gap_x));
        PUT(a->data, "gap_y", json_real(gap_y));
    }
}

static bool identical(const ScryFrameView *a, const ScryFrameView *b) {
    if (a->width != b->width || a->height != b->height) return false;
    for (uint32_t y = 0; y < a->height; y++) {
        if (memcmp(a->rgba + (size_t)y * a->stride_bytes, b->rgba + (size_t)y * b->stride_bytes, (size_t)a->width * 4))
            return false;
    }
    return true;
}

static void film(Action *a) {
    Session *s = a->s;
    bool has_action_arg = GET(a->args, "action_id") != NULL || flag(a->args, "selector_explicit");
    uint64_t id = (uint64_t)integer(a->args, "action_id", (json_int_t)s->last_action);
    char key[32];
    snprintf(key, sizeof(key), "%llu", (unsigned long long)id);
    json_t *stored = GET(s->films, key);
    bool continuous = false;
    bool live_glass = false;
    bool force_live = flag(a->args, "live");
    if (force_live && (has_action_arg || GET(a->args, "world") || GET(a->args, "stage"))) {
        reject(a, "INVALID_ARGUMENT", "film --live captures a fresh burst and cannot select an action, world or stage");
        return;
    }
    if (force_live && s->ledger.stage == SCRY_STAGE_LAYOUT) {
        reject(a, "FILM_UNAVAILABLE", "film --live needs a Glass session; layout sessions replay recorded action frames");
        return;
    }
    bool want_live = s->ledger.stage != SCRY_STAGE_LAYOUT &&
                     (force_live || (!has_action_arg && !GET(a->args, "world") && !GET(a->args, "stage") &&
                                     (!stored || GET(a->args, "duration_ms") || GET(a->args, "max_frames"))));
    if (want_live) {
        json_t *params = json_object();
        json_int_t dur = integer(a->args, "duration_ms", 1000);
        if (dur < 0) dur = 0;
        if (dur > 10000) dur = 10000;
        if (GET(a->args, "duration_ms")) json_object_set(params, "duration_ms", GET(a->args, "duration_ms"));
        if (GET(a->args, "max_frames")) json_object_set(params, "max_frames", GET(a->args, "max_frames"));
        int burst_timeout = s->timeout_ms > INT_MAX - 15000 ? INT_MAX : s->timeout_ms + (int)dur + 5000;
        json_t *burst = probe_call_timeout(a, SCRY_PROBE_OP_FILM, params, burst_timeout);
        json_decref(params);
        if (!burst) {
            const char *code = str(a->error, "code", "");
            if (!force_live && (eq(code, "UNSUPPORTED") || eq(code, "UNKNOWN_OP") || eq(code, "NOT_SUPPORTED") ||
                eq(code, "UNSUPPORTED_OPERATION"))) {
                json_decref(a->error);
                a->error = NULL;
            } else return;
        } else {
            live_glass = true;
            id = a->id;
            snprintf(key, sizeof(key), "%llu", (unsigned long long)id);
            continuous = flag(burst, "continuous");
            PUT(a->data, "live_capture", json_true());
            if (json_is_array(GET(burst, "frames"))) json_object_set(a->data, "frames", GET(burst, "frames"));
            const char *meta_keys[] = {"manifest_path", "dropped_frames", "idle_frames", "gap_detected",
                                       "max_gap_ms", "gap_limit_ms", "span_ms", "duration_ms",
                                       "promotion_120hz_measured", "median_interval_ms", "stream_stop_error"};
            for (size_t k = 0; k < COUNT(meta_keys); k++) {
                if (GET(burst, meta_keys[k])) json_object_set(a->data, meta_keys[k], GET(burst, meta_keys[k]));
            }
            json_decref(burst);
            if (json_array_size(GET(a->data, "frames")) < 2) {
                reject(a, "NO_FILM", "Glass film burst returned fewer than 2 frames");
                return;
            }
        }
    }
    if (!live_glass) {
        if (!stored || GET(a->args, "world") || GET(a->args, "stage")) replay_film(a, id);
        else json_object_set(a->data, "frames", stored);
    }
    json_t *frames = GET(a->data, "frames");
    if (a->error) return;
    size_t count = json_array_size(frames);
    if (count < 2 || count > 240) {
        reject(a, "NO_FILM", "No recording with at least a before and after frame");
        return;
    }
    Image *images = calloc(count, sizeof(*images));
    ScryFrameView *views = calloc(count, sizeof(*views));
    if (!images || !views) reject(a, "FRAME_MEMORY", "Cannot allocate film");
    for (size_t i = 0; !a->error && i < count; i++) {
        json_t *frame = json_array_get(frames, i);
        if (image_load(a, &images[i], str(frame, "path", ""), frame)) views[i] = images[i].view;
    }
    if (!a->error) {
        json_t *runs = json_array();
        size_t run = 1;
        for (size_t i = 1; i <= count; i++) {
            if (i < count && identical(&views[i - 1], &views[i])) {
                run++;
                continue;
            }
            json_array_append_new(runs, json_integer((json_int_t)run));
            run = 1;
        }
        PUT(a->data, "action_id", json_integer((json_int_t)id));
        PUT(a->data, "continuous", json_boolean(continuous));
        snprintf(a->summary, sizeof(a->summary), "film: %zu %s frames in %zu runs%s",
                 count, continuous ? "continuous" : "captured", json_array_size(runs),
                 continuous ? "" : "; unsampled frames unobserved");
        PUT(a->data, "runs", runs);
        const ScryOracleHooks *hooks = scry_oracle_get_hooks();
        char path[SCRY_MAX_PATH];
        if (hooks != scry_oracle_builtin_hooks() && hooks->compose_evidence) {
            if (!evidence_path(s, path, sizeof(path), "film", ".png") &&
                snprintf(path, sizeof(path), "%s/film-%s.png", s->dir, key) >= (int)sizeof(path))
                reject(a, "COMPOSE_FAILED", "Cannot name film");
            else if (hooks->compose_evidence(hooks->ctx, "film", path, views, count, NULL))
                reject(a, "COMPOSE_FAILED", "Cannot compose film");
            else PUT(a->data, "path", json_string(path));
        }
    }
    for (size_t i = 0; images && i < count; i++) image_release(&images[i]);
    free(images);
    free(views);
}

static json_t *default_presets(const char *axis) {
    if (eq(axis, "appearance")) return json_pack("[s,s]", "light", "dark");
    if (eq(axis, "contrast")) return json_pack("[s,s]", "normal", "high");
    if (eq(axis, "scale")) return json_pack("[s,s]", "1x", "2x");
    if (eq(axis, "rtl")) return json_pack("[s]", "rtl");
    return json_pack("[s]", "default");
}

static void matrix(Action *a) {
    json_t *axes = GET(a->args, "axes"), *presets = GET(a->args, "presets");
    if (!json_array_size(axes) || (presets && !json_is_array(presets))) {
        reject(a, "INVALID_ARGUMENT", "Expected matrix axes and optional presets");
        return;
    }
    json_t *cells = json_array(), *gaps = json_array();
    PUT(a->data, "cells", cells);
    PUT(a->data, "unverified", gaps);
    Image *images = calloc(MATRIX_MAX, sizeof(*images));
    size_t tiles = 0, i;
    json_t *axis;
    if (!images) reject(a, "FRAME_MEMORY", "Cannot allocate matrix");
    json_array_foreach(axes, i, axis) {
        if (a->error) break;
        if (!json_is_string(axis)) {
            reject(a, "INVALID_ARGUMENT", "Expected string axes and presets");
            break;
        }
        json_t *list = json_array_size(presets) ? json_incref(presets) : default_presets(json_string_value(axis));
        size_t j;
        json_t *preset;
        json_array_foreach(list, j, preset) {
            if (a->error || tiles == MATRIX_MAX) break;
            if (!json_is_string(preset)) {
                reject(a, "INVALID_ARGUMENT", "Expected string axes and presets");
                break;
            }
            json_t *variant = json_pack("{s:O,s:O}", "axis", axis, "preset", preset);
            int64_t window = 0;
            json_t *frame = look(a, variant, &images[tiles], &window);
            if (frame) {
                bool applied = flag(frame, "matrix_applied");
                if (!applied) {
                    json_array_append_new(gaps, json_pack("{s:O,s:s,s:o}", "variant", variant,
                        "reason", str(frame, "note", "probe reported variant not applied"), "frame", frame));
                    image_release(&images[tiles]);
                } else {
                    bool mirrored = eq(json_string_value(axis), "rtl");
                    bool downscaled = eq(json_string_value(axis), "scale") &&
                                      images[tiles].view.backing_scale < a->s->ledger.backing_scale - 0.1;
                    if (mirrored) json_array_append_new(gaps, json_pack("{s:O,s:s}", "variant", variant,
                        "reason", "tree geometry is not mirrored, so pixel oracles were skipped"));
                    else if (downscaled) json_array_append_new(gaps, json_pack("{s:O,s:s}", "variant", variant,
                        "reason", "synthetic downscale from native backing_scale; pixel contrast skipped"));
                    analyze_frame(a, (mirrored || downscaled) ? NULL : &images[tiles].view, window, true);
                    json_array_append_new(cells, json_pack("{s:O,s:o}", "matrix", variant, "frame", frame));
                    tiles++;
                }
            }
            json_decref(variant);
        }
        json_decref(list);
    }
    const ScryOracleHooks *hooks = scry_oracle_get_hooks();
    char path[SCRY_MAX_PATH], kind[48];
    if (!a->error && tiles > 1 && hooks != scry_oracle_builtin_hooks() && hooks->compose_evidence &&
        evidence_path(a->s, path, sizeof(path), "matrix", ".png")) {
        ScryFrameView views[MATRIX_MAX];
        for (size_t k = 0; k < tiles; k++) views[k] = images[k].view;
        snprintf(kind, sizeof(kind), "matrix:1x%zu", tiles);
        if (!hooks->compose_evidence(hooks->ctx, kind, path, views, tiles, NULL)) PUT(a->data, "path", json_string(path));
    }
    for (size_t k = 0; images && k < MATRIX_MAX; k++) image_release(&images[k]);
    free(images);
    snprintf(a->summary, sizeof(a->summary), "matrix: %zu probe-confirmed variants, %zu unverified",
             json_array_size(cells), json_array_size(gaps));
}

static void wait_ms(Session *s, uint64_t ms) {
    uint64_t deadline = scry_monotonic_ns() + ms * NS_PER_MS;
    while (!stopping && scry_monotonic_ns() < deadline) {
        poll(NULL, 0, 25);
        probe_drain(s);
    }
}

static json_t *metrics(Action *a, const char *axis, uint64_t budget_ms) {
    json_t *params = json_pack("{s:s,s:I}", "axis", axis, "budget_ms", (json_int_t)budget_ms);
    json_t *data = probe_optional(a, SCRY_PROBE_OP_METRICS, params);
    json_decref(params);
    if (data && (!eq(str(data, "axis", ""), axis) || !flag(data, "checked"))) {
        json_decref(data);
        return NULL;
    }
    return data;
}

static bool series(json_t *samples, const char *key, double *values, size_t *count) {
    size_t i, n = 0;
    json_t *v;
    json_array_foreach(samples, i, v) {
        if (json_is_number(GET(v, key))) values[n++] = json_number_value(GET(v, key));
    }
    *count = n;
    return n >= LEAK_SAMPLES;
}

static json_t *leaks(Action *a, uint64_t end) {
    Session *s = a->s;
    size_t taken = 0;
    for (size_t i = 0; i < LEAK_SAMPLES && !a->error && scry_monotonic_ns() < end; i++) {
        if (i) wait_ms(s, 300);
        probe_drain(s);
        json_t *data = metrics(a, "leaks", (end - scry_monotonic_ns()) / NS_PER_MS);
        if (!data) break;
        record_sample(s, data, s->last_action);
        json_decref(data);
        taken++;
    }
    size_t total = json_array_size(s->samples);
    if (taken < LEAK_SAMPLES || !total) return NULL;
    double *values = calloc(total, sizeof(double));
    if (!values) return NULL;
    json_t *last = json_array_get(s->samples, total - 1);
    const char *owner = str(last, "leak_owner_id", "");
    const char *keys[] = {"detached_views", "live_views"};
    json_t *observed = json_pack("{s:I,s:I}", "samples", (json_int_t)total, "sweep_samples", (json_int_t)taken);
    bool found = false;
    for (size_t k = 0; k < COUNT(keys) && !found; k++) {
        size_t n = 0;
        if (!series(s->samples, keys[k], values, &n)) continue;
        ScryTrendResult trend;
        ScryFinding f;
        if (!scry_stats_detect_resource_leak(keys[k], values, n, 0.05, 0.8, &trend, &f)) continue;
        PUT(observed, keys[k], json_pack("{s:f,s:f,s:b}", "slope", trend.theil_sen_slope,
                                         "p_value", trend.p_value_two_sided, "increasing", trend.significant_increasing));
        if (f.code != SCRY_DEFECT_RESOURCE_LEAK) continue;
        found = true;
        f.action_id = s->last_action ? s->last_action : a->id;
        COPY(f.target_id, owner);
        char summary[SCRY_MAX_TEXT];
        snprintf(summary, sizeof(summary), "RESOURCE_LEAK %s: %s grows %.2f per sample over %zu samples (p=%.3g)",
                 *owner ? owner : "unknown owner", keys[k], trend.theil_sen_slope, n, trend.p_value_two_sided);
        COPY(f.summary, summary);
        add_finding(s, &f, NULL);
    }
    free(values);
    return observed;
}

static json_t *sanitizers(Action *a, uint64_t end) {
    Session *s = a->s;
    json_t *data = metrics(a, "sanitizers", (end - scry_monotonic_ns()) / NS_PER_MS);
    if (!data) return NULL;
    json_int_t reported_by_probe = integer(data, "main_thread_violations", -1);
    History *h = s->history;
    json_int_t known = 0;
    uint64_t start = h->finding_count > FINDING_CAP ? h->finding_count - FINDING_CAP : 0;
    for (uint64_t n = start; n < h->finding_count; n++)
        if (h->findings[n % FINDING_CAP].code == SCRY_DEFECT_MAIN_THREAD_VIOLATION) known++;
    if (reported_by_probe > known) {
        ScryFinding f = {.code = SCRY_DEFECT_MAIN_THREAD_VIOLATION, .severity = SCRY_SEVERITY_FAIL,
                         .action_id = s->last_action ? s->last_action : a->id,
                         .measured_value = (double)reported_by_probe, .threshold_value = 0};
        snprintf(f.summary, sizeof(f.summary),
                 "MAIN_THREAD_VIOLATION %lld AppKit mutations off the main thread (%lld already attributed)",
                 (long long)reported_by_probe, (long long)known);
        add_finding(s, &f, NULL);
    }
    return data;
}

static json_t *strings(Action *a) {
    Session *s = a->s;
    Image img = {0};
    json_t *meta = snapshot_frame(a, &img, "strings");
    if (!meta) return NULL;
    const ScryFrameView *v = &img.view;
    double scale = v->backing_scale, area = (double)v->width * v->height;
    ScryRect *boxes = calloc(s->live.count + 1, sizeof(*boxes));
    size_t n = 0, visible = 0;
    for (size_t i = 0; boxes && i < s->live.count; i++) {
        const ScryElementSnapshot *e = &s->live.items[i];
        if (!e->visible || e->frame_pt.w <= 0 || e->frame_pt.h <= 0) continue;
        visible++;
        ScryRect r = {(e->frame_pt.x - 2) * scale, (e->frame_pt.y - 2) * scale,
                      (e->frame_pt.w + 4) * scale, (e->frame_pt.h + 4) * scale};
        if (r.w * r.h >= 0.9 * area) continue;
        boxes[n++] = r;
    }
    ScryInkConfig cfg = scry_ink_default_config();
    ScryUnlabeledInkResult res;
    ScryFinding f;
    json_t *observed = NULL;
    if (boxes && scry_spatial_detect_unlabeled_ink(v, boxes, n, &cfg, &res, &f)) {
        observed = json_pack("{s:I,s:I,s:I,s:O}", "visible_elements", (json_int_t)visible,
                             "unlabeled_regions", (json_int_t)res.unlabeled_region_count,
                             "unlabeled_ink_px", (json_int_t)res.unlabeled_ink_pixels, "frame", meta);
        if (f.code == SCRY_DEFECT_UNLABELED_INK) {
            f.action_id = a->id;
            f.region_pt = (ScryRect){res.largest_unlabeled_px.x / scale, res.largest_unlabeled_px.y / scale,
                                     res.largest_unlabeled_px.w / scale, res.largest_unlabeled_px.h / scale};
            add_finding(s, &f, NULL);
        }
    }
    free(boxes);
    image_release(&img);
    json_decref(meta);
    return observed;
}

static json_t *energy(Action *a, uint64_t end) {
    Image images[ENERGY_FRAMES] = {0};
    ScryFrameView views[ENERGY_FRAMES];
    size_t count = 0;
    for (size_t i = 0; i < ENERGY_FRAMES && scry_monotonic_ns() < end && !a->error; i++) {
        if (i) wait_ms(a->s, 100);
        json_t *meta = snapshot_frame(a, &images[count], "energy");
        if (!meta) break;
        json_decref(meta);
        views[count] = images[count].view;
        count++;
    }
    json_t *observed = NULL;
    ScryEnergyConfig cfg = scry_energy_default_config();
    ScryEnergySummary summary;
    ScryFinding f;
    if (count == ENERGY_FRAMES &&
        scry_temporal_analyze_energy(views, count, 0, true, &cfg, NULL, 0, NULL, 0, &summary, &f)) {
        observed = json_pack("{s:I,s:f,s:f,s:b,s:I}", "frames", (json_int_t)count, "peak_energy",
                             summary.peak_energy, "mean_energy", summary.mean_energy, "quiescent",
                             summary.is_quiescent, "churn_frames", (json_int_t)summary.churn_frame_count);
        if (summary.has_uncommanded_churn && f.code) {
            f.action_id = a->id;
            add_finding(a->s, &f, NULL);
        }
    }
    for (size_t i = 0; i < ENERGY_FRAMES; i++) image_release(&images[i]);
    return observed;
}

static void sweep(Action *a) {
    json_t *axes = GET(a->args, "axes");
    json_int_t ms = integer(a->args, "budget_ms", 30000);
    if (ms <= 0 || (uint64_t)ms > (UINT64_MAX - a->start) / NS_PER_MS || (axes && !json_is_array(axes))) {
        reject(a, "INVALID_ARGUMENT", "Expected axes and a positive sweep budget");
        return;
    }
    uint64_t end = a->start + (uint64_t)ms * NS_PER_MS;
    json_t *list = json_array_size(axes) ? json_incref(axes) : json_pack("[s,s]", "visual", "strings");
    json_t *observed = json_object(), *gaps = json_array();
    PUT(a->data, "observed", observed);
    PUT(a->data, "unverified", gaps);
    size_t i;
    json_t *v;
    json_array_foreach(list, i, v) {
        const char *axis = json_string_value(v);
        uint64_t now = scry_monotonic_ns();
        if (!axis || !*axis || now >= end || stopping || a->error) {
            json_array_append(gaps, v);
            continue;
        }
        json_t *result = NULL;
        if (eq(axis, "visual")) {
            Image img = {0};
            int64_t window = 0;
            json_t *frame = a->s->look == UNSUPPORTED ? NULL : look(a, NULL, &img, &window);
            if (frame) {
                analyze_frame(a, &img.view, window, false);
                result = frame;
            } else forgive(a, axis);
            image_release(&img);
        } else if (eq(axis, "strings")) result = strings(a);
        else if (eq(axis, "leaks")) result = leaks(a, end);
        else if (eq(axis, "energy")) result = energy(a, end);
        else if (eq(axis, "sanitizers")) result = sanitizers(a, end);
        else result = metrics(a, axis, (end - now) / NS_PER_MS);
        if (result) PUT(observed, axis, result);
        else json_array_append(gaps, v);
    }
    json_decref(list);
    if (json_array_size(gaps)) reject(a, "SWEEP_INCOMPLETE", "Probe or budget did not cover all requested axes");
    snprintf(a->summary, sizeof(a->summary), "sweep: %zu observed axes, %zu unverified",
             json_object_size(observed), json_array_size(gaps));
}

void perceive(Action *a) {
    if (eq(a->cmd, "diff")) diff(a);
    else if (eq(a->cmd, "film")) film(a);
    else if (refresh(a, false)) {
        if (eq(a->cmd, "measure")) measure(a);
        else if (eq(a->cmd, "matrix")) matrix(a);
        else if (eq(a->cmd, "sweep")) sweep(a);
        else {
            json_t *frame = capture(a, a->args);
            if (frame) PUT(a->data, "frame", frame);
        }
    }
}
