#include "daemon.h"
#include "scry/core.h"

#define CHECK_LIMIT (64u * 1024u * 1024u)

static const char *refs[] = {"ref", "to_ref"};
static const char *locators[] = {"locator", "to_locator"};

json_t *journal_step(Action *a) {
    json_t *args = json_deep_copy(a->args);
    json_t *step = json_pack("{s:s,s:o,s:I}", "cmd", a->cmd, "args", args, "action_id", (json_int_t)a->id);
    for (size_t i = 0; i < COUNT(refs); i++) {
        const ScryElementSnapshot *e = by_ref(&a->s->bound, str(args, refs[i], NULL));
        const char *locator = str(args, locators[i], e ? e->semantic_locator : NULL);
        if (locator) PUT(step, locators[i], json_string(locator));
        json_object_del(args, refs[i]);
        json_object_del(args, locators[i]);
    }
    return step;
}

static int severity(const char *text) {
    if (eq(text, "fail")) return SCRY_SEVERITY_FAIL;
    if (eq(text, "warn")) return SCRY_SEVERITY_WARN;
    if (eq(text, "info")) return SCRY_SEVERITY_INFO;
    return -1;
}

static json_t *outcome(bool ok, json_t *deltas, json_t *findings, json_int_t id) {
    json_t *changes = json_array(), *codes = json_array();
    int level = SCRY_SEVERITY_INFO;
    size_t i;
    json_t *v;
    json_array_foreach(deltas, i, v) {
        json_t *d = json_object();
        const char *fields[] = {"locator", "key", "field", "after"};
        for (size_t k = 0; k < COUNT(fields); k++) {
            if (GET(v, fields[k])) json_object_set(d, fields[k], GET(v, fields[k]));
        }
        if (str(v, "ref", NULL) && !str(v, "locator", NULL)) PUT(d, "unresolved", json_true());
        json_array_append_new(changes, d);
    }
    json_array_foreach(findings, i, v) {
        if (integer(v, "action_id", id) != id) continue;
        int rank = severity(str(v, "severity", ""));
        if (rank > level) level = rank;
        json_array_append(codes, GET(v, "code"));
    }
    return json_pack("{s:b,s:s,s:o,s:o}", "ok", ok, "max_severity", scry_ipc_severity_name(level),
                     "deltas", changes, "finding_codes", codes);
}

void journal_finish(Action *a, json_t *step, bool record) {
    if (record && !a->error) {
        for (size_t i = 0; i < COUNT(refs); i++) {
            if (str(a->args, refs[i], NULL) && !str(step, locators[i], NULL)) PUT(step, "unresolved", json_true());
        }
        if (eq(a->cmd, "world.preset"))
            PUT(GET(step, "args"), "snapshot", scry_world_export_initial(a->s->world));
        PUT(step, "expect", outcome(true, a->deltas, a->findings, (json_int_t)a->id));
        if (json_array_append(a->s->journal, step)) reject(a, "JOURNAL_ERROR", "Could not record action");
    }
    json_decref(step);
}

static bool stable(const char *text) {
    return text && *text && strlen(text) < SCRY_MAX_LOCATOR && strncmp(text, "ref=@", 5);
}

static bool valid_step(json_t *step) {
    json_t *args = GET(step, "args"), *expect = GET(step, "expect");
    if (!is_mutation(str(step, "cmd", "")) || !json_is_object(args) || flag(step, "unresolved")) return false;
    for (size_t i = 0; i < COUNT(refs); i++) {
        if (GET(args, refs[i]) || GET(args, locators[i]) || GET(step, refs[i]) ||
            (GET(step, locators[i]) && !stable(str(step, locators[i], NULL)))) return false;
    }
    if (!expect) return true;
    if (!json_is_object(expect) || (GET(expect, "ok") && !json_is_boolean(GET(expect, "ok"))) ||
        (GET(expect, "max_severity") && severity(str(expect, "max_severity", "")) < 0)) return false;
    json_t *changes = GET(expect, "deltas"), *codes = GET(expect, "finding_codes");
    if ((changes && !json_is_array(changes)) || (codes && !json_is_array(codes))) return false;
    size_t i;
    json_t *v;
    json_array_foreach(changes, i, v) {
        if (GET(v, "ref") || flag(v, "unresolved") || !str(v, "field", NULL) || !GET(v, "after") ||
            (GET(v, "locator") && !stable(str(v, "locator", NULL)))) return false;
    }
    json_array_foreach(codes, i, v) if (!json_is_string(v)) return false;
    return true;
}

static bool valid_steps(json_t *steps) {
    if (!json_is_array(steps)) return false;
    size_t i;
    json_t *step;
    json_array_foreach(steps, i, step) if (!valid_step(step)) return false;
    return true;
}

static json_t *run_step(Session *s, json_t *step, bool record) {
    json_t *args = json_deep_copy(GET(step, "args"));
    for (size_t i = 0; i < COUNT(locators); i++) {
        if (GET(step, locators[i])) json_object_set(args, locators[i], GET(step, locators[i]));
    }
    json_t *reply = execute(s, str(step, "cmd", ""), args, record);
    json_decref(args);
    return reply;
}

static bool same_items(json_t *expected, json_t *actual) {
    if (!expected || json_equal(expected, actual)) return true;
    size_t n = json_array_size(actual);
    if (json_array_size(expected) != n) return false;
    json_t *counts = json_object();
    bool equal = true;
    for (int pass = 0; pass < 2 && equal; pass++) {
        json_t *items = pass ? actual : expected;
        size_t i;
        json_t *item;
        json_array_foreach(items, i, item) {
            char *key = json_dumps(item, JSON_SORT_KEYS | JSON_COMPACT | JSON_ENCODE_ANY);
            json_int_t count = key ? integer(counts, key, 0) : 0;
            if (!key || (pass && !count) || PUT(counts, key, json_integer(count + (pass ? -1 : 1)))) equal = false;
            free(key);
            if (!equal) break;
        }
    }
    json_decref(counts);
    return equal;
}

static bool matches(json_t *expect, json_t *actual) {
    return !json_is_false(GET(expect, "ok")) == flag(actual, "ok") &&
        severity(str(actual, "max_severity", "")) <= severity(str(expect, "max_severity", "fail")) &&
        same_items(GET(expect, "deltas"), GET(actual, "deltas")) &&
        same_items(GET(expect, "finding_codes"), GET(actual, "finding_codes"));
}

bool journal_valid(json_t *steps) {
    return valid_steps(steps);
}

void replay(Action *a, json_t *steps, bool cross_stage) {
    if (!valid_steps(steps)) {
        reject(a, "INVALID_CHECK", "Replay needs mutations with stable locators and valid expectations");
        return;
    }
    json_t *results = json_array();
    PUT(a->data, "steps", results);
    size_t i, failed = 0;
    json_t *step;
    json_array_foreach(steps, i, step) {
        if (stopping || a->s->state != RUNNING) {
            reject(a, "REPLAY_INTERRUPTED", "Replay interrupted before step %zu", i + 1);
            break;
        }
        json_t *reply = run_step(a->s, step, false);
        json_t *result = GET(reply, "result"), *expect = GET(step, "expect");
        json_int_t id = integer(result, "action_id", 0);
        if (steps == a->s->journal) PUT(step, "replay_id", json_integer(id));
        json_t *actual = outcome(flag(reply, "ok"), GET(result, "deltas"), GET(result, "findings"), id);
        bool match = matches(expect, actual);
        json_t *row = json_pack("{s:s,s:I,s:b,s:o}", "cmd", str(step, "cmd", ""), "action_id", id,
                                "matched", match, "actual", actual);
        if (!flag(reply, "ok")) json_object_set(row, "error", GET(reply, "error"));
        if (!match) {
            char reason[SCRY_MAX_TEXT];
            snprintf(reason, sizeof(reason), "Step %zu (%s) diverged from its baseline", i + 1, str(step, "cmd", ""));
            if (expect) json_object_set(row, "expect", expect);
            if (cross_stage) defect(a, SCRY_DEFECT_STAGE_DIVERGENCE, SCRY_SEVERITY_FAIL, NULL, reason);
            reject(a, cross_stage ? "STAGE_DIVERGENCE" : "CHECK_MISMATCH", "%s", reason);
            failed++;
        }
        json_array_append_new(results, row);
        json_decref(reply);
    }
    PUT(a->data, "replayed", json_integer((json_int_t)json_array_size(results)));
    PUT(a->data, "mismatches", json_integer((json_int_t)failed));
}

static void redo(Action *a) {
    json_t *journal = a->s->journal;
    json_t *last = json_array_get(journal, json_array_size(journal) - 1);
    if (!last || !valid_step(last)) {
        reject(a, "NO_REPLAY", "No replayable last action");
        return;
    }
    json_t *reply = run_step(a->s, last, true);
    json_t *result = GET(reply, "result");
    if (!flag(reply, "ok")) a->error = json_incref(GET(reply, "error"));
    json_array_extend(a->deltas, GET(result, "deltas"));
    snprintf(a->summary, sizeof(a->summary), "redo %s", str(result, "summary", ""));
    json_object_set(a->data, "result", result);
    json_decref(reply);
}

static json_t *check_document(Session *s, const char *name, size_t count) {
    json_t *doc = json_pack("{s:s,s:i,s:s,s:s,s:O,s:[]}", "format", SCRY_CHECK_FORMAT_NAME, "v", SCRY_IPC_VERSION,
        "name", name, "baseline_stage", scry_ipc_stage_name(s->baseline_stage), "initial_world", s->initial, "steps");
    PUT(doc, "host", json_string(scry_stage_host_name(s->baseline_stage)));
    const char *fields[] = {"binary", "argv", "env", "probe_dylib", "sandbox_mode", "world", "handshake_timeout_ms"};
    for (size_t i = 0; i < COUNT(fields); i++) {
        if (GET(s->options, fields[i])) json_object_set(doc, fields[i], GET(s->options, fields[i]));
    }
    for (size_t i = 0; i < count; i++) {
        json_t *step = json_deep_copy(json_array_get(s->journal, i));
        json_object_del(step, "action_id");
        json_object_del(step, "replay_id");
        json_array_append_new(GET(doc, "steps"), step);
    }
    return doc;
}

static void keep(Action *a) {
    const char *name = str(a->args, "name", ""), *out = str(a->args, "out", NULL);
    char path[SCRY_MAX_PATH];
    if (!*name || (!out && (strchr(name, '/') ||
        snprintf(path, sizeof(path), "tests/%s.scry", name) >= (int)sizeof(path)))) {
        reject(a, "INVALID_ARGUMENT", "Expected a check name and output path");
        return;
    }
    if (!out) out = path;
    Session *s = a->s;
    if (!valid_steps(s->journal)) {
        reject(a, "UNSTABLE_JOURNAL", "Cannot promote unresolved references or malformed deltas");
        return;
    }
    size_t count = json_array_size(s->journal);
    json_t *doc = check_document(s, name, count);
    char *text = json_dumps(doc, JSON_INDENT(2) | JSON_SORT_KEYS);
    json_decref(doc);
    if (text && strlen(text) > CHECK_LIMIT) reject(a, "CHECK_LIMIT", "Check exceeds the 64 MiB replay limit");
    else if (!text || !write_artifact(out, text, strlen(text))) reject(a, "CHECK_WRITE", "Cannot write %s", out);
    else {
        PUT(a->data, "path", json_string(out));
        PUT(a->data, "step_count", json_integer((json_int_t)count));
        snprintf(a->summary, sizeof(a->summary), "Saved %zu steps to %s", count, out);
    }
    free(text);
}

static bool stage_name(const char *stage) {
    return eq(stage, "layout") || eq(stage, "glass");
}

static bool check_schema(json_t *doc) {
    return eq(str(doc, "format", ""), SCRY_CHECK_FORMAT_NAME) && integer(doc, "v", 0) == SCRY_IPC_VERSION &&
        stage_name(str(doc, "baseline_stage", "")) && *str(doc, "binary", "") &&
        json_is_object(GET(doc, "initial_world")) && valid_steps(GET(doc, "steps"));
}

static void merge_ledger(Action *a, json_t *next) {
    if (!a->ledger) a->ledger = json_incref(next);
    else if (!json_equal(a->ledger, next)) {
        json_t *prior = a->ledger;
        Session common = {.state = RUNNING, .ledger = {.time_source = SCRY_TIME_WALL}};
        common.ledger.verified_mask = (uint32_t)(integer(prior, "verified_mask", 0) & integer(next, "verified_mask", 0));
        common.advertised = (uint32_t)(integer(prior, "advertised_mask", 0) & integer(next, "advertised_mask", 0));
        a->ledger = fidelity(&common);
        const char *fields[] = {"stage", "host", "input", "capture", "time"};
        for (size_t i = 0; i < COUNT(fields); i++) {
            const char *key = fields[i];
            if (json_equal(GET(prior, key), GET(next, key))) json_object_set(a->ledger, key, GET(next, key));
            else PUT(a->ledger, key, json_string("mixed"));
        }
        if (json_equal(GET(prior, "backing_scale"), GET(next, "backing_scale")))
            json_object_set(a->ledger, "backing_scale", GET(next, "backing_scale"));
        if (json_equal(GET(prior, "nominal_hz"), GET(next, "nominal_hz")))
            json_object_set(a->ledger, "nominal_hz", GET(next, "nominal_hz"));
        PUT(a->ledger, "stamp", json_sprintf("[stage=%s | input=%s | capture=%s | time=%s | host=%s]",
            str(a->ledger, "stage", ""), str(a->ledger, "input", ""), str(a->ledger, "capture", ""),
            str(a->ledger, "time", ""), str(a->ledger, "host", "")));
        json_decref(prior);
    }
}

static json_t *trial(Action *a, json_t *doc) {
    json_t *row = json_object();
    if (!check_schema(doc)) {
        Session inactive = {.ledger = {.time_source = SCRY_TIME_WALL}};
        PUT(row, "fidelity", fidelity(&inactive));
        merge_ledger(a, GET(row, "fidelity"));
        PUT(row, "ok", json_false());
        PUT(row, "summary", json_string("Invalid scry-check v1 document"));
        PUT(row, "error", json_pack("{s:s,s:s}", "code", "INVALID_CHECK", "message", "Invalid scry-check v1 document"));
        return row;
    }
    const char *baseline = str(doc, "baseline_stage", "");
    const char *stage = str(a->args, "stage", baseline);
    const char *host = eq(stage, "layout") ? "local" : eq(stage, baseline) ? str(doc, "host", "vm") : "vm";
    Session *s = session_new("replay");
    if (!s) {
        PUT(row, "ok", json_false());
        PUT(row, "summary", json_string("Cannot allocate replay session"));
        return row;
    }
    s->isolated = true;
    Action run = {.cmd = "replay", .s = s, .id = ++s->next_id, .args = a->args,
                  .data = json_object(), .deltas = json_array(), .findings = json_array()};
    s->active = run.id;
    json_t *options = json_copy(doc);
    json_object_del(options, "initial_world");
    json_object_del(options, "steps");
    PUT(options, "stage", json_string(stage));
    PUT(options, "host", json_string(host));
    json_t *initial = GET(doc, "initial_world");
    if (eq(a->cmd, "film") && str(a->args, "world", NULL)) {
        json_object_set(options, "world", GET(a->args, "world"));
        initial = NULL;
    }
    if (!stage_name(stage) || (!eq(host, "local") && !eq(host, "vm"))) {
        reject(&run, "INVALID_STAGE", "Invalid replay stage or host");
    } else if (session_start(&run, options, initial)) {
        if (!eq(stage, scry_ipc_stage_name(s->ledger.stage)) || !eq(host, scry_stage_host_name(s->ledger.stage))) {
            defect(&run, SCRY_DEFECT_STAGE_DIVERGENCE, SCRY_SEVERITY_FAIL, NULL, "Probe reported a different stage or host");
            reject(&run, "STAGE_UNAVAILABLE", "Requested %s/%s, probe reported %s/%s", stage, host,
                   scry_ipc_stage_name(s->ledger.stage), scry_stage_host_name(s->ledger.stage));
        } else {
            replay(&run, GET(doc, "steps"), !eq(baseline, stage));
            probe_drain(s);
            check_crash(s);
            if (s->state == CRASHED) reject(&run, "TARGET_CRASH", "Target exited during replay");
        }
    }
    json_decref(options);
    collect_findings(&run, 0, 0);
    if (s->history->finding_count > FINDING_CAP)
        reject(&run, "INCOMPLETE_HISTORY", "Replay exceeded the finding window");
    json_array_extend(a->findings, run.findings);
    json_t *ledger = fidelity(s);
    merge_ledger(a, ledger);
    PUT(row, "fidelity", ledger);
    PUT(row, "stage", json_string(stage));
    PUT(row, "baseline_stage", json_string(baseline));
    PUT(row, "ok", json_boolean(!run.error));
    PUT(row, "summary", json_string(str(run.error, "message", "Replay matched baseline")));
    if (run.error) PUT(row, "error", run.error);
    const char *keys[] = {"steps", "replayed", "mismatches", "exit", "findings_evicted"};
    for (size_t i = 0; i < COUNT(keys); i++) {
        if (GET(run.data, keys[i])) json_object_set(row, keys[i], GET(run.data, keys[i]));
    }
    if (s->exit_info) json_object_set(row, "exit", s->exit_info);
    if (eq(a->cmd, "film")) {
        char key[32];
        snprintf(key, sizeof(key), "%llu", (unsigned long long)s->last_action);
        json_t *orig = GET(s->films, key);
        if (orig) {
            json_t *copied = json_array();
            size_t fi;
            json_t *entry;
            bool ok = copied != NULL;
            json_array_foreach(orig, fi, entry) {
                json_t *clone = json_deep_copy(entry);
                const char *src = str(clone, "path", "");
                char dst[SCRY_MAX_PATH];
                size_t len = 0;
                uint8_t *bytes = (*src == '/' && evidence_path(a->s, dst, sizeof(dst), "replay-film", ".png"))
                    ? read_artifact(src, 64u * 1024u * 1024u, &len) : NULL;
                if (!clone || !bytes || !write_artifact(dst, bytes, len)) {
                    free(bytes);
                    json_decref(clone);
                    ok = false;
                    break;
                }
                free(bytes);
                PUT(clone, "path", json_string(dst));
                json_array_append_new(copied, clone);
            }
            if (ok) PUT(a->data, "frames", copied);
            else {
                json_decref(copied);
                reject(&run, "FILM_COPY", "Cannot preserve replayed film frames");
            }
        }
    }
    PUT(row, "findings", run.findings);
    json_decref(run.data);
    json_decref(run.deltas);
    session_free(s);
    return row;
}

static void verify(Action *a) {
    json_t *paths = GET(a->args, "paths");
    if (!json_array_size(paths) || (GET(a->args, "stage") && !stage_name(str(a->args, "stage", NULL)))) {
        reject(a, "INVALID_ARGUMENT", "Expected check paths and an optional layout or glass stage");
        return;
    }
    json_t *checks = json_array();
    PUT(a->data, "checks", checks);
    size_t i, failed = 0;
    json_t *item;
    json_array_foreach(paths, i, item) {
        const char *path = json_string_value(item);
        size_t length = 0;
        uint8_t *bytes = read_artifact(path, CHECK_LIMIT, &length);
        json_t *doc = bytes ? json_loadb((char *)bytes, length, JSON_REJECT_DUPLICATES, NULL) : NULL;
        free(bytes);
        json_t *row = trial(a, doc);
        json_decref(doc);
        json_object_set(row, "path", item);
        size_t j;
        json_t *finding;
        json_array_foreach(GET(row, "findings"), j, finding) {
            if (eq(str(finding, "severity", ""), "fail") && flag(row, "ok")) {
                PUT(row, "ok", json_false());
                PUT(row, "summary", json_string("Matched baseline with a FAIL finding"));
            }
        }
        if (!flag(row, "ok")) {
            failed++;
            reject(a, str(GET(row, "error"), "code", "VERIFY_FAILED"), "%s: %s", path ? path : "(invalid path)",
                   str(row, "summary", "Replay failed"));
        }
        json_array_append_new(checks, row);
        if (stopping) {
            reject(a, "REPLAY_INTERRUPTED", "Verification interrupted");
            break;
        }
    }
    size_t passed = json_array_size(checks) - failed;
    PUT(a->data, "passed", json_integer((json_int_t)passed));
    PUT(a->data, "failed", json_integer((json_int_t)failed));
    snprintf(a->summary, sizeof(a->summary), "verify: %zu passed, %zu failed", passed, failed);
}

static json_t *prefix(Action *a, uint64_t id) {
    size_t i;
    json_t *step;
    json_array_foreach(a->s->journal, i, step) {
        if (id && ((uint64_t)integer(step, "action_id", 0) == id ||
                   (uint64_t)integer(step, "replay_id", 0) == id)) return check_document(a->s, a->cmd, i + 1);
    }
    reject(a, "NO_REPLAY", "No journal entry for action %llu", (unsigned long long)id);
    return NULL;
}

void replay_film(Action *a, uint64_t id) {
    json_t *doc = prefix(a, id);
    if (!doc) return;
    json_t *steps = GET(doc, "steps");
    bool world_override = str(a->args, "world", NULL) != NULL;
    const char *req_stage = str(a->args, "stage", NULL);
    bool cross_stage = req_stage && !eq(req_stage, str(doc, "baseline_stage", ""));
    if (world_override) {
        size_t i;
        json_t *st;
        json_array_foreach(steps, i, st) json_object_del(st, "expect");
    }
    json_t *last = json_array_get(steps, json_array_size(steps) - 1);
    bool injected_film = !flag(GET(last, "args"), "film");
    PUT(GET(last, "args"), "film", json_true());
    if (injected_film && !world_override) {
        if (cross_stage) {
            json_t *expect = GET(last, "expect");
            if (json_is_object(expect)) {
                json_object_del(expect, "finding_codes");
                json_object_del(expect, "max_severity");
            }
        } else {
            json_object_del(last, "expect");
        }
    }
    json_t *row = trial(a, doc);
    PUT(a->data, "replay", row);
    if (!flag(row, "ok")) reject(a, str(GET(row, "error"), "code", "REPLAY_FAILED"), "%s", str(row, "summary", ""));
    if (!json_array_size(GET(a->data, "frames"))) reject(a, "NO_FILM", "Action produced no film");
    json_decref(doc);
}

static bool vary(json_t *doc, const char *axis) {
    json_t *steps = GET(doc, "steps");
    for (size_t i = json_array_size(steps); i > 0; i--) {
        json_t *step = json_array_get(steps, i - 1), *args = GET(step, "args");
        const char *cmd = str(step, "cmd", "");
        if ((eq(axis, "delay") || eq(axis, "races")) && eq(cmd, "world.rule")) {
            PUT(args, "delay_ms", json_integer(integer(args, "delay_ms", 0) ? 0 : 1));
        } else if ((eq(axis, "clock") || eq(axis, "timers")) && eq(cmd, "clock.step")) {
            json_int_t ns = integer(args, "delta_ns", 0);
            PUT(args, "delta_ns", json_integer(ns > 1 ? ns / 2 : 2));
            json_object_del(args, "duration");
        } else if (eq(axis, "resize") && eq(cmd, "resize")) {
            PUT(args, "width", json_real(number(args, "width", 0) + 1));
        } else if (eq(axis, "scroll") && eq(cmd, "scroll")) {
            PUT(args, "momentum", json_boolean(!flag(args, "momentum")));
        } else if (eq(axis, "keyboard") && eq(cmd, "click") && GET(step, "locator")) {
            PUT(step, "cmd", json_string("press"));
            PUT(args, "key", json_string("space"));
        } else if (eq(axis, "interactions") && eq(cmd, "drag")) {
            PUT(args, "cancel", json_boolean(!flag(args, "cancel")));
        } else continue;
        return true;
    }
    return false;
}

typedef struct {
    Action *a;
    json_t *doc;
    const char *code;
    size_t evaluations;
} Shrink;

static bool reproduces(json_t *row, const char *code) {
    json_t *steps = GET(row, "steps");
    json_t *last = json_array_get(steps, json_array_size(steps) - 1);
    size_t j;
    json_t *v;
    json_array_foreach(GET(GET(last, "actual"), "finding_codes"), j, v) {
        if (eq(json_string_value(v), code)) return true;
    }
    return false;
}

static json_t *subset(json_t *doc, const size_t *indices, size_t count) {
    json_t *variant = json_deep_copy(doc), *steps = GET(doc, "steps"), *kept = json_array();
    size_t total = json_array_size(steps);
    for (size_t i = 0; i < count; i++) json_array_append(kept, json_array_get(steps, indices[i]));
    json_array_append(kept, json_array_get(steps, total - 1));
    size_t i;
    json_t *step;
    json_array_foreach(kept, i, step) json_object_del(step, "expect");
    PUT(variant, "steps", kept);
    return variant;
}

static ScryDdminOutcome shrink_trial(const size_t *indices, size_t count, void *ctx) {
    Shrink *job = ctx;
    if (job->evaluations >= 32 || stopping) return SCRY_DDMIN_UNRESOLVED;
    job->evaluations++;
    json_t *variant = subset(job->doc, indices, count);
    size_t kept = json_array_size(job->a->findings);
    json_t *row = trial(job->a, variant);
    while (json_array_size(job->a->findings) > kept) json_array_remove(job->a->findings, kept);
    json_decref(variant);
    bool found = reproduces(row, job->code);
    const char *error = str(GET(row, "error"), "code", "");
    bool unresolved = !found && *error && !eq(error, "CHECK_MISMATCH");
    json_decref(row);
    return found ? SCRY_DDMIN_FAIL : unresolved ? SCRY_DDMIN_UNRESOLVED : SCRY_DDMIN_PASS;
}

static void shrink(Action *a, json_t *doc, const char *code) {
    json_t *steps = GET(doc, "steps");
    size_t total = json_array_size(steps);
    if (total < 2 || flag(a->args, "no_shrink")) return;
    size_t *indices = calloc(total, sizeof(size_t)), count = total - 1;
    Shrink job = {.a = a, .doc = doc, .code = code};
    ScryDdminStats stats;
    if (indices && scry_ddmin_shrink(total - 1, shrink_trial, &job, indices, &count, &stats) &&
        stats.initial_reproduced) {
        json_t *minimal = subset(doc, indices, count);
        PUT(a->data, "minimal_steps", json_incref(GET(minimal, "steps")));
        json_decref(minimal);
    }
    PUT(a->data, "shrink", json_pack("{s:I,s:I,s:I,s:I,s:b,s:b}", "initial_steps", (json_int_t)total,
        "minimal_steps", (json_int_t)(stats.initial_reproduced ? count + 1 : total),
        "evaluations", (json_int_t)stats.predicate_evals, "unresolved", (json_int_t)stats.unresolved_evals,
        "reproduced", stats.initial_reproduced, "one_minimal", stats.is_one_minimal));
    free(indices);
}

static void reproduce(Action *a) {
    History *h = a->s->history;
    uint64_t id = (uint64_t)integer(a->args, "finding_id", 0);
    const char *raw = str(a->args, "finding_id", NULL);
    if (raw) id = eq(raw, "last") ? h->finding_count : parse_ms(raw, 0);
    if (!id || id > h->finding_count || h->finding_count - id >= FINDING_CAP) {
        reject(a, "NO_FINDING", "Finding is missing or evicted");
        return;
    }
    size_t slot = (id - 1) % FINDING_CAP;
    const char *code = h->names[slot];
    json_t *doc = prefix(a, h->findings[slot].action_id);
    if (!doc) return;
    bool hunt = eq(a->cmd, "hunt");
    json_t *axes = GET(a->args, "vary"), *runs = json_array();
    PUT(a->data, "runs", runs);
    PUT(a->data, "code", json_string(code));
    if (hunt && !json_array_size(axes)) reject(a, "INVALID_ARGUMENT", "hunt requires variation axes");
    size_t reproduced = 0;
    for (size_t i = 0; i < (hunt ? json_array_size(axes) : 1) && !stopping; i++) {
        const char *axis = hunt ? json_string_value(json_array_get(axes, i)) : "baseline";
        json_t *variant = json_deep_copy(doc);
        if (hunt && !vary(variant, axis)) {
            reject(a, "UNSUPPORTED_VARIATION", "No applicable step for %s", axis ? axis : "(invalid axis)");
            json_decref(variant);
            break;
        }
        json_t *row = trial(a, variant);
        bool found = reproduces(row, code);
        if (found && !reproduced) shrink(a, variant, code);
        json_decref(variant);
        if (found) reproduced++;
        PUT(row, "axis", json_string(axis));
        PUT(row, "reproduced", json_boolean(found));
        json_array_append_new(runs, row);
        if (!flag(row, "ok") && !(hunt && eq(str(GET(row, "error"), "code", ""), "CHECK_MISMATCH")))
            reject(a, "REPLAY_FAILED", "%s", str(row, "summary", ""));
    }
    PUT(a->data, "reproduced", json_boolean(reproduced != 0));
    if (!hunt && !reproduced) reject(a, "NOT_REPRODUCED", "Did not reproduce %s", code);
    snprintf(a->summary, sizeof(a->summary), "%s: %zu of %zu runs reproduced %s", a->cmd, reproduced, json_array_size(runs), code);
    json_decref(doc);
}

void journal_command(Action *a) {
    if (eq(a->cmd, "keep")) keep(a);
    else if (eq(a->cmd, "redo")) redo(a);
    else if (eq(a->cmd, "verify")) verify(a);
    else reproduce(a);
}

