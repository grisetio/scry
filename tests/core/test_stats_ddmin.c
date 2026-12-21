#include "test_harness.h"

#include "scry/core_causal.h"
#include "scry/core_stats.h"

#include <math.h>
#include <stdint.h>
#include <string.h>

static uint64_t lcg_next(uint64_t *state) {
    *state = *state * 6364136223846793005ull + 1442695040888963407ull;
    return *state >> 11;
}

static double lcg_uniform(uint64_t *state) {
    return (double)lcg_next(state) / (double)(1ull << 53);
}

static double ols_slope(const double *y, size_t n) {
    double mx = (double)(n - 1) / 2.0;
    double my = 0.0;
    for (size_t i = 0; i < n; ++i) {
        my += y[i];
    }
    my /= (double)n;
    double sxy = 0.0;
    double sxx = 0.0;
    for (size_t i = 0; i < n; ++i) {
        sxy += ((double)i - mx) * (y[i] - my);
        sxx += ((double)i - mx) * ((double)i - mx);
    }
    return sxy / sxx;
}

static void test_trend_exact_small(ScryTestCtx *ctx) {
    const double y[5] = {1.0, 3.0, 2.0, 5.0, 4.0};
    ScryTrendResult r;
    SCRY_CHECK(ctx, scry_stats_trend_analyze(y, 5, 0.05, 0.0, &r));
    SCRY_CHECK(ctx, r.sample_count == 5);
    SCRY_CHECK_NEAR(ctx, r.theil_sen_slope, 0.875, 1e-12);
    SCRY_CHECK_NEAR(ctx, r.intercept, 1.0, 1e-12);
    SCRY_CHECK_NEAR(ctx, r.kendall_s, 6.0, 0.0);
    SCRY_CHECK_NEAR(ctx, r.kendall_var_s, 16.666666666666668, 1e-9);
    SCRY_CHECK_NEAR(ctx, r.kendall_z, 1.224744871391589, 1e-9);
    SCRY_CHECK_NEAR(ctx, r.p_value_two_sided, 0.22067136191984682, 1e-9);
    SCRY_CHECK(ctx, !r.significant_increasing && !r.significant_decreasing);
}

static void test_trend_invalid_inputs(ScryTestCtx *ctx) {
    const double y[6] = {1, 2, 3, 4, 5, 6};
    ScryTrendResult r;
    SCRY_CHECK(ctx, !scry_stats_trend_analyze(y, 3, 0.05, 0.0, &r));
    SCRY_CHECK(ctx, r.sample_count == 0);
    SCRY_CHECK(ctx, !scry_stats_trend_analyze(NULL, 6, 0.05, 0.0, &r));
    SCRY_CHECK(ctx, !scry_stats_trend_analyze(y, 6, 0.05, 0.0, NULL));
    SCRY_CHECK(ctx, !scry_stats_trend_analyze(y, 6, 0.0, 0.0, &r));
    SCRY_CHECK(ctx, !scry_stats_trend_analyze(y, 6, 1.0, 0.0, &r));
    SCRY_CHECK(ctx, !scry_stats_trend_analyze(y, 6, NAN, 0.0, &r));
    SCRY_CHECK(ctx, !scry_stats_trend_analyze(y, 6, 0.05, NAN, &r));
    const double bad_nan[5] = {1, 2, NAN, 4, 5};
    const double bad_inf[5] = {1, 2, INFINITY, 4, 5};
    SCRY_CHECK(ctx, !scry_stats_trend_analyze(bad_nan, 5, 0.05, 0.0, &r));
    SCRY_CHECK(ctx, !scry_stats_trend_analyze(bad_inf, 5, 0.05, 0.0, &r));
    ScryFinding f;
    ScryTrendResult t;
    SCRY_CHECK(ctx, !scry_stats_detect_resource_leak("fds", bad_nan, 5, 0.05, 0.0, &t, &f));
    SCRY_CHECK(ctx, t.sample_count == 0 && f.code == SCRY_DEFECT_NONE);
}

static void test_trend_flat_noise_zero_false_positives(ScryTestCtx *ctx) {
    size_t false_leaks = 0;
    size_t false_trends = 0;
    for (uint64_t seed = 1; seed <= 64; ++seed) {
        uint64_t st = seed * 0x9E3779B97F4A7C15ull;
        double y[40];
        for (size_t i = 0; i < 40; ++i) {
            y[i] = 4096.0 + (lcg_uniform(&st) - 0.5) * 8.0;
        }
        ScryTrendResult r;
        ScryFinding f;
        if (scry_stats_detect_resource_leak("phys_footprint", y, 40, 0.01, 0.5, &r, &f)) {
            false_leaks += 1;
        }
        if (r.significant_increasing || f.code != SCRY_DEFECT_NONE) {
            false_trends += 1;
        }
        SCRY_CHECK(ctx, r.sample_count == 40 && fabs(r.theil_sen_slope) < 0.5);
    }
    SCRY_CHECK_MSG(ctx, false_leaks == 0 && false_trends == 0, "false leaks=%zu trends=%zu", false_leaks, false_trends);
}

static void test_trend_outlier_contaminated_leak(ScryTestCtx *ctx) {
    double y[48];
    uint64_t st = 0xA11CEull;
    for (size_t i = 0; i < 48; ++i) {
        y[i] = 1000.0 + 2.0 * (double)i + (lcg_uniform(&st) - 0.5) * 6.0;
    }
    y[3] = 90000.0;
    y[11] = 85000.0;
    y[40] = -50000.0;
    y[44] = -60000.0;
    y[46] = 0.0;
    double ols = ols_slope(y, 48);
    SCRY_CHECK_MSG(ctx, ols < 0.0, "OLS slope %.3f should be dragged negative by outliers", ols);
    ScryTrendResult r;
    ScryFinding f;
    SCRY_CHECK(ctx, scry_stats_detect_resource_leak("NSView.count", y, 48, 0.01, 1.0, &r, &f));
    SCRY_CHECK_NEAR(ctx, r.theil_sen_slope, 2.0, 0.25);
    SCRY_CHECK_NEAR(ctx, r.intercept, 1000.0, 6.0);
    SCRY_CHECK(ctx, r.significant_increasing && !r.significant_decreasing && r.kendall_s > 0.0);
    SCRY_CHECK(ctx, r.p_value_two_sided < 1e-6);
    SCRY_CHECK(ctx, f.code == SCRY_DEFECT_RESOURCE_LEAK && f.severity == SCRY_SEVERITY_FAIL);
    SCRY_CHECK(ctx, strcmp(f.target_id, "NSView.count") == 0);
    SCRY_CHECK_NEAR(ctx, f.measured_value, r.theil_sen_slope, 0.0);
    SCRY_CHECK_NEAR(ctx, f.threshold_value, 1.0, 0.0);
    SCRY_CHECK_MSG(ctx, strstr(f.summary, "NSView.count grows") != NULL, "summary='%s'", f.summary);

    SCRY_CHECK(ctx, !scry_stats_detect_resource_leak("NSView.count", y, 48, 0.01, 5.0, &r, &f));
    SCRY_CHECK(ctx, !r.significant_increasing && f.code == SCRY_DEFECT_NONE);
}

static void test_trend_ties(ScryTestCtx *ctx) {
    const double y[12] = {1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3};
    ScryTrendResult r;
    SCRY_CHECK(ctx, scry_stats_trend_analyze(y, 12, 0.01, 0.0, &r));
    SCRY_CHECK_NEAR(ctx, r.kendall_s, 48.0, 0.0);
    SCRY_CHECK_NEAR(ctx, r.kendall_var_s, 186.66666666666666, 1e-9);
    SCRY_CHECK_NEAR(ctx, r.kendall_z, 3.4400477571435797, 1e-9);
    SCRY_CHECK_NEAR(ctx, r.p_value_two_sided, 0.0005816115483546813, 1e-12);
    SCRY_CHECK_NEAR(ctx, r.theil_sen_slope, 0.2111111111111111, 1e-12);
    SCRY_CHECK_NEAR(ctx, r.intercept, 0.8388888888888888, 1e-12);
    SCRY_CHECK(ctx, r.significant_increasing);

    const double flat[8] = {7, 7, 7, 7, 7, 7, 7, 7};
    SCRY_CHECK(ctx, scry_stats_trend_analyze(flat, 8, 0.05, 0.0, &r));
    SCRY_CHECK_NEAR(ctx, r.kendall_s, 0.0, 0.0);
    SCRY_CHECK_NEAR(ctx, r.kendall_var_s, 0.0, 0.0);
    SCRY_CHECK_NEAR(ctx, r.kendall_z, 0.0, 0.0);
    SCRY_CHECK_NEAR(ctx, r.p_value_two_sided, 1.0, 0.0);
    SCRY_CHECK_NEAR(ctx, r.theil_sen_slope, 0.0, 0.0);
    SCRY_CHECK(ctx, !r.significant_increasing && !r.significant_decreasing);
    ScryFinding f;
    SCRY_CHECK(ctx, !scry_stats_detect_resource_leak("fds", flat, 8, 0.05, 0.0, NULL, &f));
    SCRY_CHECK(ctx, f.code == SCRY_DEFECT_NONE);

    double step_plateau[20];
    for (size_t i = 0; i < 20; ++i) {
        step_plateau[i] = i < 5 ? 10.0 : 11.0;
    }
    SCRY_CHECK(ctx, scry_stats_trend_analyze(step_plateau, 20, 0.05, 0.0, &r));
    SCRY_CHECK_NEAR(ctx, r.theil_sen_slope, 0.0, 0.0);
    SCRY_CHECK(ctx, !r.significant_increasing && !r.significant_decreasing);
    SCRY_CHECK(ctx, !scry_stats_detect_resource_leak("fds", step_plateau, 20, 0.05, 0.0, &r, &f));
    SCRY_CHECK(ctx, f.code == SCRY_DEFECT_NONE);
}

static void test_trend_decreasing_not_leak(ScryTestCtx *ctx) {
    double y[32];
    uint64_t st = 77;
    for (size_t i = 0; i < 32; ++i) {
        y[i] = 500.0 - 3.0 * (double)i + (lcg_uniform(&st) - 0.5) * 4.0;
    }
    ScryTrendResult r;
    ScryFinding f;
    SCRY_CHECK(ctx, !scry_stats_detect_resource_leak("CALayer.count", y, 32, 0.01, 0.5, &r, &f));
    SCRY_CHECK(ctx, r.significant_decreasing && !r.significant_increasing);
    SCRY_CHECK(ctx, r.kendall_s < 0.0 && r.kendall_z < 0.0 && r.p_value_two_sided < 1e-6);
    SCRY_CHECK_NEAR(ctx, r.theil_sen_slope, -3.0, 0.2);
    SCRY_CHECK(ctx, f.code == SCRY_DEFECT_NONE);
}

typedef struct {
    size_t required[4];
    size_t required_count;
    size_t flaky_missing;
    bool use_flaky;
    size_t item_count;
    bool saw_invalid_subset;
    size_t calls;
} DdminFixture;

static bool fixture_contains(const size_t *idx, size_t n, size_t v) {
    for (size_t i = 0; i < n; ++i) {
        if (idx[i] == v) {
            return true;
        }
    }
    return false;
}

static ScryDdminOutcome fixture_predicate(const size_t *idx, size_t n, void *user) {
    DdminFixture *fx = user;
    fx->calls += 1;
    for (size_t i = 0; i < n; ++i) {
        if (idx[i] >= fx->item_count || (i > 0 && idx[i] <= idx[i - 1])) {
            fx->saw_invalid_subset = true;
        }
    }
    size_t present = 0;
    bool flaky_absent = false;
    for (size_t r = 0; r < fx->required_count; ++r) {
        if (fixture_contains(idx, n, fx->required[r])) {
            present += 1;
        } else if (fx->use_flaky && fx->required[r] == fx->flaky_missing) {
            flaky_absent = true;
        }
    }
    if (present == fx->required_count) {
        return SCRY_DDMIN_FAIL;
    }
    if (flaky_absent && present + 1 == fx->required_count) {
        return SCRY_DDMIN_UNRESOLVED;
    }
    return SCRY_DDMIN_PASS;
}

static ScryDdminOutcome always_pass(const size_t *idx, size_t n, void *user) {
    (void)idx;
    (void)n;
    (void)user;
    return SCRY_DDMIN_PASS;
}

static ScryDdminOutcome always_unresolved(const size_t *idx, size_t n, void *user) {
    (void)idx;
    (void)n;
    (void)user;
    return SCRY_DDMIN_UNRESOLVED;
}

static void test_ddmin_two_element_interaction(ScryTestCtx *ctx) {
    DdminFixture fx = {{7, 23, 0, 0}, 2, 0, false, 32, false, 0};
    size_t out[32];
    size_t n = 32;
    ScryDdminStats st;
    SCRY_CHECK(ctx, scry_ddmin_shrink(32, fixture_predicate, &fx, out, &n, &st));
    SCRY_CHECK(ctx, st.initial_reproduced && st.is_one_minimal);
    SCRY_CHECK(ctx, n == 2 && st.minimized_count == 2 && st.initial_count == 32);
    SCRY_CHECK(ctx, out[0] == 7 && out[1] == 23);
    SCRY_CHECK(ctx, st.unresolved_evals == 0 && st.predicate_evals == fx.calls);
    SCRY_CHECK(ctx, !fx.saw_invalid_subset);
}

static void test_ddmin_three_element_interaction(ScryTestCtx *ctx) {
    DdminFixture fx = {{3, 17, 29, 0}, 3, 0, false, 32, false, 0};
    size_t out[32];
    size_t n = 32;
    ScryDdminStats st;
    SCRY_CHECK(ctx, scry_ddmin_shrink(32, fixture_predicate, &fx, out, &n, &st));
    SCRY_CHECK(ctx, st.initial_reproduced && st.is_one_minimal);
    SCRY_CHECK(ctx, n == 3 && out[0] == 3 && out[1] == 17 && out[2] == 29);
    SCRY_CHECK(ctx, !fx.saw_invalid_subset);

    size_t small[1];
    size_t cap = 1;
    fx.calls = 0;
    SCRY_CHECK(ctx, scry_ddmin_shrink(32, fixture_predicate, &fx, small, &cap, &st));
    SCRY_CHECK(ctx, cap == 3 && small[0] == 3 && st.minimized_count == 3);

    size_t count_only = 0;
    SCRY_CHECK(ctx, scry_ddmin_shrink(32, fixture_predicate, &fx, NULL, &count_only, NULL));
    SCRY_CHECK(ctx, count_only == 3);
}

static void test_ddmin_single_and_degenerate(ScryTestCtx *ctx) {
    DdminFixture fx = {{13, 0, 0, 0}, 1, 0, false, 32, false, 0};
    size_t out[32];
    size_t n = 32;
    ScryDdminStats st;
    SCRY_CHECK(ctx, scry_ddmin_shrink(32, fixture_predicate, &fx, out, &n, &st));
    SCRY_CHECK(ctx, n == 1 && out[0] == 13 && st.is_one_minimal);

    DdminFixture empty_fail = {{0, 0, 0, 0}, 0, 0, false, 8, false, 0};
    n = 8;
    SCRY_CHECK(ctx, scry_ddmin_shrink(8, fixture_predicate, &empty_fail, out, &n, &st));
    SCRY_CHECK(ctx, n == 0 && st.initial_reproduced && st.is_one_minimal);
}

static void test_ddmin_unresolved_never_overclaims(ScryTestCtx *ctx) {
    DdminFixture fx = {{4, 9, 12, 0}, 3, 12, true, 32, false, 0};
    size_t out[32];
    size_t n = 32;
    ScryDdminStats st;
    SCRY_CHECK(ctx, scry_ddmin_shrink(32, fixture_predicate, &fx, out, &n, &st));
    SCRY_CHECK(ctx, st.initial_reproduced);
    SCRY_CHECK_MSG(ctx, n == 3 && out[0] == 4 && out[1] == 9 && out[2] == 12, "n=%zu", n);
    SCRY_CHECK(ctx, st.unresolved_evals > 0);
    SCRY_CHECK(ctx, !st.is_one_minimal);
    SCRY_CHECK(ctx, !fx.saw_invalid_subset);
}

static void test_ddmin_non_reproducing(ScryTestCtx *ctx) {
    size_t out[16];
    size_t n = 16;
    ScryDdminStats st;
    SCRY_CHECK(ctx, scry_ddmin_shrink(16, always_pass, NULL, out, &n, &st));
    SCRY_CHECK(ctx, !st.initial_reproduced && !st.is_one_minimal);
    SCRY_CHECK(ctx, n == 0 && st.minimized_count == 0 && st.predicate_evals == 1 && st.initial_count == 16);

    n = 16;
    SCRY_CHECK(ctx, scry_ddmin_shrink(16, always_unresolved, NULL, out, &n, &st));
    SCRY_CHECK(ctx, !st.initial_reproduced && !st.is_one_minimal);
    SCRY_CHECK(ctx, n == 0 && st.predicate_evals == 1 && st.unresolved_evals == 1);

    SCRY_CHECK(ctx, !scry_ddmin_shrink(16, NULL, NULL, out, &n, &st));
    SCRY_CHECK(ctx, !scry_ddmin_shrink(16, always_pass, NULL, out, NULL, &st));
}

void scry_run_stats_ddmin_tests(ScryTestCtx *ctx) {
    SCRY_RUN_TEST(ctx, test_trend_exact_small);
    SCRY_RUN_TEST(ctx, test_trend_invalid_inputs);
    SCRY_RUN_TEST(ctx, test_trend_flat_noise_zero_false_positives);
    SCRY_RUN_TEST(ctx, test_trend_outlier_contaminated_leak);
    SCRY_RUN_TEST(ctx, test_trend_ties);
    SCRY_RUN_TEST(ctx, test_trend_decreasing_not_leak);
    SCRY_RUN_TEST(ctx, test_ddmin_two_element_interaction);
    SCRY_RUN_TEST(ctx, test_ddmin_three_element_interaction);
    SCRY_RUN_TEST(ctx, test_ddmin_single_and_degenerate);
    SCRY_RUN_TEST(ctx, test_ddmin_unresolved_never_overclaims);
    SCRY_RUN_TEST(ctx, test_ddmin_non_reproducing);
}
