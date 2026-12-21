#include "scry/core_spatial.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

ScryDesignLintConfig scry_design_lint_default_config(void) {
    return (ScryDesignLintConfig){
        .alignment_near_miss_min_pt = 0.5,
        .alignment_near_miss_max_pt = 2,
        .spacing_grid_pt = 4,
        .spacing_tolerance_pt = 0.5,
        .min_destructive_gap_pt = 12,
        .min_overlap_area_pt2 = 1,
        .clip_tolerance_pt = 0.5
    };
}

static bool nonnegative(double value) {
    return isfinite(value) && value >= 0;
}

static bool valid_rect(ScryRect r) {
    return isfinite(r.x) && isfinite(r.y) && nonnegative(r.w) && nonnegative(r.h) &&
           isfinite(r.x + r.w) && isfinite(r.y + r.h);
}

static bool valid_config(const ScryDesignLintConfig *cfg) {
    return cfg && nonnegative(cfg->alignment_near_miss_min_pt) &&
           isfinite(cfg->alignment_near_miss_max_pt) &&
           cfg->alignment_near_miss_max_pt >= cfg->alignment_near_miss_min_pt &&
           isfinite(cfg->spacing_grid_pt) && cfg->spacing_grid_pt > 0 &&
           nonnegative(cfg->spacing_tolerance_pt) && nonnegative(cfg->min_destructive_gap_pt) &&
           nonnegative(cfg->min_overlap_area_pt2) && nonnegative(cfg->clip_tolerance_pt);
}

void scry_design_hit_target_5points(ScryRect r, double inset, ScryPoint points[5]) {
    if (!points || !valid_rect(r) || !isfinite(inset)) return;
    double dx = fmin(r.w / 2, fmax(0, inset)), dy = fmin(r.h / 2, fmax(0, inset));
    points[0] = (ScryPoint){r.x + r.w / 2, r.y + r.h / 2};
    points[1] = (ScryPoint){r.x + dx, r.y + dy};
    points[2] = (ScryPoint){r.x + (r.w - dx), r.y + dy};
    points[3] = (ScryPoint){r.x + dx, r.y + (r.h - dy)};
    points[4] = (ScryPoint){r.x + (r.w - dx), r.y + (r.h - dy)};
}

typedef struct {
    const ScryDesignLintConfig *cfg;
    ScryDesignLintSummary *summary;
    ScryFinding *findings;
    size_t capacity, written;
} Lint;

static void issue(Lint *lint, ScryDefectCode code, ScrySeverity severity,
                  const ScryUiNode *node, const ScryUiNode *related, const char *description,
                  double value, double threshold) {
    if (lint->written == lint->capacity) return;
    ScryFinding *f = &lint->findings[lint->written++];
    *f = (ScryFinding){.code = code, .severity = severity, .region_pt = node->frame_pt,
                       .measured_value = value, .threshold_value = threshold};
    snprintf(f->target_id, sizeof(f->target_id), "%.*s", SCRY_MAX_ID - 1, node->id);
    snprintf(f->summary, sizeof(f->summary), "%s: %s%s%.*s (%.5g, threshold %.5g)",
             description, f->target_id, related ? " and " : "",
             SCRY_MAX_ID, related ? related->id : "", value, threshold);
}

static void check_node(Lint *lint, const ScryUiNode *node, const ScryUiNode *parent) {
    if (node->is_text && node->is_truncated) {
        ++lint->summary->truncation_count;
        issue(lint, SCRY_DEFECT_TEXT_TRUNCATION, SCRY_SEVERITY_FAIL, node, NULL,
              "Text truncation", 1, 0);
    }
    if (!parent) return;
    ScryRect p = parent->frame_pt, r = node->frame_pt;
    double x = fmax(p.x - r.x, r.x + r.w - (p.x + p.w));
    double y = fmax(p.y - r.y, r.y + r.h - (p.y + p.h));
    double outside = fmax(x, y);
    if (outside > lint->cfg->clip_tolerance_pt) {
        ++lint->summary->ancestor_clip_count;
        issue(lint, SCRY_DEFECT_ANCESTOR_CLIP, SCRY_SEVERITY_FAIL, node, parent,
              "Child exceeds parent in pt", outside, lint->cfg->clip_tolerance_pt);
    }
}

static bool near_miss(const ScryDesignLintConfig *cfg, double diff) {
    return diff > 0 && diff >= cfg->alignment_near_miss_min_pt && diff <= cfg->alignment_near_miss_max_pt;
}

static bool aligned_elsewhere(const ScryDesignLintConfig *cfg, double lead, double center, double trail) {
    return (center <= 1.0 && center < lead) ||
           (trail < cfg->alignment_near_miss_min_pt && trail < lead);
}

static void check_pair(Lint *lint, const ScryUiNode *a, const ScryUiNode *b) {
    const ScryDesignLintConfig *cfg = lint->cfg;
    ScryRect p = a->frame_pt, q = b->frame_pt;
    double width = fmin(p.x + p.w, q.x + q.w) - fmax(p.x, q.x);
    double height = fmin(p.y + p.h, q.y + q.h) - fmax(p.y, q.y);
    if (width > 0 && height > 0 && width * height >= cfg->min_overlap_area_pt2) {
        const ScryUiNode *above = a > b ? a : b, *below = a > b ? b : a;
        ++lint->summary->overlap_count;
        issue(lint, SCRY_DEFECT_SIBLING_OVERLAP, SCRY_SEVERITY_FAIL, above, below,
              "Sibling overlap in pt^2", width * height, cfg->min_overlap_area_pt2);
    }
    double dx = fabs(p.x - q.x), dy = fabs(p.y - q.y);
    if (near_miss(cfg, dx) &&
        aligned_elsewhere(cfg, dx, fabs((p.x + p.w / 2) - (q.x + q.w / 2)), fabs((p.x + p.w) - (q.x + q.w))))
        dx = 0;
    if (near_miss(cfg, dy) &&
        aligned_elsewhere(cfg, dy, fabs((p.y + p.h / 2) - (q.y + q.h / 2)), fabs((p.y + p.h) - (q.y + q.h))))
        dy = 0;
    if (near_miss(cfg, dx) || near_miss(cfg, dy)) {
        ++lint->summary->alignment_near_miss_count;
        issue(lint, SCRY_DEFECT_ALIGNMENT_DRIFT, SCRY_SEVERITY_WARN, a, b,
              near_miss(cfg, dx) ? "Left rail drift in pt" : "Top rail drift in pt",
              near_miss(cfg, dx) ? dx : dy, cfg->alignment_near_miss_max_pt);
    }
    if ((a->is_destructive && b->is_primary_action) || (b->is_destructive && a->is_primary_action)) {
        double gap = hypot(fmax(0, -width), fmax(0, -height));
        if (gap < cfg->min_destructive_gap_pt) {
            ++lint->summary->destructive_proximity_count;
            issue(lint, SCRY_DEFECT_SPACING_RHYTHM, SCRY_SEVERITY_WARN,
                  a->is_destructive ? a : b, a->is_destructive ? b : a,
                  "destructive proximity in pt", gap, cfg->min_destructive_gap_pt);
        }
    }
}

typedef struct {
    const ScryUiNode *node;
    double start, end, perp_start, perp_end;
} AxisEntry;

static int by_parent_and_start(const void *lhs, const void *rhs) {
    const AxisEntry *a = lhs, *b = rhs;
    if (a->node->parent_index != b->node->parent_index) {
        return a->node->parent_index < b->node->parent_index ? -1 : 1;
    }
    if (a->start != b->start) return a->start < b->start ? -1 : 1;
    if (a->end != b->end) return a->end < b->end ? -1 : 1;
    return (a->node > b->node) - (a->node < b->node);
}

static bool hairline(const ScryUiNode *node) {
    return node->frame_pt.h <= 2.0 || node->frame_pt.w <= 2.0;
}

static void check_siblings(Lint *lint, AxisEntry *entries, size_t count, bool vertical) {
    for (size_t i = 0; i < count; ++i) {
        ScryRect r = entries[i].node->frame_pt;
        entries[i].start = vertical ? r.y : r.x;
        entries[i].end = entries[i].start + (vertical ? r.h : r.w);
        entries[i].perp_start = vertical ? r.x : r.y;
        entries[i].perp_end = entries[i].perp_start + (vertical ? r.w : r.h);
    }
    qsort(entries, count, sizeof(*entries), by_parent_and_start);
    size_t first = 0;
    while (first < count) {
        size_t group_end = first + 1;
        while (group_end < count &&
               entries[group_end].node->parent_index == entries[first].node->parent_index) {
            ++group_end;
        }
        if (!vertical) {
            for (size_t i = first + 1; i < group_end; ++i) {
                for (size_t j = first; j < i; ++j) check_pair(lint, entries[j].node, entries[i].node);
            }
        }
        for (size_t i = first; i < group_end; ++i) {
            if (hairline(entries[i].node)) continue;
            for (size_t j = i + 1; j < group_end; ++j) {
                if (hairline(entries[j].node)) continue;
                double overlap = fmin(entries[i].perp_end, entries[j].perp_end) -
                                 fmax(entries[i].perp_start, entries[j].perp_start);
                if (overlap <= 0) continue;
                double gap = entries[j].start - entries[i].end;
                if (gap < 0) continue;
                if (gap == 0) break;
                double deviation = fabs(remainder(gap, lint->cfg->spacing_grid_pt));
                if (deviation > lint->cfg->spacing_tolerance_pt) {
                    ++lint->summary->spacing_rhythm_violation_count;
                    issue(lint, SCRY_DEFECT_SPACING_RHYTHM, SCRY_SEVERITY_WARN, entries[i].node, entries[j].node,
                          vertical ? "Vertical grid deviation in pt" : "Horizontal grid deviation in pt",
                          deviation, lint->cfg->spacing_tolerance_pt);
                }
                break;
            }
        }
        first = group_end;
    }
}

static int by_value(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static size_t census(const ScryUiNode *nodes, size_t count, double *values, bool fonts) {
    size_t n = 0;
    for (size_t i = 0; i < count; ++i) {
        double v = fonts ? nodes[i].font_size_pt : nodes[i].corner_radius_pt;
        if (v > 0) values[n++] = round(10 * v);
    }
    qsort(values, n, sizeof(double), by_value);
    size_t unique = 0;
    for (size_t i = 0; i < n; ++i) {
        if (!i || values[i] != values[i - 1]) ++unique;
    }
    return unique;
}

bool scry_design_lint(
    const ScryUiNode *nodes, size_t count, const ScryDesignLintConfig *cfg,
    ScryFinding *findings, size_t capacity, size_t *finding_count, ScryDesignLintSummary *summary
) {
    if (!valid_config(cfg) || !summary || (count && !nodes) || (capacity && !findings) ||
        count > SIZE_MAX / sizeof(AxisEntry)) return false;
    *summary = (ScryDesignLintSummary){0};
    if (finding_count) *finding_count = 0;
    if (!count) return true;
    for (size_t i = 0; i < count; ++i) {
        if (!valid_rect(nodes[i].frame_pt) || !isfinite(nodes[i].font_size_pt) ||
            !isfinite(nodes[i].corner_radius_pt)) return false;
    }

    AxisEntry *entries = malloc(count * sizeof(*entries));
    double *values = malloc(count * sizeof(*values));
    if (!entries || !values) {
        free(entries);
        free(values);
        return false;
    }
    Lint lint = {.cfg = cfg, .summary = summary, .findings = findings, .capacity = capacity};
    for (size_t i = 0; i < count; ++i) {
        entries[i].node = &nodes[i];
        int32_t p = nodes[i].parent_index;
        const ScryUiNode *parent = p >= 0 && (size_t)p < count ? &nodes[p] : NULL;
        check_node(&lint, &nodes[i], parent);
    }
    summary->unique_font_sizes = census(nodes, count, values, true);
    summary->unique_corner_radii = census(nodes, count, values, false);
    free(values);
    check_siblings(&lint, entries, count, false);
    check_siblings(&lint, entries, count, true);
    free(entries);
    if (finding_count) *finding_count = lint.written;
    return true;
}
