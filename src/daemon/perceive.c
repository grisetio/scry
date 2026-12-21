#include "daemon.h"

#include <math.h>

typedef struct {
    uint8_t *bytes, *pixels;
    size_t length;
    ScryFrameView view;
} Image;

static void release(Image *image) {
    free(image->pixels);
    free(image->bytes);
    *image = (Image){0};
}

static bool load(Action *a, Image *image, const char *path, json_t *frame) {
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
        release(image);
        return false;
    }
    return true;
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
    uint8_t *out = malloc(width * height * 4);
    if (!out) {
        reject(a, "FRAME_MEMORY", "Cannot allocate crop");
        return false;
    }
    for (uint32_t j = 0; j < height; j++) {
        const uint8_t *row = v->rgba + (y + j / scale) * v->stride_bytes;
        for (uint32_t k = 0; k < width; k++) {
            uint8_t *dst = out + (j * width + k) * 4;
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
    PUT(a->data, "region_pt", rect_json(e->frame_pt));
    PUT(a->data, "magnification", json_integer(scale));
    return true;
}

static bool save(Action *a, Image *image, json_t *frame, json_t *params, bool render) {
    const char *out = str(params, "out", NULL);
    const char *format = render ? "png" : str(frame, "format", "png");
    char path[SCRY_MAX_PATH];
    if (!out) {
        if (snprintf(path, sizeof(path), "%s/frames/frame-XXXXXX.%s", a->s->isolated ? state_dir : a->s->dir,
                     format) >= (int)sizeof(path) || !ensure_parent(path)) return false;
        int fd = mkstemps(path, (int)strlen(format) + 1);
        if (fd < 0) return false;
        close(fd);
        out = path;
    }
    bool ok = render ? write_png(out, &image->view) : write_artifact(out, image->bytes, image->length);
    if (!ok) {
        if (out == path) unlink(path);
        return false;
    }
    PUT(frame, "path", json_string(out));
    if (render) {
        PUT(frame, "format", json_string("png"));
        PUT(frame, "width", json_integer(image->view.width));
        PUT(frame, "height", json_integer(image->view.height));
        PUT(frame, "stride_bytes", json_integer(image->view.stride_bytes));
    }
    return true;
}

json_t *capture(Action *a, json_t *params) {
    Session *s = a->s;
    const char *ref = str(params, "ref", NULL);
    const ScryElementSnapshot *e = by_ref(&s->live, ref);
    bool zoom = eq(a->cmd, "zoom"), mark = flag(params, "annotate");
    json_int_t scale = zoom ? integer(params, "scale", 4) : 1;
    if ((ref && !e) || (zoom && (!e || (scale != 4 && scale != 8)))) {
        reject(a, "INVALID_ARGUMENT", "Expected a live reference and 4x or 8x zoom");
        return NULL;
    }
    json_t *request = json_object();
    PUT(request, "raw", json_boolean(flag(params, "raw")));
    if (GET(params, "matrix")) json_object_set(request, "matrix", GET(params, "matrix"));
    json_t *data = probe_call(a, SCRY_PROBE_OP_LOOK, request);
    json_decref(request);
    if (!data) return NULL;
    json_t *frame = GET(data, "frame");
    const char *path = str(frame, "path", "");
    Image img = {0};
    if (GET(params, "matrix") && !json_equal(GET(params, "matrix"), GET(data, "matrix")))
        reject(a, "MATRIX_UNAVAILABLE", "Probe did not confirm the requested matrix variant");
    else if (*path != '/' || strlen(path) >= SCRY_MAX_PATH || !str(frame, "format", NULL))
        reject(a, "INVALID_FRAME", "look requires an absolute frame path and format");
    else if (load(a, &img, path, frame)) {
        s->image_rev = (uint64_t)integer(frame, "image_rev", 0);
        s->ledger.backing_scale = img.view.backing_scale;
        observe(s, SCRY_CAP_LAYER_PIXELS);
        analyze_frame(a, &img.view);
        if (mark) annotate(a, &img);
        if (e) crop(a, &img, e, (unsigned)scale, zoom && flag(params, "grid"));
        if (!a->error && !save(a, &img, frame, params, mark || e))
            reject(a, "FRAME_WRITE", "Cannot save frame: %s", strerror(errno));
    }
    release(&img);
    json_t *result = a->error ? NULL : json_incref(frame);
    json_decref(data);
    return result;
}

static void diff(Action *a) {
    Image left = {0}, right = {0};
    const ScryOracleHooks *hooks = scry_oracle_get_hooks();
    if (load(a, &left, str(a->args, "a", ""), NULL) && load(a, &right, str(a->args, "b", ""), NULL)) {
        ScryDiffMetrics m = {0};
        if (!hooks->diff_frames || hooks->diff_frames(hooks->ctx, &left.view, &right.view, &m))
            reject(a, "DIFF_FAILED", "Cannot compare frames; equal dimensions are required");
        else {
            PUT(a->data, "changed_pixel_ratio", json_real(m.changed_pixel_ratio));
            PUT(a->data, "computed_by_core", json_boolean(m.computed_by_core));
            if (m.computed_by_core) {
                PUT(a->data, "local_ssim", json_real(m.local_ssim));
                PUT(a->data, "oklab_delta_e", json_real(m.oklab_delta_e));
                PUT(a->data, "flash_score", json_real(m.flash_score));
                PUT(a->data, "flow_dx", json_real(m.flow_dx));
                PUT(a->data, "flow_dy", json_real(m.flow_dy));
            } else PUT(a->data, "unverified", json_pack("[s,s,s,s]", "local_ssim", "oklab_delta_e", "flash", "flow"));
            snprintf(a->summary, sizeof(a->summary), "diff: %.4f%% changed (%s)", m.changed_pixel_ratio * 100,
                     m.computed_by_core ? "core" : "exact RGBA only; perceptual metrics unavailable");
        }
    }
    release(&left);
    release(&right);
}

static void measure(Action *a) {
    const Tree *tree = &a->s->live;
    const ScryElementSnapshot *first = by_ref(tree, str(a->args, "ref", NULL));
    const ScryElementSnapshot *second = by_ref(tree, str(a->args, "ref2", NULL));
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
        PUT(a->data, "frame2", rect_json(t));
        PUT(a->data, "dx", json_real(dx));
        PUT(a->data, "dy", json_real(dy));
        PUT(a->data, "distance", json_real(hypot(dx, dy)));
    }
}

static void film(Action *a) {
    Session *s = a->s;
    uint64_t id = (uint64_t)integer(a->args, "action_id", (json_int_t)s->last_action);
    char key[32];
    snprintf(key, sizeof(key), "%llu", (unsigned long long)id);
    json_t *stored = GET(s->films, key);
    if (!stored || GET(a->args, "world") || GET(a->args, "stage")) replay_film(a, id);
    else json_object_set(a->data, "frames", stored);
    json_t *frames = GET(a->data, "frames");
    if (a->error) return;
    if (json_array_size(frames) != 2) {
        reject(a, "NO_FILM", "No complete before and after recording");
        return;
    }
    Image images[2] = {0};
    for (size_t i = 0; i < 2; i++) {
        json_t *frame = json_array_get(frames, i);
        if (!load(a, &images[i], str(frame, "path", ""), frame)) break;
    }
    if (!a->error) {
        ScryFrameView views[] = {images[0].view, images[1].view};
        bool identical = views[0].width == views[1].width && views[0].height == views[1].height;
        for (uint32_t y = 0; identical && y < views[0].height; y++)
            identical = !memcmp(views[0].rgba + y * views[0].stride_bytes,
                                views[1].rgba + y * views[1].stride_bytes, views[0].width * 4);
        PUT(a->data, "runs", identical ? json_pack("[i]", 2) : json_pack("[i,i]", 1, 1));
        PUT(a->data, "action_id", json_integer((json_int_t)id));
        PUT(a->data, "continuous", json_false());
        snprintf(a->summary, sizeof(a->summary), "film: two checkpoints, %s; intervening frames unobserved",
                 identical ? "identical" : "different");
        const ScryOracleHooks *hooks = scry_oracle_get_hooks();
        if (hooks != scry_oracle_builtin_hooks() && hooks->compose_evidence) {
            char path[SCRY_MAX_PATH];
            if (snprintf(path, sizeof(path), "%s/film-%s.png", s->dir, key) >= (int)sizeof(path) ||
                hooks->compose_evidence(hooks->ctx, "film", path, views, 2, NULL))
                reject(a, "COMPOSE_FAILED", "Cannot compose film");
            else PUT(a->data, "path", json_string(path));
        }
    }
    for (size_t i = 0; i < 2; i++) release(&images[i]);
}

static void matrix(Action *a) {
    json_t *axes = GET(a->args, "axes"), *presets = GET(a->args, "presets");
    if (!json_array_size(axes) || (presets && !json_is_array(presets))) {
        reject(a, "INVALID_ARGUMENT", "Expected matrix axes and optional presets");
        return;
    }
    json_t *cells = json_array();
    PUT(a->data, "cells", cells);
    size_t i;
    json_t *axis;
    json_array_foreach(axes, i, axis) {
        size_t count = json_array_size(presets);
        for (size_t j = 0; j < (count ? count : 1); j++) {
            json_t *preset = count ? json_array_get(presets, j) : json_null();
            if (!json_is_string(axis) || (count && !json_is_string(preset))) {
                reject(a, "INVALID_ARGUMENT", "Expected string axes and presets");
                return;
            }
            json_t *cell = json_pack("{s:{s:O,s:O}}", "matrix", "axis", axis, "preset", preset);
            json_t *frame = capture(a, cell);
            if (!frame) {
                json_decref(cell);
                return;
            }
            PUT(cell, "frame", frame);
            json_array_append_new(cells, cell);
        }
    }
    snprintf(a->summary, sizeof(a->summary), "matrix: %zu probe-confirmed variants", json_array_size(cells));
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
        if (eq(axis, "visual")) {
            json_t *frame = capture(a, NULL);
            if (frame) PUT(observed, axis, frame);
            analyze(a, &a->s->live, NULL);
        } else if (eq(axis, "strings")) {
            size_t visible = 0;
            for (size_t j = 0; j < a->s->live.count; j++) {
                const ScryElementSnapshot *e = &a->s->live.items[j];
                if (!e->visible) continue;
                visible++;
                if (eq(e->role, "AXButton") && !e->title[0] && !e->value[0])
                    defect(a, SCRY_DEFECT_UNLABELED_INK, SCRY_SEVERITY_WARN, e, "Visible button has no title or value");
            }
            PUT(observed, axis, json_pack("{s:I}", "visible_elements", (json_int_t)visible));
        } else {
            json_t *params = json_pack("{s:s,s:I}", "axis", axis, "budget_ms", (json_int_t)((end - now) / NS_PER_MS));
            json_t *metrics = probe_call(a, SCRY_PROBE_OP_METRICS, params);
            json_decref(params);
            if (metrics && eq(str(metrics, "axis", NULL), axis) && flag(metrics, "checked"))
                json_object_set(observed, axis, metrics);
            json_decref(metrics);
        }
        if (!GET(observed, axis)) json_array_append(gaps, v);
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
