#include "daemon.h"
#include "scry/core.h"

#include <math.h>

typedef struct {
    ScryFinding *items;
    size_t max, count;
} Out;

typedef struct {
    const ScryElementSnapshot *items;
    size_t count;
    json_t *index;
    bool *parent;
} Elems;

static void push(Out *o, const ScryFinding *f) {
    for (size_t i = 0; i < o->count; i++) {
        if (o->items[i].code == f->code && eq(o->items[i].target_id, f->target_id) &&
            o->items[i].start_seq == f->start_seq) return;
    }
    if (o->count < o->max) o->items[o->count++] = *f;
}

static const char *name_of(const ScryElementSnapshot *e) {
    return e->identifier[0] ? e->identifier : e->ref;
}

static ScryFinding about(ScryDefectCode code, ScrySeverity level, const ScryElementSnapshot *e) {
    ScryFinding f = {.code = code, .severity = level};
    if (e) {
        f.region_pt = e->frame_pt;
        COPY(f.target_id, name_of(e));
        COPY(f.source_loc, e->source_loc);
        COPY(f.ivar_name, e->owning_ivar);
    }
    return f;
}

static bool positive(ScryRect r) {
    return isfinite(r.x) && isfinite(r.y) && isfinite(r.w) && isfinite(r.h) && r.w > 0 && r.h > 0;
}

static bool usable(const ScryFrameView *f) {
    return f && f->rgba && f->width && f->height && f->stride_bytes >= 4ull * f->width &&
           isfinite(f->backing_scale) && f->backing_scale > 0;
}

static bool same_size(const ScryFrameView *a, const ScryFrameView *b) {
    return a->width == b->width && a->height == b->height;
}

static ScryRect inset(ScryRect r, double d) {
    return (ScryRect){r.x - d, r.y - d, r.w + 2 * d, r.h + 2 * d};
}

static ScryRect intersect(ScryRect a, ScryRect b) {
    double x = fmax(a.x, b.x), y = fmax(a.y, b.y);
    double r = fmin(a.x + a.w, b.x + b.w), btm = fmin(a.y + a.h, b.y + b.h);
    return (ScryRect){x, y, fmax(0, r - x), fmax(0, btm - y)};
}

static bool contains(ScryRect outer, ScryRect inner) {
    return inner.x >= outer.x && inner.y >= outer.y && inner.x + inner.w <= outer.x + outer.w &&
           inner.y + inner.h <= outer.y + outer.h;
}

static bool to_pixels(const ScryFrameView *f, ScryRect pt, ScryRect *px) {
    double s = f->backing_scale;
    double x = fmax(0, floor(pt.x * s)), y = fmax(0, floor(pt.y * s));
    double r = fmin(f->width, ceil((pt.x + pt.w) * s)), b = fmin(f->height, ceil((pt.y + pt.h) * s));
    if (!positive(pt) || r <= x || b <= y) return false;
    *px = (ScryRect){x, y, r - x, b - y};
    return true;
}

static Elems index_elems(const ScryElementSnapshot *items, size_t count) {
    Elems e = {.items = items, .count = count, .index = json_object(), .parent = calloc(count + 1, sizeof(bool))};
    for (size_t i = 0; e.index && i < count; i++) {
        if (items[i].ref[0] && !GET(e.index, items[i].ref)) PUT(e.index, items[i].ref, json_integer((json_int_t)i));
    }
    for (size_t i = 0; e.parent && e.index && i < count; i++) {
        json_int_t p = integer(e.index, items[i].parent_ref, -1);
        if (p >= 0 && (size_t)p != i) e.parent[p] = true;
    }
    return e;
}

static void free_elems(Elems *e) {
    json_decref(e->index);
    free(e->parent);
    *e = (Elems){0};
}

static const ScryElementSnapshot *find(const Elems *e, const char *ref) {
    json_int_t i = ref && *ref ? integer(e->index, ref, -1) : -1;
    return i < 0 ? NULL : &e->items[i];
}

static const ScryElementSnapshot *parent_of(const Elems *e, const ScryElementSnapshot *x) {
    const ScryElementSnapshot *p = find(e, x->parent_ref);
    return p == x ? NULL : p;
}

static bool is_container(const Elems *e, const ScryElementSnapshot *x) {
    return x->is_container || (e->parent && e->parent[x - e->items]);
}

static bool drawn(const ScryElementSnapshot *x) {
    return x->visible && positive(x->frame_pt);
}

static bool has_text(const ScryElementSnapshot *x) {
    return x->is_text && (x->title[0] || x->value[0]);
}

static bool within(const Elems *e, const ScryElementSnapshot *x, const ScryElementSnapshot *group) {
    for (int depth = 0; x && depth < 64; depth++) {
        if (x == group || (group->ref[0] && eq(x->ref, group->ref))) return true;
        x = parent_of(e, x);
    }
    return false;
}

static const ScryElementSnapshot *innermost(const Elems *e, ScryRect region, bool leaf_only) {
    const ScryElementSnapshot *best = NULL;
    for (size_t i = 0; i < e->count; i++) {
        const ScryElementSnapshot *x = &e->items[i];
        if (!drawn(x) || (leaf_only && is_container(e, x)) || !contains(inset(x->frame_pt, 1), region)) continue;
        if (!best || x->frame_pt.w * x->frame_pt.h < best->frame_pt.w * best->frame_pt.h) best = x;
    }
    return best;
}

static void occlusion(const Elems *e, Out *o) {
    for (size_t i = 0; i < e->count; i++) {
        const ScryElementSnapshot *x = &e->items[i];
        if (!x->visible || !x->occluded) continue;
        ScryFinding f = about(SCRY_DEFECT_OCCLUDED_TARGET, SCRY_SEVERITY_WARN, x);
        snprintf(f.summary, sizeof(f.summary), "OCCLUDED_TARGET %s (%s)", name_of(x), x->title);
        push(o, &f);
    }
}

static const ScryElementSnapshot *node_elem(const Elems *e, const size_t *map, size_t nodes,
                                            const char *id) {
    for (size_t k = 0; k < nodes; k++) {
        if (eq(name_of(&e->items[map[k]]), id)) return &e->items[map[k]];
    }
    return NULL;
}

static bool overlapping_sibling(const ScryUiNode *nodes, size_t count, const ScryUiNode *n) {
    for (size_t k = 0; k < count; k++) {
        const ScryUiNode *m = &nodes[k];
        if (m == n || m->parent_index != n->parent_index) continue;
        ScryRect r = intersect(m->frame_pt, n->frame_pt);
        if (r.w >= 1.0 && r.h >= 1.0 && r.w * r.h >= 1.0) return true;
    }
    return false;
}

static void lint(const Elems *e, Out *o) {
    size_t n = e->count;
    ScryUiNode *nodes = calloc(n + 1, sizeof(*nodes));
    size_t *map = calloc(n + 1, sizeof(*map));
    long *node_of = calloc(n + 1, sizeof(*node_of));
    ScryFinding *found = calloc(n * 4 + 16, sizeof(*found));
    json_t *groups = json_object();
    if (!nodes || !map || !node_of || !found || !groups || n > INT32_MAX / 4) goto done;
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        const ScryElementSnapshot *x = &e->items[i];
        node_of[i] = -1;
        if (!drawn(x)) continue;
        node_of[i] = (long)k;
        map[k] = i;
        ScryUiNode *node = &nodes[k++];
        COPY(node->id, name_of(x));
        node->frame_pt = x->frame_pt;
        node->is_text = x->is_text;
        node->is_truncated = x->is_truncated;
        node->font_size_pt = isfinite(x->font_size_pt) ? x->font_size_pt : 0;
        node->corner_radius_pt = isfinite(x->corner_radius_pt) ? x->corner_radius_pt : 0;
    }
    for (size_t j = 0; j < k; j++) {
        const ScryElementSnapshot *x = &e->items[map[j]];
        const ScryElementSnapshot *p = parent_of(e, x);
        long parent = p ? node_of[p - e->items] : -1;
        if (is_container(e, x)) {
            nodes[j].parent_index = -(int32_t)(2 * n + 2 + j);
        } else if (parent >= 0) {
            nodes[j].parent_index = (int32_t)parent;
        } else {
            char key[SCRY_MAX_REF + 32];
            snprintf(key, sizeof(key), "%lld|%s", (long long)x->window_number, x->parent_ref);
            if (!GET(groups, key)) PUT(groups, key, json_integer((json_int_t)j));
            nodes[j].parent_index = -(int32_t)(1 + integer(groups, key, (json_int_t)j));
        }
    }
    ScryDesignLintConfig cfg = scry_design_lint_default_config();
    ScryDesignLintSummary summary;
    size_t count = 0, capacity = n * 4 + 16;
    if (!scry_design_lint(nodes, k, &cfg, found, capacity, &count, &summary)) goto done;
    for (size_t i = 0; i < count; i++) {
        ScryFinding *f = &found[i];
        const ScryElementSnapshot *x = node_elem(e, map, k, f->target_id);
        if (!x) continue;
        if (f->code == SCRY_DEFECT_ANCESTOR_CLIP) {
            const ScryElementSnapshot *p = parent_of(e, x);
            if (!x->is_text || !p || !p->clips_to_bounds) continue;
        } else if (f->code == SCRY_DEFECT_SIBLING_OVERLAP) {
            if (!overlapping_sibling(nodes, k, &nodes[node_of[x - e->items]])) continue;
        } else if (f->code == SCRY_DEFECT_ALIGNMENT_DRIFT || f->code == SCRY_DEFECT_SPACING_RHYTHM) {
            if (eq(x->class_name, "SwiftUI.AccessibilityNode") || !strncmp(x->identifier, "_NS:", 4)) continue;
        } else if (f->code != SCRY_DEFECT_TEXT_TRUNCATION) continue;
        ScryFinding out = about(f->code, f->severity, x);
        out.measured_value = f->measured_value;
        out.threshold_value = f->threshold_value;
        snprintf(out.summary, sizeof(out.summary), "%s %s", scry_defect_name(f->code), f->summary);
        trim_utf8(out.summary);
        push(o, &out);
    }
done:
    json_decref(groups);
    free(found);
    free(node_of);
    free(map);
    free(nodes);
}

static double fraction(double v) {
    return fabs(v - round(v));
}

static void blur(const ScryFrameView *frame, const Elems *e, Out *o) {
    double s = frame->backing_scale;
    for (size_t i = 0; i < e->count; i++) {
        const ScryElementSnapshot *x = &e->items[i];
        if (!drawn(x)) continue;
        ScryRect r = x->frame_pt;
        bool horizontal = r.h <= r.w;
        double lead = horizontal ? r.y : r.x, extent = horizontal ? r.h : r.w;
        bool thin = x->is_hairline || extent <= 2.5;
        if (!thin && !x->layer_rasterizes) continue;
        bool raster = x->layer_rasterizes && x->rasterization_scale > 0 && x->rasterization_scale < s - 0.05;
        bool misaligned = thin && (fraction(lead * s) > 0.15 || fraction((lead + extent) * s) > 0.15 ||
                                   extent * s < 0.9);
        if (!raster && !misaligned) continue;
        ScryRect band = thin ? (horizontal ? (ScryRect){r.x, r.y - 3, r.w, r.h + 6} :
                                             (ScryRect){r.x - 3, r.y, r.w + 6, r.h}) :
                               (ScryRect){r.x, r.y - 3, r.w, 6};
        ScryRect px;
        if (!to_pixels(frame, band, &px)) continue;
        ScryEsfConfig cfg = scry_esf_default_config();
        cfg.horizontal_edge = horizontal || !thin;
        cfg.min_edge_contrast = 0.03;
        ScryEsfResult res;
        if (!scry_spatial_measure_esf(frame, px, &cfg, &res, NULL) || !res.edge_found) continue;
        ScryFinding f = about(SCRY_DEFECT_SUBPIXEL_BLUR, SCRY_SEVERITY_WARN, x);
        f.measured_value = raster ? x->rasterization_scale : extent * s;
        f.threshold_value = raster ? s : 1;
        snprintf(f.summary, sizeof(f.summary),
                 "SUBPIXEL_BLUR %s: %s at %.2fx (edge at %.2fpt spans %.2fpx, 10-90%% rise %.2fpx)",
                 name_of(x), raster ? "layer rasterized below backing scale" : "edge off the pixel grid",
                 s, lead, extent * s, res.rise_width_px);
        push(o, &f);
    }
}

static void contrast(const ScryFrameView *frame, const Elems *e, Out *o) {
    for (size_t i = 0; i < e->count; i++) {
        const ScryElementSnapshot *x = &e->items[i];
        ScryRect px;
        if (!drawn(x) || !x->enabled || !has_text(x) || x->frame_pt.w < 8 || x->frame_pt.h < 8 ||
            !to_pixels(frame, x->frame_pt, &px)) continue;
        ScryContrastConfig cfg = scry_contrast_default_config();
        cfg.erosion_radius_px = px.h >= 12 ? 1 : 0;
        cfg.min_wcag_ratio = x->font_size_pt >= 18 ? 3.0 : 4.5;
        cfg.min_apca_lc = 0;
        ScryContrastResult res;
        if (!scry_spatial_measure_contrast(frame, px, &cfg, &res, NULL) || !res.valid || !res.fails_wcag ||
            res.core_fg_pixels < 4 || res.ring_bg_pixels < 4) continue;
        ScryFinding f = about(SCRY_DEFECT_LOW_CONTRAST, SCRY_SEVERITY_FAIL, x);
        f.measured_value = res.wcag_ratio;
        f.threshold_value = cfg.min_wcag_ratio;
        snprintf(f.summary, sizeof(f.summary),
                 "LOW_CONTRAST %s: %.2f:1 below %.1f:1 (ink #%02x%02x%02x on #%02x%02x%02x)", name_of(x),
                 res.wcag_ratio, cfg.min_wcag_ratio, res.fg_rgb[0], res.fg_rgb[1], res.fg_rgb[2],
                 res.bg_rgb[0], res.bg_rgb[1], res.bg_rgb[2]);
        push(o, &f);
    }
}

static void glyphs(const ScryFrameView *frame, const Elems *e, Out *o) {
    for (size_t i = 0; i < e->count; i++) {
        const ScryElementSnapshot *x = &e->items[i];
        if (!drawn(x) || !has_text(x)) continue;
        const ScryElementSnapshot *p = parent_of(e, x);
        ScryRect clip = x->clip_frame;
        if (!positive(clip) && p && p->clips_to_bounds && positive(p->frame_pt)) clip = p->frame_pt;
        if (!positive(clip) && x->clips_to_bounds) clip = x->frame_pt;
        if (!positive(clip)) continue;
        ScryRect r = x->frame_pt;
        double top = clip.y - r.y, bottom = (r.y + r.h) - (clip.y + clip.h);
        bool extent = x->text_extent_h_pt > clip.h + 0.5;
        if (top <= 0.5 && bottom <= 0.5 && !extent) continue;
        ScryRect region = intersect(clip, (ScryRect){r.x, clip.y, r.w, clip.h}), px;
        if (!to_pixels(frame, region, &px)) continue;
        ScryInkConfig cfg = scry_ink_default_config();
        ScryInkProfileResult ink;
        if (!scry_spatial_analyze_ink(frame, px, &cfg, &ink, NULL, NULL) || !ink.has_ink) continue;
        bool cut = (bottom > 0.5 && ink.clipped_bottom) || (top > 0.5 && ink.clipped_top) ||
                   (extent && (ink.clipped_bottom || ink.clipped_top));
        if (!cut) continue;
        ScryFinding f = about(SCRY_DEFECT_CLIPPED_GLYPH, SCRY_SEVERITY_FAIL, x);
        f.measured_value = fmax(fmax(top, bottom), x->text_extent_h_pt - clip.h);
        f.threshold_value = 0.5;
        snprintf(f.summary, sizeof(f.summary), "CLIPPED_GLYPH %s: ink reaches the %s clip edge (overflow %.2fpt)",
                 name_of(x), ink.clipped_bottom ? "bottom" : "top", f.measured_value);
        push(o, &f);
    }
}

static int frame_hook(void *ctx, const ScryFrameView *frame, const ScryElementSnapshot *elements,
                      size_t count, ScryFinding *out, size_t max, size_t *out_count) {
    (void)ctx;
    if (!out_count || (count && !elements) || (max && !out)) return -1;
    Out o = {out, max, 0};
    Elems e = index_elems(elements, count);
    if (!e.index || !e.parent) {
        free_elems(&e);
        return -1;
    }
    occlusion(&e, &o);
    lint(&e, &o);
    if (usable(frame)) {
        blur(frame, &e, &o);
        contrast(frame, &e, &o);
        glyphs(frame, &e, &o);
    }
    free_elems(&e);
    *out_count = o.count;
    return 0;
}

typedef struct {
    const ScryEvent *target;
    uint64_t prompt_ns;
    json_t *ambient;
    const char *cmd;
} Context;

static Context context(const ScryEvent *events, size_t count) {
    Context c = {.ambient = json_object(), .cmd = ""};
    for (size_t i = 0; i < count; i++) {
        const ScryEvent *ev = &events[i];
        if (eq(ev->kind, "scry.target")) {
            c.target = ev;
            c.cmd = ev->detail;
        } else if (eq(ev->kind, "scry.prompt")) {
            c.prompt_ns = ev->monotonic_ns;
        } else if (eq(ev->kind, "scry.ambient") && c.ambient) {
            PUT(c.ambient, ev->target_id, json_true());
        }
    }
    return c;
}

static void from_events(const ScryEvent *events, size_t count, const Elems *before, const Elems *after,
                        Out *o) {
    for (size_t i = 0; i < count; i++) {
        const ScryEvent *ev = &events[i];
        ScryDefectCode code;
        ScrySeverity level = SCRY_SEVERITY_FAIL;
        const char *label;
        if (eq(ev->kind, "sandbox.denied") || eq(ev->kind, "DENIED_EFFECT")) {
            code = SCRY_DEFECT_DENIED_EFFECT;
            label = "DENIED_EFFECT";
        } else if (eq(ev->kind, "main.stall") || eq(ev->kind, "stall")) {
            code = SCRY_DEFECT_MAIN_THREAD_STALL;
            level = SCRY_SEVERITY_WARN;
            label = "MAIN_THREAD_STALL";
        } else if (eq(ev->kind, "thread.violation")) {
            code = SCRY_DEFECT_MAIN_THREAD_VIOLATION;
            label = "MAIN_THREAD_VIOLATION";
        } else if (eq(ev->kind, "layout.ambiguous")) {
            code = SCRY_DEFECT_AMBIGUOUS_LAYOUT;
            label = "AMBIGUOUS_LAYOUT";
        } else continue;
        ScryFinding f = {.code = code, .severity = level, .start_seq = ev->seq, .end_seq = ev->seq};
        if (code == SCRY_DEFECT_MAIN_THREAD_STALL) {
            f.threshold_value = 8.0;
        }
        COPY(f.target_id, ev->target_id);
        COPY(f.source_loc, ev->source_loc);
        const ScryElementSnapshot *x = find(after, ev->target_id);
        if (!x) x = find(before, ev->target_id);
        if (x) {
            f.region_pt = x->frame_pt;
            COPY(f.ivar_name, x->owning_ivar);
            if (!f.source_loc[0]) COPY(f.source_loc, x->source_loc);
        }
        const char *detail = ev->detail[0] ? ev->detail :
                             code == SCRY_DEFECT_MAIN_THREAD_STALL ? "exceeded 8 ms" : ev->target_id;
        snprintf(f.summary, sizeof(f.summary), "%s %s", label, detail);
        trim_utf8(f.summary);
        push(o, &f);
    }
}

typedef struct {
    uint8_t *pixels;
    ScryFrameView view;
} Copy;

static bool neutralize(const ScryFrameView *frames, size_t count, ScryRect region, Copy *copies) {
    const ScryFrameView *base = &frames[0];
    ScryRect px = {0};
    bool mask = positive(region) && to_pixels(base, region, &px);
    for (size_t i = 0; i < count; i++) {
        const ScryFrameView *f = &frames[i];
        size_t bytes = (size_t)f->stride_bytes * f->height;
        copies[i].pixels = malloc(bytes ? bytes : 1);
        if (!copies[i].pixels) return false;
        memcpy(copies[i].pixels, f->rgba, bytes);
        copies[i].view = *f;
        copies[i].view.rgba = copies[i].pixels;
        if (!mask || !i) continue;
        for (uint32_t y = (uint32_t)px.y; y < (uint32_t)(px.y + px.h); y++) {
            memcpy(copies[i].pixels + (size_t)y * f->stride_bytes + (size_t)px.x * 4,
                   base->rgba + (size_t)y * base->stride_bytes + (size_t)px.x * 4, (size_t)px.w * 4);
        }
    }
    return true;
}

static void free_copies(Copy *copies, size_t count) {
    for (size_t i = 0; copies && i < count; i++) free(copies[i].pixels);
    free(copies);
}

static bool comparable(const ScryFrameView *frames, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (!usable(&frames[i]) || !same_size(&frames[i], &frames[0]) ||
            frames[i].backing_scale != frames[0].backing_scale) return false;
    }
    return count > 0;
}

static bool frames_distinct(const ScryFrameView *a, const ScryFrameView *b) {
    if (!same_size(a, b)) return true;
    size_t diff = 0;
    for (uint32_t y = 0; y < a->height; y++) {
        const uint8_t *p = a->rgba + (size_t)y * a->stride_bytes;
        const uint8_t *q = b->rgba + (size_t)y * b->stride_bytes;
        for (uint32_t x = 0; x < a->width; x++) {
            int dr = abs((int)p[x * 4] - (int)q[x * 4]);
            int dg = abs((int)p[x * 4 + 1] - (int)q[x * 4 + 1]);
            int db = abs((int)p[x * 4 + 2] - (int)q[x * 4 + 2]);
            if (dr > 8 || dg > 8 || db > 8) {
                if (++diff >= 16) return true;
            }
        }
    }
    return false;
}

static void flash(const ScryFrameView *frames, size_t count, const ScryElementSnapshot *target,
                  const Elems *after, Out *o) {
    if (count < 3 || !comparable(frames, count)) return;
    Copy *copies = calloc(count, sizeof(*copies));
    size_t *unique = calloc(count, sizeof(*unique));
    if (!copies || !unique || !neutralize(frames, count, target ? inset(target->frame_pt, 2) : (ScryRect){0}, copies)) {
        free(unique);
        free_copies(copies, count);
        return;
    }
    size_t ucount = 0;
    for (size_t i = 0; i < count; i++) {
        if (!ucount || frames_distinct(&copies[unique[ucount - 1]].view, &copies[i].view)) unique[ucount++] = i;
    }
    ScryFlashConfig cfg = scry_flash_default_config();
    ScryFlashResult best = {0};
    size_t best_index = 0;
    for (size_t i = 1; i + 1 < ucount; i++) {
        ScryFlashResult res;
        if (!scry_temporal_detect_flash(&copies[unique[i - 1]].view, &copies[unique[i]].view,
                                        &copies[unique[i + 1]].view, &cfg, &res, NULL) ||
            !res.detected) continue;
        if (!best.detected || res.affected_tiles > best.affected_tiles) {
            best = res;
            best_index = unique[i];
        }
    }
    free(unique);
    if (best.detected) {
        ScryFrameView *views = calloc(count, sizeof(*views));
        ScryEnergySummary energy = {0};
        ScryEnergyConfig ecfg = scry_energy_default_config();
        bool measured = false;
        if (views) {
            for (size_t i = 0; i < count; i++) views[i] = copies[i].view;
            measured = scry_temporal_analyze_energy(views, count, 0, false, &ecfg, NULL, 0, NULL, 0, &energy, NULL);
        }
        free(views);
        double s = frames[0].backing_scale;
        ScryRect region = {best.worst_region_px.x / s, best.worst_region_px.y / s,
                           best.worst_region_px.w / s, best.worst_region_px.h / s};
        ScryRect center = {region.x + region.w / 2, region.y + region.h / 2, 0, 0};
        const ScryElementSnapshot *x = innermost(after, center, true);
        if (!x) x = innermost(after, center, false);
        ScryFinding f = about(SCRY_DEFECT_TRANSIENT_FLASH, SCRY_SEVERITY_FAIL, x);
        f.region_pt = region;
        f.measured_value = best.max_impulse;
        f.threshold_value = cfg.threshold_luma;
        char energy_text[96] = "";
        if (measured) snprintf(energy_text, sizeof(energy_text), ", peak change energy %.3f", energy.peak_energy);
        snprintf(f.summary, sizeof(f.summary),
                 "TRANSIENT_FLASH %s: frame %zu of %zu departs and returns (%u tiles, impulse %.2f%s)",
                 x ? name_of(x) : "region", best_index, count, best.affected_tiles, best.max_impulse, energy_text);
        push(o, &f);
    }
    free_copies(copies, count);
}

static bool element_changed(const ScryElementSnapshot *b, const ScryElementSnapshot *a) {
    return !a || !eq(a->title, b->title) || !eq(a->value, b->value) || !eq(a->tooltip, b->tooltip) ||
           a->is_selected != b->is_selected || a->visible != b->visible;
}

static bool ambient(const Context *c, const ScryElementSnapshot *x) {
    return c && c->ambient && GET(c->ambient, x->ref);
}

static void color_only(const ScryFrameView *frames, size_t count, const ScryElementSnapshot *target,
                       const Context *c, const Elems *before, const Elems *after, Out *o) {
    if (count < 2 || !comparable(frames, count)) return;
    const ScryFrameView *a = &frames[0], *b = &frames[count - 1];
    ScryFloatMap map = {.width = a->width, .height = a->height, .stride_floats = a->width};
    map.capacity_floats = (size_t)a->width * a->height;
    map.data = malloc(map.capacity_floats * sizeof(float));
    ScryPerceptualDiffResult diff;
    if (!map.data || !scry_spatial_perceptual_diff(a, b, 0.05, &map, &diff)) {
        free(map.data);
        return;
    }
    double s = a->backing_scale;
    double area = (double)a->width * a->height / (s * s);
    for (size_t h = 0; h < after->count; h++) {
        const ScryElementSnapshot *holder = &after->items[h];
        if (!drawn(holder) || is_container(after, holder) || holder->is_text) continue;
        if (holder->frame_pt.w * holder->frame_pt.h > 0.25 * area) continue;
        if (target && (eq(holder->ref, target->ref) || within(after, holder, target))) continue;
        if (c && ambient(c, holder)) continue;
        ScryRect box;
        if (!to_pixels(a, holder->frame_pt, &box)) continue;
        uint32_t bx0 = (uint32_t)box.x, by0 = (uint32_t)box.y;
        uint32_t bx1 = (uint32_t)(box.x + box.w), by1 = (uint32_t)(box.y + box.h);
        uint32_t x0 = a->width, y0 = a->height, x1 = 0, y1 = 0;
        size_t changed_px = 0;
        for (uint32_t y = by0; y < by1; y++) {
            for (uint32_t x = bx0; x < bx1; x++) {
                if (map.data[(size_t)y * map.stride_floats + x] <= 0.05) continue;
                changed_px++;
                if (x < x0) x0 = x;
                if (y < y0) y0 = y;
                if (x > x1) x1 = x;
                if (y > y1) y1 = y;
            }
        }
        if (changed_px < 16 || x1 < x0 || y1 < y0) continue;
        const ScryElementSnapshot *parent = parent_of(after, holder);
        const ScryElementSnapshot *check_scope = parent ? parent : holder;
        const ScryElementSnapshot *group = (parent && parent->frame_pt.w * parent->frame_pt.h <= 0.5 * area) ? parent : holder;
        bool cue_changed = false;
        const ScryElementSnapshot *ancestor = find(before, check_scope->ref);
        for (size_t i = 0; ancestor && i < before->count && !cue_changed; i++) {
            const ScryElementSnapshot *x = &before->items[i];
            if (target && eq(x->ref, target->ref)) continue;
            if (ambient(c, x)) continue;
            if (!within(before, x, ancestor)) continue;
            const ScryElementSnapshot *now = find(after, x->ref);
            if (element_changed(x, now)) cue_changed = true;
        }
        for (size_t i = 0; i < after->count && !cue_changed; i++) {
            const ScryElementSnapshot *x = &after->items[i];
            if (ambient(c, x)) continue;
            if (within(after, x, check_scope) && !find(before, x->ref)) cue_changed = true;
        }
        if (cue_changed) continue;
        ScryRect px = {x0, y0, x1 - x0 + 1, y1 - y0 + 1};
        ScryRect pt = {px.x / s, px.y / s, px.w / s, px.h / s};
        ScryFrameView roi_a = *a, roi_b = *b;
        roi_a.width = roi_b.width = (uint32_t)px.w;
        roi_a.height = roi_b.height = (uint32_t)px.h;
        roi_a.rgba = a->rgba + (size_t)px.y * a->stride_bytes + (size_t)px.x * 4;
        roi_b.rgba = b->rgba + (size_t)px.y * b->stride_bytes + (size_t)px.x * 4;
        ScryColorOnlyResult res;
        if (!scry_spatial_check_color_only_signal(&roi_a, &roi_b, 0.05, 0.1, &res, NULL) ||
            !res.is_color_only_signal) continue;
        ScryFinding f = about(SCRY_DEFECT_COLOR_ONLY_SIGNAL, SCRY_SEVERITY_FAIL, group);
        f.region_pt = pt;
        f.measured_value = res.min_cvd_delta_e;
        f.threshold_value = 0.05;
        snprintf(f.summary, sizeof(f.summary),
                 "COLOR_ONLY_SIGNAL %s: state change in %s is carried by hue alone (OKLab dE %.3f, %.3f under CVD, "
                 "shape change %.3f, no text change)", name_of(group), name_of(holder), res.normal_delta_e,
                 res.min_cvd_delta_e, res.shape_structural_diff);
        push(o, &f);
    }
    free(map.data);
}

static void churn(const Elems *before, const Elems *after, Out *o) {
    json_t *seen = json_object();
    for (size_t i = 0; seen && i < after->count; i++) {
        const char *parent = after->items[i].parent_ref;
        if (!*parent || GET(seen, parent)) continue;
        PUT(seen, parent, json_true());
        const ScryElementSnapshot *owner = find(after, parent);
        size_t old_count = 0, new_count = 0, replaced = 0;
        const ScryElementSnapshot *olds[256], *news[256];
        for (size_t j = 0; j < before->count && old_count < 256; j++)
            if (eq(before->items[j].parent_ref, parent)) olds[old_count++] = &before->items[j];
        for (size_t j = 0; j < after->count && new_count < 256; j++)
            if (eq(after->items[j].parent_ref, parent)) news[new_count++] = &after->items[j];
        if (!old_count || old_count != new_count) continue;
        bool shape = true;
        for (size_t j = 0; j < old_count; j++) {
            if (!eq(olds[j]->role, news[j]->role)) shape = false;
            if (olds[j]->object_id[0] && news[j]->object_id[0] && !eq(olds[j]->object_id, news[j]->object_id))
                replaced++;
        }
        if (!shape || replaced < 2) continue;
        ScryFinding f = about(SCRY_DEFECT_VIEW_CHURN, SCRY_SEVERITY_WARN, owner);
        if (!owner) COPY(f.target_id, parent);
        f.measured_value = (double)replaced;
        f.threshold_value = 2;
        snprintf(f.summary, sizeof(f.summary),
                 "VIEW_CHURN %s: %zu of %zu children were replaced by new objects with the same roles",
                 owner ? name_of(owner) : parent, replaced, old_count);
        push(o, &f);
    }
    json_decref(seen);
}

static const ScryElementSnapshot *counterpart(const Elems *e, const ScryElementSnapshot *x) {
    if (x->identifier[0]) {
        for (size_t i = 0; i < e->count; i++) if (eq(e->items[i].identifier, x->identifier)) return &e->items[i];
    }
    return find(e, x->ref);
}

static void tooltip(const Context *c, const Elems *before, const Elems *after, Out *o) {
    if (!c->target || !eq(c->cmd, "hover")) return;
    const ScryElementSnapshot *t = find(before, c->target->target_id);
    if (!t || !t->tooltip[0]) return;
    const ScryElementSnapshot *now = counterpart(after, t);
    const char *why = !now ? "the hovered element was removed" :
                      !now->tooltip[0] ? "the hovered element lost its tooltip" :
                      t->object_id[0] && now->object_id[0] && !eq(t->object_id, now->object_id) ?
                      "the hovered element was replaced by a new view" : NULL;
    if (!why) return;
    ScryFinding f = about(SCRY_DEFECT_TOOLTIP_DROP, SCRY_SEVERITY_WARN, t);
    snprintf(f.summary, sizeof(f.summary), "TOOLTIP_DROP %s: %s while hovering", name_of(t), why);
    push(o, &f);
}

static bool pixel_effect(const ScryFrameView *frames, size_t count, const Elems *before, const Elems *after,
                         const Context *c, const ScryElementSnapshot *target) {
    if (count < 2 || !comparable(frames, count)) return false;
    const ScryFrameView *a = &frames[0], *b = &frames[count - 1];
    uint8_t *skip = calloc((size_t)a->width * a->height, 1);
    if (!skip) return false;
    const Elems *trees[] = {before, after};
    for (size_t t = 0; t < 2; t++) {
        for (size_t i = 0; i < trees[t]->count; i++) {
            const ScryElementSnapshot *x = &trees[t]->items[i];
            const ScryElementSnapshot *other = find(trees[1 - t], x->ref);
            bool focus = other && other->focused != x->focused;
            double pad = x == target || (target && eq(x->ref, target->ref)) ? 2 : focus ? 4 : 1;
            ScryRect px;
            if (!(x == target || (target && eq(x->ref, target->ref)) || focus || ambient(c, x)) ||
                !to_pixels(a, inset(x->frame_pt, pad), &px)) continue;
            for (uint32_t y = (uint32_t)px.y; y < (uint32_t)(px.y + px.h); y++)
                memset(skip + (size_t)y * a->width + (size_t)px.x, 1, (size_t)px.w);
        }
    }
    size_t changed = 0;
    for (uint32_t y = 0; y < a->height && changed <= 16; y++) {
        const uint8_t *p = a->rgba + (size_t)y * a->stride_bytes, *q = b->rgba + (size_t)y * b->stride_bytes;
        for (uint32_t x = 0; x < a->width; x++) {
            if (skip[(size_t)y * a->width + x]) continue;
            int d = 0;
            for (int k = 0; k < 3; k++) {
                int v = abs((int)p[x * 4 + k] - (int)q[x * 4 + k]);
                if (v > d) d = v;
            }
            if (d > 24) changed++;
        }
    }
    free(skip);
    return changed > 16;
}

static bool event_effect(const Context *c, const ScryEvent *events, size_t count) {
    bool interposed_accept = false;
    for (size_t i = 0; i < count; i++) {
        if (eq(events[i].kind, "scry.interposed_accept")) interposed_accept = true;
    }
    for (size_t i = 0; i < count; i++) {
        const ScryEvent *ev = &events[i];
        if (!strncmp(ev->kind, "modal.", 6) || eq(ev->kind, "sandbox.denied") ||
            eq(ev->kind, "sandbox.redirect") || eq(ev->kind, "scry.effect")) return true;
        if (interposed_accept) continue;
        bool initiated = eq(ev->kind, "world.request") || eq(ev->kind, "world.accept") ||
                         eq(ev->kind, "world.app_write") || eq(ev->kind, "world.held");
        if (initiated && c->target && ev->monotonic_ns >= c->target->monotonic_ns &&
            (!c->prompt_ns || ev->monotonic_ns <= c->prompt_ns)) return true;
    }
    return false;
}

static bool tree_effect(const Context *c, const Elems *before, const Elems *after, const ScryElementSnapshot *t) {
    for (size_t i = 0; i < before->count; i++) {
        const ScryElementSnapshot *b = &before->items[i], *a = find(after, b->ref);
        if (ambient(c, b)) continue;
        if (!a) return true;
        bool self = eq(b->ref, t->ref);
        bool push_self = self && eq(b->role, "AXButton");
        bool changed = push_self
            ? (!eq(a->title, b->title) || !eq(a->value, b->value) || !eq(a->tooltip, b->tooltip) || a->visible != b->visible)
            : element_changed(b, a);
        ScryRect p = b->frame_pt, q = a->frame_pt;
        if (changed || a->occluded != b->occluded || !eq(a->object_id, b->object_id) ||
            !eq(a->role, b->role) || fabs(p.x - q.x) > 0.5 || fabs(p.y - q.y) > 0.5 ||
            fabs(p.w - q.w) > 0.5 || fabs(p.h - q.h) > 0.5 || (!self && a->enabled != b->enabled)) return true;
    }
    for (size_t i = 0; i < after->count; i++) {
        if (!find(before, after->items[i].ref) && !ambient(c, &after->items[i])) return true;
    }
    return false;
}

static const ScryElementSnapshot *same_target(const Elems *after, const ScryElementSnapshot *b) {
    if (b->semantic_locator[0]) {
        for (size_t i = 0; i < after->count; i++) {
            if (eq(after->items[i].semantic_locator, b->semantic_locator)) return &after->items[i];
        }
    }
    if (b->identifier[0]) {
        for (size_t i = 0; i < after->count; i++) {
            const ScryElementSnapshot *a = &after->items[i];
            if (eq(a->identifier, b->identifier) && eq(a->role, b->role) && eq(a->title, b->title)) return a;
        }
    }
    if (b->title[0]) {
        const ScryElementSnapshot *best = NULL;
        double best_d = 1e18;
        for (size_t i = 0; i < after->count; i++) {
            const ScryElementSnapshot *a = &after->items[i];
            if (!eq(a->role, b->role) || !eq(a->title, b->title)) continue;
            if (b->window_number && a->window_number && a->window_number != b->window_number) continue;
            double d = fabs(a->frame_pt.x - b->frame_pt.x) + fabs(a->frame_pt.y - b->frame_pt.y);
            if (!best || d < best_d) {
                best = a;
                best_d = d;
            }
        }
        return best;
    }
    const ScryElementSnapshot *a = counterpart(after, b);
    return (a && eq(a->role, b->role)) ? a : NULL;
}

static bool segment_reverted_event(const ScryEvent *events, size_t count, const ScryElementSnapshot *b) {
    for (size_t i = 0; i < count; i++) {
        const ScryEvent *ev = &events[i];
        if (!eq(ev->kind, "state.segment_reverted")) continue;
        if (!ev->target_id[0] || (b->title[0] && eq(ev->target_id, b->title)) ||
            (b->identifier[0] && eq(ev->target_id, b->identifier))) return true;
    }
    return false;
}

static void segment_revert_shift(const Context *c, const ScryEvent *events, size_t count,
                                 const Elems *before, const Elems *after, Out *o) {
    if (!c->target || !eq(c->cmd, "click")) return;
    const ScryElementSnapshot *b = find(before, c->target->target_id);
    if (!b || !b->enabled || !eq(b->role, "AXButton")) return;
    const ScryElementSnapshot *a = same_target(after, b);
    if (!a) return;
    if (segment_reverted_event(events, count, b) && eq(a->value, "0") && !a->is_selected) {
        ScryFinding f = about(SCRY_DEFECT_STATE_REVERSAL, SCRY_SEVERITY_FAIL, a);
        snprintf(f.summary, sizeof(f.summary),
                 "STATE_REVERSAL %s: clicked segment %s reverted to unselected state",
                 name_of(a), a->title[0] ? a->title : a->ref);
        push(o, &f);
    }
    double dy = a->frame_pt.y - b->frame_pt.y;
    double dx = a->frame_pt.x - b->frame_pt.x;
    if (fabs(dy) > 4.0 || fabs(dx) > 4.0) {
        ScryFinding f = about(SCRY_DEFECT_LAYOUT_THRASH, SCRY_SEVERITY_WARN, a);
        f.measured_value = fmax(fabs(dx), fabs(dy));
        f.threshold_value = 4.0;
        snprintf(f.summary, sizeof(f.summary),
                 "LAYOUT_THRASH %s: clicked target %s shifted by (%.1f, %.1f)pt",
                 name_of(a), a->title[0] ? a->title : a->ref, dx, dy);
        push(o, &f);
    }
}

static void no_effect(const Context *c, const ScryEvent *events, size_t count, const ScryFrameView *frames,
                      size_t frame_count, const Elems *before, const Elems *after, Out *o) {
    if (!c->target || !(eq(c->cmd, "click") || eq(c->cmd, "press"))) return;
    const ScryElementSnapshot *t = find(before, c->target->target_id);
    if (!t || !t->enabled || event_effect(c, events, count) || tree_effect(c, before, after, t) ||
        pixel_effect(frames, frame_count, before, after, c, t)) return;
    ScryFinding f = about(SCRY_DEFECT_NO_EFFECT, SCRY_SEVERITY_FAIL, t);
    snprintf(f.summary, sizeof(f.summary), "NO_EFFECT %s %s", name_of(t), t->title);
    push(o, &f);
}

static int action_hook(void *ctx, uint64_t action_id, const ScryEvent *events, size_t event_count,
                       const ScryFrameView *frames, size_t frame_count, const ScryElementSnapshot *before_elems,
                       size_t before_count, const ScryElementSnapshot *after_elems, size_t after_count,
                       ScryFinding *out, size_t max, size_t *out_count) {
    (void)ctx;
    if (!out_count || (event_count && !events) || (frame_count && !frames) || (before_count && !before_elems) ||
        (after_count && !after_elems) || (max && !out)) return -1;
    Out o = {out, max, 0};
    Elems before = index_elems(before_elems, before_count), after = index_elems(after_elems, after_count);
    Context c = context(events, event_count);
    int rc = -1;
    if (before.index && before.parent && after.index && after.parent && c.ambient) {
        const ScryElementSnapshot *target = c.target ? find(&before, c.target->target_id) : NULL;
        from_events(events, event_count, &before, &after, &o);
        flash(frames, frame_count, target, &after, &o);
        color_only(frames, frame_count, target, &c, &before, &after, &o);
        churn(&before, &after, &o);
        tooltip(&c, &before, &after, &o);
        segment_revert_shift(&c, events, event_count, &before, &after, &o);
        no_effect(&c, events, event_count, frames, frame_count, &before, &after, &o);
        rc = 0;
    }
    for (size_t i = 0; i < o.count; i++) {
        if (!o.items[i].action_id) o.items[i].action_id = action_id;
    }
    json_decref(c.ambient);
    free_elems(&before);
    free_elems(&after);
    *out_count = o.count;
    return rc;
}

static int diff_hook(void *ctx, const ScryFrameView *a, const ScryFrameView *b, ScryDiffMetrics *m) {
    (void)ctx;
    if (!m || !usable(a) || !usable(b) || !same_size(a, b)) return -1;
    *m = (ScryDiffMetrics){0};
    ScryPerceptualDiffResult diff;
    if (scry_spatial_perceptual_diff(a, b, 0.02, NULL, &diff)) {
        m->oklab_delta_e = diff.mean_delta_e;
        m->local_ssim = diff.mean_ssim;
        m->changed_pixel_ratio = (double)diff.differing_pixels / ((double)a->width * a->height);
        m->perceptual_valid = true;
    }
    ScryPhaseCorrResult flow;
    if (scry_temporal_phase_correlate(a, b, &flow) && flow.valid) {
        m->flow_dx = flow.dx_px;
        m->flow_dy = flow.dy_px;
        m->flow_valid = true;
    }
    m->computed_by_core = m->perceptual_valid;
    return m->perceptual_valid ? 0 : -1;
}

static bool identical(const ScryFrameView *a, const ScryFrameView *b) {
    if (!same_size(a, b)) return false;
    for (uint32_t y = 0; y < a->height; y++) {
        if (memcmp(a->rgba + (size_t)y * a->stride_bytes, b->rgba + (size_t)y * b->stride_bytes, (size_t)a->width * 4))
            return false;
    }
    return true;
}

static bool filmstrip(const char *path, const ScryFrameView *frames, size_t count) {
    ScryFilmstripItem *items = calloc(count, sizeof(*items));
    size_t n = 0;
    for (size_t i = 0; items && i < count; i++) {
        if (n && identical(&items[n - 1].frame, &frames[i])) {
            items[n - 1].repeat_count++;
            continue;
        }
        items[n] = (ScryFilmstripItem){.frame = frames[i], .repeat_count = 1};
        snprintf(items[n].label, sizeof(items[n].label), "frame %zu", i);
        n++;
    }
    bool ok = items && scry_evidence_compose_filmstrip(items, n, 8, path, NULL);
    free(items);
    return ok;
}

static bool three_up(const char *path, const ScryFrameView *a, const ScryFrameView *b) {
    if (!same_size(a, b)) return false;
    ScryFloatMap map = {.width = a->width, .height = a->height, .stride_floats = a->width};
    map.capacity_floats = (size_t)a->width * a->height;
    map.data = malloc(map.capacity_floats * sizeof(float));
    ScryPerceptualDiffResult diff;
    bool ok = map.data && scry_spatial_perceptual_diff(a, b, 0.02, &map, &diff);
    ScryFloatMapView view = {map.width, map.height, map.stride_floats, map.data};
    ok = ok && scry_evidence_compose_3up_diff(a, b, &view, fmax(0.05, diff.max_delta_e), path, NULL);
    free(map.data);
    return ok;
}

static int compose_hook(void *ctx, const char *kind, const char *path, const ScryFrameView *frames,
                        size_t count, const ScryRect *roi) {
    (void)ctx;
    if (!kind || !path || !frames || !count) {
        errno = EINVAL;
        return -1;
    }
    for (size_t i = 0; i < count; i++) {
        if (!usable(&frames[i])) {
            errno = EINVAL;
            return -1;
        }
    }
    bool ok = false;
    unsigned scale = 0, rows = 0, cols = 0;
    if (eq(kind, "film")) ok = filmstrip(path, frames, count);
    else if (eq(kind, "diff3") && count == 2) ok = three_up(path, &frames[0], &frames[1]);
    else if (sscanf(kind, "loupe:%u", &scale) == 1 && roi && scale >= 1 && scale <= 16) {
        ok = scry_evidence_compose_loupe(&frames[0], *roi, scale, strstr(kind, ":grid") != NULL, false, path, NULL);
    } else if (sscanf(kind, "matrix:%ux%u", &rows, &cols) == 2 && rows && cols && (size_t)rows * cols == count) {
        ScryMatrixSpec spec = {.rows = rows, .cols = cols, .tiles = frames, .gap_px = 8};
        ok = scry_evidence_compose_matrix(&spec, path, NULL);
    } else {
        errno = ENOTSUP;
        return -1;
    }
    if (!ok) errno = EIO;
    return ok ? 0 : -1;
}

static const ScryOracleHooks core_hooks = {
    .analyze_action = action_hook,
    .analyze_frame = frame_hook,
    .diff_frames = diff_hook,
    .compose_evidence = compose_hook,
};

void register_core_hooks(void) {
    scry_oracle_register_hooks(&core_hooks);
}
