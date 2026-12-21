#include "daemon.h"

ScryRect parse_rect(json_t *v) {
    return (ScryRect){number(v, "x", 0), number(v, "y", 0),
                      number(v, "w", number(v, "width", 0)), number(v, "h", number(v, "height", 0))};
}

json_t *rect_json(ScryRect r) {
    return json_pack("{s:f,s:f,s:f,s:f}", "x", r.x, "y", r.y, "w", r.w, "h", r.h);
}

static void append_event(Session *s, ScryEvent *event, uint64_t duration) {
    History *h = s->history;
    pthread_mutex_lock(&h->lock);
    size_t i = h->event_count % EVENT_CAP;
    event->seq = ++h->event_count;
    h->events[i] = *event;
    h->durations[i] = duration;
    pthread_mutex_unlock(&h->lock);
}

void world_event(void *ctx, const char *kind, const char *target, const char *detail, uint64_t ns) {
    Session *s = ctx;
    ScryEvent event = {.monotonic_ns = scry_monotonic_ns(), .virtual_ns = ns,
                       .action_id = s->active, .generation = s->generation};
    COPY(event.kind, kind ? kind : "world.rpc");
    COPY(event.target_id, target ? target : "");
    COPY(event.detail, detail ? detail : "");
    append_event(s, &event, 0);
}

void add_finding(Session *s, const ScryFinding *finding, const char *name) {
    History *h = s->history;
    size_t i = h->finding_count++ % FINDING_CAP;
    h->findings[i] = *finding;
    trim_utf8(h->findings[i].summary);
    COPY(h->names[i], name ? name : scry_defect_name(finding->code));
}

void defect(Action *a, ScryDefectCode code, ScrySeverity level,
            const ScryElementSnapshot *elem, const char *summary) {
    ScryFinding f = {.code = code, .severity = level, .action_id = a->id};
    if (elem) {
        f.region_pt = elem->frame_pt;
        COPY(f.target_id, elem->ref);
        COPY(f.source_loc, elem->source_loc);
        COPY(f.ivar_name, elem->owning_ivar);
    }
    COPY(f.summary, summary);
    add_finding(a->s, &f, NULL);
}

void defect_named(Action *a, ScryDefectCode code, ScrySeverity level,
                  const ScryElementSnapshot *elem, const char *summary) {
    ScryFinding f = {.code = code, .severity = level, .action_id = a->id};
    if (elem) {
        f.region_pt = elem->frame_pt;
        COPY(f.target_id, elem->identifier[0] ? elem->identifier : elem->ref);
        COPY(f.source_loc, elem->source_loc);
        COPY(f.ivar_name, elem->owning_ivar);
    }
    COPY(f.summary, summary);
    add_finding(a->s, &f, NULL);
}

void ingest(Session *s, json_t *frame) {
    uint64_t id = (uint64_t)integer(frame, "action_id", (json_int_t)s->active);
    const char *type = str(frame, "type", "");
    if (eq(type, "event")) {
        json_t *v = GET(frame, "event");
        ScryEvent e = {.action_id = id, .generation = (uint32_t)integer(frame, "generation", s->generation),
                       .monotonic_ns = (uint64_t)integer(v, "monotonic_ns", (json_int_t)scry_monotonic_ns()),
                       .virtual_ns = (uint64_t)integer(v, "virtual_ns", 0),
                       .parent_seq = (uint64_t)integer(v, "parent_seq", 0)};
        COPY(e.kind, str(v, "kind", "probe"));
        if (eq(e.kind, "ca.commit")) observe(s, SCRY_CAP_CA_COMMITS);
        if (!strncmp(e.kind, "modal.", 6)) observe(s, SCRY_CAP_MODALS);
        if (!strncmp(e.kind, "clock.", 6) || !strncmp(e.kind, "timer.", 6)) observe(s, SCRY_CAP_SCHEDULE);
        COPY(e.target_id, str(v, "target_id", ""));
        COPY(e.detail, str(v, "detail", ""));
        COPY(e.source_loc, str(v, "source_loc", ""));
        append_event(s, &e, (uint64_t)integer(v, "duration_us", 0));
    } else if (eq(type, "finding")) {
        json_t *v = GET(frame, "finding");
        const char *name = str(v, "code", NULL);
        const char *severity = str(v, "severity", "fail");
        ScryFinding f = {.action_id = id,
                         .code = name ? scry_defect_from_name(name) : (ScryDefectCode)integer(v, "code", 0),
                         .severity = eq(severity, "info") ? SCRY_SEVERITY_INFO :
                                     eq(severity, "warn") ? SCRY_SEVERITY_WARN : SCRY_SEVERITY_FAIL,
                         .start_seq = (uint64_t)integer(v, "start_seq", 0),
                         .end_seq = (uint64_t)integer(v, "end_seq", 0),
                         .region_pt = parse_rect(GET(v, "region_pt")),
                         .threshold_value = number(v, "threshold_value", 0),
                         .measured_value = number(v, "measured_value", 0)};
        COPY(f.summary, str(v, "summary", name ? name : scry_defect_name(f.code)));
        COPY(f.target_id, str(v, "target_id", ""));
        COPY(f.source_loc, str(v, "source_loc", ""));
        COPY(f.ivar_name, str(v, "ivar_name", ""));
        COPY(f.evidence_path, str(v, "evidence_path", ""));
        add_finding(s, &f, name);
    } else if (eq(type, "observation") && s->world && str(frame, "key", NULL) && GET(frame, "value")) {
        scry_world_record_observation(s->world, str(frame, "key", ""), GET(frame, "value"));
    }
}

static json_t *finding_json(History *h, uint64_t index) {
    size_t i = index % FINDING_CAP;
    ScryFinding *f = &h->findings[i];
    json_t *value = json_pack("{s:I,s:s,s:i,s:s,s:I,s:I,s:I,s:o,s:f,s:f,s:s,s:s,s:s,s:s,s:s}",
        "id", (json_int_t)index + 1, "code", h->names[i], "code_num", (int)f->code,
        "severity", scry_ipc_severity_name(f->severity), "action_id", (json_int_t)f->action_id,
        "start_seq", (json_int_t)f->start_seq, "end_seq", (json_int_t)f->end_seq,
        "region_pt", rect_json(f->region_pt), "measured_value", f->measured_value,
        "threshold_value", f->threshold_value, "target_id", f->target_id, "ivar_name", f->ivar_name,
        "source_loc", f->source_loc, "summary", f->summary, "evidence_path", f->evidence_path);
    return value;
}

void collect_findings(Action *a, uint64_t from, uint64_t action_id) {
    History *h = a->s->history;
    if (h->finding_count > from + FINDING_CAP) {
        PUT(a->data, "findings_evicted", json_integer(h->finding_count - from - FINDING_CAP));
        from = h->finding_count - FINDING_CAP;
    }
    for (uint64_t n = from; n < h->finding_count; n++) {
        if (!action_id || h->findings[n % FINDING_CAP].action_id == action_id)
            json_array_append_new(a->findings, finding_json(h, n));
    }
    if (!action_id) h->reported = h->finding_count;
}

static bool selected(const char *filter, const char *kind) {
    if (!filter || !*filter) return true;
    while (*filter) {
        size_t n = strcspn(filter, ",");
        if (n && !strncmp(filter, kind, n)) return true;
        if (n == 6 && !strncmp(filter, "stalls", n) && strstr(kind, "stall")) return true;
        filter += n;
        if (*filter) filter++;
    }
    return false;
}

static json_t *event_json(ScryEvent *e, uint64_t us) {
    return json_pack("{s:I,s:I,s:I,s:I,s:I,s:I,s:I,s:s,s:s,s:s,s:s}",
        "seq", (json_int_t)e->seq, "action_id", (json_int_t)e->action_id,
        "parent_seq", (json_int_t)e->parent_seq, "monotonic_ns", (json_int_t)e->monotonic_ns,
        "virtual_ns", (json_int_t)e->virtual_ns, "generation", (json_int_t)e->generation,
        "duration_us", (json_int_t)us, "kind", e->kind, "target_id", e->target_id,
        "detail", e->detail, "source_loc", e->source_loc);
}

void history_command(Action *a) {
    Session *s = a->s;
    History *h = s->history;
    bool verdict = eq(a->cmd, "verdict");
    uint64_t id = verdict ? 0 : (uint64_t)integer(a->args, "action_id", (json_int_t)s->last_action);
    const char *value = str(a->args, "action_id", NULL);
    if (!verdict && value && !eq(value, "last")) id = parse_ms(value, 0);
    collect_findings(a, 0, id);
    if (verdict) {
        json_t *ledger = fidelity(s);
        json_object_update(a->data, ledger);
        json_decref(ledger);
        bool failed = false;
        size_t i;
        json_t *finding;
        json_array_foreach(a->findings, i, finding) {
            if (eq(str(finding, "severity", ""), "fail")) failed = true;
        }
        const char *verdict_text = failed ? "FAIL" : s->state != RUNNING || !s->ledger.verified_mask ||
            h->finding_count > FINDING_CAP ? "UNVERIFIED" : "PASS";
        PUT(a->data, "verdict", json_string(verdict_text));
        snprintf(a->summary, sizeof(a->summary), "%s: %zu retained findings", verdict_text,
                 json_array_size(a->findings));
        return;
    }
    PUT(a->data, "action_id", json_integer((json_int_t)id));
    json_t *events = json_array();
    PUT(a->data, "events", events);
    const char *filter = str(a->args, "filter", "");
    uint64_t duration = 0;
    pthread_mutex_lock(&h->lock);
    uint64_t start = h->event_count > EVENT_CAP ? h->event_count - EVENT_CAP : 0;
    for (uint64_t n = start; n < h->event_count; n++) {
        size_t i = n % EVENT_CAP;
        ScryEvent *event = &h->events[i];
        if ((id && event->action_id != id) || !selected(filter, event->kind)) continue;
        json_array_append_new(events, event_json(event, h->durations[i]));
        duration += h->durations[i];
    }
    pthread_mutex_unlock(&h->lock);
    PUT(a->data, "events_evicted", json_integer((json_int_t)start));
    PUT(a->data, "event_duration_us", json_integer((json_int_t)duration));
    snprintf(a->summary, sizeof(a->summary), "%s action %llu: %zu events, %zu findings",
             a->cmd, (unsigned long long)id, json_array_size(events), json_array_size(a->findings));
}

static bool event_code(ScryDefectCode code) {
    return code == SCRY_DEFECT_MAIN_THREAD_STALL || code == SCRY_DEFECT_DENIED_EFFECT ||
           code == SCRY_DEFECT_MAIN_THREAD_VIOLATION || code == SCRY_DEFECT_AMBIGUOUS_LAYOUT ||
           code == SCRY_DEFECT_VIEW_CHURN || code == SCRY_DEFECT_RESOURCE_LEAK;
}

static bool reported(Session *s, uint64_t action, const ScryFinding *f) {
    History *h = s->history;
    uint64_t start = h->finding_count > FINDING_CAP ? h->finding_count - FINDING_CAP : 0;
    for (uint64_t n = start; n < h->finding_count; n++) {
        const ScryFinding *g = &h->findings[n % FINDING_CAP];
        if (g->action_id != action || g->code != f->code) continue;
        if (event_code(f->code) || eq(g->target_id, f->target_id)) return true;
    }
    return false;
}

static void oracle_findings(Action *a, int rc, ScryFinding *output, size_t count, bool implicit) {
    Session *s = a->s;
    if (rc || count > FINDING_CAP) reject(a, "ORACLE_ERROR", "Oracle analysis failed");
    else {
        for (size_t i = 0; i < count; i++) {
            ScryFinding *f = &output[i];
            if (!f->action_id) f->action_id = a->id;
            if (reported(s, f->action_id, f)) continue;
            char key[SCRY_MAX_ID + 64];
            snprintf(key, sizeof(key), "%s|%s", scry_defect_name(f->code), f->target_id);
            if (implicit && GET(s->reported_static, key)) continue;
            if (s->reported_static) PUT(s->reported_static, key, json_true());
            add_finding(s, f, NULL);
        }
    }
    free(output);
}

void analyze_frame(Action *a, const ScryFrameView *frame, int64_t window, bool implicit) {
    Session *s = a->s;
    const ScryOracleHooks *hooks = scry_oracle_get_hooks();
    ScryFinding *output = calloc(FINDING_CAP, sizeof(*output));
    ScryElementSnapshot *items = calloc(s->live.count + 1, sizeof(*items));
    size_t n = 0, count = 0;
    for (size_t i = 0; items && i < s->live.count; i++) {
        const ScryElementSnapshot *e = &s->live.items[i];
        if (frame && window && e->window_number && e->window_number != window) continue;
        items[n++] = *e;
    }
    int rc = output && items && hooks->analyze_frame ?
        hooks->analyze_frame(hooks->ctx, frame, items, n, output, FINDING_CAP, &count) : -1;
    free(items);
    oracle_findings(a, rc, output, count, implicit);
}

static ScryEvent synthetic(const char *kind, const char *target, const char *detail, uint64_t ns, uint64_t id) {
    ScryEvent e = {.action_id = id, .monotonic_ns = ns};
    COPY(e.kind, kind);
    COPY(e.target_id, target ? target : "");
    COPY(e.detail, detail ? detail : "");
    return e;
}

void analyze(Action *a, const Tree *before, const ScryElementSnapshot *target,
             const ScryFrameView *frames, size_t frame_count) {
    Session *s = a->s;
    History *h = s->history;
    size_t n = 0, count = 0, extra = 4 + json_object_size(a->ambient);
    bool interposed_accept = flag(s->hello, "posix_interpose") && session_has_event(s, "sandbox.redirect");
    pthread_mutex_lock(&h->lock);
    uint64_t start = h->event_count > EVENT_CAP ? h->event_count - EVENT_CAP : 0;
    ScryEvent *events = calloc(h->event_count - start + extra + 1, sizeof(*events));
    if (events && target) {
        events[n++] = synthetic("scry.target", target->ref, a->cmd, a->dispatched, a->id);
        if (a->replied) events[n++] = synthetic("scry.prompt", "", "", a->replied + 100 * NS_PER_MS, a->id);
        if (interposed_accept) events[n++] = synthetic("scry.interposed_accept", "", "", a->dispatched, a->id);
        if (a->error || flag(a->data, "effect") || json_array_size(GET(a->data, "deltas")) ||
            json_array_size(GET(a->data, "ivar_diffs")))
            events[n++] = synthetic("scry.effect", target->ref, "probe reported an effect", a->dispatched, a->id);
        const char *ref;
        json_t *v;
        json_object_foreach(a->ambient, ref, v) {
            if (n < extra + 1) events[n++] = synthetic("scry.ambient", ref, "", a->dispatched, a->id);
        }
    }
    for (uint64_t k = start; events && k < h->event_count; k++) {
        ScryEvent *e = &h->events[k % EVENT_CAP];
        if (e->action_id == a->id) events[n++] = *e;
    }
    pthread_mutex_unlock(&h->lock);
    const ScryOracleHooks *hooks = scry_oracle_get_hooks();
    ScryFinding *output = calloc(FINDING_CAP, sizeof(*output));
    int rc = events && output && hooks->analyze_action ?
        hooks->analyze_action(hooks->ctx, a->id, events, n, frames, frame_count, before->items, before->count,
                              s->live.items, s->live.count, output, FINDING_CAP, &count) : -1;
    free(events);
    oracle_findings(a, rc, output, count, false);
}

static bool async_command(const char *cmd) {
    return !strncmp(cmd, "world.", 6) || !strncmp(cmd, "clock.", 6);
}

static bool input_command(const char *cmd) {
    static const char *verbs[] = {"click", "down", "up", "press", "type", "drag", "scroll", "resize", "modal"};
    for (size_t i = 0; i < COUNT(verbs); i++) if (eq(cmd, verbs[i])) return true;
    return false;
}

static bool sequence(const char *text, size_t *prefix, long long *value) {
    const char *digit = text;
    while (*digit && (*digit < '0' || *digit > '9')) digit++;
    if (!*digit || digit == text) return false;
    *prefix = (size_t)(digit - text);
    *value = strtoll(digit, NULL, 10);
    return true;
}

static bool regressed(const char *old, const char *now) {
    size_t a, b;
    long long x, y;
    return sequence(old, &a, &x) && sequence(now, &b, &y) && a == b && !strncmp(old, now, a) && y < x;
}

void track_values(Action *a, const Tree *tree) {
    Session *s = a->s;
    if (!s->values) return;
    bool input = input_command(a->cmd) && a->phase == PHASE_SYNC;
    for (size_t i = 0; i < tree->count; i++) {
        const ScryElementSnapshot *e = &tree->items[i];
        const char *text = e->value[0] ? e->value : e->is_text ? e->title : NULL;
        if (!text || !*text) continue;
        char key[SCRY_MAX_LOCATOR + 16];
        if (e->semantic_locator[0]) snprintf(key, sizeof(key), "%s", e->semantic_locator);
        else if (e->identifier[0]) snprintf(key, sizeof(key), "%s", e->identifier);
        else snprintf(key, sizeof(key), "ref:%s", e->ref);
        json_t *hist = GET(s->values, key);
        if (!hist) {
            hist = json_array();
            PUT(s->values, key, hist);
        }
        size_t size = json_array_size(hist);
        json_t *last = size ? json_array_get(hist, size - 1) : NULL;
        if (last && eq(str(last, "v", ""), text)) continue;
        if (last) {
            const char *old = str(last, "v", "");
            json_t *prior = size > 1 ? json_array_get(hist, size - 2) : NULL;
            char summary[SCRY_MAX_TEXT];
            bool stale = async_command(a->cmd) && regressed(old, text);
            bool reverted = !input && !input_command(a->cmd) && prior && eq(str(prior, "v", ""), text) &&
                            flag(last, "input") && (uint64_t)integer(last, "a", 0) != a->id;
            if (stale || reverted) {
                snprintf(summary, sizeof(summary), "STATE_REVERSAL %s: \"%s\" replaced by %s \"%s\"",
                         e->identifier[0] ? e->identifier : e->ref, old,
                         stale ? "older sequence" : "earlier value", text);
                defect_named(a, SCRY_DEFECT_STATE_REVERSAL, SCRY_SEVERITY_FAIL, e, summary);
            }
        }
        json_array_append_new(hist, json_pack("{s:s,s:I,s:b}", "v", text, "a", (json_int_t)a->id, "input", input));
        while (json_array_size(hist) > 6) json_array_remove(hist, 0);
    }
}

void record_sample(Session *s, json_t *metrics, uint64_t action_id) {
    if (!s->samples || !json_is_object(metrics) || !flag(metrics, "checked")) return;
    json_t *sample = json_pack("{s:I,s:I}", "action_id", (json_int_t)action_id,
                               "t_ns", (json_int_t)scry_monotonic_ns());
    const char *keys[] = {"detached_views", "live_views", "live_layers", "view_churn", "main_thread_violations",
                          "stalls_count", "max_stall_us", "denied_effects", "wakeups", "leak_owner_id"};
    for (size_t i = 0; sample && i < COUNT(keys); i++) {
        json_t *v = GET(metrics, keys[i]);
        if (json_is_number(v) || json_is_string(v)) json_object_set(sample, keys[i], v);
    }
    json_array_append_new(s->samples, sample);
    while (json_array_size(s->samples) > 256) json_array_remove(s->samples, 0);
}
