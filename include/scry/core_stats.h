#ifndef SCRY_CORE_STATS_H
#define SCRY_CORE_STATS_H

#include "scry/contracts.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    size_t sample_count;
    double theil_sen_slope;
    double intercept;
    double kendall_s;
    double kendall_var_s;
    double kendall_z;
    double p_value_two_sided;
    bool significant_increasing;
    bool significant_decreasing;
} ScryTrendResult;

typedef enum {
    SCRY_DDMIN_PASS = 0,
    SCRY_DDMIN_FAIL = 1,
    SCRY_DDMIN_UNRESOLVED = 2
} ScryDdminOutcome;

typedef ScryDdminOutcome (*ScryDdminPredicate)(
    const size_t *indices,
    size_t count,
    void *user_ctx
);

typedef struct {
    size_t initial_count;
    size_t minimized_count;
    size_t predicate_evals;
    size_t unresolved_evals;
    bool initial_reproduced;
    bool is_one_minimal;
} ScryDdminStats;

bool scry_stats_trend_analyze(
    const double *values,
    size_t count,
    double alpha,
    double min_slope,
    ScryTrendResult *out_result
);

bool scry_stats_detect_resource_leak(
    const char *metric_name,
    const double *cycle_values,
    size_t cycle_count,
    double alpha,
    double min_slope_per_cycle,
    ScryTrendResult *out_trend,
    ScryFinding *out_finding
);

bool scry_ddmin_shrink(
    size_t item_count,
    ScryDdminPredicate predicate,
    void *user_ctx,
    size_t *out_indices,
    size_t *io_count,
    ScryDdminStats *out_stats
);

#endif
