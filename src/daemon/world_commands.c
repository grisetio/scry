#include "daemon.h"

bool start_world(Action *a, json_t *initial) {
    Session *s = a->s;
    char err[SCRY_MAX_TEXT] = "", path[SCRY_MAX_PATH], url[SCRY_MAX_PATH];
    const char *config = str(s->options, "world", NULL);
    ScryWorld *w = s->world = scry_world_create(s->dir, s->dir);
    if (!w) goto error;
    scry_world_set_home(w, s->home);
    if (config && *config && scry_world_load_config(w, config, err, sizeof(err))) goto error;
    if (initial && scry_world_import_frozen(w, initial, err, sizeof(err))) goto error;
    json_t *map = scry_world_build_map_json(w);
    if (!map) goto error;
    size_t count = json_object_size(map);
    json_decref(map);
    if (!count) {
        uint16_t port = 0;
        if (scry_world_add_unix_endpoint(w, "unix", "/scry/world.sock", NULL, path, sizeof(path)) ||
            scry_world_add_http_endpoint(w, "http", "http://127.0.0.1:0", NULL, &port, url, sizeof(url)))
            goto error;
    }
    json_decref(s->initial);
    s->initial = initial ? json_deep_copy(initial) : scry_world_export_initial(w);
    scry_world_set_event_callback(w, world_event, s);
    if (!s->initial || scry_world_start(w)) goto error;
    return true;
error:
    reject(a, "WORLD_START", "Cannot start world: %s", *err ? err : strerror(errno));
    return false;
}

static void record_world(Action *a) {
    json_t *args = a->args;
    const char *path = str(args, "socket", NULL), *out = str(args, "out", NULL);
    json_int_t timeout = integer(args, "timeout_ms", 1000);
    if (!flag(args, "read_only") || !path || timeout <= 0 || timeout > INT_MAX || !ensure_parent(out)) {
        reject(a, "INVALID_ARGUMENT", "world.record requires a socket, --read-only, --out and a positive timeout");
        return;
    }
    char err[SCRY_MAX_TEXT] = "";
    size_t frames = 0;
    if (scry_world_record_socket(path, out, (int)timeout, &frames, err, sizeof(err))) {
        reject(a, "WORLD_RECORD", "%s", *err ? err : strerror(errno));
        return;
    }
    PUT(a->data, "out", json_string(out));
    PUT(a->data, "frames", json_integer((json_int_t)frames));
}

static int clock_command(Action *a) {
    ScryWorld *w = a->s->world;
    const char *verb = a->cmd + strlen("clock.");
    int rc = -1;
    size_t fired = 0;
    uint64_t ns = 0;
    if (eq(verb, "freeze")) rc = scry_world_clock_freeze(w);
    else if (eq(verb, "resume")) rc = scry_world_clock_resume(w);
    else if (eq(verb, "step")) {
        json_int_t delta = integer(a->args, "delta_ns", -1);
        if (delta >= 0) ns = (uint64_t)delta;
        else if (scry_world_parse_duration_ns(str(a->args, "duration", ""), &ns)) {
            reject(a, "INVALID_DURATION", "Invalid clock duration");
            return -1;
        }
        rc = scry_world_clock_step_ns(w, ns, &fired);
    } else if (eq(verb, "fire_next_timer")) rc = scry_world_clock_fire_next_timer(w, &ns, &fired);
    if (rc) return rc;
    json_t *clock = scry_world_clock_json(w);
    PUT(a->data, "clock", clock);
    json_object_update(a->data, clock);
    PUT(a->data, "fired_timers", json_integer((json_int_t)fired));
    json_t *params = json_deep_copy(a->args);
    bool fire = eq(verb, "fire_next_timer");
    PUT(params, "action", json_string(fire ? "fire-next-timer" : verb));
    PUT(params, "op", json_string(fire ? "fire-next-timer" : verb));
    if (eq(verb, "step")) PUT(params, "delta_ns", json_integer((json_int_t)ns));
    if (fire) PUT(params, "time_ns", json_integer((json_int_t)ns));
    json_object_set(params, "clock", clock);
    json_t *reply = probe_call(a, SCRY_PROBE_OP_CLOCK, params);
    json_decref(params);
    if (!reply) {
        a->s->ledger.verified_mask &= ~SCRY_CAP_SCHEDULE;
        PUT(a->data, "world_applied", json_true());
        return -1;
    }
    PUT(a->data, "probe", reply);
    observe(a->s, SCRY_CAP_SCHEDULE);
    a->s->ledger.time_source = flag(clock, "frozen") ? SCRY_TIME_VIRTUAL : SCRY_TIME_WALL;
    return 0;
}

void world_command(Action *a) {
    if (eq(a->cmd, "world.record")) {
        record_world(a);
        return;
    }
    json_t *args = a->args;
    ScryWorld *w = a->s->world;
    const char *target = str(args, "target", "");
    const char *id = str(args, "id", str(args, "as", str(args, "hold_id", target)));
    char err[SCRY_MAX_TEXT] = "";
    int rc = 0;
    bool clock = !strncmp(a->cmd, "clock.", 6);
    if (clock) rc = clock_command(a);
    else if (eq(a->cmd, "world.preset") && GET(args, "snapshot")) {
        json_t *snapshot = json_deep_copy(GET(args, "snapshot"));
        json_t *current = scry_world_export_frozen(w);
        json_object_set(snapshot, "holds", GET(current, "holds"));
        rc = scry_world_import_frozen(w, snapshot, err, sizeof(err));
        json_decref(current);
        json_decref(snapshot);
    } else if (eq(a->cmd, "world.preset"))
        rc = scry_world_preset_apply(w, str(args, "name", str(args, "preset", "")), err, sizeof(err));
    else if (eq(a->cmd, "world.reset")) rc = scry_world_reset(w);
    else if (eq(a->cmd, "world.set")) {
        const char *expr = str(args, "expr", str(args, "path_eq_val", NULL));
        json_t *combined = NULL;
        if (!expr && str(args, "path", NULL) && GET(args, "value")) {
            char *value = json_dumps(GET(args, "value"), JSON_COMPACT | JSON_ENCODE_ANY);
            if (value) combined = json_sprintf("%s=%s", str(args, "path", ""), value);
            free(value);
            expr = json_string_value(combined);
        }
        rc = scry_world_set_path(w, expr ? expr : "", err, sizeof(err));
        json_decref(combined);
    } else if (eq(a->cmd, "world.patch")) {
        const char *raw = str(args, "json", str(args, "patch", NULL));
        char *patch = raw ? NULL : json_dumps(GET(args, "patch"), JSON_COMPACT | JSON_ENCODE_ANY);
        rc = scry_world_patch_endpoint(w, str(args, "endpoint", ""), raw ? raw : patch, err, sizeof(err));
        free(patch);
    } else if (eq(a->cmd, "world.rule")) {
        const char *raw = str(args, "error_json", NULL);
        json_t *value = GET(args, "error");
        char *error = !raw && value && !json_is_null(value) ? json_dumps(value, JSON_COMPACT | JSON_ENCODE_ANY) : NULL;
        rc = scry_world_add_rule(w, target, integer(args, "delay_ms", 0), raw ? raw : error,
                                 flag(args, "drop"), flag(args, "once"), err, sizeof(err));
        free(error);
    } else if (eq(a->cmd, "world.hold")) {
        rc = scry_world_hold(w, target, id, err, sizeof(err));
        PUT(a->data, "id", json_string(id));
    } else if (eq(a->cmd, "world.release")) {
        size_t released = 0;
        rc = scry_world_release(w, id, &released, err, sizeof(err));
        PUT(a->data, "released", json_integer((json_int_t)released));
    } else if (!eq(a->cmd, "world.show")) {
        reject(a, "UNKNOWN_COMMAND", "Unknown world command %s", a->cmd);
        return;
    }
    if (rc) reject(a, "WORLD_ERROR", "%s", *err ? err : "World operation failed");
    if (!clock && !a->error) {
        json_t *show = scry_world_show_json(w);
        json_object_update(a->data, show);
        json_decref(show);
        PUT(a->data, "world_map", scry_world_build_map_json(w));
    }
}

static bool observed(Action *a) {
    if (refresh(a, false)) return true;
    json_decref(a->error);
    a->error = NULL;
    PUT(a->data, "observation_gap", json_string("tree refresh failed around the world step"));
    return false;
}

void world_step(Action *a, json_t *step) {
    Session *s = a->s;
    bool watch = step && s->probe >= 0 && (eq(a->cmd, "world.release") || !strncmp(a->cmd, "clock.", 6));
    Tree before = {0};
    if (watch && observed(a)) {
        before = s->live;
        s->live = (Tree){0};
        if (!(s->live.data = json_incref(before.data))) watch = false;
        else {
            s->live.items = calloc(before.count + 1, sizeof(*before.items));
            s->live.index = json_incref(before.index);
            if (s->live.items) memcpy(s->live.items, before.items, before.count * sizeof(*before.items));
            s->live.count = s->live.items ? before.count : 0;
        }
    } else watch = false;
    world_command(a);
    if (watch && !a->error) {
        Tree prior = s->live;
        s->live = (Tree){0};
        a->phase = PHASE_ASYNC;
        if (observed(a)) tree_clear(&prior);
        else s->live = prior;
        settle(a, 200);
        a->phase = PHASE_IDLE;
        compare(a, &before);
    }
    probe_drain(s);
    if (step) analyze(a, watch ? &before : &s->live, NULL, NULL, 0);
    tree_clear(&before);
}

void cached_observations(Action *a) {
    json_t *diff = scry_world_diff_truth_vs_cache(a->s->world);
    if (!diff) return;
    json_t *list = GET(diff, "discrepancies");
    json_t *item;
    size_t i;
    json_array_foreach(list, i, item) {
        json_object_set(item, "cache", GET(item, "cached"));
        json_array_append_new(a->deltas, json_pack("{s:s,s:s,s:O,s:O}", "field", "truth_vs_cache",
            "key", str(item, "key", ""), "before", GET(item, "cached"), "after", GET(item, "truth")));
    }
    json_object_set(a->data, "stale_diffs", list);
    PUT(a->data, "truth_vs_cache", diff);
}
