#ifndef SCRY_CORE_CAUSAL_H
#define SCRY_CORE_CAUSAL_H

#include "scry/contracts.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct ScryCausalStore ScryCausalStore;

typedef struct {
    uint64_t seq;
    uint64_t parent_seq;
    uint64_t delta_us;
    uint64_t cumulative_us;
    char kind[48];
    char target_id[SCRY_MAX_ID];
    char source_loc[SCRY_MAX_ID];
} ScryTimingSpan;

typedef struct {
    uint64_t action_id;
    uint64_t start_seq;
    uint64_t end_seq;
    uint64_t total_monotonic_us;
    uint64_t total_virtual_us;
    size_t span_count;
    bool history_truncated_by_eviction;
} ScryCriticalPath;

typedef struct {
    ScryFinding finding;
    uint64_t root_cause_seq;
    uint64_t causal_duration_us;
    size_t chain_length;
    bool chain_truncated_by_eviction;
    char root_kind[48];
    char root_source_loc[SCRY_MAX_ID];
    char explanation[SCRY_MAX_TEXT];
} ScryWhyReport;

typedef enum {
    SCRY_STAGE_COMPARE_AGREE = 0,
    SCRY_STAGE_COMPARE_DIVERGED = 1,
    SCRY_STAGE_COMPARE_INCOMPARABLE = 2
} ScryStageCompareStatus;

typedef struct {
    uint64_t action_id;
    uint32_t semantic_hash;
    uint64_t event_trace_hash;
    const ScryFinding *findings;
    size_t finding_count;
    double primary_metric;
    ScryStage stage;
    uint32_t verified_mask;
} ScryStageSnapshot;

typedef struct {
    ScryStageCompareStatus status;
    uint32_t overlap_verified_mask;
    uint32_t layout_only_defect_mask;
    uint32_t glass_only_defect_mask;
    bool semantic_mismatch;
    bool trace_mismatch;
    bool finding_identity_mismatch;
    bool metric_mismatch;
    double metric_delta;
} ScryStageCompareResult;

ScryCausalStore *scry_causal_store_create(size_t event_capacity, size_t finding_capacity);
void scry_causal_store_destroy(ScryCausalStore *store);
void scry_causal_store_clear(ScryCausalStore *store);

uint64_t scry_causal_append_event(ScryCausalStore *store, const ScryEvent *event);
bool scry_causal_append_finding(ScryCausalStore *store, const ScryFinding *finding);

size_t scry_causal_event_count(const ScryCausalStore *store);
size_t scry_causal_finding_count(const ScryCausalStore *store);
uint64_t scry_causal_evicted_events(const ScryCausalStore *store);
uint64_t scry_causal_evicted_findings(const ScryCausalStore *store);
uint64_t scry_causal_last_seq(const ScryCausalStore *store);

bool scry_causal_get_event_by_seq(const ScryCausalStore *store, uint64_t seq, ScryEvent *out_event);

size_t scry_causal_query_action_events(
    const ScryCausalStore *store,
    uint64_t action_id,
    const char *const *kind_filters,
    size_t kind_filter_count,
    ScryEvent *out_events,
    size_t max_events,
    size_t *out_total_matches,
    bool *out_history_truncated_by_eviction
);

size_t scry_causal_query_action_findings(
    const ScryCausalStore *store,
    uint64_t action_id,
    ScryFinding *out_findings,
    size_t max_findings,
    size_t *out_total_matches,
    bool *out_history_truncated_by_eviction
);

size_t scry_causal_trace_chain(
    const ScryCausalStore *store,
    uint64_t leaf_seq,
    ScryEvent *out_chain,
    size_t max_chain,
    size_t *out_total_chain_len,
    bool *out_truncated_by_eviction
);

bool scry_causal_extract_critical_path(
    const ScryCausalStore *store,
    uint64_t action_id,
    ScryCriticalPath *out_path,
    ScryTimingSpan *out_spans,
    size_t max_spans,
    size_t *out_total_spans
);

bool scry_causal_explain_finding(
    const ScryCausalStore *store,
    const ScryFinding *finding,
    ScryWhyReport *out_report,
    ScryEvent *out_chain,
    size_t max_chain,
    size_t *out_chain_len
);

const char *scry_stage_name(ScryStage stage);
const char *scry_input_path_name(ScryInputPath path);
const char *scry_capture_path_name(ScryCapturePath path);
const char *scry_time_source_name(ScryTimeSource source);
const char *scry_defect_code_name(ScryDefectCode code);
const char *scry_severity_name(ScrySeverity severity);
const char *scry_capability_name(ScryCapabilityFlags flag);
uint32_t scry_defect_required_caps(ScryDefectCode code);

ScryFidelityLedger scry_fidelity_default_for_stage(
    ScryStage stage,
    ScryCapturePath capture_path,
    ScryTimeSource time_source,
    double backing_scale,
    uint32_t nominal_hz
);

bool scry_fidelity_is_consistent(const ScryFidelityLedger *ledger);
bool scry_fidelity_is_verified(const ScryFidelityLedger *ledger, uint32_t required_caps);
uint32_t scry_fidelity_missing_caps(const ScryFidelityLedger *ledger, uint32_t required_caps);

size_t scry_fidelity_format_stamp(const ScryFidelityLedger *ledger, char *buf, size_t buf_size);
size_t scry_fidelity_format_verdict_table(
    const ScryFidelityLedger *ledger,
    uint32_t requested_caps,
    char *buf,
    size_t buf_size
);

bool scry_fidelity_compare_stages(
    const ScryStageSnapshot *layout_snap,
    const ScryStageSnapshot *glass_snap,
    double metric_tolerance,
    ScryStageCompareResult *out_result,
    ScryFinding *out_finding
);

#endif
