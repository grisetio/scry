#include "daemon.h"

#include <sys/socket.h>
#include <sys/un.h>

void probe_disconnect(Session *s) {
    if (s->probe >= 0) close(s->probe);
    s->probe = -1;
    free(s->line.bytes);
    s->line = (Line){0};
}

static bool async_frame(Session *s, json_t *frame) {
    const char *type = str(frame, "type", "");
    if (integer(frame, "v", 0) != SCRY_IPC_VERSION) return false;
    if ((GET(frame, "action_id") && integer(frame, "action_id", -1) < 0) ||
        (GET(frame, "generation") && integer(frame, "generation", -1) < 0) ||
        integer(frame, "generation", 0) > UINT32_MAX) return false;
    if ((eq(type, "event") && str(GET(frame, "event"), "kind", NULL)) ||
        (eq(type, "finding") && GET(GET(frame, "finding"), "code")) ||
        (eq(type, "observation") && str(frame, "key", NULL) && GET(frame, "value"))) {
        ingest(s, frame);
        return true;
    }
    return false;
}

void probe_drain(Session *s) {
    for (size_t i = 0; i < EVENT_CAP && s->probe >= 0; i++) {
        json_t *frame;
        int rc = receive_json(s->probe, &s->line, &frame);
        if (!rc) break;
        if (rc < 0 || !async_frame(s, frame)) probe_disconnect(s);
        json_decref(frame);
    }
}

static int ready(Session *s, int fd, short events, uint64_t deadline) {
    for (;;) {
        int rc = wait_ready(fd, events, deadline);
        if (rc) return rc;
        if (child_exited(s) || glass_exited(s)) return -1;
        session_tick(s);
    }
}

bool probe_hello(Action *a, int listener) {
    Session *s = a->s;
    uint64_t deadline = scry_monotonic_ns() + (uint64_t)s->timeout_ms * NS_PER_MS;
    json_t *frame = NULL;
    bool had_glass = s->glass_pid > 0;
    while (!child_exited(s) && !(had_glass && (s->glass_pid <= 0 || glass_exited(s)))) {
        int fd = s->probe < 0 ? listener : s->probe;
        if (ready(s, fd, POLLIN, deadline) < 0) break;
        if (s->probe < 0) {
            s->probe = accept_peer(listener);
            if (s->probe < 0 && errno != EAGAIN && errno != EINTR) break;
            continue;
        }
        int rc = receive_json(fd, &s->line, &frame);
        if (!rc) continue;
        const char *stage = str(frame, "stage", NULL);
        const char *host = str(frame, "host", "local");
        json_int_t caps = integer(frame, "capabilities", -1);
        json_int_t hz = integer(frame, "nominal_hz", -1);
        bool glass_peer_ok = true;
        if (had_glass) {
            pid_t peer_pid = 0;
            socklen_t peer_len = sizeof(peer_pid);
            if (getsockopt(s->probe, SOL_LOCAL, LOCAL_PEERPID, &peer_pid, &peer_len) != 0 ||
                peer_pid != s->glass_pid || integer(frame, "glass_pid", -1) != (json_int_t)s->glass_pid)
                glass_peer_ok = false;
        }
        if (rc != 1 || !glass_peer_ok || integer(frame, "v", 0) != SCRY_IPC_VERSION ||
            !eq(str(frame, "type", ""), "hello") ||
            (GET(frame, "protocol") && !eq(str(frame, "protocol", NULL), SCRY_PROBE_PROTOCOL_NAME)) ||
            integer(frame, "pid", -1) != s->pid || !str(frame, "bundle_id", NULL) ||
            (GET(frame, "host") && !json_is_string(GET(frame, "host"))) ||
            (!eq(host, "local") && !(eq(stage, "glass") && eq(host, "vm"))) ||
            (!eq(stage, "layout") && !eq(stage, "glass")) ||
            caps < 0 || caps > UINT32_MAX || hz < 0 || hz > INT_MAX || number(frame, "backing_scale", 0) <= 0) {
            json_decref(frame);
            reject(a, "INVALID_HELLO", "Invalid scry-probe v1 hello");
            return false;
        }
        s->hello = frame;
        ScryFidelityLedger *l = &s->ledger;
        *l = (ScryFidelityLedger){.time_source = SCRY_TIME_WALL};
        if (eq(stage, "glass")) {
            l->stage = eq(str(frame, "host", "local"), "vm") ? SCRY_STAGE_GLASS_VM : SCRY_STAGE_GLASS_HOST;
            l->input_path = SCRY_INPUT_HID;
            l->capture_path = hz >= 120 ? SCRY_CAPTURE_DISPLAY_120 : SCRY_CAPTURE_DISPLAY_60;
        }
        l->backing_scale = number(frame, "backing_scale", 1);
        l->nominal_hz = (uint32_t)integer(frame, "nominal_hz", 0);
        s->advertised = (uint32_t)caps;
        reconcile_glass_fidelity(s, GET(frame, "fidelity"));
        return true;
    }
    if (had_glass && s->glass_pid <= 0) {
        json_t *tail = read_tail(s->glass_log);
        const char *msg = json_string_value(tail);
        reject(a, "STAGE_UNAVAILABLE", "scry-glassd exited before hello: %s", msg && *msg ? msg : "glass backend exited");
        json_decref(tail);
    } else if (child_exited(s)) reject(a, "TARGET_EXITED", "Target exited before probe hello");
    else reject(a, "HANDSHAKE_TIMEOUT", "No probe hello within %d ms", s->timeout_ms);
    return false;
}

static bool send_request(Session *s, uint64_t action, const char *op, json_t *params, uint64_t deadline) {
    json_t *req = json_pack("{s:i,s:I,s:s,s:I,s:O}", "v", SCRY_IPC_VERSION,
                            "id", (json_int_t)++s->request_id, "op", op,
                            "action_id", (json_int_t)action, "params", params);
    char *bytes = json_dumps(req, JSON_COMPACT);
    json_decref(req);
    if (!bytes) return false;
    size_t length = strlen(bytes), offset = 0;
    bytes[length++] = '\n';
    while (length <= SCRY_MAX_LINE_BYTES + 1 && offset < length) {
        if (ready(s, s->probe, POLLOUT, deadline) < 0) break;
        ssize_t n = write(s->probe, bytes + offset, length - offset);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        if (n <= 0) break;
        offset += (size_t)n;
    }
    free(bytes);
    return offset == length;
}

void probe_quit(Session *s) {
    if (s->probe < 0 || stopping) return;
    json_t *empty = json_object();
    bool sent = send_request(s, s->active, SCRY_PROBE_OP_QUIT, empty, scry_monotonic_ns() + 10 * NS_PER_MS);
    json_decref(empty);
    uint64_t deadline = scry_monotonic_ns() + 150 * NS_PER_MS;
    while (sent && s->probe >= 0 && !child_exited(s) && scry_monotonic_ns() < deadline) {
        struct pollfd p = {.fd = s->probe, .events = POLLIN};
        if (poll(&p, 1, 10) <= 0) continue;
        json_t *frame = NULL;
        int rc = receive_json(s->probe, &s->line, &frame);
        if (rc < 0) break;
        if (!rc) continue;
        bool reply = integer(frame, "id", -1) == (json_int_t)s->request_id;
        if (!reply) async_frame(s, frame);
        json_decref(frame);
        if (reply) break;
    }
}

json_t *probe_optional(Action *a, const char *op, json_t *params) {
    Session *s = a->s;
    Support *support = eq(op, SCRY_PROBE_OP_LOOK) ? &s->look : eq(op, SCRY_PROBE_OP_METRICS) ? &s->metrics : NULL;
    if (a->error || (support && *support == UNSUPPORTED) || s->probe < 0) return NULL;
    json_t *result = probe_call(a, op, params);
    if (result) {
        if (support) *support = SUPPORTED;
        return result;
    }
    const char *code = str(a->error, "code", "");
    if (eq(code, "TARGET_CRASH") || eq(code, "PROBE_TIMEOUT") || eq(code, "PROBE_DISCONNECTED") ||
        eq(code, "PROBE_PROTOCOL")) return NULL;
    if (support && (eq(code, "UNSUPPORTED") || eq(code, "UNKNOWN_OP") || eq(code, "NOT_SUPPORTED")))
        *support = UNSUPPORTED;
    json_decref(a->error);
    a->error = NULL;
    return NULL;
}

json_t *probe_call(Action *a, const char *op, json_t *params) {
    return probe_call_timeout(a, op, params, a->s->timeout_ms);
}

json_t *probe_call_timeout(Action *a, const char *op, json_t *params, int timeout_ms) {
    Session *s = a->s;
    int budget = timeout_ms > 0 ? timeout_ms : s->timeout_ms;
    uint64_t deadline = scry_monotonic_ns() + (uint64_t)budget * NS_PER_MS;
    json_t *empty = params ? NULL : json_object();
    bool sent = s->probe >= 0 && send_request(s, a->id, op, params ? params : empty, deadline);
    json_decref(empty);
    while (sent && ready(s, s->probe, POLLIN, deadline) > 0) {
        json_t *frame = NULL;
        int rc = receive_json(s->probe, &s->line, &frame);
        if (rc < 0) break;
        if (!rc) continue;
        if (async_frame(s, frame)) {
            json_decref(frame);
            continue;
        }
        if (integer(frame, "v", 0) != SCRY_IPC_VERSION ||
            (GET(frame, "type") && !eq(str(frame, "type", ""), "reply")) ||
            (GET(frame, "action_id") && integer(frame, "action_id", -1) != (json_int_t)a->id) ||
            integer(frame, "id", -1) != (json_int_t)s->request_id ||
            !json_is_boolean(GET(frame, "ok"))) {
            json_decref(frame);
            reject(a, "PROBE_PROTOCOL", "Invalid or uncorrelated %s reply", op);
            probe_disconnect(s);
            return NULL;
        }
        json_t *result = NULL;
        if (!flag(frame, "ok")) {
            json_t *error = GET(frame, "error");
            reject(a, str(error, "code", "PROBE_ERROR"), "%s",
                   str(error, "message", str(frame, "error", "Probe rejected operation")));
        } else if (GET(frame, "data") && !json_is_null(GET(frame, "data")) &&
                   !json_is_object(GET(frame, "data"))) {
            reject(a, "PROBE_PROTOCOL", "Invalid data in %s reply", op);
        } else {
            result = json_is_object(GET(frame, "data")) ? json_incref(GET(frame, "data")) : json_object();
            reconcile_glass_fidelity(s, GET(result, "fidelity"));
        }
        json_decref(frame);
        return result;
    }
    probe_disconnect(s);
    bool exited = child_exited(s);
    if (!exited && scry_monotonic_ns() < deadline) {
        uint64_t grace = scry_monotonic_ns() + 20 * NS_PER_MS;
        while (!exited && scry_monotonic_ns() < grace) {
            poll(NULL, 0, 1);
            exited = child_exited(s);
        }
    }
    if (exited) reject(a, "TARGET_CRASH", "Target exited during %s", op);
    else if (scry_monotonic_ns() >= deadline) reject(a, "PROBE_TIMEOUT", "Timed out waiting for %s", op);
    else reject(a, "PROBE_DISCONNECTED", "Probe disconnected during %s", op);
    return NULL;
}
