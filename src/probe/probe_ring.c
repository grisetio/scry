#include "probe_internal.h"

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SCRY_RING_DEFAULT_EVENTS 8192u
#define SCRY_RING_DEFAULT_FINDINGS 1024u
#define SCRY_RING_DEFECT_SLOTS 64u

static const char k_scry_replacement[] = "\xEF\xBF\xBD";

static size_t scry_utf8_seq_len(const unsigned char *s, size_t avail)
{
    unsigned char c = s[0];
    if (c < 0x80) {
        return 1;
    }
    size_t need = 0;
    unsigned char lo = 0x80;
    unsigned char hi = 0xBF;
    if (c >= 0xC2 && c <= 0xDF) {
        need = 2;
    } else if (c == 0xE0) {
        need = 3;
        lo = 0xA0;
    } else if ((c >= 0xE1 && c <= 0xEC) || c == 0xEE || c == 0xEF) {
        need = 3;
    } else if (c == 0xED) {
        need = 3;
        hi = 0x9F;
    } else if (c == 0xF0) {
        need = 4;
        lo = 0x90;
    } else if (c >= 0xF1 && c <= 0xF3) {
        need = 4;
    } else if (c == 0xF4) {
        need = 4;
        hi = 0x8F;
    } else {
        return 0;
    }
    if (avail < need) {
        return 0;
    }
    if (s[1] < lo || s[1] > hi) {
        return 0;
    }
    for (size_t i = 2; i < need; i++) {
        if (s[i] < 0x80 || s[i] > 0xBF) {
            return 0;
        }
    }
    return need;
}

static size_t scry_utf8_copy_n(char *dst, size_t dst_cap, const char *src, size_t src_len)
{
    if (dst == NULL || dst_cap == 0) {
        return 0;
    }
    size_t out = 0;
    size_t i = 0;
    const unsigned char *s = (const unsigned char *)src;
    while (src != NULL && i < src_len && s[i] != 0) {
        size_t n = scry_utf8_seq_len(s + i, src_len - i);
        const char *piece = n > 0 ? src + i : k_scry_replacement;
        size_t piece_len = n > 0 ? n : sizeof(k_scry_replacement) - 1;
        if (out + piece_len > dst_cap - 1) {
            break;
        }
        memcpy(dst + out, piece, piece_len);
        out += piece_len;
        i += n > 0 ? n : 1;
    }
    dst[out] = '\0';
    return out;
}

void scry_utf8_copy(char *dst, size_t dst_cap, const char *src)
{
    scry_utf8_copy_n(dst, dst_cap, src, src != NULL ? strlen(src) : 0);
}

static json_t *scry_json_text_n(const char *s, size_t max_len)
{
    size_t len = s != NULL ? strnlen(s, max_len) : 0;
    size_t cap = len * 3 + 1;
    char *buf = malloc(cap);
    if (buf == NULL) {
        return NULL;
    }
    scry_utf8_copy_n(buf, cap, s, len);
    json_t *str = json_string(buf);
    free(buf);
    return str;
}

static json_t *scry_json_u64(uint64_t v)
{
    return json_integer(v > (uint64_t)INT64_MAX ? (json_int_t)INT64_MAX : (json_int_t)v);
}

static json_t *scry_json_double(double v)
{
    return isfinite(v) ? json_real(v) : json_null();
}

static bool scry_set(json_t *obj, const char *key, json_t *value)
{
    return json_object_set_new(obj, key, value) == 0;
}

#define SCRY_TEXT_FIELD(s) scry_json_text_n((s), sizeof(s))

static const char *const k_scry_defect_names[] = {
    "NONE",
    "NO_EFFECT",
    "OCCLUDED_TARGET",
    "STALE_TARGET",
    "TARGET_MOVED_RACE",
    "IDENTITY_CHANGE",
    "STATE_REVERSAL",
    "TRANSIENT_FLASH",
    "LAYOUT_THRASH",
    "SIBLING_OVERLAP",
    "ANCESTOR_CLIP",
    "TEXT_TRUNCATION",
    "CLIPPED_GLYPH",
    "SUBPIXEL_BLUR",
    "ALIGNMENT_DRIFT",
    "SPACING_RHYTHM",
    "LOW_CONTRAST",
    "COLOR_ONLY_SIGNAL",
    "UNLABELED_INK",
    "VIEW_CHURN",
    "TOOLTIP_DROP",
    "FOCUS_LOSS",
    "MAIN_THREAD_STALL",
    "ANIMATION_JANK",
    "DROPPED_VSYNC",
    "MODAL_DEADLOCK",
    "AMBIGUOUS_LAYOUT",
    "RESOURCE_LEAK",
    "ENERGY_WAKEUP",
    "MAIN_THREAD_VIOLATION",
    "DENIED_EFFECT",
    "STAGE_DIVERGENCE"
};

static const char *const k_scry_cap_names[] = {
    "geometry",
    "semantics",
    "ca_commits",
    "schedule",
    "layer_pixels",
    "composited_glass",
    "live_backdrop",
    "hid_routing",
    "real_popover",
    "statusbar",
    "modals",
    "promotion_120hz"
};

static const char *scry_defect_name(ScryDefectCode code)
{
    size_t n = sizeof(k_scry_defect_names) / sizeof(k_scry_defect_names[0]);
    return ((unsigned)code < n) ? k_scry_defect_names[(unsigned)code] : "UNKNOWN";
}

static const char *scry_severity_name(ScrySeverity s)
{
    switch (s) {
    case SCRY_SEVERITY_INFO:
        return "info";
    case SCRY_SEVERITY_WARN:
        return "warn";
    case SCRY_SEVERITY_FAIL:
        return "fail";
    default:
        return "unknown";
    }
}

static const char *scry_stage_name(ScryStage s)
{
    switch (s) {
    case SCRY_STAGE_LAYOUT:
        return "layout";
    case SCRY_STAGE_GLASS_VM:
    case SCRY_STAGE_GLASS_HOST:
        return "glass";
    default:
        return "unknown";
    }
}

static const char *scry_host_name(ScryStage s)
{
    switch (s) {
    case SCRY_STAGE_GLASS_VM:
        return "vm";
    case SCRY_STAGE_LAYOUT:
    case SCRY_STAGE_GLASS_HOST:
        return "local";
    default:
        return "unknown";
    }
}

static const char *scry_input_name(ScryInputPath p)
{
    switch (p) {
    case SCRY_INPUT_IN_PROCESS:
        return "in-process";
    case SCRY_INPUT_HID:
        return "hid";
    default:
        return "unknown";
    }
}

static const char *scry_capture_name(ScryCapturePath p)
{
    switch (p) {
    case SCRY_CAPTURE_LAYER:
        return "layer";
    case SCRY_CAPTURE_SCSTREAM_SELF:
        return "scstream";
    case SCRY_CAPTURE_DISPLAY_60:
        return "display@60";
    case SCRY_CAPTURE_DISPLAY_120:
        return "display@120";
    default:
        return "unknown";
    }
}

static const char *scry_time_name(ScryTimeSource t)
{
    switch (t) {
    case SCRY_TIME_VIRTUAL:
        return "virtual";
    case SCRY_TIME_WALL:
        return "wall";
    default:
        return "unknown";
    }
}

json_t *scry_json_from_event(const ScryEvent *ev)
{
    if (ev == NULL) {
        return NULL;
    }
    json_t *obj = json_object();
    if (obj == NULL) {
        return NULL;
    }
    bool ok = scry_set(obj, "v", json_integer(SCRY_IPC_VERSION))
        && scry_set(obj, "type", json_string("event"))
        && scry_set(obj, "seq", scry_json_u64(ev->seq))
        && scry_set(obj, "action_id", scry_json_u64(ev->action_id))
        && scry_set(obj, "parent_seq", scry_json_u64(ev->parent_seq))
        && scry_set(obj, "monotonic_ns", scry_json_u64(ev->monotonic_ns))
        && scry_set(obj, "virtual_ns", scry_json_u64(ev->virtual_ns))
        && scry_set(obj, "generation", json_integer((json_int_t)ev->generation))
        && scry_set(obj, "kind", SCRY_TEXT_FIELD(ev->kind))
        && scry_set(obj, "target_id", SCRY_TEXT_FIELD(ev->target_id))
        && scry_set(obj, "detail", SCRY_TEXT_FIELD(ev->detail))
        && scry_set(obj, "source_loc", SCRY_TEXT_FIELD(ev->source_loc));
    if (!ok) {
        json_decref(obj);
        return NULL;
    }
    return obj;
}

json_t *scry_json_from_finding(const ScryFinding *f)
{
    if (f == NULL) {
        return NULL;
    }
    json_t *obj = json_object();
    json_t *region = json_object();
    if (obj == NULL || region == NULL) {
        json_decref(obj);
        json_decref(region);
        return NULL;
    }
    bool ok = scry_set(region, "x", scry_json_double(f->region_pt.x))
        && scry_set(region, "y", scry_json_double(f->region_pt.y))
        && scry_set(region, "w", scry_json_double(f->region_pt.w))
        && scry_set(region, "h", scry_json_double(f->region_pt.h));
    if (!ok) {
        json_decref(obj);
        json_decref(region);
        return NULL;
    }
    ok = scry_set(obj, "v", json_integer(SCRY_IPC_VERSION))
        && scry_set(obj, "type", json_string("finding"))
        && scry_set(obj, "code", json_integer((json_int_t)f->code))
        && scry_set(obj, "code_name", json_string(scry_defect_name(f->code)))
        && scry_set(obj, "severity", json_integer((json_int_t)f->severity))
        && scry_set(obj, "severity_name", json_string(scry_severity_name(f->severity)))
        && scry_set(obj, "action_id", scry_json_u64(f->action_id))
        && scry_set(obj, "start_seq", scry_json_u64(f->start_seq))
        && scry_set(obj, "end_seq", scry_json_u64(f->end_seq))
        && scry_set(obj, "region_pt", region)
        && scry_set(obj, "measured_value", scry_json_double(f->measured_value))
        && scry_set(obj, "threshold_value", scry_json_double(f->threshold_value))
        && scry_set(obj, "target_id", SCRY_TEXT_FIELD(f->target_id))
        && scry_set(obj, "ivar_name", SCRY_TEXT_FIELD(f->ivar_name))
        && scry_set(obj, "source_loc", SCRY_TEXT_FIELD(f->source_loc))
        && scry_set(obj, "summary", SCRY_TEXT_FIELD(f->summary))
        && scry_set(obj, "evidence_path", SCRY_TEXT_FIELD(f->evidence_path));
    if (!ok) {
        json_decref(obj);
        return NULL;
    }
    return obj;
}

static json_t *scry_cap_names(uint32_t mask)
{
    json_t *arr = json_array();
    if (arr == NULL) {
        return NULL;
    }
    size_t known = sizeof(k_scry_cap_names) / sizeof(k_scry_cap_names[0]);
    for (unsigned bit = 0; bit < 32; bit++) {
        if ((mask & (1u << bit)) == 0) {
            continue;
        }
        json_t *name;
        if (bit < known) {
            name = json_string(k_scry_cap_names[bit]);
        } else {
            char buf[32];
            snprintf(buf, sizeof(buf), "unknown_bit_%u", bit);
            name = json_string(buf);
        }
        if (json_array_append_new(arr, name) != 0) {
            json_decref(arr);
            return NULL;
        }
    }
    return arr;
}

json_t *scry_json_from_fidelity(const ScryFidelityLedger *ledger)
{
    if (ledger == NULL) {
        return NULL;
    }
    json_t *obj = json_object();
    if (obj == NULL) {
        return NULL;
    }
    bool ok = scry_set(obj, "stage", json_integer((json_int_t)ledger->stage))
        && scry_set(obj, "stage_name", json_string(scry_stage_name(ledger->stage)))
        && scry_set(obj, "host", json_string(scry_host_name(ledger->stage)))
        && scry_set(obj, "input_path", json_integer((json_int_t)ledger->input_path))
        && scry_set(obj, "input_name", json_string(scry_input_name(ledger->input_path)))
        && scry_set(obj, "capture_path", json_integer((json_int_t)ledger->capture_path))
        && scry_set(obj, "capture_name", json_string(scry_capture_name(ledger->capture_path)))
        && scry_set(obj, "time_source", json_integer((json_int_t)ledger->time_source))
        && scry_set(obj, "time_name", json_string(scry_time_name(ledger->time_source)))
        && scry_set(obj, "verified_mask", json_integer((json_int_t)ledger->verified_mask))
        && scry_set(obj, "unverified_mask", json_integer((json_int_t)ledger->unverified_mask))
        && scry_set(obj, "verified", scry_cap_names(ledger->verified_mask))
        && scry_set(obj, "unverified", scry_cap_names(ledger->unverified_mask))
        && scry_set(obj, "backing_scale", scry_json_double(ledger->backing_scale))
        && scry_set(obj, "nominal_hz", json_integer((json_int_t)ledger->nominal_hz));
    if (!ok) {
        json_decref(obj);
        return NULL;
    }
    return obj;
}

typedef struct {
    ScryEvent *events;
    size_t event_cap;
    size_t event_head;
    size_t event_count;
    ScryFinding *findings;
    size_t finding_cap;
    size_t finding_head;
    size_t finding_count;
    size_t want_event_cap;
    size_t want_finding_cap;
    uint64_t next_seq;
    uint32_t generation;
    uint64_t next_action_id;
    uint64_t dropped_events;
    uint64_t dropped_findings;
    uint64_t total_events;
    uint64_t total_findings;
    uint64_t defect_counts[SCRY_RING_DEFECT_SLOTS];
    ScryRingEmitFn emit_fn;
    void *emit_ctx;
    uint64_t emit_ticket_next;
} ScryRingState;

static pthread_mutex_t g_ring_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_emit_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_emit_cond = PTHREAD_COND_INITIALIZER;
static uint64_t g_emit_serving = 0;
static _Thread_local bool t_ring_in_emit = false;
static ScryRingState g_ring = {
    .next_seq = 1,
    .generation = 1,
    .next_action_id = 1,
    .want_event_cap = SCRY_RING_DEFAULT_EVENTS,
    .want_finding_cap = SCRY_RING_DEFAULT_FINDINGS
};

static void scry_ring_reset_counters_locked(void)
{
    g_ring.event_head = 0;
    g_ring.event_count = 0;
    g_ring.finding_head = 0;
    g_ring.finding_count = 0;
    g_ring.next_seq = 1;
    g_ring.generation = 1;
    g_ring.next_action_id = 1;
    g_ring.dropped_events = 0;
    g_ring.dropped_findings = 0;
    g_ring.total_events = 0;
    g_ring.total_findings = 0;
    memset(g_ring.defect_counts, 0, sizeof(g_ring.defect_counts));
}

static bool scry_ring_ensure_locked(void)
{
    if (g_ring.events == NULL) {
        g_ring.events = calloc(g_ring.want_event_cap, sizeof(ScryEvent));
        g_ring.event_cap = g_ring.events != NULL ? g_ring.want_event_cap : 0;
        g_ring.event_head = 0;
        g_ring.event_count = 0;
    }
    if (g_ring.findings == NULL) {
        g_ring.findings = calloc(g_ring.want_finding_cap, sizeof(ScryFinding));
        g_ring.finding_cap = g_ring.findings != NULL ? g_ring.want_finding_cap : 0;
        g_ring.finding_head = 0;
        g_ring.finding_count = 0;
    }
    return g_ring.events != NULL && g_ring.findings != NULL;
}

void scry_ring_init(size_t event_cap, size_t finding_cap)
{
    size_t ecap = event_cap != 0 ? event_cap : SCRY_RING_DEFAULT_EVENTS;
    size_t fcap = finding_cap != 0 ? finding_cap : SCRY_RING_DEFAULT_FINDINGS;
    ScryEvent *events = calloc(ecap, sizeof(ScryEvent));
    ScryFinding *findings = calloc(fcap, sizeof(ScryFinding));
    pthread_mutex_lock(&g_ring_lock);
    ScryEvent *old_events = g_ring.events;
    ScryFinding *old_findings = g_ring.findings;
    g_ring.events = events;
    g_ring.event_cap = events != NULL ? ecap : 0;
    g_ring.findings = findings;
    g_ring.finding_cap = findings != NULL ? fcap : 0;
    g_ring.want_event_cap = ecap;
    g_ring.want_finding_cap = fcap;
    scry_ring_reset_counters_locked();
    pthread_mutex_unlock(&g_ring_lock);
    free(old_events);
    free(old_findings);
}

void scry_ring_destroy(void)
{
    pthread_mutex_lock(&g_ring_lock);
    ScryEvent *old_events = g_ring.events;
    ScryFinding *old_findings = g_ring.findings;
    g_ring.events = NULL;
    g_ring.event_cap = 0;
    g_ring.findings = NULL;
    g_ring.finding_cap = 0;
    g_ring.want_event_cap = SCRY_RING_DEFAULT_EVENTS;
    g_ring.want_finding_cap = SCRY_RING_DEFAULT_FINDINGS;
    g_ring.emit_fn = NULL;
    g_ring.emit_ctx = NULL;
    scry_ring_reset_counters_locked();
    pthread_mutex_unlock(&g_ring_lock);
    free(old_events);
    free(old_findings);
}

void scry_ring_set_emitter(ScryRingEmitFn fn, void *ctx)
{
    pthread_mutex_lock(&g_ring_lock);
    g_ring.emit_fn = fn;
    g_ring.emit_ctx = fn != NULL ? ctx : NULL;
    pthread_mutex_unlock(&g_ring_lock);
}

uint32_t scry_ring_generation(void)
{
    pthread_mutex_lock(&g_ring_lock);
    uint32_t gen = g_ring.generation;
    pthread_mutex_unlock(&g_ring_lock);
    return gen;
}

uint32_t scry_ring_bump_generation(void)
{
    pthread_mutex_lock(&g_ring_lock);
    g_ring.generation = g_ring.generation == UINT32_MAX ? 1 : g_ring.generation + 1;
    uint32_t gen = g_ring.generation;
    pthread_mutex_unlock(&g_ring_lock);
    return gen;
}

uint64_t scry_ring_current_seq(void)
{
    pthread_mutex_lock(&g_ring_lock);
    uint64_t seq = g_ring.next_seq - 1;
    pthread_mutex_unlock(&g_ring_lock);
    return seq;
}

uint64_t scry_ring_next_action_id(void)
{
    pthread_mutex_lock(&g_ring_lock);
    uint64_t id = g_ring.next_action_id++;
    if (g_ring.next_action_id == 0) {
        g_ring.next_action_id = 1;
    }
    pthread_mutex_unlock(&g_ring_lock);
    return id;
}

typedef struct {
    ScryRingEmitFn fn;
    void *ctx;
    bool ordered;
    uint64_t ticket;
} ScryEmitPlan;

static ScryEmitPlan scry_ring_plan_emit_locked(void)
{
    ScryEmitPlan plan = {g_ring.emit_fn, g_ring.emit_ctx, false, 0};
    if (plan.fn != NULL && !t_ring_in_emit) {
        plan.ordered = true;
        plan.ticket = g_ring.emit_ticket_next++;
    }
    return plan;
}

static void scry_ring_emit(const ScryEmitPlan *plan, json_t *obj)
{
    if (plan->fn == NULL) {
        json_decref(obj);
        return;
    }
    if (plan->ordered) {
        pthread_mutex_lock(&g_emit_lock);
        while (g_emit_serving != plan->ticket) {
            pthread_cond_wait(&g_emit_cond, &g_emit_lock);
        }
        pthread_mutex_unlock(&g_emit_lock);
    }
    size_t len = 0;
    char *line = obj != NULL ? scry_ipc_encode_line(obj, &len) : NULL;
    json_decref(obj);
    if (line != NULL) {
        bool was_in_emit = t_ring_in_emit;
        t_ring_in_emit = true;
        plan->fn(line, len, plan->ctx);
        t_ring_in_emit = was_in_emit;
        free(line);
    }
    if (plan->ordered) {
        pthread_mutex_lock(&g_emit_lock);
        g_emit_serving++;
        pthread_cond_broadcast(&g_emit_cond);
        pthread_mutex_unlock(&g_emit_lock);
    }
}

uint64_t scry_ring_push_event(
    uint64_t action_id,
    uint64_t parent_seq,
    const char *kind,
    const char *target_id,
    const char *detail,
    const char *source_loc
)
{
    ScryEvent ev;
    memset(&ev, 0, sizeof(ev));
    scry_utf8_copy(ev.kind, sizeof(ev.kind), kind);
    scry_utf8_copy(ev.target_id, sizeof(ev.target_id), target_id);
    scry_utf8_copy(ev.detail, sizeof(ev.detail), detail);
    scry_utf8_copy(ev.source_loc, sizeof(ev.source_loc), source_loc);
    ev.action_id = action_id;
    ev.parent_seq = parent_seq;
    pthread_mutex_lock(&g_ring_lock);
    if (!scry_ring_ensure_locked()) {
        pthread_mutex_unlock(&g_ring_lock);
        return 0;
    }
    ev.seq = g_ring.next_seq++;
    ev.generation = g_ring.generation;
    ev.monotonic_ns = scry_clock_monotonic_ns();
    ev.virtual_ns = scry_clock_virtual_ns();
    size_t slot;
    if (g_ring.event_count == g_ring.event_cap) {
        slot = g_ring.event_head;
        g_ring.event_head = (g_ring.event_head + 1) % g_ring.event_cap;
        g_ring.dropped_events++;
    } else {
        slot = (g_ring.event_head + g_ring.event_count) % g_ring.event_cap;
        g_ring.event_count++;
    }
    g_ring.events[slot] = ev;
    g_ring.total_events++;
    ScryEmitPlan plan = scry_ring_plan_emit_locked();
    pthread_mutex_unlock(&g_ring_lock);
    if (plan.fn != NULL) {
        scry_ring_emit(&plan, scry_json_from_event(&ev));
    }
    return ev.seq;
}

int scry_ring_push_finding(const ScryFinding *finding)
{
    if (finding == NULL) {
        return -EINVAL;
    }
    ScryFinding f = *finding;
    f.target_id[sizeof(f.target_id) - 1] = '\0';
    f.ivar_name[sizeof(f.ivar_name) - 1] = '\0';
    f.source_loc[sizeof(f.source_loc) - 1] = '\0';
    f.summary[sizeof(f.summary) - 1] = '\0';
    f.evidence_path[sizeof(f.evidence_path) - 1] = '\0';
    pthread_mutex_lock(&g_ring_lock);
    if (!scry_ring_ensure_locked()) {
        pthread_mutex_unlock(&g_ring_lock);
        return -ENOMEM;
    }
    size_t slot;
    if (g_ring.finding_count == g_ring.finding_cap) {
        slot = g_ring.finding_head;
        g_ring.finding_head = (g_ring.finding_head + 1) % g_ring.finding_cap;
        g_ring.dropped_findings++;
    } else {
        slot = (g_ring.finding_head + g_ring.finding_count) % g_ring.finding_cap;
        g_ring.finding_count++;
    }
    g_ring.findings[slot] = f;
    g_ring.total_findings++;
    if ((unsigned)f.code < SCRY_RING_DEFECT_SLOTS) {
        g_ring.defect_counts[(unsigned)f.code]++;
    }
    ScryEmitPlan plan = scry_ring_plan_emit_locked();
    pthread_mutex_unlock(&g_ring_lock);
    if (plan.fn != NULL) {
        scry_ring_emit(&plan, scry_json_from_finding(&f));
    }
    return 0;
}

uint64_t scry_ring_dropped_events(void)
{
    pthread_mutex_lock(&g_ring_lock);
    uint64_t v = g_ring.dropped_events;
    pthread_mutex_unlock(&g_ring_lock);
    return v;
}

uint64_t scry_ring_dropped_findings(void)
{
    pthread_mutex_lock(&g_ring_lock);
    uint64_t v = g_ring.dropped_findings;
    pthread_mutex_unlock(&g_ring_lock);
    return v;
}

uint64_t scry_ring_total_events(void)
{
    pthread_mutex_lock(&g_ring_lock);
    uint64_t v = g_ring.total_events;
    pthread_mutex_unlock(&g_ring_lock);
    return v;
}

uint64_t scry_ring_total_findings(void)
{
    pthread_mutex_lock(&g_ring_lock);
    uint64_t v = g_ring.total_findings;
    pthread_mutex_unlock(&g_ring_lock);
    return v;
}

uint64_t scry_ring_defect_count(ScryDefectCode code)
{
    if ((unsigned)code >= SCRY_RING_DEFECT_SLOTS) {
        return 0;
    }
    pthread_mutex_lock(&g_ring_lock);
    uint64_t v = g_ring.defect_counts[(unsigned)code];
    pthread_mutex_unlock(&g_ring_lock);
    return v;
}

static bool scry_range_match(uint64_t lo, uint64_t hi, uint64_t start_seq, uint64_t end_seq)
{
    uint64_t end = end_seq == 0 ? UINT64_MAX : end_seq;
    return hi >= start_seq && lo <= end;
}

json_t *scry_ring_findings_json_range(uint64_t start_seq, uint64_t end_seq, uint64_t action_id)
{
    json_t *arr = json_array();
    if (arr == NULL) {
        return NULL;
    }
    pthread_mutex_lock(&g_ring_lock);
    for (size_t i = 0; i < g_ring.finding_count; i++) {
        const ScryFinding *f = &g_ring.findings[(g_ring.finding_head + i) % g_ring.finding_cap];
        if (action_id != 0 && f->action_id != action_id) {
            continue;
        }
        uint64_t lo = f->start_seq <= f->end_seq ? f->start_seq : f->end_seq;
        uint64_t hi = f->start_seq <= f->end_seq ? f->end_seq : f->start_seq;
        if (!scry_range_match(lo, hi, start_seq, end_seq)) {
            continue;
        }
        if (json_array_append_new(arr, scry_json_from_finding(f)) != 0) {
            pthread_mutex_unlock(&g_ring_lock);
            json_decref(arr);
            return NULL;
        }
    }
    pthread_mutex_unlock(&g_ring_lock);
    return arr;
}

json_t *scry_ring_events_json_range(uint64_t start_seq, uint64_t end_seq, uint64_t action_id)
{
    json_t *arr = json_array();
    if (arr == NULL) {
        return NULL;
    }
    pthread_mutex_lock(&g_ring_lock);
    for (size_t i = 0; i < g_ring.event_count; i++) {
        const ScryEvent *ev = &g_ring.events[(g_ring.event_head + i) % g_ring.event_cap];
        if (action_id != 0 && ev->action_id != action_id) {
            continue;
        }
        if (!scry_range_match(ev->seq, ev->seq, start_seq, end_seq)) {
            continue;
        }
        if (json_array_append_new(arr, scry_json_from_event(ev)) != 0) {
            pthread_mutex_unlock(&g_ring_lock);
            json_decref(arr);
            return NULL;
        }
    }
    pthread_mutex_unlock(&g_ring_lock);
    return arr;
}

char *scry_ipc_encode_line(json_t *obj, size_t *len_out)
{
    if (len_out != NULL) {
        *len_out = 0;
    }
    if (obj == NULL) {
        return NULL;
    }
    char *body = json_dumps(obj, JSON_COMPACT);
    if (body == NULL) {
        return NULL;
    }
    size_t len = strlen(body);
    char *line = malloc(len + 2);
    if (line == NULL) {
        free(body);
        return NULL;
    }
    memcpy(line, body, len);
    line[len] = '\n';
    line[len + 1] = '\0';
    free(body);
    if (len_out != NULL) {
        *len_out = len + 1;
    }
    return line;
}

char *scry_ipc_encode_response_ok(int64_t id, json_t *result_borrowed, size_t *len_out)
{
    if (len_out != NULL) {
        *len_out = 0;
    }
    json_t *obj = json_object();
    if (obj == NULL) {
        return NULL;
    }
    json_t *result = result_borrowed != NULL ? json_incref(result_borrowed) : json_object();
    bool ok = scry_set(obj, "v", json_integer(SCRY_IPC_VERSION))
        && scry_set(obj, "id", json_integer((json_int_t)id))
        && scry_set(obj, "ok", json_true())
        && scry_set(obj, "result", result);
    char *line = ok ? scry_ipc_encode_line(obj, len_out) : NULL;
    json_decref(obj);
    return line;
}

char *scry_ipc_encode_response_err(int64_t id, const char *error_msg, size_t *len_out)
{
    if (len_out != NULL) {
        *len_out = 0;
    }
    json_t *obj = json_object();
    if (obj == NULL) {
        return NULL;
    }
    const char *msg = error_msg != NULL && error_msg[0] != '\0' ? error_msg : "error";
    bool ok = scry_set(obj, "v", json_integer(SCRY_IPC_VERSION))
        && scry_set(obj, "id", json_integer((json_int_t)id))
        && scry_set(obj, "ok", json_false())
        && scry_set(obj, "error", scry_json_text_n(msg, strlen(msg)));
    char *line = ok ? scry_ipc_encode_line(obj, len_out) : NULL;
    json_decref(obj);
    return line;
}

static int scry_parse_fail(int rc, char *err_out, size_t err_cap, const char *msg)
{
    if (err_out != NULL && err_cap > 0) {
        scry_utf8_copy(err_out, err_cap, msg);
    }
    return rc;
}

int scry_ipc_parse_request(
    const char *line,
    size_t len,
    int64_t *id_out,
    char *op_out,
    size_t op_cap,
    json_t **params_out,
    char *err_out,
    size_t err_cap
)
{
    if (id_out != NULL) {
        *id_out = 0;
    }
    if (op_out != NULL && op_cap > 0) {
        op_out[0] = '\0';
    }
    if (params_out != NULL) {
        *params_out = NULL;
    }
    if (err_out != NULL && err_cap > 0) {
        err_out[0] = '\0';
    }
    if (line == NULL) {
        return scry_parse_fail(-EINVAL, err_out, err_cap, "request frame is null");
    }
    if (len > SCRY_PROBE_MAX_FRAME_BYTES) {
        char msg[96];
        snprintf(msg, sizeof(msg), "request frame exceeds %u bytes", (unsigned)SCRY_PROBE_MAX_FRAME_BYTES);
        return scry_parse_fail(-E2BIG, err_out, err_cap, msg);
    }
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
        len--;
    }
    json_error_t jerr;
    json_t *root = json_loadb(line, len, JSON_REJECT_DUPLICATES, &jerr);
    if (root == NULL) {
        char msg[SCRY_MAX_TEXT];
        snprintf(msg, sizeof(msg), "invalid json: %s", jerr.text);
        return scry_parse_fail(-EINVAL, err_out, err_cap, msg);
    }
    if (!json_is_object(root)) {
        json_decref(root);
        return scry_parse_fail(-EINVAL, err_out, err_cap, "request must be a json object");
    }
    json_t *id = json_object_get(root, "id");
    if (!json_is_integer(id)) {
        json_decref(root);
        return scry_parse_fail(-EINVAL, err_out, err_cap, "request id must be an integer");
    }
    int64_t id_value = (int64_t)json_integer_value(id);
    if (id_out != NULL) {
        *id_out = id_value;
    }
    json_t *v = json_object_get(root, "v");
    if (!json_is_integer(v) || json_integer_value(v) != SCRY_IPC_VERSION) {
        json_decref(root);
        return scry_parse_fail(-EINVAL, err_out, err_cap, "unsupported or missing protocol version (expected v=1)");
    }
    json_t *op = json_object_get(root, "op");
    if (!json_is_string(op) || json_string_length(op) == 0) {
        json_decref(root);
        return scry_parse_fail(-EINVAL, err_out, err_cap, "request op must be a non-empty string");
    }
    if (op_out == NULL || json_string_length(op) >= op_cap || strlen(json_string_value(op)) != json_string_length(op)) {
        json_decref(root);
        return scry_parse_fail(-ENAMETOOLONG, err_out, err_cap, "request op is too long or contains NUL");
    }
    json_t *params = json_object_get(root, "params");
    if (params != NULL && !json_is_null(params) && !json_is_object(params)) {
        json_decref(root);
        return scry_parse_fail(-EINVAL, err_out, err_cap, "request params must be an object");
    }
    memcpy(op_out, json_string_value(op), json_string_length(op) + 1);
    json_t *owned = json_is_object(params) ? json_incref(params) : json_object();
    json_decref(root);
    if (owned == NULL) {
        return scry_parse_fail(-ENOMEM, err_out, err_cap, "out of memory");
    }
    if (params_out != NULL) {
        *params_out = owned;
    } else {
        json_decref(owned);
    }
    return 0;
}
