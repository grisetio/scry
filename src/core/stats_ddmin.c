#include "scry/core_stats.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int scry_cmp_double(const void *a, const void *b) {
    double x = *(const double *)a;
    double y = *(const double *)b;
    return (x > y) - (x < y);
}

static double scry_median_sorted(const double *v, size_t n) {
    if (n % 2 == 1) {
        return v[n / 2];
    }
    return 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

bool scry_stats_trend_analyze(
    const double *values,
    size_t count,
    double alpha,
    double min_slope,
    ScryTrendResult *out_result
) {
    if (out_result != NULL) {
        memset(out_result, 0, sizeof(*out_result));
    }
    if (values == NULL || out_result == NULL || count < 4) {
        return false;
    }
    if (!(alpha > 0.0 && alpha < 1.0) || !isfinite(min_slope)) {
        return false;
    }
    for (size_t i = 0; i < count; ++i) {
        if (!isfinite(values[i])) {
            return false;
        }
    }
    if (count > ((size_t)1 << 26)) {
        return false;
    }
    size_t pairs = count * (count - 1) / 2;
    double *slopes = malloc(pairs * sizeof(double));
    double *scratch = malloc(count * sizeof(double));
    if (slopes == NULL || scratch == NULL) {
        free(slopes);
        free(scratch);
        return false;
    }

    size_t k = 0;
    long long s = 0;
    for (size_t i = 0; i + 1 < count; ++i) {
        for (size_t j = i + 1; j < count; ++j) {
            double dy = values[j] - values[i];
            slopes[k++] = dy / (double)(j - i);
            s += (dy > 0.0) - (dy < 0.0);
        }
    }
    qsort(slopes, pairs, sizeof(double), scry_cmp_double);
    double slope = scry_median_sorted(slopes, pairs);
    free(slopes);

    for (size_t i = 0; i < count; ++i) {
        scratch[i] = values[i] - slope * (double)i;
    }
    qsort(scratch, count, sizeof(double), scry_cmp_double);
    double intercept = scry_median_sorted(scratch, count);

    memcpy(scratch, values, count * sizeof(double));
    qsort(scratch, count, sizeof(double), scry_cmp_double);
    double tie_term = 0.0;
    size_t run = 1;
    for (size_t i = 1; i <= count; ++i) {
        if (i < count && scratch[i] == scratch[i - 1]) {
            run += 1;
            continue;
        }
        if (run > 1) {
            double t = (double)run;
            tie_term += t * (t - 1.0) * (2.0 * t + 5.0);
        }
        run = 1;
    }
    free(scratch);

    double n = (double)count;
    double var_s = (n * (n - 1.0) * (2.0 * n + 5.0) - tie_term) / 18.0;
    double z = 0.0;
    if (var_s > 0.0) {
        if (s > 0) {
            z = ((double)s - 1.0) / sqrt(var_s);
        } else if (s < 0) {
            z = ((double)s + 1.0) / sqrt(var_s);
        }
    } else {
        var_s = 0.0;
    }
    double p = erfc(fabs(z) / sqrt(2.0));

    out_result->sample_count = count;
    out_result->theil_sen_slope = slope;
    out_result->intercept = intercept;
    out_result->kendall_s = (double)s;
    out_result->kendall_var_s = var_s;
    out_result->kendall_z = z;
    out_result->p_value_two_sided = p;
    out_result->significant_increasing = p < alpha && slope > 0.0 && slope >= min_slope && s > 0;
    out_result->significant_decreasing = p < alpha && slope < 0.0 && -slope >= min_slope && s < 0;
    return true;
}

bool scry_stats_detect_resource_leak(
    const char *metric_name,
    const double *cycle_values,
    size_t cycle_count,
    double alpha,
    double min_slope_per_cycle,
    ScryTrendResult *out_trend,
    ScryFinding *out_finding
) {
    ScryTrendResult trend;
    bool ok = scry_stats_trend_analyze(cycle_values, cycle_count, alpha, min_slope_per_cycle, &trend);
    if (out_trend != NULL) {
        *out_trend = trend;
    }
    if (out_finding != NULL) {
        memset(out_finding, 0, sizeof(*out_finding));
    }
    if (!ok || !trend.significant_increasing) {
        return false;
    }
    if (out_finding != NULL) {
        const char *name = (metric_name != NULL && metric_name[0] != '\0') ? metric_name : "metric";
        out_finding->code = SCRY_DEFECT_RESOURCE_LEAK;
        out_finding->severity = SCRY_SEVERITY_FAIL;
        out_finding->measured_value = trend.theil_sen_slope;
        out_finding->threshold_value = min_slope_per_cycle;
        snprintf(out_finding->target_id, sizeof(out_finding->target_id), "%s", name);
        snprintf(
            out_finding->summary,
            sizeof(out_finding->summary),
            "%s grows %.6g/cycle over %zu cycles (Theil-Sen, min %.6g); Mann-Kendall S=%.0f Z=%.3f p=%.3g < alpha=%.3g",
            name,
            trend.theil_sen_slope,
            trend.sample_count,
            min_slope_per_cycle,
            trend.kendall_s,
            trend.kendall_z,
            trend.p_value_two_sided,
            alpha
        );
    }
    return true;
}

typedef struct {
    ScryDdminPredicate predicate;
    void *user_ctx;
    ScryDdminStats *stats;
} ScryDdminRun;

static ScryDdminOutcome scry_ddmin_eval(ScryDdminRun *run, const size_t *indices, size_t count) {
    ScryDdminOutcome outcome = run->predicate(indices, count, run->user_ctx);
    run->stats->predicate_evals += 1;
    if (outcome != SCRY_DDMIN_PASS && outcome != SCRY_DDMIN_FAIL) {
        outcome = SCRY_DDMIN_UNRESOLVED;
    }
    if (outcome == SCRY_DDMIN_UNRESOLVED) {
        run->stats->unresolved_evals += 1;
    }
    return outcome;
}

static void scry_chunk_bounds(size_t len, size_t parts, size_t i, size_t *begin, size_t *end) {
    *begin = len * i / parts;
    *end = len * (i + 1) / parts;
}

bool scry_ddmin_shrink(
    size_t item_count,
    ScryDdminPredicate predicate,
    void *user_ctx,
    size_t *out_indices,
    size_t *io_count,
    ScryDdminStats *out_stats
) {
    ScryDdminStats stats;
    memset(&stats, 0, sizeof(stats));
    stats.initial_count = item_count;
    if (out_stats != NULL) {
        *out_stats = stats;
    }
    if (predicate == NULL || (out_indices != NULL && io_count == NULL)) {
        return false;
    }
    if (item_count > SIZE_MAX / sizeof(size_t) - 1) {
        return false;
    }
    size_t alloc_n = item_count == 0 ? 1 : item_count;
    size_t *current = malloc(alloc_n * sizeof(size_t));
    size_t *trial = malloc(alloc_n * sizeof(size_t));
    if (current == NULL || trial == NULL) {
        free(current);
        free(trial);
        return false;
    }
    for (size_t i = 0; i < item_count; ++i) {
        current[i] = i;
    }
    size_t len = item_count;
    ScryDdminRun run = {predicate, user_ctx, &stats};

    if (scry_ddmin_eval(&run, current, len) != SCRY_DDMIN_FAIL) {
        stats.initial_reproduced = false;
        stats.is_one_minimal = false;
        stats.minimized_count = 0;
        if (io_count != NULL) {
            *io_count = 0;
        }
        if (out_stats != NULL) {
            *out_stats = stats;
        }
        free(current);
        free(trial);
        return true;
    }
    stats.initial_reproduced = true;

    bool deletions_checked = false;
    bool deletions_all_pass = false;
    size_t parts = 2;
    while (len >= 2) {
        if (parts > len) {
            parts = len;
        }
        bool reduced = false;
        bool subsets_all_pass = true;
        for (size_t c = 0; c < parts && !reduced; ++c) {
            size_t b = 0;
            size_t e = 0;
            scry_chunk_bounds(len, parts, c, &b, &e);
            ScryDdminOutcome o = scry_ddmin_eval(&run, current + b, e - b);
            if (o == SCRY_DDMIN_FAIL) {
                memmove(current, current + b, (e - b) * sizeof(size_t));
                len = e - b;
                parts = 2;
                reduced = true;
            } else if (o != SCRY_DDMIN_PASS) {
                subsets_all_pass = false;
            }
        }
        if (reduced) {
            continue;
        }
        bool complements_all_pass = true;
        if (parts > 2) {
            for (size_t c = 0; c < parts && !reduced; ++c) {
                size_t b = 0;
                size_t e = 0;
                scry_chunk_bounds(len, parts, c, &b, &e);
                size_t tn = 0;
                for (size_t i = 0; i < b; ++i) {
                    trial[tn++] = current[i];
                }
                for (size_t i = e; i < len; ++i) {
                    trial[tn++] = current[i];
                }
                ScryDdminOutcome o = scry_ddmin_eval(&run, trial, tn);
                if (o == SCRY_DDMIN_FAIL) {
                    memcpy(current, trial, tn * sizeof(size_t));
                    len = tn;
                    parts = parts - 1 > 2 ? parts - 1 : 2;
                    reduced = true;
                } else if (o != SCRY_DDMIN_PASS) {
                    complements_all_pass = false;
                }
            }
        }
        if (reduced) {
            continue;
        }
        if (parts >= len) {
            deletions_checked = true;
            deletions_all_pass = (len == 2) ? subsets_all_pass : complements_all_pass;
            break;
        }
        parts = parts * 2 < len ? parts * 2 : len;
    }

    if (len == 1) {
        ScryDdminOutcome o = scry_ddmin_eval(&run, trial, 0);
        if (o == SCRY_DDMIN_FAIL) {
            len = 0;
            deletions_checked = true;
            deletions_all_pass = true;
        } else {
            deletions_checked = true;
            deletions_all_pass = o == SCRY_DDMIN_PASS;
        }
    } else if (len == 0) {
        deletions_checked = true;
        deletions_all_pass = true;
    }

    stats.minimized_count = len;
    stats.is_one_minimal = deletions_checked && deletions_all_pass;
    if (io_count != NULL) {
        if (out_indices != NULL) {
            size_t cap = *io_count;
            size_t n = cap < len ? cap : len;
            memcpy(out_indices, current, n * sizeof(size_t));
        }
        *io_count = len;
    }
    if (out_stats != NULL) {
        *out_stats = stats;
    }
    free(current);
    free(trial);
    return true;
}
