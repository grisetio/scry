#include "test_harness.h"

#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
    ScryTestCtx ctx;
    memset(&ctx, 0, sizeof(ctx));

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--verbose") == 0 || strcmp(argv[i], "-v") == 0) {
            ctx.verbose = true;
        }
    }

    if (ctx.verbose) {
        printf("Running scry core Tier 1 test suite...\n");
    }

    scry_run_causal_tests(&ctx);
    scry_run_stats_ddmin_tests(&ctx);
    scry_run_temporal_dsp_tests(&ctx);
    scry_run_spatial_dsp_tests(&ctx);
    scry_run_design_lint_tests(&ctx);
    scry_run_evidence_composer_tests(&ctx);

    if (ctx.failed > 0) {
        fprintf(stderr, "scry_core_tests: %d/%d FAILED\n", ctx.failed, ctx.total);
        return 1;
    }

    printf("scry_core_tests: %d/%d passed\n", ctx.total, ctx.total);
    return 0;
}
