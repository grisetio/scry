#ifndef SCRY_CORE_TEST_HARNESS_H
#define SCRY_CORE_TEST_HARNESS_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    int total;
    int failed;
    bool verbose;
    const char *current_test;
    bool current_failed;
} ScryTestCtx;

static inline void scry_test_begin(ScryTestCtx *ctx, const char *name) {
    ctx->total += 1;
    ctx->current_test = name;
    ctx->current_failed = false;
}

static inline void scry_test_end(ScryTestCtx *ctx) {
    if (ctx->current_failed) {
        ctx->failed += 1;
    } else if (ctx->verbose) {
        printf("  PASS %s\n", ctx->current_test);
    }
}

#define SCRY_CHECK(ctx, cond) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "FAIL %s (%s:%d): %s\n", (ctx)->current_test, __FILE__, __LINE__, #cond); \
            (ctx)->current_failed = true; \
        } \
    } while (0)

#define SCRY_CHECK_MSG(ctx, cond, ...) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "FAIL %s (%s:%d): ", (ctx)->current_test, __FILE__, __LINE__); \
            fprintf(stderr, __VA_ARGS__); \
            fputc('\n', stderr); \
            (ctx)->current_failed = true; \
        } \
    } while (0)

#define SCRY_CHECK_NEAR(ctx, actual, expected, tol) \
    do { \
        double _a = (double)(actual); \
        double _e = (double)(expected); \
        double _t = (double)(tol); \
        if (!isfinite(_a) || !isfinite(_e) || !isfinite(_t) || _t < 0.0 || fabs(_a - _e) > _t) { \
            fprintf(stderr, "FAIL %s (%s:%d): %s=%.6f expected=%.6f tol=%.6f\n", \
                (ctx)->current_test, __FILE__, __LINE__, #actual, _a, _e, _t); \
            (ctx)->current_failed = true; \
        } \
    } while (0)

#define SCRY_RUN_TEST(ctx, fn) \
    do { \
        scry_test_begin((ctx), #fn); \
        fn((ctx)); \
        scry_test_end((ctx)); \
    } while (0)

void scry_run_causal_tests(ScryTestCtx *ctx);
void scry_run_stats_ddmin_tests(ScryTestCtx *ctx);
void scry_run_temporal_dsp_tests(ScryTestCtx *ctx);
void scry_run_spatial_dsp_tests(ScryTestCtx *ctx);
void scry_run_design_lint_tests(ScryTestCtx *ctx);
void scry_run_evidence_composer_tests(ScryTestCtx *ctx);

#endif
