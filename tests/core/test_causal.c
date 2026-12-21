#include "test_harness.h"

#include "scry/core_causal.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define US 1000ull

static ScryEvent mk_event(
    uint64_t action_id,
    uint64_t parent_seq,
    uint64_t monotonic_ns,
    const char *kind,
    const char *target_id,
    const char *source_loc
) {
    ScryEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.seq = 999;
    ev.action_id = action_id;
    ev.parent_seq = parent_seq;
    ev.monotonic_ns = monotonic_ns;
    ev.virtual_ns = monotonic_ns / 2;
    snprintf(ev.kind, sizeof(ev.kind), "%s", kind);
    snprintf(ev.target_id, sizeof(ev.target_id), "%s", target_id != NULL ? target_id : "");
    snprintf(ev.source_loc, sizeof(ev.source_loc), "%s", source_loc != NULL ? source_loc : "");
    return ev;
}

static uint64_t add(ScryCausalStore *s, uint64_t action, uint64_t parent, uint64_t mono_ns, const char *kind) {
    ScryEvent ev = mk_event(action, parent, mono_ns, kind, NULL, NULL);
    return scry_causal_append_event(s, &ev);
}

static ScryFinding mk_finding(ScryDefectCode code, uint64_t action_id, const char *target_id) {
    ScryFinding f;
    memset(&f, 0, sizeof(f));
    f.code = code;
    f.severity = SCRY_SEVERITY_FAIL;
    f.action_id = action_id;
    snprintf(f.target_id, sizeof(f.target_id), "%s", target_id);
    return f;
}

static void test_causal_seq_and_lookup(ScryTestCtx *ctx) {
    SCRY_CHECK(ctx, scry_causal_store_create(0, 4) == NULL);
    SCRY_CHECK(ctx, scry_causal_store_create(4, 0) == NULL);
    ScryCausalStore *s = scry_causal_store_create(8, 4);
    SCRY_CHECK(ctx, s != NULL);
    if (s == NULL) {
        return;
    }
    SCRY_CHECK(ctx, scry_causal_append_event(s, NULL) == 0);
    const char *kinds[5] = {"click", "hit", "action", "layout", "commit"};
    for (uint64_t i = 0; i < 5; ++i) {
        uint64_t seq = add(s, 1, 0, i * US, kinds[i]);
        SCRY_CHECK_MSG(ctx, seq == i + 1, "seq=%llu expected=%llu", (unsigned long long)seq, (unsigned long long)(i + 1));
    }
    SCRY_CHECK(ctx, scry_causal_last_seq(s) == 5);
    SCRY_CHECK(ctx, scry_causal_event_count(s) == 5);
    ScryEvent ev;
    SCRY_CHECK(ctx, scry_causal_get_event_by_seq(s, 4, &ev));
    SCRY_CHECK(ctx, ev.seq == 4 && strcmp(ev.kind, "layout") == 0);
    SCRY_CHECK(ctx, !scry_causal_get_event_by_seq(s, 0, &ev));
    SCRY_CHECK(ctx, !scry_causal_get_event_by_seq(s, 6, &ev));
    SCRY_CHECK(ctx, scry_causal_get_event_by_seq(s, 1, NULL));

    for (uint64_t i = 0; i < 20; ++i) {
        add(s, 2, 0, (10 + i) * US, "tick");
    }
    SCRY_CHECK(ctx, scry_causal_last_seq(s) == 25);
    SCRY_CHECK(ctx, scry_causal_event_count(s) == 8);
    SCRY_CHECK(ctx, scry_causal_evicted_events(s) == 17);
    SCRY_CHECK(ctx, !scry_causal_get_event_by_seq(s, 17, &ev));
    for (uint64_t seq = 18; seq <= 25; ++seq) {
        SCRY_CHECK(ctx, scry_causal_get_event_by_seq(s, seq, &ev) && ev.seq == seq);
        SCRY_CHECK(ctx, ev.monotonic_ns == (seq - 5 - 1 + 10) * US);
    }
    scry_causal_store_destroy(s);
    scry_causal_store_destroy(NULL);
}

static void test_causal_eviction_vs_buffer_truncation(ScryTestCtx *ctx) {
    ScryCausalStore *s = scry_causal_store_create(4, 2);
    if (s == NULL) {
        SCRY_CHECK(ctx, s != NULL);
        return;
    }
    add(s, 1, 0, 1 * US, "click");
    add(s, 1, 1, 2 * US, "layout");
    add(s, 2, 0, 3 * US, "click");
    add(s, 2, 3, 4 * US, "ipc");
    add(s, 2, 4, 5 * US, "layout");
    add(s, 3, 0, 6 * US, "click");

    ScryEvent out[8];
    size_t total = 99;
    bool trunc = true;
    size_t n = scry_causal_query_action_events(s, 1, NULL, 0, out, 8, &total, &trunc);
    SCRY_CHECK(ctx, n == 0 && total == 0 && trunc);

    n = scry_causal_query_action_events(s, 2, NULL, 0, out, 8, &total, &trunc);
    SCRY_CHECK(ctx, n == 3 && total == 3 && !trunc);
    SCRY_CHECK(ctx, out[0].seq == 3 && out[1].seq == 4 && out[2].seq == 5);

    n = scry_causal_query_action_events(s, 2, NULL, 0, out, 1, &total, &trunc);
    SCRY_CHECK(ctx, n == 1 && total == 3 && !trunc && out[0].seq == 3);

    n = scry_causal_query_action_events(s, 2, NULL, 0, NULL, 0, &total, &trunc);
    SCRY_CHECK(ctx, n == 0 && total == 3 && !trunc);

    n = scry_causal_query_action_events(s, 3, NULL, 0, out, 8, &total, &trunc);
    SCRY_CHECK(ctx, n == 1 && total == 1 && !trunc);

    n = scry_causal_query_action_events(s, 99, NULL, 0, out, 8, &total, &trunc);
    SCRY_CHECK(ctx, n == 0 && total == 0 && !trunc);

    add(s, 3, 6, 7 * US, "layout");
    n = scry_causal_query_action_events(s, 2, NULL, 0, out, 8, &total, &trunc);
    SCRY_CHECK(ctx, n == 2 && total == 2 && trunc);
    n = scry_causal_query_action_events(s, 3, NULL, 0, out, 8, &total, &trunc);
    SCRY_CHECK(ctx, n == 2 && total == 2 && !trunc);
    SCRY_CHECK(ctx, scry_causal_evicted_events(s) == 3);

    ScryFinding f10 = mk_finding(SCRY_DEFECT_NO_EFFECT, 10, "btn.a");
    ScryFinding f11 = mk_finding(SCRY_DEFECT_SIBLING_OVERLAP, 11, "btn.b");
    ScryFinding f12 = mk_finding(SCRY_DEFECT_LOW_CONTRAST, 12, "lbl.c");
    SCRY_CHECK(ctx, scry_causal_append_finding(s, &f10));
    SCRY_CHECK(ctx, scry_causal_append_finding(s, &f11));
    SCRY_CHECK(ctx, scry_causal_append_finding(s, &f11));
    SCRY_CHECK(ctx, scry_causal_append_finding(s, &f12));
    SCRY_CHECK(ctx, !scry_causal_append_finding(s, NULL));
    SCRY_CHECK(ctx, scry_causal_finding_count(s) == 2);
    SCRY_CHECK(ctx, scry_causal_evicted_findings(s) == 2);

    ScryFinding fout[4];
    n = scry_causal_query_action_findings(s, 10, fout, 4, &total, &trunc);
    SCRY_CHECK(ctx, n == 0 && total == 0 && trunc);
    n = scry_causal_query_action_findings(s, 11, fout, 4, &total, &trunc);
    SCRY_CHECK(ctx, n == 1 && total == 1 && trunc);
    n = scry_causal_query_action_findings(s, 12, NULL, 0, &total, &trunc);
    SCRY_CHECK(ctx, n == 0 && total == 1 && !trunc);
    n = scry_causal_query_action_findings(s, 12, fout, 4, &total, &trunc);
    SCRY_CHECK(ctx, n == 1 && fout[0].code == SCRY_DEFECT_LOW_CONTRAST && strcmp(fout[0].target_id, "lbl.c") == 0);

    n = scry_causal_query_action_events(s, 3, NULL, 0, out, 8, &total, &trunc);
    SCRY_CHECK(ctx, !trunc);

    scry_causal_store_clear(s);
    SCRY_CHECK(ctx, scry_causal_event_count(s) == 0 && scry_causal_finding_count(s) == 0);
    SCRY_CHECK(ctx, scry_causal_last_seq(s) == 0 && scry_causal_evicted_events(s) == 0);
    n = scry_causal_query_action_events(s, 1, NULL, 0, out, 8, &total, &trunc);
    SCRY_CHECK(ctx, n == 0 && total == 0 && !trunc);
    n = scry_causal_query_action_findings(s, 10, fout, 4, &total, &trunc);
    SCRY_CHECK(ctx, n == 0 && total == 0 && !trunc);
    SCRY_CHECK(ctx, add(s, 4, 0, 0, "click") == 1);
    scry_causal_store_destroy(s);
}

static void test_causal_eviction_many_actions(ScryTestCtx *ctx) {
    ScryCausalStore *s = scry_causal_store_create(16, 4);
    if (s == NULL) {
        SCRY_CHECK(ctx, s != NULL);
        return;
    }
    for (uint64_t a = 0; a < 200; ++a) {
        add(s, a, 0, a * US, "click");
        add(s, a, 0, a * US + 1, "layout");
    }
    size_t total = 0;
    bool trunc = false;
    size_t false_flags = 0;
    size_t missed_flags = 0;
    for (uint64_t a = 0; a < 200; ++a) {
        scry_causal_query_action_events(s, a, NULL, 0, NULL, 0, &total, &trunc);
        bool expect_evicted = a < 192;
        if (trunc && !expect_evicted) {
            false_flags += 1;
        }
        if (!trunc && expect_evicted) {
            missed_flags += 1;
        }
        SCRY_CHECK(ctx, total == (expect_evicted ? 0u : 2u));
    }
    SCRY_CHECK_MSG(ctx, false_flags == 0 && missed_flags == 0, "false=%zu missed=%zu", false_flags, missed_flags);
    scry_causal_store_destroy(s);

    s = scry_causal_store_create(4, 2);
    if (s == NULL) {
        SCRY_CHECK(ctx, s != NULL);
        return;
    }
    for (uint64_t a = 1; a <= 700; ++a) {
        SCRY_CHECK(ctx, add(s, a, 0, a * US, "click") == a);
        ScryFinding f = mk_finding(SCRY_DEFECT_NO_EFFECT, a, "btn");
        SCRY_CHECK(ctx, scry_causal_append_finding(s, &f));
    }
    scry_causal_query_action_events(s, 700, NULL, 0, NULL, 0, &total, &trunc);
    SCRY_CHECK(ctx, total == 1 && trunc);
    scry_causal_query_action_findings(s, 700, NULL, 0, &total, &trunc);
    SCRY_CHECK(ctx, total == 1 && trunc);
    scry_causal_store_clear(s);
    SCRY_CHECK(ctx, add(s, 900, 0, US, "click") == 1);
    scry_causal_query_action_events(s, 900, NULL, 0, NULL, 0, &total, &trunc);
    SCRY_CHECK(ctx, total == 1 && !trunc);
    scry_causal_store_destroy(s);
}

static void test_causal_kind_filters(ScryTestCtx *ctx) {
    ScryCausalStore *s = scry_causal_store_create(16, 4);
    if (s == NULL) {
        SCRY_CHECK(ctx, s != NULL);
        return;
    }
    add(s, 5, 0, 0, "click");
    add(s, 5, 1, 1 * US, "layout");
    add(s, 6, 0, 2 * US, "layout");
    add(s, 5, 2, 3 * US, "ca_commit");
    add(s, 5, 4, 4 * US, "layout");
    add(s, 5, 5, 5 * US, "ipc");
    ScryEvent out[8];
    size_t total = 0;
    bool trunc = true;
    const char *const filters[2] = {"layout", "ipc"};
    size_t n = scry_causal_query_action_events(s, 5, filters, 2, out, 8, &total, &trunc);
    SCRY_CHECK(ctx, n == 3 && total == 3 && !trunc);
    SCRY_CHECK(ctx, out[0].seq == 2 && out[1].seq == 5 && out[2].seq == 6);
    const char *const prefix_only[1] = {"lay"};
    n = scry_causal_query_action_events(s, 5, prefix_only, 1, out, 8, &total, &trunc);
    SCRY_CHECK(ctx, n == 0 && total == 0);
    n = scry_causal_query_action_events(s, 5, NULL, 0, out, 8, &total, &trunc);
    SCRY_CHECK(ctx, n == 5 && total == 5);
    n = scry_causal_query_action_events(s, 5, NULL, 1, out, 8, &total, &trunc);
    SCRY_CHECK(ctx, n == 0 && total == 0);
    scry_causal_store_destroy(s);
}

static void test_causal_trace_chain(ScryTestCtx *ctx) {
    ScryCausalStore *s = scry_causal_store_create(16, 4);
    if (s == NULL) {
        SCRY_CHECK(ctx, s != NULL);
        return;
    }
    add(s, 1, 0, 0, "click");
    add(s, 1, 1, 10 * US, "action");
    add(s, 2, 0, 15 * US, "timer");
    add(s, 1, 2, 30 * US, "layout");
    ScryEvent chain[8];
    size_t total = 0;
    bool trunc = true;
    size_t n = scry_causal_trace_chain(s, 4, chain, 8, &total, &trunc);
    SCRY_CHECK(ctx, n == 3 && total == 3 && !trunc);
    SCRY_CHECK(ctx, chain[0].seq == 1 && chain[1].seq == 2 && chain[2].seq == 4);
    n = scry_causal_trace_chain(s, 4, chain, 2, &total, &trunc);
    SCRY_CHECK(ctx, n == 2 && total == 3 && chain[0].seq == 1 && chain[1].seq == 2);
    n = scry_causal_trace_chain(s, 4, NULL, 0, &total, &trunc);
    SCRY_CHECK(ctx, n == 0 && total == 3 && !trunc);
    n = scry_causal_trace_chain(s, 99, chain, 8, &total, &trunc);
    SCRY_CHECK(ctx, n == 0 && total == 0 && !trunc);
    n = scry_causal_trace_chain(s, 3, chain, 8, &total, &trunc);
    SCRY_CHECK(ctx, n == 1 && total == 1 && chain[0].seq == 3 && !trunc);
    scry_causal_store_destroy(s);

    s = scry_causal_store_create(4, 4);
    if (s == NULL) {
        SCRY_CHECK(ctx, s != NULL);
        return;
    }
    add(s, 1, 0, 0, "click");
    add(s, 1, 1, 1 * US, "action");
    add(s, 1, 2, 2 * US, "ipc");
    add(s, 9, 0, 3 * US, "timer");
    add(s, 1, 3, 4 * US, "layout");
    n = scry_causal_trace_chain(s, 5, chain, 8, &total, &trunc);
    SCRY_CHECK(ctx, n == 3 && total == 3 && trunc);
    SCRY_CHECK(ctx, chain[0].seq == 2 && chain[1].seq == 3 && chain[2].seq == 5);
    n = scry_causal_trace_chain(s, 1, chain, 8, &total, &trunc);
    SCRY_CHECK(ctx, n == 0 && total == 0 && trunc);
    n = scry_causal_trace_chain(s, 4, chain, 8, &total, &trunc);
    SCRY_CHECK(ctx, n == 1 && !trunc);
    scry_causal_store_destroy(s);

    s = scry_causal_store_create(16, 4);
    if (s == NULL) {
        SCRY_CHECK(ctx, s != NULL);
        return;
    }
    add(s, 1, 0, 0, "click");
    add(s, 1, 1, 1 * US, "action");
    add(s, 1, 5, 2 * US, "bogus_forward");
    add(s, 1, 0, 3 * US, "noise");
    add(s, 1, 3, 4 * US, "layout");
    add(s, 1, 6, 5 * US, "self_loop");
    n = scry_causal_trace_chain(s, 5, chain, 8, &total, &trunc);
    SCRY_CHECK(ctx, n == 2 && total == 2 && !trunc);
    SCRY_CHECK(ctx, chain[0].seq == 3 && chain[1].seq == 5);
    n = scry_causal_trace_chain(s, 6, chain, 8, &total, &trunc);
    SCRY_CHECK(ctx, n == 1 && total == 1 && !trunc && chain[0].seq == 6);
    scry_causal_store_destroy(s);
}

static void test_causal_critical_path(ScryTestCtx *ctx) {
    ScryCausalStore *s = scry_causal_store_create(32, 4);
    if (s == NULL) {
        SCRY_CHECK(ctx, s != NULL);
        return;
    }
    uint64_t root = add(s, 7, 0, 0, "click");
    uint64_t ipc = add(s, 7, root, 100 * US, "ipc");
    uint64_t lay = add(s, 7, root, 50 * US, "layout");
    add(s, 8, 0, 60 * US, "other");
    uint64_t reply = add(s, 7, ipc, 900 * US, "reply");
    uint64_t commit = add(s, 7, lay, 300 * US, "ca_commit");
    uint64_t draw = add(s, 7, commit, 400 * US, "draw");
    (void)draw;

    ScryCriticalPath cp;
    ScryTimingSpan spans[8];
    size_t total_spans = 0;
    SCRY_CHECK(ctx, scry_causal_extract_critical_path(s, 7, &cp, spans, 8, &total_spans));
    SCRY_CHECK(ctx, cp.action_id == 7 && cp.span_count == 3 && total_spans == 3);
    SCRY_CHECK(ctx, cp.start_seq == root && cp.end_seq == reply);
    SCRY_CHECK(ctx, cp.total_monotonic_us == 900 && cp.total_virtual_us == 450);
    SCRY_CHECK(ctx, !cp.history_truncated_by_eviction);
    SCRY_CHECK(ctx, spans[0].seq == root && spans[0].delta_us == 0 && spans[0].cumulative_us == 0);
    SCRY_CHECK(ctx, spans[1].seq == ipc && spans[1].delta_us == 100 && spans[1].cumulative_us == 100);
    SCRY_CHECK(ctx, spans[2].seq == reply && spans[2].delta_us == 800 && spans[2].cumulative_us == 900);
    SCRY_CHECK(ctx, spans[2].parent_seq == ipc && strcmp(spans[2].kind, "reply") == 0);

    SCRY_CHECK(ctx, scry_causal_extract_critical_path(s, 7, &cp, spans, 1, &total_spans));
    SCRY_CHECK(ctx, total_spans == 3 && cp.span_count == 3 && spans[0].seq == root);
    SCRY_CHECK(ctx, scry_causal_extract_critical_path(s, 7, &cp, NULL, 0, NULL));

    uint64_t r2 = add(s, 20, 0, 1000 * US, "click");
    uint64_t c2 = add(s, 20, r2, 900 * US, "skewed");
    uint64_t c3 = add(s, 20, c2, 1200 * US, "layout");
    SCRY_CHECK(ctx, scry_causal_extract_critical_path(s, 20, &cp, spans, 8, &total_spans));
    SCRY_CHECK(ctx, cp.span_count == 3 && cp.start_seq == r2 && cp.end_seq == c3);
    SCRY_CHECK(ctx, spans[1].delta_us == 0 && spans[2].delta_us == 300 && cp.total_monotonic_us == 300);

    add(s, 30, 0, 10 * US, "a");
    add(s, 30, 0, 20 * US, "b");
    uint64_t last = add(s, 30, 0, 5 * US, "c");
    SCRY_CHECK(ctx, scry_causal_extract_critical_path(s, 30, &cp, spans, 8, &total_spans));
    SCRY_CHECK(ctx, cp.span_count == 3 && cp.end_seq == last);
    SCRY_CHECK(ctx, spans[1].delta_us == 10 && spans[2].delta_us == 0 && cp.total_monotonic_us == 10);

    SCRY_CHECK(ctx, !scry_causal_extract_critical_path(s, 999, &cp, spans, 8, &total_spans));
    SCRY_CHECK(ctx, total_spans == 0 && cp.span_count == 0 && !cp.history_truncated_by_eviction);
    scry_causal_store_destroy(s);

    s = scry_causal_store_create(3, 4);
    if (s == NULL) {
        SCRY_CHECK(ctx, s != NULL);
        return;
    }
    add(s, 1, 0, 0, "click");
    add(s, 1, 1, 10 * US, "action");
    add(s, 1, 2, 30 * US, "layout");
    add(s, 1, 3, 70 * US, "commit");
    SCRY_CHECK(ctx, scry_causal_extract_critical_path(s, 1, &cp, spans, 8, &total_spans));
    SCRY_CHECK(ctx, cp.history_truncated_by_eviction && cp.start_seq == 2 && cp.end_seq == 4);
    SCRY_CHECK(ctx, cp.total_monotonic_us == 60);
    scry_causal_store_destroy(s);
}

static void test_causal_explain_finding(ScryTestCtx *ctx) {
    ScryCausalStore *s = scry_causal_store_create(16, 4);
    if (s == NULL) {
        SCRY_CHECK(ctx, s != NULL);
        return;
    }
    ScryEvent root_ev = mk_event(3, 0, 1000 * US, "click", "btn.stop", "AppDelegate.m:40");
    uint64_t root = scry_causal_append_event(s, &root_ev);
    uint64_t mid = add(s, 3, root, 1200 * US, "ipc_reply");
    add(s, 4, 0, 1300 * US, "unrelated");
    uint64_t leaf = add(s, 3, mid, 2830 * US, "state_flip");

    ScryFinding f = mk_finding(SCRY_DEFECT_STATE_REVERSAL, 3, "btn.stop");
    f.end_seq = leaf;
    ScryWhyReport why;
    ScryEvent chain[4];
    size_t chain_len = 0;
    SCRY_CHECK(ctx, scry_causal_explain_finding(s, &f, &why, chain, 4, &chain_len));
    SCRY_CHECK(ctx, why.root_cause_seq == root && why.chain_length == 3 && chain_len == 3);
    SCRY_CHECK(ctx, why.causal_duration_us == 1830 && !why.chain_truncated_by_eviction);
    SCRY_CHECK(ctx, strcmp(why.root_kind, "click") == 0 && strcmp(why.root_source_loc, "AppDelegate.m:40") == 0);
    SCRY_CHECK(ctx, chain[0].seq == root && chain[2].seq == leaf);
    SCRY_CHECK(ctx, why.finding.code == SCRY_DEFECT_STATE_REVERSAL);
    SCRY_CHECK_MSG(
        ctx,
        strcmp(
            why.explanation,
            "STATE_REVERSAL on btn.stop: root #1 click (AppDelegate.m:40) -> #4 state_flip, 3 hops, 1830 us"
        ) == 0,
        "explanation='%s'",
        why.explanation
    );

    ScryFinding g = mk_finding(SCRY_DEFECT_NO_EFFECT, 3, "btn.stop");
    SCRY_CHECK(ctx, scry_causal_explain_finding(s, &g, &why, NULL, 0, &chain_len));
    SCRY_CHECK(ctx, why.root_cause_seq == root && why.chain_length == 3 && chain_len == 0);

    ScryFinding h = mk_finding(SCRY_DEFECT_NO_EFFECT, 3, "btn.stop");
    h.start_seq = mid;
    SCRY_CHECK(ctx, scry_causal_explain_finding(s, &h, &why, NULL, 0, NULL));
    SCRY_CHECK(ctx, why.chain_length == 2 && why.causal_duration_us == 200);

    ScryFinding missing = mk_finding(SCRY_DEFECT_NO_EFFECT, 77, "btn.ghost");
    SCRY_CHECK(ctx, !scry_causal_explain_finding(s, &missing, &why, chain, 4, &chain_len));
    SCRY_CHECK(ctx, why.root_cause_seq == 0 && chain_len == 0);
    SCRY_CHECK(ctx, strstr(why.explanation, "no retained causal events") != NULL);
    SCRY_CHECK(ctx, !why.chain_truncated_by_eviction);
    scry_causal_store_destroy(s);

    s = scry_causal_store_create(3, 4);
    if (s == NULL) {
        SCRY_CHECK(ctx, s != NULL);
        return;
    }
    add(s, 1, 0, 0, "click");
    add(s, 1, 1, 10 * US, "action");
    add(s, 1, 2, 20 * US, "layout");
    add(s, 1, 3, 50 * US, "commit");
    ScryFinding e = mk_finding(SCRY_DEFECT_LAYOUT_THRASH, 1, "split.view");
    e.end_seq = 4;
    SCRY_CHECK(ctx, scry_causal_explain_finding(s, &e, &why, NULL, 0, NULL));
    SCRY_CHECK(ctx, why.root_cause_seq == 2 && why.chain_truncated_by_eviction && why.chain_length == 3);
    SCRY_CHECK(ctx, strstr(why.explanation, "truncated by eviction") != NULL);
    ScryFinding stale = mk_finding(SCRY_DEFECT_LAYOUT_THRASH, 1, "split.view");
    stale.end_seq = 1;
    SCRY_CHECK(ctx, scry_causal_explain_finding(s, &stale, &why, NULL, 0, NULL));
    SCRY_CHECK(ctx, why.chain_truncated_by_eviction && why.root_cause_seq == 2);

    scry_causal_store_clear(s);
    add(s, 9, 0, 0, "start");
    add(s, 9, 0, 10 * US, "mid");
    add(s, 9, 0, 20 * US, "end");
    add(s, 10, 0, 30 * US, "evictor");
    ScryFinding unlinked = mk_finding(SCRY_DEFECT_LAYOUT_THRASH, 9, "split.view");
    unlinked.start_seq = 1;
    unlinked.end_seq = 3;
    SCRY_CHECK(ctx, scry_causal_explain_finding(s, &unlinked, &why, NULL, 0, NULL));
    SCRY_CHECK(ctx, why.root_cause_seq == 3 && why.chain_truncated_by_eviction);
    scry_causal_store_destroy(s);
}

static void test_fidelity_names(ScryTestCtx *ctx) {
    SCRY_CHECK(ctx, strcmp(scry_stage_name(SCRY_STAGE_LAYOUT), "layout") == 0);
    SCRY_CHECK(ctx, strcmp(scry_stage_name(SCRY_STAGE_GLASS_VM), "glass-vm") == 0);
    SCRY_CHECK(ctx, strcmp(scry_stage_name(SCRY_STAGE_GLASS_HOST), "glass-host") == 0);
    SCRY_CHECK(ctx, strcmp(scry_input_path_name(SCRY_INPUT_HID), "hid") == 0);
    SCRY_CHECK(ctx, strcmp(scry_capture_path_name(SCRY_CAPTURE_DISPLAY_120), "display@120") == 0);
    SCRY_CHECK(ctx, strcmp(scry_time_source_name(SCRY_TIME_WALL), "wall") == 0);
    SCRY_CHECK(ctx, strcmp(scry_severity_name(SCRY_SEVERITY_WARN), "WARN") == 0);
    SCRY_CHECK(ctx, strcmp(scry_defect_code_name(SCRY_DEFECT_DENIED_EFFECT), "DENIED_EFFECT") == 0);
    SCRY_CHECK(ctx, strcmp(scry_defect_code_name(SCRY_DEFECT_STAGE_DIVERGENCE), "STAGE_DIVERGENCE") == 0);
    SCRY_CHECK(ctx, strcmp(scry_defect_code_name((ScryDefectCode)32), "UNKNOWN") == 0);
    SCRY_CHECK(ctx, strcmp(scry_capability_name(SCRY_CAP_PROMOTION_120HZ), "promotion_120hz") == 0);

    for (int a = 0; a <= 31; ++a) {
        const char *na = scry_defect_code_name((ScryDefectCode)a);
        SCRY_CHECK_MSG(ctx, strcmp(na, "UNKNOWN") != 0, "code %d unnamed", a);
        for (int b = a + 1; b <= 31; ++b) {
            SCRY_CHECK_MSG(ctx, strcmp(na, scry_defect_code_name((ScryDefectCode)b)) != 0, "dup %d %d", a, b);
        }
    }
    for (unsigned a = 0; a < 12; ++a) {
        const char *na = scry_capability_name((ScryCapabilityFlags)(1u << a));
        SCRY_CHECK_MSG(ctx, strcmp(na, "unknown") != 0, "cap bit %u unnamed", a);
        for (unsigned b = a + 1; b < 12; ++b) {
            SCRY_CHECK(ctx, strcmp(na, scry_capability_name((ScryCapabilityFlags)(1u << b))) != 0);
        }
    }

    SCRY_CHECK(ctx, scry_defect_required_caps(SCRY_DEFECT_SIBLING_OVERLAP) == SCRY_CAP_GEOMETRY);
    SCRY_CHECK(ctx, scry_defect_required_caps(SCRY_DEFECT_TEXT_TRUNCATION) == SCRY_CAP_GEOMETRY);
    SCRY_CHECK(ctx, scry_defect_required_caps(SCRY_DEFECT_LOW_CONTRAST) == SCRY_CAP_LAYER_PIXELS);
    SCRY_CHECK(ctx, (scry_defect_required_caps(SCRY_DEFECT_UNLABELED_INK) & SCRY_CAP_LAYER_PIXELS) != 0);
    SCRY_CHECK(ctx, scry_defect_required_caps(SCRY_DEFECT_MODAL_DEADLOCK) == SCRY_CAP_MODALS);
    SCRY_CHECK(ctx, scry_defect_required_caps(SCRY_DEFECT_DROPPED_VSYNC) == (SCRY_CAP_CA_COMMITS | SCRY_CAP_COMPOSITED_GLASS));
    SCRY_CHECK(ctx, scry_defect_required_caps(SCRY_DEFECT_ANIMATION_JANK) == SCRY_CAP_CA_COMMITS);
    for (int c = 1; c <= 30; ++c) {
        SCRY_CHECK_MSG(ctx, scry_defect_required_caps((ScryDefectCode)c) != 0, "code %d has no caps", c);
    }
}

static const uint32_t LAYOUT_VERIFIED = SCRY_CAP_GEOMETRY | SCRY_CAP_SEMANTICS | SCRY_CAP_CA_COMMITS |
                                        SCRY_CAP_SCHEDULE | SCRY_CAP_LAYER_PIXELS | SCRY_CAP_MODALS;
static const uint32_t ALL_CAPS = (1u << 12) - 1u;

static void test_fidelity_defaults_and_consistency(ScryTestCtx *ctx) {
    ScryFidelityLedger l = scry_fidelity_default_for_stage(SCRY_STAGE_LAYOUT, SCRY_CAPTURE_LAYER, SCRY_TIME_VIRTUAL, 2.0, 60);
    SCRY_CHECK(ctx, l.input_path == SCRY_INPUT_IN_PROCESS);
    SCRY_CHECK(ctx, l.verified_mask == LAYOUT_VERIFIED);
    SCRY_CHECK(ctx, l.unverified_mask == (ALL_CAPS & ~LAYOUT_VERIFIED));
    SCRY_CHECK(ctx, scry_fidelity_is_consistent(&l));
    SCRY_CHECK(ctx, scry_fidelity_is_verified(&l, SCRY_CAP_GEOMETRY | SCRY_CAP_MODALS));
    SCRY_CHECK(ctx, !scry_fidelity_is_verified(&l, scry_defect_required_caps(SCRY_DEFECT_DROPPED_VSYNC)));
    SCRY_CHECK(ctx, !scry_fidelity_is_verified(&l, SCRY_CAP_GEOMETRY | SCRY_CAP_COMPOSITED_GLASS));
    SCRY_CHECK(ctx, scry_fidelity_missing_caps(&l, SCRY_CAP_GEOMETRY | SCRY_CAP_COMPOSITED_GLASS) == SCRY_CAP_COMPOSITED_GLASS);
    SCRY_CHECK(ctx, !scry_fidelity_is_verified(&l, 1u << 20));

    ScryFidelityLedger g120 = scry_fidelity_default_for_stage(SCRY_STAGE_GLASS_VM, SCRY_CAPTURE_DISPLAY_120, SCRY_TIME_WALL, 2.0, 120);
    SCRY_CHECK(ctx, g120.input_path == SCRY_INPUT_HID);
    SCRY_CHECK(ctx, g120.verified_mask == ALL_CAPS && g120.unverified_mask == 0);
    SCRY_CHECK(ctx, scry_fidelity_is_consistent(&g120));

    ScryFidelityLedger g60 = scry_fidelity_default_for_stage(SCRY_STAGE_GLASS_HOST, SCRY_CAPTURE_DISPLAY_60, SCRY_TIME_WALL, 2.0, 60);
    SCRY_CHECK(ctx, g60.unverified_mask == SCRY_CAP_PROMOTION_120HZ && scry_fidelity_is_consistent(&g60));
    SCRY_CHECK(ctx, scry_fidelity_is_verified(&g60, scry_defect_required_caps(SCRY_DEFECT_DROPPED_VSYNC)));
    ScryFidelityLedger g120lo = scry_fidelity_default_for_stage(SCRY_STAGE_GLASS_VM, SCRY_CAPTURE_DISPLAY_120, SCRY_TIME_WALL, 2.0, 60);
    SCRY_CHECK(ctx, (g120lo.verified_mask & SCRY_CAP_PROMOTION_120HZ) == 0 && scry_fidelity_is_consistent(&g120lo));
    ScryFidelityLedger glayer = scry_fidelity_default_for_stage(SCRY_STAGE_GLASS_VM, SCRY_CAPTURE_LAYER, SCRY_TIME_WALL, 2.0, 60);
    SCRY_CHECK(ctx, (glayer.verified_mask & (SCRY_CAP_COMPOSITED_GLASS | SCRY_CAP_LIVE_BACKDROP)) == 0);
    SCRY_CHECK(ctx, (glayer.verified_mask & SCRY_CAP_HID_ROUTING) != 0 && scry_fidelity_is_consistent(&glayer));
    ScryFidelityLedger gself = scry_fidelity_default_for_stage(SCRY_STAGE_GLASS_HOST, SCRY_CAPTURE_SCSTREAM_SELF, SCRY_TIME_WALL, 2.0, 60);
    SCRY_CHECK(ctx, scry_fidelity_is_consistent(&gself));
    SCRY_CHECK(ctx, !scry_fidelity_is_verified(&gself, scry_defect_required_caps(SCRY_DEFECT_DROPPED_VSYNC)));
    SCRY_CHECK(ctx, (gself.verified_mask & (SCRY_CAP_COMPOSITED_GLASS | SCRY_CAP_LIVE_BACKDROP)) == 0);
    ScryFidelityLedger bad_self = gself;
    bad_self.verified_mask |= SCRY_CAP_COMPOSITED_GLASS;
    bad_self.unverified_mask &= ~SCRY_CAP_COMPOSITED_GLASS;
    SCRY_CHECK(ctx, !scry_fidelity_is_consistent(&bad_self));

    ScryFidelityLedger bad = l;
    bad.verified_mask |= SCRY_CAP_HID_ROUTING;
    bad.unverified_mask &= ~SCRY_CAP_HID_ROUTING;
    SCRY_CHECK(ctx, !scry_fidelity_is_consistent(&bad));
    SCRY_CHECK(ctx, !scry_fidelity_is_verified(&bad, SCRY_CAP_GEOMETRY));
    SCRY_CHECK(ctx, scry_fidelity_missing_caps(&bad, SCRY_CAP_GEOMETRY) == SCRY_CAP_GEOMETRY);
    bad = l;
    bad.unverified_mask |= SCRY_CAP_GEOMETRY;
    SCRY_CHECK(ctx, !scry_fidelity_is_consistent(&bad));
    bad = l;
    bad.unverified_mask &= ~SCRY_CAP_STATUSBAR;
    SCRY_CHECK(ctx, !scry_fidelity_is_consistent(&bad));
    bad = g60;
    bad.verified_mask |= SCRY_CAP_PROMOTION_120HZ;
    bad.unverified_mask = 0;
    SCRY_CHECK(ctx, !scry_fidelity_is_consistent(&bad));
    bad = g120;
    bad.input_path = SCRY_INPUT_IN_PROCESS;
    SCRY_CHECK(ctx, !scry_fidelity_is_consistent(&bad));
    bad = l;
    bad.backing_scale = NAN;
    SCRY_CHECK(ctx, !scry_fidelity_is_consistent(&bad));
    bad = l;
    bad.nominal_hz = 0;
    SCRY_CHECK(ctx, !scry_fidelity_is_consistent(&bad));
    SCRY_CHECK(ctx, !scry_fidelity_is_consistent(NULL));
    SCRY_CHECK(ctx, scry_fidelity_missing_caps(NULL, SCRY_CAP_MODALS) == SCRY_CAP_MODALS);
}

static void test_fidelity_stamp(ScryTestCtx *ctx) {
    ScryFidelityLedger l = scry_fidelity_default_for_stage(SCRY_STAGE_LAYOUT, SCRY_CAPTURE_LAYER, SCRY_TIME_VIRTUAL, 2.0, 60);
    const char *expected =
        "[stage=layout | input=in-process | capture=layer | time=virtual | host=local] "
        "verified=[geometry,semantics,ca_commits,schedule,layer_pixels,modals] "
        "unverified=[composited_glass,live_backdrop,hid_routing,real_popover,statusbar,promotion_120hz]";
    char buf[512];
    size_t n = scry_fidelity_format_stamp(&l, buf, sizeof(buf));
    SCRY_CHECK_MSG(ctx, strcmp(buf, expected) == 0, "stamp='%s'", buf);
    SCRY_CHECK(ctx, n == strlen(expected));
    SCRY_CHECK(ctx, scry_fidelity_format_stamp(&l, NULL, 0) == n);
    char small[16];
    memset(small, 'x', sizeof(small));
    SCRY_CHECK(ctx, scry_fidelity_format_stamp(&l, small, sizeof(small)) == n);
    SCRY_CHECK(ctx, small[15] == '\0' && strncmp(small, expected, 15) == 0);

    ScryFidelityLedger g = scry_fidelity_default_for_stage(SCRY_STAGE_GLASS_VM, SCRY_CAPTURE_DISPLAY_120, SCRY_TIME_WALL, 2.0, 120);
    scry_fidelity_format_stamp(&g, buf, sizeof(buf));
    const char *glass_prefix = "[stage=glass | input=hid | capture=display@120 | time=wall | host=vm] verified=[geometry,";
    SCRY_CHECK_MSG(ctx, strncmp(buf, glass_prefix, strlen(glass_prefix)) == 0, "stamp='%s'", buf);
    SCRY_CHECK(ctx, strstr(buf, "unverified=[]") != NULL && strstr(buf, "INCONSISTENT") == NULL);
    ScryFidelityLedger gh = scry_fidelity_default_for_stage(SCRY_STAGE_GLASS_HOST, SCRY_CAPTURE_DISPLAY_60, SCRY_TIME_WALL, 2.0, 60);
    scry_fidelity_format_stamp(&gh, buf, sizeof(buf));
    SCRY_CHECK(ctx, strstr(buf, "host=local]") != NULL && strstr(buf, "unverified=[promotion_120hz]") != NULL);

    ScryFidelityLedger bad = l;
    bad.verified_mask |= SCRY_CAP_STATUSBAR;
    bad.unverified_mask &= ~SCRY_CAP_STATUSBAR;
    scry_fidelity_format_stamp(&bad, buf, sizeof(buf));
    SCRY_CHECK(ctx, strstr(buf, " INCONSISTENT") != NULL);
}

static void test_fidelity_verdict_table(ScryTestCtx *ctx) {
    ScryFidelityLedger l = scry_fidelity_default_for_stage(SCRY_STAGE_LAYOUT, SCRY_CAPTURE_LAYER, SCRY_TIME_VIRTUAL, 2.0, 60);
    char buf[2048];
    uint32_t req = SCRY_CAP_GEOMETRY | SCRY_CAP_COMPOSITED_GLASS | SCRY_CAP_PROMOTION_120HZ;
    size_t n = scry_fidelity_format_verdict_table(&l, req, buf, sizeof(buf));
    SCRY_CHECK(ctx, n == strlen(buf));
    SCRY_CHECK_MSG(ctx, strstr(buf, "\ngeometry           VERIFIED   observed via stage=layout") != NULL, "table:\n%s", buf);
    SCRY_CHECK_MSG(ctx, strstr(buf, "\ncomposited_glass   UNVERIFIED requires stage=glass") != NULL, "table:\n%s", buf);
    SCRY_CHECK(ctx, strstr(buf, "\npromotion_120hz    UNVERIFIED requires stage=glass capture=display@120") != NULL);
    SCRY_CHECK(ctx, strstr(buf, "verdict: 1/3 requested capabilities verified\n") != NULL);
    SCRY_CHECK(ctx, strstr(buf, "semantics          ") == NULL);
    SCRY_CHECK(ctx, scry_fidelity_format_verdict_table(&l, req, NULL, 0) == n);
    char tiny[8];
    SCRY_CHECK(ctx, scry_fidelity_format_verdict_table(&l, req, tiny, sizeof(tiny)) == n && tiny[7] == '\0');

    ScryFidelityLedger bad = l;
    bad.verified_mask |= SCRY_CAP_HID_ROUTING;
    bad.unverified_mask &= ~SCRY_CAP_HID_ROUTING;
    scry_fidelity_format_verdict_table(&bad, SCRY_CAP_GEOMETRY | SCRY_CAP_HID_ROUTING, buf, sizeof(buf));
    SCRY_CHECK(ctx, strstr(buf, "VERIFIED   ") == NULL);
    SCRY_CHECK(ctx, strstr(buf, "verdict: 0/2") != NULL);

    ScryFidelityLedger g = scry_fidelity_default_for_stage(SCRY_STAGE_GLASS_VM, SCRY_CAPTURE_DISPLAY_120, SCRY_TIME_WALL, 2.0, 120);
    scry_fidelity_format_verdict_table(&g, req | (1u << 25), buf, sizeof(buf));
    SCRY_CHECK(ctx, strstr(buf, "verdict: 3/3 requested capabilities verified, unknown bits rejected") != NULL);
}

static ScryStageSnapshot mk_snap(ScryStage stage, uint32_t verified, const ScryFinding *f, size_t nf, double metric) {
    ScryStageSnapshot s;
    memset(&s, 0, sizeof(s));
    s.action_id = 42;
    s.semantic_hash = 0xC0FFEEu;
    s.event_trace_hash = 0x1234ull;
    s.findings = f;
    s.finding_count = nf;
    s.primary_metric = metric;
    s.stage = stage;
    s.verified_mask = verified;
    return s;
}

static void test_fidelity_compare_stages(ScryTestCtx *ctx) {
    ScryFidelityLedger gl = scry_fidelity_default_for_stage(SCRY_STAGE_GLASS_VM, SCRY_CAPTURE_DISPLAY_60, SCRY_TIME_WALL, 2.0, 60);
    ScryFinding la[2] = {
        mk_finding(SCRY_DEFECT_SIBLING_OVERLAP, 42, "row.a"),
        mk_finding(SCRY_DEFECT_LOW_CONTRAST, 42, "lbl.b"),
    };
    ScryFinding ga[2] = {
        mk_finding(SCRY_DEFECT_LOW_CONTRAST, 42, "lbl.b"),
        mk_finding(SCRY_DEFECT_SIBLING_OVERLAP, 42, "row.a"),
    };
    ScryStageSnapshot L = mk_snap(SCRY_STAGE_LAYOUT, LAYOUT_VERIFIED, la, 2, 10.0);
    ScryStageSnapshot G = mk_snap(SCRY_STAGE_GLASS_VM, gl.verified_mask, ga, 2, 10.2);
    ScryStageCompareResult r;
    ScryFinding out;
    SCRY_CHECK(ctx, scry_fidelity_compare_stages(&L, &G, 0.5, &r, &out));
    SCRY_CHECK(ctx, r.status == SCRY_STAGE_COMPARE_AGREE && r.overlap_verified_mask == LAYOUT_VERIFIED);
    SCRY_CHECK(ctx, !r.semantic_mismatch && !r.trace_mismatch && !r.finding_identity_mismatch && !r.metric_mismatch);
    SCRY_CHECK(ctx, out.code == SCRY_DEFECT_NONE);
    SCRY_CHECK_NEAR(ctx, r.metric_delta, 0.2, 1e-9);

    ScryFinding gx[1] = {mk_finding(SCRY_DEFECT_TRANSIENT_FLASH, 42, "popover")};
    ScryStageSnapshot Ld = mk_snap(SCRY_STAGE_LAYOUT, SCRY_CAP_GEOMETRY, la, 1, 1.0);
    ScryStageSnapshot Gd = mk_snap(SCRY_STAGE_GLASS_VM, SCRY_CAP_COMPOSITED_GLASS, gx, 1, 99.0);
    Gd.semantic_hash = 1;
    Gd.event_trace_hash = 2;
    SCRY_CHECK(ctx, scry_fidelity_compare_stages(&Ld, &Gd, 0.5, &r, &out));
    SCRY_CHECK(ctx, r.status == SCRY_STAGE_COMPARE_INCOMPARABLE && r.overlap_verified_mask == 0);
    SCRY_CHECK(ctx, !r.semantic_mismatch && !r.trace_mismatch && !r.finding_identity_mismatch && !r.metric_mismatch);
    SCRY_CHECK(ctx, out.code == SCRY_DEFECT_NONE);

    ScryFinding gc[2] = {
        mk_finding(SCRY_DEFECT_ANCESTOR_CLIP, 42, "row.a"),
        mk_finding(SCRY_DEFECT_LOW_CONTRAST, 42, "lbl.b"),
    };
    G = mk_snap(SCRY_STAGE_GLASS_VM, gl.verified_mask, gc, 2, 10.0);
    L = mk_snap(SCRY_STAGE_LAYOUT, LAYOUT_VERIFIED, la, 2, 10.0);
    SCRY_CHECK(ctx, scry_fidelity_compare_stages(&L, &G, 0.5, &r, &out));
    SCRY_CHECK(ctx, r.status == SCRY_STAGE_COMPARE_DIVERGED && r.finding_identity_mismatch);
    SCRY_CHECK(ctx, r.layout_only_defect_mask == (1u << SCRY_DEFECT_SIBLING_OVERLAP));
    SCRY_CHECK(ctx, r.glass_only_defect_mask == (1u << SCRY_DEFECT_ANCESTOR_CLIP));
    SCRY_CHECK(ctx, !r.metric_mismatch && !r.semantic_mismatch && !r.trace_mismatch);
    SCRY_CHECK(ctx, out.code == SCRY_DEFECT_STAGE_DIVERGENCE && out.severity == SCRY_SEVERITY_FAIL);
    SCRY_CHECK(ctx, out.action_id == 42 && strcmp(out.target_id, "row.a") == 0);
    SCRY_CHECK_MSG(ctx, strstr(out.summary, "SIBLING_OVERLAP@row.a") != NULL, "summary='%s'", out.summary);

    ScryFinding gt[2] = {
        mk_finding(SCRY_DEFECT_SIBLING_OVERLAP, 42, "row.z"),
        mk_finding(SCRY_DEFECT_LOW_CONTRAST, 42, "lbl.b"),
    };
    G = mk_snap(SCRY_STAGE_GLASS_VM, gl.verified_mask, gt, 2, 10.0);
    SCRY_CHECK(ctx, scry_fidelity_compare_stages(&L, &G, 0.5, &r, &out));
    SCRY_CHECK(ctx, r.status == SCRY_STAGE_COMPARE_DIVERGED && r.finding_identity_mismatch);
    SCRY_CHECK(ctx, r.layout_only_defect_mask == 0 && r.glass_only_defect_mask == 0);
    SCRY_CHECK(ctx, out.code == SCRY_DEFECT_STAGE_DIVERGENCE);

    ScryFinding lm[1] = {mk_finding(SCRY_DEFECT_SIBLING_OVERLAP, 42, "row.a")};
    ScryFinding gm[2] = {
        mk_finding(SCRY_DEFECT_SIBLING_OVERLAP, 42, "row.a"),
        mk_finding(SCRY_DEFECT_SIBLING_OVERLAP, 42, "row.a"),
    };
    L = mk_snap(SCRY_STAGE_LAYOUT, LAYOUT_VERIFIED, lm, 1, 10.0);
    G = mk_snap(SCRY_STAGE_GLASS_VM, gl.verified_mask, gm, 2, 10.0);
    SCRY_CHECK(ctx, scry_fidelity_compare_stages(&L, &G, 0.5, &r, &out));
    SCRY_CHECK(ctx, r.status == SCRY_STAGE_COMPARE_DIVERGED && r.finding_identity_mismatch);

    ScryFinding li[1] = {mk_finding(SCRY_DEFECT_SIBLING_OVERLAP, 42, "row.a")};
    ScryFinding gi[1] = {mk_finding(SCRY_DEFECT_SIBLING_OVERLAP, 42, "row.a")};
    snprintf(li[0].ivar_name, sizeof(li[0].ivar_name), "sib.b");
    snprintf(gi[0].ivar_name, sizeof(gi[0].ivar_name), "sib.c");
    L = mk_snap(SCRY_STAGE_LAYOUT, LAYOUT_VERIFIED, li, 1, 10.0);
    G = mk_snap(SCRY_STAGE_GLASS_VM, gl.verified_mask, gi, 1, 10.0);
    SCRY_CHECK(ctx, scry_fidelity_compare_stages(&L, &G, 0.5, &r, &out));
    SCRY_CHECK(ctx, r.status == SCRY_STAGE_COMPARE_DIVERGED && r.finding_identity_mismatch);

    ScryFinding gvs[1] = {mk_finding(SCRY_DEFECT_DROPPED_VSYNC, 42, "win")};
    L = mk_snap(SCRY_STAGE_LAYOUT, LAYOUT_VERIFIED, NULL, 0, 10.0);
    G = mk_snap(SCRY_STAGE_GLASS_VM, gl.verified_mask, gvs, 1, 10.0);
    SCRY_CHECK(ctx, scry_fidelity_compare_stages(&L, &G, 0.5, &r, &out));
    SCRY_CHECK(ctx, r.status == SCRY_STAGE_COMPARE_AGREE && !r.finding_identity_mismatch);

    ScryFinding full_id = mk_finding(SCRY_DEFECT_SIBLING_OVERLAP, 42, "");
    memset(full_id.target_id, 'A', sizeof(full_id.target_id));
    L = mk_snap(SCRY_STAGE_LAYOUT, LAYOUT_VERIFIED, &full_id, 1, 10.0);
    G = mk_snap(SCRY_STAGE_GLASS_VM, gl.verified_mask, NULL, 0, 10.0);
    SCRY_CHECK(ctx, scry_fidelity_compare_stages(&L, &G, 0.5, &r, &out));
    SCRY_CHECK(ctx, r.status == SCRY_STAGE_COMPARE_DIVERGED && out.target_id[sizeof(out.target_id) - 1] == '\0');
    SCRY_CHECK(ctx, strlen(out.target_id) == sizeof(out.target_id) - 1);

    L = mk_snap(SCRY_STAGE_LAYOUT, LAYOUT_VERIFIED, la, 2, 10.0);

    G = mk_snap(SCRY_STAGE_GLASS_VM, gl.verified_mask, ga, 2, 12.0);
    SCRY_CHECK(ctx, scry_fidelity_compare_stages(&L, &G, 0.5, &r, &out));
    SCRY_CHECK(ctx, r.status == SCRY_STAGE_COMPARE_DIVERGED && r.metric_mismatch && !r.finding_identity_mismatch);
    SCRY_CHECK_NEAR(ctx, r.metric_delta, 2.0, 1e-12);
    SCRY_CHECK_NEAR(ctx, out.measured_value, 2.0, 1e-12);
    SCRY_CHECK(ctx, strstr(out.summary, "metric(") != NULL);

    G = mk_snap(SCRY_STAGE_GLASS_VM, gl.verified_mask, ga, 2, NAN);
    SCRY_CHECK(ctx, scry_fidelity_compare_stages(&L, &G, 0.5, &r, &out));
    SCRY_CHECK(ctx, r.status == SCRY_STAGE_COMPARE_DIVERGED && r.metric_mismatch && isnan(r.metric_delta));
    L.primary_metric = NAN;
    SCRY_CHECK(ctx, scry_fidelity_compare_stages(&L, &G, 0.5, &r, &out));
    SCRY_CHECK(ctx, r.status == SCRY_STAGE_COMPARE_AGREE && !r.metric_mismatch);

    uint32_t layout_partial = SCRY_CAP_GEOMETRY | SCRY_CAP_SEMANTICS;
    ScryFinding lp[1] = {mk_finding(SCRY_DEFECT_SIBLING_OVERLAP, 42, "row.a")};
    ScryFinding gp[3] = {
        mk_finding(SCRY_DEFECT_SIBLING_OVERLAP, 42, "row.a"),
        mk_finding(SCRY_DEFECT_LOW_CONTRAST, 42, "glass.chrome"),
        mk_finding(SCRY_DEFECT_DROPPED_VSYNC, 42, "popover"),
    };
    L = mk_snap(SCRY_STAGE_LAYOUT, layout_partial, lp, 1, 5.0);
    G = mk_snap(SCRY_STAGE_GLASS_VM, gl.verified_mask, gp, 3, 5.0);
    G.event_trace_hash = 0xBEEF;
    SCRY_CHECK(ctx, scry_fidelity_compare_stages(&L, &G, 0.0, &r, &out));
    SCRY_CHECK(ctx, r.status == SCRY_STAGE_COMPARE_AGREE && r.overlap_verified_mask == layout_partial);
    SCRY_CHECK(ctx, !r.finding_identity_mismatch && !r.trace_mismatch && r.glass_only_defect_mask == 0);
    SCRY_CHECK(ctx, out.code == SCRY_DEFECT_NONE);

    L = mk_snap(SCRY_STAGE_LAYOUT, LAYOUT_VERIFIED, la, 2, 10.0);
    G = mk_snap(SCRY_STAGE_GLASS_VM, gl.verified_mask, ga, 2, 10.0);
    G.event_trace_hash = 0x9999;
    SCRY_CHECK(ctx, scry_fidelity_compare_stages(&L, &G, 0.5, &r, &out));
    SCRY_CHECK(ctx, r.status == SCRY_STAGE_COMPARE_DIVERGED && r.trace_mismatch && !r.semantic_mismatch);
    G.event_trace_hash = L.event_trace_hash;
    G.semantic_hash = 0xDEADu;
    SCRY_CHECK(ctx, scry_fidelity_compare_stages(&L, &G, 0.5, &r, &out));
    SCRY_CHECK(ctx, r.status == SCRY_STAGE_COMPARE_DIVERGED && r.semantic_mismatch && !r.trace_mismatch);
    L.verified_mask = SCRY_CAP_GEOMETRY;
    SCRY_CHECK(ctx, scry_fidelity_compare_stages(&L, &G, 0.5, &r, &out));
    SCRY_CHECK(ctx, !r.semantic_mismatch && r.status == SCRY_STAGE_COMPARE_AGREE);

    SCRY_CHECK(ctx, !scry_fidelity_compare_stages(NULL, &G, 0.5, &r, &out));
    SCRY_CHECK(ctx, !scry_fidelity_compare_stages(&L, &G, -1.0, &r, &out));
    SCRY_CHECK(ctx, !scry_fidelity_compare_stages(&L, &G, NAN, &r, &out));
    SCRY_CHECK(ctx, !scry_fidelity_compare_stages(&L, &G, 0.5, NULL, &out));
    SCRY_CHECK(ctx, scry_fidelity_compare_stages(&L, &G, 0.5, &r, NULL));
}

void scry_run_causal_tests(ScryTestCtx *ctx) {
    SCRY_RUN_TEST(ctx, test_causal_seq_and_lookup);
    SCRY_RUN_TEST(ctx, test_causal_eviction_vs_buffer_truncation);
    SCRY_RUN_TEST(ctx, test_causal_eviction_many_actions);
    SCRY_RUN_TEST(ctx, test_causal_kind_filters);
    SCRY_RUN_TEST(ctx, test_causal_trace_chain);
    SCRY_RUN_TEST(ctx, test_causal_critical_path);
    SCRY_RUN_TEST(ctx, test_causal_explain_finding);
    SCRY_RUN_TEST(ctx, test_fidelity_names);
    SCRY_RUN_TEST(ctx, test_fidelity_defaults_and_consistency);
    SCRY_RUN_TEST(ctx, test_fidelity_stamp);
    SCRY_RUN_TEST(ctx, test_fidelity_verdict_table);
    SCRY_RUN_TEST(ctx, test_fidelity_compare_stages);
}
