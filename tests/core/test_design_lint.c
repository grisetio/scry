#include "scry/core_spatial.h"
#include "test_harness.h"

static void clean_layout_and_census(ScryTestCtx *ctx) {
    ScryUiNode nodes[] = {
        {.id = "container", .parent_index = -1, .frame_pt = {0, 0, 200, 200}},
        {.id = "label", .parent_index = 0, .frame_pt = {12, 12, 32, 16},
         .is_text = true, .font_size_pt = 13, .corner_radius_pt = 4.01},
        {.id = "confirm", .parent_index = 0, .frame_pt = {12, 36, 32, 16},
         .is_primary_action = true, .font_size_pt = 13.04, .corner_radius_pt = 4.04},
        {.id = "delete", .parent_index = 0, .frame_pt = {56, 36, 32, 16},
         .is_destructive = true, .font_size_pt = 13.06, .corner_radius_pt = 4.08},
        {.id = "child", .parent_index = 1, .frame_pt = {12, 12, 32, 16}, .is_truncated = true}
    };
    ScryDesignLintConfig cfg = scry_design_lint_default_config();
    ScryDesignLintSummary s;
    ScryFinding f[8];
    size_t n;
    SCRY_CHECK(ctx, scry_design_lint(nodes, 5, &cfg, f, 8, &n, &s));
    SCRY_CHECK(ctx, n == 0 && !s.overlap_count && !s.ancestor_clip_count && !s.truncation_count);
    SCRY_CHECK(ctx, !s.alignment_near_miss_count && !s.spacing_rhythm_violation_count);
    SCRY_CHECK(ctx, !s.destructive_proximity_count && s.unique_font_sizes == 2 && s.unique_corner_radii == 2);
    SCRY_CHECK(ctx, scry_design_lint(NULL, 0, &cfg, NULL, 0, &n, &s));
    SCRY_CHECK(ctx, n == 0 && s.unique_font_sizes == 0 && s.unique_corner_radii == 0);
}

static void overlap_clip_truncation(ScryTestCtx *ctx) {
    ScryUiNode nodes[] = {
        {.id = "box", .parent_index = -1, .frame_pt = {10, 10, 40, 40}},
        {.id = "message", .parent_index = 0, .frame_pt = {10, 10, 20, 20},
         .is_text = true, .is_truncated = true},
        {.id = "badge", .parent_index = 0, .frame_pt = {26, 26, 25, 24}}
    };
    ScryDesignLintConfig cfg = scry_design_lint_default_config();
    cfg.min_overlap_area_pt2 = 16;
    ScryDesignLintSummary s;
    ScryFinding f[4];
    size_t n;
    SCRY_CHECK(ctx, scry_design_lint(nodes, 3, &cfg, f, 4, &n, &s));
    SCRY_CHECK(ctx, n == 3 && s.truncation_count == 1 && s.ancestor_clip_count == 1 && s.overlap_count == 1);
    SCRY_CHECK(ctx, f[0].code == SCRY_DEFECT_TEXT_TRUNCATION && !strcmp(f[0].target_id, "message"));
    SCRY_CHECK(ctx, f[1].code == SCRY_DEFECT_ANCESTOR_CLIP && f[1].measured_value == 1 &&
                    f[1].region_pt.x == 26 && !strcmp(f[1].target_id, "badge"));
    SCRY_CHECK(ctx, f[2].code == SCRY_DEFECT_SIBLING_OVERLAP && f[2].measured_value == 16);
    f[1].code = SCRY_DEFECT_NONE;
    SCRY_CHECK(ctx, scry_design_lint(nodes, 3, &cfg, f, 1, &n, &s));
    SCRY_CHECK(ctx, n == 1 && s.overlap_count == 1 && f[1].code == SCRY_DEFECT_NONE);
    nodes[1].is_truncated = false;
    nodes[2].frame_pt.w = 24.5;
    cfg.min_overlap_area_pt2 = 16.1;
    SCRY_CHECK(ctx, scry_design_lint(nodes, 3, &cfg, f, 4, &n, &s));
    SCRY_CHECK(ctx, !n && !s.overlap_count && !s.ancestor_clip_count && !s.truncation_count);
}

static void misaligned_rails_and_spacing(ScryTestCtx *ctx) {
    ScryUiNode nodes[] = {
        {.parent_index = -1, .frame_pt = {14, 53, 12, 12}},
        {.parent_index = -1, .frame_pt = {12, 12, 12, 12}},
        {.parent_index = -1, .frame_pt = {13, 32, 12, 12}}
    };
    ScryDesignLintConfig cfg = scry_design_lint_default_config();
    ScryDesignLintSummary s;
    ScryFinding f[6];
    size_t n;
    for (int axis = 0; axis < 2; ++axis) {
        SCRY_CHECK(ctx, scry_design_lint(nodes, 3, &cfg, f, 6, &n, &s));
        SCRY_CHECK(ctx, n == 4 && s.alignment_near_miss_count == 3 && s.spacing_rhythm_violation_count == 1);
        size_t spacing = 0, alignment = 0;
        for (size_t i = 0; i < n; ++i) {
            if (f[i].code == SCRY_DEFECT_ALIGNMENT_DRIFT) ++alignment;
            if (f[i].code == SCRY_DEFECT_SPACING_RHYTHM) {
                ++spacing;
                SCRY_CHECK_NEAR(ctx, f[i].measured_value, 1, 0);
            }
        }
        SCRY_CHECK(ctx, spacing == 1 && alignment == 3);
        for (size_t i = 0; i < 3; ++i) {
            ScryRect r = nodes[i].frame_pt;
            nodes[i].frame_pt = (ScryRect){r.y, r.x, r.h, r.w};
        }
    }
    nodes[0].frame_pt = (ScryRect){12, 52.5, 12, 12};
    nodes[2].frame_pt.x = 12;
    SCRY_CHECK(ctx, scry_design_lint(nodes, 3, &cfg, f, 6, &n, &s));
    SCRY_CHECK(ctx, !n && !s.spacing_rhythm_violation_count && !s.alignment_near_miss_count);

    ScryUiNode clean_two_row[] = {
        {.id = "title", .parent_index = -1, .frame_pt = {12, 12, 70, 16}},
        {.id = "ok", .parent_index = -1, .frame_pt = {148, 36, 40, 16}}
    };
    SCRY_CHECK(ctx, scry_design_lint(clean_two_row, 2, &cfg, f, 6, &n, &s));
    SCRY_CHECK(ctx, !n && !s.spacing_rhythm_violation_count);

    ScryUiNode bad_two_row[] = {
        {.id = "header", .parent_index = -1, .frame_pt = {12, 12, 176, 16}},
        {.id = "cancel", .parent_index = -1, .frame_pt = {12, 36, 40, 16}},
        {.id = "ok", .parent_index = -1, .frame_pt = {58, 36, 40, 16}}
    };
    SCRY_CHECK(ctx, scry_design_lint(bad_two_row, 3, &cfg, f, 6, &n, &s));
    SCRY_CHECK(ctx, n == 1 && s.spacing_rhythm_violation_count == 1);
    SCRY_CHECK(ctx, f[0].code == SCRY_DEFECT_SPACING_RHYTHM && strstr(f[0].summary, "cancel") && strstr(f[0].summary, "ok"));

    ScryUiNode flush_rows[] = {
        {.id = "row1", .parent_index = -1, .frame_pt = {0, 0, 200, 22}},
        {.id = "row2", .parent_index = -1, .frame_pt = {0, 22, 200, 22}},
        {.id = "footer", .parent_index = -1, .frame_pt = {0, 52, 200, 20}}
    };
    SCRY_CHECK(ctx, scry_design_lint(flush_rows, 3, &cfg, f, 6, &n, &s));
    SCRY_CHECK(ctx, !n && !s.spacing_rhythm_violation_count);
}

static void centered_hairline_and_paint_order(ScryTestCtx *ctx) {
    ScryDesignLintConfig cfg = scry_design_lint_default_config();
    ScryDesignLintSummary s;
    ScryFinding f[6];
    size_t n;
    ScryUiNode centered[] = {
        {.id = "icon", .parent_index = -1, .frame_pt = {12, 10, 24, 24}},
        {.id = "label", .parent_index = -1, .frame_pt = {40, 12, 80, 20}}
    };
    SCRY_CHECK(ctx, scry_design_lint(centered, 2, &cfg, f, 6, &n, &s));
    SCRY_CHECK(ctx, n == 0 && !s.alignment_near_miss_count);
    centered[1].frame_pt.y = 11;
    SCRY_CHECK(ctx, scry_design_lint(centered, 2, &cfg, f, 6, &n, &s));
    SCRY_CHECK(ctx, n == 1 && s.alignment_near_miss_count == 1 && f[0].code == SCRY_DEFECT_ALIGNMENT_DRIFT);

    ScryUiNode divided[] = {
        {.id = "row1", .parent_index = -1, .frame_pt = {0, 0, 200, 24}},
        {.id = "rule", .parent_index = -1, .frame_pt = {0, 24, 200, 1}},
        {.id = "row2", .parent_index = -1, .frame_pt = {0, 28, 200, 24}}
    };
    SCRY_CHECK(ctx, scry_design_lint(divided, 3, &cfg, f, 6, &n, &s));
    SCRY_CHECK(ctx, n == 0 && !s.spacing_rhythm_violation_count);
    divided[2].frame_pt.y = 27;
    SCRY_CHECK(ctx, scry_design_lint(divided, 3, &cfg, f, 6, &n, &s));
    SCRY_CHECK(ctx, n == 1 && s.spacing_rhythm_violation_count == 1 && !strcmp(f[0].target_id, "row1"));

    ScryUiNode stacked[] = {
        {.id = "under", .parent_index = -1, .frame_pt = {0, 0, 60, 20}},
        {.id = "over", .parent_index = -1, .frame_pt = {40, 0, 40, 20}}
    };
    SCRY_CHECK(ctx, scry_design_lint(stacked, 2, &cfg, f, 6, &n, &s));
    SCRY_CHECK(ctx, n == 1 && f[0].code == SCRY_DEFECT_SIBLING_OVERLAP && !strcmp(f[0].target_id, "over"));
    SCRY_CHECK(ctx, strstr(f[0].summary, "under") != NULL);
}

static void destructive_proximity(ScryTestCtx *ctx) {
    ScryUiNode nodes[] = {
        {.id = "save", .parent_index = -1, .frame_pt = {0, 0, 20, 20}, .is_primary_action = true},
        {.id = "remove", .parent_index = -1, .frame_pt = {23, 24, 20, 20}, .is_destructive = true}
    };
    ScryDesignLintConfig cfg = scry_design_lint_default_config();
    cfg.spacing_grid_pt = 1;
    cfg.min_destructive_gap_pt = 5.1;
    ScryDesignLintSummary s;
    ScryFinding f[4];
    size_t n;
    SCRY_CHECK(ctx, scry_design_lint(nodes, 2, &cfg, f, 4, &n, &s));
    SCRY_CHECK(ctx, n == 1 && s.destructive_proximity_count == 1 && s.spacing_rhythm_violation_count == 0);
    SCRY_CHECK(ctx, f[0].severity == SCRY_SEVERITY_WARN && f[0].code == SCRY_DEFECT_SPACING_RHYTHM);
    SCRY_CHECK(ctx, strstr(f[0].summary, "destructive proximity") && !strcmp(f[0].target_id, "remove"));
    SCRY_CHECK_NEAR(ctx, f[0].measured_value, 5, 1e-10);
    cfg.min_destructive_gap_pt = 5;
    SCRY_CHECK(ctx, scry_design_lint(nodes, 2, &cfg, f, 4, &n, &s));
    SCRY_CHECK(ctx, n == 0 && !s.destructive_proximity_count);
    nodes[0].frame_pt.x = NAN;
    SCRY_CHECK(ctx, !scry_design_lint(nodes, 2, &cfg, f, 4, &n, &s));
}

static void probe_insets(ScryTestCtx *ctx) {
    ScryPoint p[5];
    scry_design_hit_target_5points((ScryRect){10, 20, 30, 40}, 2, p);
    SCRY_CHECK(ctx, p[0].x == 25 && p[0].y == 40);
    SCRY_CHECK(ctx, p[1].x == 12 && p[1].y == 22 && p[2].x == 38 && p[2].y == 22);
    SCRY_CHECK(ctx, p[3].x == 12 && p[3].y == 58 && p[4].x == 38 && p[4].y == 58);
    scry_design_hit_target_5points((ScryRect){-1, 2, 1, 10}, 3, p);
    for (size_t i = 0; i < 5; ++i) SCRY_CHECK(ctx, p[i].x == -0.5);
    SCRY_CHECK(ctx, p[1].y == 5 && p[3].y == 9);
    scry_design_hit_target_5points((ScryRect){0, 0, 1, 2}, 12, p);
    for (size_t i = 0; i < 5; ++i) SCRY_CHECK(ctx, p[i].x == 0.5 && p[i].y == 1);
    scry_design_hit_target_5points((ScryRect){0, 0, 3, 4}, -1, p);
    SCRY_CHECK(ctx, p[1].x == 0 && p[1].y == 0 && p[4].x == 3 && p[4].y == 4);
}

void scry_run_design_lint_tests(ScryTestCtx *ctx) {
    SCRY_RUN_TEST(ctx, clean_layout_and_census);
    SCRY_RUN_TEST(ctx, overlap_clip_truncation);
    SCRY_RUN_TEST(ctx, misaligned_rails_and_spacing);
    SCRY_RUN_TEST(ctx, centered_hairline_and_paint_order);
    SCRY_RUN_TEST(ctx, destructive_proximity);
    SCRY_RUN_TEST(ctx, probe_insets);
}
