#include "daemon.h"

#include <stdarg.h>

static struct {
    const Caller *caller;
    char token[SCRY_HOST_TOKEN_CAP];
    bool has_token;
    bool bad_token;
} current;

const char *request_auth_token(void) {
    return current.has_token ? current.token : NULL;
}

bool request_has_auth_token(void) {
    return current.has_token;
}

static bool session_host_active(Session *s) {
    return s && s->glass_host_owned && s->state == RUNNING;
}

bool glass_scope(Session *s, const char *cmd, json_t *args) {
    if (current.has_token || eq(str(args, "stage", NULL), "glass") || session_host_active(s)) return true;
    if (eq(cmd, "shutdown") || (eq(cmd, "close") && flag(args, "all"))) {
        for (Session *entry = session_first(); entry; entry = entry->next) {
            if (session_host_active(entry)) return true;
        }
    }
    return false;
}

bool glass_caller_trusted(Action *a) {
    const Caller *caller = current.caller;
    char reason[SCRY_HOST_MSG_CAP] = "";
    if (!caller || !caller->inspected || !daemon_self_known) {
        reject(a, SCRY_GLASS_ERR_HOST_CALLER_UNTRUSTED,
               "scryd cannot inspect the connecting CLI (LOCAL_PEERTOKEN unavailable); Glass commands are refused");
        return false;
    }
    if (!scry_peer_same_session(&caller->peer, &daemon_self, reason, sizeof(reason))) {
        reject(a, SCRY_GLASS_ERR_HOST_CALLER_UNTRUSTED, "Glass command refused: %s", reason);
        return false;
    }
    if (daemon_self.is_adhoc) return true;
    char prefix[SCRY_MAX_ID], expected[SCRY_MAX_ID + 8];
    if (!scry_bundle_prefix(&daemon_self, "scryd", prefix, sizeof(prefix)) ||
        snprintf(expected, sizeof(expected), "%s.scry", prefix) >= (int)sizeof(expected) ||
        !scry_peer_matches_signed(&caller->peer, expected, daemon_self.team_id, reason, sizeof(reason))) {
        reject(a, SCRY_GLASS_ERR_HOST_CALLER_UNTRUSTED, "Glass command refused for %s: %s", caller->peer.path,
               reason[0] ? reason : "CLI identity does not match");
        return false;
    }
    return true;
}

void reject(Action *a, const char *code, const char *format, ...) {
    if (a->error) return;
    char message[SCRY_MAX_PATH];
    va_list ap;
    va_start(ap, format);
    vsnprintf(message, sizeof(message), format, ap);
    va_end(ap);
    trim_utf8(message);
    a->error = json_pack("{s:s,s:s}", "code", code, "message", message);
    if (!a->error) a->error = json_pack("{s:s,s:s}", "code", code, "message", code);
}

static json_t *capabilities(uint32_t mask) {
    char text[SCRY_MAX_TEXT], *save = NULL;
    json_t *values = json_array();
    if (scry_format_cap_mask(mask, text, sizeof(text)) < 0) return values;
    for (char *p = strtok_r(text, ",", &save); p; p = strtok_r(NULL, ",", &save))
        json_array_append_new(values, json_string(p));
    return values;
}

static const uint32_t GLASS_ONLY_CAPS =
    SCRY_CAP_COMPOSITED_GLASS | SCRY_CAP_LIVE_BACKDROP | SCRY_CAP_HID_ROUTING |
    SCRY_CAP_REAL_POPOVER | SCRY_CAP_STATUSBAR | SCRY_CAP_PROMOTION_120HZ;

static const uint32_t WALL_ONLY_GLASS_CAPS =
    SCRY_CAP_COMPOSITED_GLASS | SCRY_CAP_LIVE_BACKDROP | SCRY_CAP_PROMOTION_120HZ;

void observe(Session *s, uint32_t mask) {
    if (s->ledger.stage == SCRY_STAGE_LAYOUT) mask &= ~GLASS_ONLY_CAPS;
    if (s->ledger.time_source == SCRY_TIME_VIRTUAL) mask &= ~WALL_ONLY_GLASS_CAPS;
    s->ledger.verified_mask |= mask & s->advertised;
}

void set_time_source(Session *s, ScryTimeSource src) {
    s->ledger.time_source = src;
    if (src == SCRY_TIME_VIRTUAL) s->ledger.verified_mask &= ~WALL_ONLY_GLASS_CAPS;
}

void reconcile_glass_fidelity(Session *s, json_t *fid) {
    if (s->ledger.stage == SCRY_STAGE_LAYOUT || !json_is_object(fid)) return;
    const char *ts = str(fid, "time", NULL);
    if (eq(ts, "virtual")) set_time_source(s, SCRY_TIME_VIRTUAL);
    else if (eq(ts, "wall")) set_time_source(s, SCRY_TIME_WALL);
    json_t *vm = GET(fid, "verified_mask");
    if (!json_is_integer(vm)) return;
    json_int_t raw = json_integer_value(vm);
    if (raw < 0 || raw > UINT32_MAX) return;
    uint32_t glass_bits = (uint32_t)raw & GLASS_ONLY_CAPS & s->advertised;
    if (s->ledger.time_source == SCRY_TIME_VIRTUAL) glass_bits &= ~WALL_ONLY_GLASS_CAPS;
    s->ledger.verified_mask = (s->ledger.verified_mask & ~GLASS_ONLY_CAPS) | glass_bits;
}

json_t *fidelity(Session *s) {
    ScryFidelityLedger l = s->ledger;
    if (s->state != RUNNING) l.verified_mask = 0;
    if (l.time_source == SCRY_TIME_VIRTUAL) l.verified_mask &= ~WALL_ONLY_GLASS_CAPS;
    l.unverified_mask = ((SCRY_CAP_PROMOTION_120HZ << 1) - 1u) & ~l.verified_mask;
    char stamp[SCRY_MAX_TEXT];
    scry_format_fidelity_stamp(&l, NULL, stamp, sizeof(stamp));
    json_t *ledger = json_pack("{s:s,s:s,s:s,s:s,s:s,s:f,s:i,s:i,s:i,s:o,s:o,s:s}",
        "stage", scry_ipc_stage_name(l.stage), "host", scry_stage_host_name(l.stage),
        "input", scry_ipc_input_path_name(l.input_path), "capture", scry_ipc_capture_path_name(l.capture_path),
        "time", scry_ipc_time_source_name(l.time_source), "backing_scale", l.backing_scale,
        "nominal_hz", (int)l.nominal_hz, "verified_mask", (int)l.verified_mask,
        "unverified_mask", (int)l.unverified_mask, "verified", capabilities(l.verified_mask),
        "unverified", capabilities(l.unverified_mask), "stamp", stamp);
    PUT(ledger, "advertised_mask", json_integer(s->advertised));
    const char *proof[] = {"positive element bounds in see", "accessibility role in see", "ca.commit event",
        "clock acknowledgement or timer event", "decoded layer capture",
        "WindowServer SCStream display capture", "SCStream display capture with live backdrop",
        "session event tap observed synthetic HID event", "live AXPopover in SCStream capture region",
        "live status bar item in SCStream capture region", "modal event",
        "measured SCStream displayTime median <= 10.5ms"};
    json_t *claims = json_object();
    for (size_t i = 0; i < COUNT(proof); i++) {
        uint32_t bit = 1u << i;
        char name[64];
        if (scry_format_cap_mask(bit, name, sizeof(name)) < 0) continue;
        bool glass_only = (bit & GLASS_ONLY_CAPS) != 0;
        bool seen = (l.verified_mask & bit) != 0;
        const char *gap = (glass_only && l.stage == SCRY_STAGE_LAYOUT) ? "requires independent glass backend evidence" :
            s->state != RUNNING ? "no running probe" : !(s->advertised & bit) ? "not advertised by probe" :
            "advertised but not observed";
        PUT(claims, name, json_pack("{s:b,s:s,s:s}", "verified", seen, "evidence", seen ? proof[i] : "",
                                    "gap", seen ? "" : gap));
    }
    PUT(ledger, "claims", claims);
    if (s->host_info) PUT(ledger, "sandbox", host_sandbox_json(s));
    return ledger;
}

bool is_mutation(const char *cmd) {
    static const char *verbs[] = {"click", "down", "up", "hover", "press", "type", "drag", "scroll",
        "resize", "modal", "world.preset", "world.reset", "world.set", "world.patch", "world.rule",
        "world.hold", "world.release", "clock.freeze", "clock.resume", "clock.step", "clock.fire_next_timer"};
    for (size_t i = 0; i < COUNT(verbs); i++) if (eq(cmd, verbs[i])) return true;
    return false;
}

static bool history_read(const char *cmd) {
    return eq(cmd, "why") || eq(cmd, "trace") || eq(cmd, "verdict");
}

static void route(Action *a, json_t *step) {
    const char *cmd = a->cmd;
    Session *s = a->s;
    if (!*cmd || !json_is_object(a->args)) reject(a, "INVALID_REQUEST", "Expected scry-ipc v1 request");
    else if (eq(cmd, "ping")) {
        PUT(a->data, "pid", json_integer(getpid()));
        PUT(a->data, "protocol", json_string(SCRY_IPC_PROTOCOL_NAME));
        if (s->state == RUNNING && flag(a->args, "probe")) PUT(a->data, "probe", probe_call(a, SCRY_PROBE_OP_PING, NULL));
        COPY(a->summary, "pong");
    } else if (eq(cmd, "shutdown")) {
        stopping = 1;
        COPY(a->summary, "scryd shutting down");
    } else if (eq(cmd, "open") || eq(cmd, "reload") || eq(cmd, "stage") ||
               eq(cmd, "status") || eq(cmd, "close")) lifecycle(a);
    else if (eq(cmd, "do")) batch(a);
    else if (eq(cmd, "verify")) journal_command(a);
    else if (eq(cmd, "world.record")) world_command(a);
    else if (eq(cmd, "diff")) perceive(a);
    else if (history_read(cmd) && (s->options || eq(cmd, "verdict"))) history_command(a);
    else if (eq(cmd, "keep") && s->initial) journal_command(a);
    else if (s->state != RUNNING) {
        const char *host_code = s->state == CRASHED ? host_stop_code(s) : NULL;
        const char *reason = host_code ? host_code : s->state == CRASHED ? "TARGET_CRASH" :
                             s->state == REAPED ? "SESSION_REAPED" : "NO_SESSION";
        if (host_code) reject(a, host_code, "Session %s stopped: %s", s->name, s->host_termination_msg);
        else reject(a, reason, "Session %s is not running", s->name);
    } else if (eq(cmd, "redo") || eq(cmd, "hunt") || eq(cmd, "repro")) journal_command(a);
    else if (eq(cmd, "see")) see(a);
    else if (eq(cmd, "world.show") || (step && strchr(cmd, '.'))) world_step(a, step);
    else if (step) act(a, step);
    else if (eq(cmd, "look") || eq(cmd, "film") || eq(cmd, "zoom") ||
             eq(cmd, "matrix") || eq(cmd, "measure") || eq(cmd, "sweep")) perceive(a);
    else reject(a, "UNKNOWN_COMMAND", "Unknown command %s", cmd);
}

json_t *execute(Session *s, const char *cmd, json_t *args, bool record) {
    History *h = s->history;
    Action a = {.s = s, .cmd = cmd, .args = args, .id = ++s->next_id,
        .start = scry_monotonic_ns(), .data = json_object(), .deltas = json_array(),
        .findings = json_array(), .finding_start = h->reported};
    s->executing++;
    uint64_t parent = s->active;
    s->active = a.id;
    bool guarded = false;
    if (current.bad_token) {
        reject(&a, "INVALID_ARGUMENT", "auth_token must be a printable token without quotes, spaces or control characters");
        guarded = true;
    } else guarded = glass_scope(s, cmd, args) && !glass_caller_trusted(&a);
    json_t *step = !guarded && is_mutation(cmd) && s->state == RUNNING ? journal_step(&a) : NULL;
    if (step) s->last_action = a.id;
    if (!guarded) route(&a, step);
    if (s->state == RUNNING) {
        probe_drain(s);
        check_crash(s);
        if (s->state == CRASHED) {
            const char *code = host_stop_code(s);
            if (code) reject(&a, code, "%s", s->host_termination_msg);
            else reject(&a, "TARGET_CRASH", "Target exited during %s", cmd);
        }
        if (s->world && (step || eq(cmd, "world.show") || eq(cmd, "see") || eq(cmd, "verdict") ||
                         eq(cmd, "status") || eq(cmd, "look"))) cached_observations(&a);
    }
    if (s->state == CRASHED && s->exit_info) json_object_set(a.data, "exit", s->exit_info);
    if (!history_read(cmd) || a.error) collect_findings(&a, a.finding_start, 0);
    if (step) journal_finish(&a, step, record);
    if (a.error) {
        const char *ref = str(args, "ref", "");
        snprintf(a.summary, sizeof(a.summary), "REFUSED %s%s%s (%s)", cmd, *ref ? " " : "", ref,
                 str(a.error, "code", "ERROR"));
    } else if (!*a.summary) COPY(a.summary, cmd);
    uint64_t now = scry_monotonic_ns();
    if (!eq(cmd, "ping") && !eq(cmd, "shutdown")) s->last_activity = now;
    s->active = s->executing > 1 ? parent : s->last_action;
    s->executing--;
    trim_utf8(a.summary);
    json_decref(a.ambient);
    json_t *result = json_pack("{s:s,s:s,s:I,s:I,s:I,s:s,s:o,s:o,s:o,s:o}",
        "cmd", cmd, "session", s->name, "action_id", (json_int_t)a.id, "generation", (json_int_t)s->generation,
        "duration_us", (json_int_t)((now - a.start) / 1000), "summary", a.summary, "deltas", a.deltas,
        "findings", a.findings, "fidelity", a.ledger ? a.ledger : fidelity(s), "data", a.data);
    return json_pack("{s:i,s:b,s:o,s:o}", "v", SCRY_IPC_VERSION, "ok", !a.error,
                     "error", a.error ? a.error : json_null(), "result", result);
}

static bool take_token(json_t *args) {
    json_t *value = GET(args, "auth_token");
    if (!value) return true;
    const char *text = json_string_value(value);
    bool ok = text && scry_secret_valid(text) && strlen(text) < sizeof(current.token);
    if (ok) {
        memcpy(current.token, text, strlen(text) + 1);
        current.has_token = true;
    }
    scry_secret_zero_json(args, "auth_token");
    return ok;
}

static void drop_token(void) {
    scry_secret_zero(current.token, sizeof(current.token));
    current.has_token = false;
    current.bad_token = false;
}

json_t *dispatch(json_t *request, const Caller *caller) {
    const char *name = str(request, "session", SCRY_DEFAULT_SESSION_NAME);
    json_t *args = GET(request, "args");
    drop_token();
    current.caller = caller;
    current.bad_token = json_is_object(args) && !take_token(args);
    bool valid = integer(request, "v", 0) == SCRY_IPC_VERSION &&
                 json_is_integer(GET(request, "id")) && *name && strlen(name) <= SCRY_MAX_PATH &&
                 *str(request, "cmd", "") && json_string_length(GET(request, "cmd")) < 64 &&
                 (!GET(request, "protocol") || eq(str(request, "protocol", NULL), SCRY_IPC_PROTOCOL_NAME)) &&
                 (!GET(request, "session") || json_is_string(GET(request, "session"))) &&
                 (!args || json_is_object(args));
    const char *cmd = valid ? str(request, "cmd", "") : "";
    if (!valid) name = SCRY_DEFAULT_SESSION_NAME;
    Session *s = valid ? session_find(name) : NULL;
    if (!s) s = session_new(name);
    if (!s) return NULL;
    json_t *empty = args ? NULL : json_object();
    json_t *reply = execute(s, cmd, args ? args : empty, true);
    PUT(reply, "id", json_integer(integer(request, "id", 0)));
    json_decref(empty);
    drop_token();
    current.caller = NULL;
    if (s != session_find(name)) session_free(s);
    session_prune();
    return reply;
}

void batch(Action *a) {
    json_t *commands = GET(a->args, "commands");
    if (!json_is_array(commands)) {
        reject(a, "INVALID_ARGUMENT", "Expected commands array");
        return;
    }
    json_t *results = json_array();
    PUT(a->data, "results", results);
    size_t i, failed = 0;
    json_t *entry;
    json_array_foreach(commands, i, entry) {
        const char *cmd = str(entry, "cmd", "");
        if (!*cmd || strlen(cmd) >= 64 || eq(cmd, "do") || !json_is_object(GET(entry, "args"))) {
            reject(a, "INVALID_COMMAND", "Invalid batch command %zu", i + 1);
            failed++;
            break;
        }
        json_t *reply = execute(a->s, cmd, GET(entry, "args"), true);
        PUT(reply, "id", json_integer((json_int_t)i + 1));
        json_array_append_new(results, reply);
        bool unsuccessful = !flag(reply, "ok");
        size_t j;
        json_t *finding;
        json_array_foreach(GET(GET(reply, "result"), "findings"), j, finding) {
            if (eq(str(finding, "severity", ""), "fail")) unsuccessful = true;
        }
        if (unsuccessful) {
            failed++;
            reject(a, "BATCH_FAILED", "Command %zu (%s): %s", i + 1, cmd,
                   str(GET(reply, "error"), "message", "FAIL finding"));
            if (!flag(a->args, "continue_on_error")) break;
        }
        if (stopping) break;
    }
    PUT(a->data, "executed", json_integer((json_int_t)json_array_size(results)));
    PUT(a->data, "failed", json_integer((json_int_t)failed));
    PUT(a->data, "total", json_integer((json_int_t)json_array_size(commands)));
}
