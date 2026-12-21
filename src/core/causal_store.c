#include "scry/core_causal.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SCRY_EVICT_SET_MIN_CAP 512u
#define SCRY_EVICT_SET_MAX_CAP 65536u

typedef struct {
    uint64_t *keys;
    unsigned char *used;
    size_t capacity;
    size_t max_capacity;
    size_t count;
    bool has_zero;
    bool overflowed;
} ScryU64Set;

struct ScryCausalStore {
    ScryEvent *events;
    size_t event_capacity;
    size_t event_head;
    size_t event_count;
    ScryFinding *findings;
    size_t finding_capacity;
    size_t finding_head;
    size_t finding_count;
    uint64_t last_seq;
    uint64_t evicted_events;
    uint64_t evicted_findings;
    ScryU64Set evicted_event_actions;
    ScryU64Set evicted_finding_actions;
};

static uint64_t scry_mix64(uint64_t x) {
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebull;
    x ^= x >> 31;
    return x;
}

static size_t scry_evict_set_bound(size_t ring_capacity) {
    size_t cap = SCRY_EVICT_SET_MIN_CAP;
    while (cap < SCRY_EVICT_SET_MAX_CAP && cap / 8u < ring_capacity) {
        cap *= 2u;
    }
    return cap;
}

static void scry_set_free(ScryU64Set *set) {
    size_t bound = set->max_capacity;
    free(set->keys);
    free(set->used);
    memset(set, 0, sizeof(*set));
    set->max_capacity = bound;
}

static bool scry_set_contains_or_uncertain(const ScryU64Set *set, uint64_t key) {
    if (set->overflowed) {
        return true;
    }
    if (key == 0) {
        return set->has_zero;
    }
    if (set->capacity == 0) {
        return false;
    }
    size_t mask = set->capacity - 1;
    size_t idx = (size_t)scry_mix64(key) & mask;
    for (size_t probe = 0; probe < set->capacity; ++probe) {
        if (!set->used[idx]) {
            return false;
        }
        if (set->keys[idx] == key) {
            return true;
        }
        idx = (idx + 1) & mask;
    }
    return false;
}

static void scry_set_insert_unchecked(ScryU64Set *set, uint64_t key) {
    size_t mask = set->capacity - 1;
    size_t idx = (size_t)scry_mix64(key) & mask;
    while (set->used[idx]) {
        if (set->keys[idx] == key) {
            return;
        }
        idx = (idx + 1) & mask;
    }
    set->used[idx] = 1;
    set->keys[idx] = key;
    set->count += 1;
}

static bool scry_set_reserve_one(ScryU64Set *set) {
    if (set->capacity != 0 && (set->count + 1) * 4 <= set->capacity * 3) {
        return true;
    }
    size_t new_capacity = set->capacity == 0 ? 16 : set->capacity * 2;
    size_t limit = set->max_capacity != 0 ? set->max_capacity : SCRY_EVICT_SET_MIN_CAP;
    if (new_capacity > limit || new_capacity < set->capacity || new_capacity > SIZE_MAX / sizeof(uint64_t)) {
        return false;
    }
    uint64_t *keys = calloc(new_capacity, sizeof(uint64_t));
    unsigned char *used = calloc(new_capacity, 1);
    if (keys == NULL || used == NULL) {
        free(keys);
        free(used);
        return false;
    }
    ScryU64Set grown = {keys, used, new_capacity, set->max_capacity, 0, set->has_zero, false};
    for (size_t i = 0; i < set->capacity; ++i) {
        if (set->used[i]) {
            scry_set_insert_unchecked(&grown, set->keys[i]);
        }
    }
    free(set->keys);
    free(set->used);
    *set = grown;
    return true;
}

static void scry_set_record_evicted(ScryU64Set *set, uint64_t key) {
    if (set->overflowed) {
        return;
    }
    if (key == 0) {
        set->has_zero = true;
        return;
    }
    if (scry_set_contains_or_uncertain(set, key)) {
        return;
    }
    if (!scry_set_reserve_one(set)) {
        set->overflowed = true;
        return;
    }
    scry_set_insert_unchecked(set, key);
}

static void scry_terminate(char *buf, size_t size) {
    if (size > 0) {
        buf[size - 1] = '\0';
    }
}

static int scry_bounded_len(const char *s, size_t cap) {
    size_t n = 0;
    while (n < cap && s[n] != '\0') {
        ++n;
    }
    return (int)n;
}

ScryCausalStore *scry_causal_store_create(size_t event_capacity, size_t finding_capacity) {
    if (event_capacity == 0 || finding_capacity == 0) {
        return NULL;
    }
    if (event_capacity > SIZE_MAX / sizeof(ScryEvent) || finding_capacity > SIZE_MAX / sizeof(ScryFinding)) {
        return NULL;
    }
    ScryCausalStore *store = calloc(1, sizeof(*store));
    if (store == NULL) {
        return NULL;
    }
    store->events = calloc(event_capacity, sizeof(ScryEvent));
    store->findings = calloc(finding_capacity, sizeof(ScryFinding));
    if (store->events == NULL || store->findings == NULL) {
        free(store->events);
        free(store->findings);
        free(store);
        return NULL;
    }
    store->event_capacity = event_capacity;
    store->finding_capacity = finding_capacity;
    store->evicted_event_actions.max_capacity = scry_evict_set_bound(event_capacity);
    store->evicted_finding_actions.max_capacity = scry_evict_set_bound(finding_capacity);
    return store;
}

void scry_causal_store_destroy(ScryCausalStore *store) {
    if (store == NULL) {
        return;
    }
    scry_set_free(&store->evicted_event_actions);
    scry_set_free(&store->evicted_finding_actions);
    free(store->events);
    free(store->findings);
    free(store);
}

void scry_causal_store_clear(ScryCausalStore *store) {
    if (store == NULL) {
        return;
    }
    scry_set_free(&store->evicted_event_actions);
    scry_set_free(&store->evicted_finding_actions);
    store->event_head = 0;
    store->event_count = 0;
    store->finding_head = 0;
    store->finding_count = 0;
    store->last_seq = 0;
    store->evicted_events = 0;
    store->evicted_findings = 0;
}

static const ScryEvent *scry_event_at(const ScryCausalStore *store, size_t i) {
    return &store->events[(store->event_head + i) % store->event_capacity];
}

static const ScryFinding *scry_finding_at(const ScryCausalStore *store, size_t i) {
    return &store->findings[(store->finding_head + i) % store->finding_capacity];
}

static uint64_t scry_oldest_seq(const ScryCausalStore *store) {
    return store->last_seq - (uint64_t)store->event_count + 1;
}

static const ScryEvent *scry_find_seq(const ScryCausalStore *store, uint64_t seq) {
    if (store == NULL || seq == 0 || store->event_count == 0 || seq > store->last_seq) {
        return NULL;
    }
    uint64_t oldest = scry_oldest_seq(store);
    if (seq < oldest) {
        return NULL;
    }
    return scry_event_at(store, (size_t)(seq - oldest));
}

static bool scry_seq_evicted(const ScryCausalStore *store, uint64_t seq) {
    if (seq == 0 || seq > store->last_seq) {
        return false;
    }
    return store->event_count == 0 || seq < scry_oldest_seq(store);
}

uint64_t scry_causal_append_event(ScryCausalStore *store, const ScryEvent *event) {
    if (store == NULL || event == NULL || store->last_seq == UINT64_MAX) {
        return 0;
    }
    if (store->event_count == store->event_capacity) {
        const ScryEvent *victim = scry_event_at(store, 0);
        scry_set_record_evicted(&store->evicted_event_actions, victim->action_id);
        store->event_head = (store->event_head + 1) % store->event_capacity;
        store->event_count -= 1;
        store->evicted_events += 1;
    }
    ScryEvent *slot = &store->events[(store->event_head + store->event_count) % store->event_capacity];
    *slot = *event;
    store->last_seq += 1;
    slot->seq = store->last_seq;
    scry_terminate(slot->kind, sizeof(slot->kind));
    scry_terminate(slot->target_id, sizeof(slot->target_id));
    scry_terminate(slot->detail, sizeof(slot->detail));
    scry_terminate(slot->source_loc, sizeof(slot->source_loc));
    store->event_count += 1;
    return slot->seq;
}

bool scry_causal_append_finding(ScryCausalStore *store, const ScryFinding *finding) {
    if (store == NULL || finding == NULL) {
        return false;
    }
    if (store->finding_count == store->finding_capacity) {
        const ScryFinding *victim = scry_finding_at(store, 0);
        scry_set_record_evicted(&store->evicted_finding_actions, victim->action_id);
        store->finding_head = (store->finding_head + 1) % store->finding_capacity;
        store->finding_count -= 1;
        store->evicted_findings += 1;
    }
    ScryFinding *slot = &store->findings[(store->finding_head + store->finding_count) % store->finding_capacity];
    *slot = *finding;
    scry_terminate(slot->target_id, sizeof(slot->target_id));
    scry_terminate(slot->ivar_name, sizeof(slot->ivar_name));
    scry_terminate(slot->source_loc, sizeof(slot->source_loc));
    scry_terminate(slot->summary, sizeof(slot->summary));
    scry_terminate(slot->evidence_path, sizeof(slot->evidence_path));
    store->finding_count += 1;
    return true;
}

size_t scry_causal_event_count(const ScryCausalStore *store) {
    return store == NULL ? 0 : store->event_count;
}

size_t scry_causal_finding_count(const ScryCausalStore *store) {
    return store == NULL ? 0 : store->finding_count;
}

uint64_t scry_causal_evicted_events(const ScryCausalStore *store) {
    return store == NULL ? 0 : store->evicted_events;
}

uint64_t scry_causal_evicted_findings(const ScryCausalStore *store) {
    return store == NULL ? 0 : store->evicted_findings;
}

uint64_t scry_causal_last_seq(const ScryCausalStore *store) {
    return store == NULL ? 0 : store->last_seq;
}

bool scry_causal_get_event_by_seq(const ScryCausalStore *store, uint64_t seq, ScryEvent *out_event) {
    const ScryEvent *found = scry_find_seq(store, seq);
    if (found == NULL) {
        return false;
    }
    if (out_event != NULL) {
        *out_event = *found;
    }
    return true;
}

static bool scry_kind_matches(const char *kind, const char *const *filters, size_t filter_count) {
    if (filter_count == 0) {
        return true;
    }
    for (size_t i = 0; i < filter_count; ++i) {
        if (filters[i] != NULL && strcmp(kind, filters[i]) == 0) {
            return true;
        }
    }
    return false;
}

size_t scry_causal_query_action_events(
    const ScryCausalStore *store,
    uint64_t action_id,
    const char *const *kind_filters,
    size_t kind_filter_count,
    ScryEvent *out_events,
    size_t max_events,
    size_t *out_total_matches,
    bool *out_history_truncated_by_eviction
) {
    if (out_total_matches != NULL) {
        *out_total_matches = 0;
    }
    if (out_history_truncated_by_eviction != NULL) {
        *out_history_truncated_by_eviction = false;
    }
    if (store == NULL || (kind_filter_count > 0 && kind_filters == NULL)) {
        return 0;
    }
    size_t total = 0;
    size_t written = 0;
    for (size_t i = 0; i < store->event_count; ++i) {
        const ScryEvent *ev = scry_event_at(store, i);
        if (ev->action_id != action_id || !scry_kind_matches(ev->kind, kind_filters, kind_filter_count)) {
            continue;
        }
        if (out_events != NULL && written < max_events) {
            out_events[written++] = *ev;
        }
        total += 1;
    }
    if (out_total_matches != NULL) {
        *out_total_matches = total;
    }
    if (out_history_truncated_by_eviction != NULL) {
        *out_history_truncated_by_eviction = scry_set_contains_or_uncertain(&store->evicted_event_actions, action_id);
    }
    return written;
}

size_t scry_causal_query_action_findings(
    const ScryCausalStore *store,
    uint64_t action_id,
    ScryFinding *out_findings,
    size_t max_findings,
    size_t *out_total_matches,
    bool *out_history_truncated_by_eviction
) {
    if (out_total_matches != NULL) {
        *out_total_matches = 0;
    }
    if (out_history_truncated_by_eviction != NULL) {
        *out_history_truncated_by_eviction = false;
    }
    if (store == NULL) {
        return 0;
    }
    size_t total = 0;
    size_t written = 0;
    for (size_t i = 0; i < store->finding_count; ++i) {
        const ScryFinding *fd = scry_finding_at(store, i);
        if (fd->action_id != action_id) {
            continue;
        }
        if (out_findings != NULL && written < max_findings) {
            out_findings[written++] = *fd;
        }
        total += 1;
    }
    if (out_total_matches != NULL) {
        *out_total_matches = total;
    }
    if (out_history_truncated_by_eviction != NULL) {
        *out_history_truncated_by_eviction = scry_set_contains_or_uncertain(&store->evicted_finding_actions, action_id);
    }
    return written;
}

static size_t scry_chain_walk(
    const ScryCausalStore *store,
    const ScryEvent *leaf,
    ScryEvent *out_chain,
    size_t max_chain,
    size_t total,
    bool *out_truncated
) {
    size_t depth = 0;
    const ScryEvent *cur = leaf;
    bool truncated = false;
    while (cur != NULL) {
        if (out_chain != NULL && total > 0) {
            size_t pos = total - 1 - depth;
            if (pos < max_chain) {
                out_chain[pos] = *cur;
            }
        }
        depth += 1;
        uint64_t parent = cur->parent_seq;
        if (parent == 0 || parent >= cur->seq) {
            break;
        }
        const ScryEvent *next = scry_find_seq(store, parent);
        if (next == NULL) {
            truncated = scry_seq_evicted(store, parent);
            break;
        }
        cur = next;
    }
    if (out_truncated != NULL) {
        *out_truncated = truncated;
    }
    return depth;
}

size_t scry_causal_trace_chain(
    const ScryCausalStore *store,
    uint64_t leaf_seq,
    ScryEvent *out_chain,
    size_t max_chain,
    size_t *out_total_chain_len,
    bool *out_truncated_by_eviction
) {
    if (out_total_chain_len != NULL) {
        *out_total_chain_len = 0;
    }
    if (out_truncated_by_eviction != NULL) {
        *out_truncated_by_eviction = false;
    }
    if (store == NULL) {
        return 0;
    }
    const ScryEvent *leaf = scry_find_seq(store, leaf_seq);
    if (leaf == NULL) {
        if (out_truncated_by_eviction != NULL) {
            *out_truncated_by_eviction = scry_seq_evicted(store, leaf_seq);
        }
        return 0;
    }
    bool truncated = false;
    size_t total = scry_chain_walk(store, leaf, NULL, 0, 0, &truncated);
    if (out_chain != NULL && max_chain > 0) {
        scry_chain_walk(store, leaf, out_chain, max_chain, total, NULL);
    }
    if (out_total_chain_len != NULL) {
        *out_total_chain_len = total;
    }
    if (out_truncated_by_eviction != NULL) {
        *out_truncated_by_eviction = truncated;
    }
    if (out_chain == NULL) {
        return 0;
    }
    return total < max_chain ? total : max_chain;
}

static uint64_t scry_clamped_delta(uint64_t later, uint64_t earlier) {
    return later > earlier ? later - earlier : 0;
}

static size_t scry_index_of_seq(const size_t *ring_idx, size_t n, const ScryCausalStore *store, uint64_t seq) {
    size_t lo = 0;
    size_t hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        uint64_t mid_seq = scry_event_at(store, ring_idx[mid])->seq;
        if (mid_seq == seq) {
            return mid;
        }
        if (mid_seq < seq) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return SIZE_MAX;
}

static void scry_fill_span(ScryTimingSpan *span, const ScryEvent *ev, uint64_t delta_ns, uint64_t cumulative_ns) {
    memset(span, 0, sizeof(*span));
    span->seq = ev->seq;
    span->parent_seq = ev->parent_seq;
    span->delta_us = delta_ns / 1000u;
    span->cumulative_us = cumulative_ns / 1000u;
    memcpy(span->kind, ev->kind, sizeof(span->kind));
    memcpy(span->target_id, ev->target_id, sizeof(span->target_id));
    memcpy(span->source_loc, ev->source_loc, sizeof(span->source_loc));
}

bool scry_causal_extract_critical_path(
    const ScryCausalStore *store,
    uint64_t action_id,
    ScryCriticalPath *out_path,
    ScryTimingSpan *out_spans,
    size_t max_spans,
    size_t *out_total_spans
) {
    if (out_total_spans != NULL) {
        *out_total_spans = 0;
    }
    if (store == NULL || out_path == NULL) {
        return false;
    }
    memset(out_path, 0, sizeof(*out_path));
    out_path->action_id = action_id;
    out_path->history_truncated_by_eviction = scry_set_contains_or_uncertain(&store->evicted_event_actions, action_id);

    size_t n = 0;
    for (size_t i = 0; i < store->event_count; ++i) {
        if (scry_event_at(store, i)->action_id == action_id) {
            n += 1;
        }
    }
    if (n == 0) {
        return false;
    }
    size_t *ring_idx = malloc(n * sizeof(size_t));
    size_t *prev = malloc(n * sizeof(size_t));
    size_t *hops = malloc(n * sizeof(size_t));
    uint64_t *weight = malloc(n * sizeof(uint64_t));
    size_t *path = malloc(n * sizeof(size_t));
    if (ring_idx == NULL || prev == NULL || hops == NULL || weight == NULL || path == NULL) {
        free(ring_idx);
        free(prev);
        free(hops);
        free(weight);
        free(path);
        return false;
    }
    size_t k = 0;
    for (size_t i = 0; i < store->event_count; ++i) {
        if (scry_event_at(store, i)->action_id == action_id) {
            ring_idx[k++] = i;
        }
    }

    bool any_link = false;
    for (size_t i = 0; i < n; ++i) {
        const ScryEvent *ev = scry_event_at(store, ring_idx[i]);
        prev[i] = SIZE_MAX;
        hops[i] = 1;
        weight[i] = 0;
        if (ev->parent_seq != 0 && ev->parent_seq < ev->seq) {
            size_t p = scry_index_of_seq(ring_idx, i, store, ev->parent_seq);
            if (p != SIZE_MAX) {
                const ScryEvent *pe = scry_event_at(store, ring_idx[p]);
                prev[i] = p;
                hops[i] = hops[p] + 1;
                weight[i] = weight[p] + scry_clamped_delta(ev->monotonic_ns, pe->monotonic_ns);
                any_link = true;
            }
        }
    }

    size_t path_len = 0;
    if (any_link) {
        size_t best = 0;
        for (size_t i = 1; i < n; ++i) {
            if (weight[i] > weight[best] || (weight[i] == weight[best] && hops[i] > hops[best])) {
                best = i;
            }
        }
        size_t len = hops[best];
        size_t cur = best;
        for (size_t pos = len; pos > 0; --pos) {
            path[pos - 1] = cur;
            cur = prev[cur];
        }
        path_len = len;
    } else {
        for (size_t i = 0; i < n; ++i) {
            path[i] = i;
        }
        path_len = n;
    }

    uint64_t cumulative_ns = 0;
    uint64_t virtual_ns = 0;
    for (size_t i = 0; i < path_len; ++i) {
        const ScryEvent *ev = scry_event_at(store, ring_idx[path[i]]);
        uint64_t delta_ns = 0;
        if (i > 0) {
            const ScryEvent *pe = scry_event_at(store, ring_idx[path[i - 1]]);
            delta_ns = scry_clamped_delta(ev->monotonic_ns, pe->monotonic_ns);
            virtual_ns += scry_clamped_delta(ev->virtual_ns, pe->virtual_ns);
        }
        cumulative_ns += delta_ns;
        if (out_spans != NULL && i < max_spans) {
            scry_fill_span(&out_spans[i], ev, delta_ns, cumulative_ns);
        }
    }
    out_path->start_seq = scry_event_at(store, ring_idx[path[0]])->seq;
    out_path->end_seq = scry_event_at(store, ring_idx[path[path_len - 1]])->seq;
    out_path->total_monotonic_us = cumulative_ns / 1000u;
    out_path->total_virtual_us = virtual_ns / 1000u;
    out_path->span_count = path_len;
    if (out_total_spans != NULL) {
        *out_total_spans = path_len;
    }
    free(ring_idx);
    free(prev);
    free(hops);
    free(weight);
    free(path);
    return true;
}

static void scry_appendf(char *buf, size_t size, size_t *len, const char *fmt, ...) {
    if (*len >= size) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *len, size - *len, fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    *len += (size_t)n;
    if (*len >= size) {
        *len = size;
    }
}

bool scry_causal_explain_finding(
    const ScryCausalStore *store,
    const ScryFinding *finding,
    ScryWhyReport *out_report,
    ScryEvent *out_chain,
    size_t max_chain,
    size_t *out_chain_len
) {
    if (out_chain_len != NULL) {
        *out_chain_len = 0;
    }
    if (store == NULL || finding == NULL || out_report == NULL) {
        return false;
    }
    memset(out_report, 0, sizeof(*out_report));
    out_report->finding = *finding;
    scry_terminate(out_report->finding.target_id, sizeof(out_report->finding.target_id));
    scry_terminate(out_report->finding.ivar_name, sizeof(out_report->finding.ivar_name));
    scry_terminate(out_report->finding.source_loc, sizeof(out_report->finding.source_loc));
    scry_terminate(out_report->finding.summary, sizeof(out_report->finding.summary));
    scry_terminate(out_report->finding.evidence_path, sizeof(out_report->finding.evidence_path));

    const char *code_name = scry_defect_code_name(finding->code);
    const ScryFinding *fd = &out_report->finding;
    bool anchor_evicted = false;
    if (finding->end_seq != 0) {
        anchor_evicted = anchor_evicted || scry_seq_evicted(store, finding->end_seq);
    }
    if (finding->start_seq != 0) {
        anchor_evicted = anchor_evicted || scry_seq_evicted(store, finding->start_seq);
    }
    const ScryEvent *anchor = NULL;
    if (finding->end_seq != 0) {
        anchor = scry_find_seq(store, finding->end_seq);
    }
    if (anchor == NULL && finding->start_seq != 0) {
        anchor = scry_find_seq(store, finding->start_seq);
    }
    if (anchor == NULL) {
        for (size_t i = store->event_count; i > 0; --i) {
            const ScryEvent *ev = scry_event_at(store, i - 1);
            if (ev->action_id == finding->action_id) {
                anchor = ev;
                break;
            }
        }
    }
    if (anchor == NULL) {
        out_report->chain_truncated_by_eviction =
            anchor_evicted || scry_set_contains_or_uncertain(&store->evicted_event_actions, finding->action_id);
        snprintf(
            out_report->explanation,
            sizeof(out_report->explanation),
            "%s on %.*s: no retained causal events for action %llu%s",
            code_name,
            scry_bounded_len(fd->target_id, sizeof(fd->target_id)),
            fd->target_id,
            (unsigned long long)finding->action_id,
            out_report->chain_truncated_by_eviction ? " (history evicted)" : ""
        );
        return false;
    }

    ScryEvent root_buf;
    ScryEvent *chain_dst = (out_chain != NULL && max_chain > 0) ? out_chain : &root_buf;
    size_t chain_cap = (out_chain != NULL && max_chain > 0) ? max_chain : 1;
    size_t total = 0;
    bool truncated = false;
    size_t written = scry_causal_trace_chain(store, anchor->seq, chain_dst, chain_cap, &total, &truncated);
    if (written == 0) {
        return false;
    }
    const ScryEvent *root = &chain_dst[0];

    out_report->root_cause_seq = root->seq;
    out_report->causal_duration_us = scry_clamped_delta(anchor->monotonic_ns, root->monotonic_ns) / 1000u;
    out_report->chain_length = total;
    out_report->chain_truncated_by_eviction = truncated || anchor_evicted;
    memcpy(out_report->root_kind, root->kind, sizeof(out_report->root_kind));
    memcpy(out_report->root_source_loc, root->source_loc, sizeof(out_report->root_source_loc));

    char *ex = out_report->explanation;
    size_t ex_size = sizeof(out_report->explanation);
    size_t len = 0;
    int tlen = scry_bounded_len(fd->target_id, sizeof(fd->target_id));
    scry_appendf(ex, ex_size, &len, "%s", code_name);
    if (tlen > 0) {
        scry_appendf(ex, ex_size, &len, " on %.*s", tlen, fd->target_id);
    }
    scry_appendf(
        ex,
        ex_size,
        &len,
        ": root #%llu %s",
        (unsigned long long)root->seq,
        root->kind[0] != '\0' ? root->kind : "event"
    );
    if (root->source_loc[0] != '\0') {
        scry_appendf(ex, ex_size, &len, " (%s)", root->source_loc);
    }
    scry_appendf(
        ex,
        ex_size,
        &len,
        " -> #%llu %s, %zu hop%s, %llu us",
        (unsigned long long)anchor->seq,
        anchor->kind[0] != '\0' ? anchor->kind : "event",
        total,
        total == 1 ? "" : "s",
        (unsigned long long)out_report->causal_duration_us
    );
    if (out_report->chain_truncated_by_eviction) {
        scry_appendf(ex, ex_size, &len, "; chain truncated by eviction, root is earliest retained");
    }

    if (out_chain_len != NULL && out_chain != NULL && max_chain > 0) {
        *out_chain_len = written;
    }
    return true;
}
