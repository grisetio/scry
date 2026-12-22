#include "daemon.h"

#include <sys/socket.h>

#define HOST_OPEN_SLACK_MS 15000ULL
#define HOST_RELOAD_TIMEOUT_MS 15000ULL
#define HOST_ATTACH_SLACK_MS 5000ULL

const char *host_attach_mode(json_t *options) {
    return eq(str(options, "probe_dylib", ""), SCRY_PROBE_DYLIB_NONE) ? "blackbox" : "greybox";
}

const char *host_sandbox_mode(json_t *options) {
    if (eq(host_attach_mode(options), "blackbox")) return "none";
    return eq(str(options, "sandbox_mode", "deny-default"), "observe") ? "observe" : "deny-default";
}

const char *host_stop_code(Session *s) {
    return *s->host_termination_code ? s->host_termination_code : NULL;
}

void host_frame(Session *s, json_t *frame) {
    const char *code = str(frame, "reason_code", "");
    COPY(s->host_termination_code, *code ? code : SCRY_GLASS_ERR_HOST_DISCONNECTED);
    COPY(s->host_termination_msg, str(frame, "message", "Scry.app terminated the Glass session"));
}

static bool host_send(Action *a, int fd, uint64_t id, const char *op, json_t *params, const char *secret,
                      uint64_t deadline) {
    json_t *req = json_pack("{s:i,s:I,s:s,s:O}", "v", 1, "id", (json_int_t)id, "op", op, "params", params);
    char *text = req ? json_dumps(req, JSON_COMPACT) : NULL;
    json_decref(req);
    if (!text) {
        reject(a, "ENCODE_ERROR", "Cannot encode %s", op);
        return false;
    }
    char *wire = text;
    if (secret && *secret) {
        wire = scry_json_splice_secret(text, "auth_token", secret);
        free(text);
        if (!wire) {
            reject(a, "INVALID_ARGUMENT", "Authorization token has invalid characters or length");
            return false;
        }
    }
    size_t length = strlen(wire), offset = 0;
    char *line = malloc(length + 1);
    if (line) memcpy(line, wire, length);
    scry_secret_zero(wire, length);
    free(wire);
    if (!line) {
        reject(a, "ENCODE_ERROR", "Cannot frame %s", op);
        return false;
    }
    line[length++] = '\n';
    while (offset < length) {
        int rc = wait_ready(fd, POLLOUT, deadline);
        if (rc < 0) break;
        if (!rc) continue;
        ssize_t n = write(fd, line + offset, length - offset);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        if (n <= 0) break;
        offset += (size_t)n;
    }
    scry_secret_zero(line, length);
    free(line);
    if (offset != length) {
        reject(a, SCRY_GLASS_ERR_HOST_DISCONNECTED, "Cannot send %s to Scry.app", op);
        return false;
    }
    return true;
}

static json_t *host_await(Action *a, int fd, Line *line, uint64_t id, const char *op, uint64_t deadline, bool adopted,
                          bool watch_target) {
    Session *s = a->s;
    for (;;) {
        if (watch_target && child_exited(s)) {
            reject(a, "TARGET_EXITED", "Target exited before Scry.app completed %s", op);
            return NULL;
        }
        int ready = wait_ready(fd, POLLIN, deadline);
        if (ready < 0) {
            reject(a, "HOST_TIMEOUT", "Scry.app did not answer %s in time", op);
            return NULL;
        }
        if (!ready) {
            session_tick(s);
            continue;
        }
        json_t *frame = NULL;
        int rc = receive_json(fd, line, &frame);
        if (!rc) continue;
        if (rc < 0) {
            if (adopted) {
                probe_lost(s);
                reject(a, *s->host_termination_code ? s->host_termination_code : SCRY_GLASS_ERR_HOST_DISCONNECTED,
                       "%s", *s->host_termination_msg ? s->host_termination_msg : "Scry.app closed the connection");
            } else {
                reject(a, SCRY_GLASS_ERR_HOST_DISCONNECTED, "Scry.app closed the connection during %s", op);
            }
            return NULL;
        }
        if (!json_is_object(frame)) {
            json_decref(frame);
            reject(a, "HOST_PROTOCOL", "Scry.app sent invalid JSON during %s", op);
            return NULL;
        }
        if (eq(str(frame, "type", ""), "host_terminated")) {
            const char *code = str(frame, "reason_code", SCRY_GLASS_ERR_HOST_DISCONNECTED);
            if (adopted) host_frame(s, frame);
            reject(a, *code ? code : SCRY_GLASS_ERR_HOST_DISCONNECTED, "%s",
                   str(frame, "message", "Scry.app terminated the session"));
            json_decref(frame);
            return NULL;
        }
        if (integer(frame, "id", -1) == (json_int_t)id && json_is_boolean(GET(frame, "ok"))) {
            json_t *data = NULL;
            if (!flag(frame, "ok")) {
                json_t *error = GET(frame, "error");
                reject(a, str(error, "code", "HOST_ERROR"), "%s", str(error, "message", "Scry.app rejected the request"));
            } else if (GET(frame, "data") && !json_is_null(GET(frame, "data")) && !json_is_object(GET(frame, "data"))) {
                reject(a, "HOST_PROTOCOL", "Scry.app sent invalid data for %s", op);
            } else {
                data = json_is_object(GET(frame, "data")) ? json_incref(GET(frame, "data")) : json_object();
            }
            json_decref(frame);
            return data;
        }
        if (adopted && async_frame(s, frame)) {
            json_decref(frame);
            continue;
        }
        json_decref(frame);
        reject(a, "HOST_PROTOCOL", "Scry.app sent an uncorrelated frame during %s", op);
        return NULL;
    }
}

static bool probe_socket_valid(json_t *data, const char *attach) {
    const char *path = str(data, "probe_socket", "");
    if (eq(attach, "blackbox")) return !*path;
    return *path == '/' && strlen(path) < SCRY_GLASS_HOST_SUN_PATH_CAP;
}

bool host_prelaunch(Action *a, json_t *options, int *fd_out, Line *line_out, json_t **ready_out) {
    Session *s = a->s;
    *fd_out = -1;
    *line_out = (Line){0};
    *ready_out = NULL;
    if (!glass_caller_trusted(a)) return false;
    ScryAppInstall app;
    scry_app_discover(NULL, &app);
    ScryHostConn conn;
    scry_host_conn_init(&conn);
    scry_host_connect(&conn, &app, SCRY_HOST_CONNECT_TIMEOUT_MS);
    char code[SCRY_HOST_CODE_CAP], msg[SCRY_HOST_MSG_CAP];
    json_t *status = NULL;
    if (!scry_host_verify_status(&conn, &app, "daemon", &status, code, sizeof(code), msg, sizeof(msg))) {
        json_decref(status);
        scry_host_close(&conn);
        reject(a, code, "%s", msg);
        return false;
    }
    json_decref(status);
    ScryPeerIdentity first = conn.peer;
    scry_host_close(&conn);
    scry_host_connect(&conn, &app, SCRY_HOST_CONNECT_TIMEOUT_MS);
    if (!scry_host_require_trusted(&conn, &app, code, sizeof(code), msg, sizeof(msg))) {
        scry_host_close(&conn);
        reject(a, code, "%s", msg);
        return false;
    }
    if (conn.peer.pid != first.pid || conn.peer.start_tvsec != first.start_tvsec ||
        conn.peer.start_tvusec != first.start_tvusec) {
        scry_host_close(&conn);
        reject(a, SCRY_GLASS_ERR_HOST_INSTALLATION_MISMATCH,
               "glass-host.sock changed owner between host.status and session.open (pid %d then %d)", (int)first.pid,
               (int)conn.peer.pid);
        return false;
    }
    int fd = scry_host_take_fd(&conn);
    const char *attach = host_attach_mode(options);
    json_int_t ttl = integer(options, "ttl_ms", (json_int_t)SCRY_GLASS_HOST_DEFAULT_TTL_MS);
    if (ttl <= 0 || (uint64_t)ttl > SCRY_GLASS_HOST_MAX_TTL_MS) ttl = (json_int_t)SCRY_GLASS_HOST_MAX_TTL_MS;
    json_int_t wait = integer(options, "auth_wait_ms", (json_int_t)SCRY_GLASS_HOST_AUTH_WAIT_MS);
    if (wait < 0 || (uint64_t)wait > SCRY_GLASS_HOST_MAX_TTL_MS) wait = (json_int_t)SCRY_GLASS_HOST_AUTH_WAIT_MS;
    char label[SCRY_MAX_TEXT];
    snprintf(label, sizeof(label), "scryd session %s", s->name);
    json_t *params = scry_host_base_params(NULL);
    PUT(params, "session", json_string(s->name));
    PUT(params, "target_binary", json_string(str(options, "binary", "")));
    PUT(params, "attach_mode", json_string(attach));
    PUT(params, "sandbox_mode", json_string(host_sandbox_mode(options)));
    PUT(params, "evidence_dir", json_string(s->evidence));
    PUT(params, "ttl_ms", json_integer(ttl));
    PUT(params, "opt_in_host_lease", json_true());
    PUT(params, "non_interactive", json_boolean(flag(options, "non_interactive")));
    PUT(params, "auth_wait_ms", json_integer(wait));
    PUT(params, "caller_label", json_string(label));
    Line line = {0};
    uint64_t id = ++s->request_id;
    uint64_t deadline = scry_monotonic_ns() + ((uint64_t)wait + HOST_OPEN_SLACK_MS) * NS_PER_MS;
    bool sent = host_send(a, fd, id, "session.open", params, request_auth_token(), deadline);
    json_decref(params);
    json_t *ready = sent ? host_await(a, fd, &line, id, "session.open", deadline, false, false) : NULL;
    if (ready && (!eq(str(ready, "status", ""), "ready") || !probe_socket_valid(ready, attach))) {
        reject(a, "HOST_PROTOCOL", "Scry.app session.ready is malformed for %s attach", attach);
        json_decref(ready);
        ready = NULL;
    }
    if (!ready) {
        close(fd);
        free(line.bytes);
        return false;
    }
    *fd_out = fd;
    *line_out = line;
    *ready_out = ready;
    return true;
}

static json_t *host_record(json_t *ready, json_t *options) {
    json_t *info = json_pack("{s:s,s:s,s:s,s:s,s:s,s:s}", "owner", "Scry.app", "attach_mode", host_attach_mode(options),
                             "sandbox_mode", host_sandbox_mode(options), "probe_socket", str(ready, "probe_socket", ""),
                             "grant_id", str(ready, "grant_id", ""), "grant_kind", str(ready, "grant_kind", ""));
    const char *keys[] = {"glass_pid", "lease", "tcc", "display"};
    for (size_t i = 0; i < COUNT(keys); i++) {
        if (GET(ready, keys[i])) json_object_set(info, keys[i], GET(ready, keys[i]));
    }
    PUT(info, "sandbox_enforced", json_null());
    return info;
}

void host_adopt(Session *s, int fd, Line *line, json_t *ready, json_t *options) {
    s->probe = fd;
    free(s->line.bytes);
    s->line = *line;
    *line = (Line){0};
    s->glass_host_owned = true;
    COPY(s->host_probe_socket, str(ready, "probe_socket", ""));
    json_t *prior = s->host_info;
    s->host_info = host_record(ready, options);
    if (prior && GET(prior, "reloads")) PUT(s->host_info, "reloads", json_integer(integer(prior, "reloads", 0) + 1));
    else if (prior) PUT(s->host_info, "reloads", json_integer(1));
    json_decref(prior);
    json_decref(ready);
}

bool host_begin_reload(Action *a, json_t *options, json_t **ready_out) {
    Session *s = a->s;
    *ready_out = NULL;
    if (!glass_caller_trusted(a)) return false;
    const char *attach = host_attach_mode(options);
    json_t *params = json_pack("{s:s,s:s,s:s}", "target_binary", str(options, "binary", ""), "attach_mode", attach,
                               "sandbox_mode", host_sandbox_mode(options));
    uint64_t id = ++s->request_id;
    uint64_t deadline = scry_monotonic_ns() + HOST_RELOAD_TIMEOUT_MS * NS_PER_MS;
    bool sent = host_send(a, s->probe, id, "session.begin_reload", params, NULL, deadline);
    json_decref(params);
    json_t *ready = sent ? host_await(a, s->probe, &s->line, id, "session.begin_reload", deadline, true, false) : NULL;
    if (ready && (!eq(str(ready, "status", ""), "reload_ready") || !probe_socket_valid(ready, attach))) {
        reject(a, "HOST_PROTOCOL", "Scry.app reload.ready is malformed for %s attach", attach);
        json_decref(ready);
        ready = NULL;
    }
    if (!ready) return false;
    json_t *info = s->host_info;
    if (info) {
        const char *keys[] = {"grant_id", "grant_kind", "glass_pid", "lease", "tcc", "display"};
        for (size_t i = 0; i < COUNT(keys); i++) {
            if (!GET(ready, keys[i]) && GET(info, keys[i])) json_object_set(ready, keys[i], GET(info, keys[i]));
        }
    }
    *ready_out = ready;
    return true;
}

bool host_attach(Action *a) {
    Session *s = a->s;
    json_t *params = json_pack("{s:i,s:i}", "pid", (int)s->pid, "timeout_ms", s->timeout_ms);
    uint64_t id = ++s->request_id;
    uint64_t deadline = scry_monotonic_ns() + ((uint64_t)s->timeout_ms + HOST_ATTACH_SLACK_MS) * NS_PER_MS;
    bool sent = host_send(a, s->probe, id, "session.attach_target", params, NULL, deadline);
    json_decref(params);
    json_t *attached = sent ? host_await(a, s->probe, &s->line, id, "session.attach_target", deadline, false, true) : NULL;
    if (!attached) return false;
    if (!eq(str(attached, "status", ""), "attached") || integer(attached, "pid", -1) != (json_int_t)s->pid) {
        json_decref(attached);
        reject(a, "HOST_PROTOCOL", "Scry.app attached a different target than pid %d", (int)s->pid);
        return false;
    }
    if (json_is_boolean(GET(attached, "sandbox_enforced")))
        json_object_set(s->host_info, "sandbox_enforced", GET(attached, "sandbox_enforced"));
    json_decref(attached);
    for (;;) {
        if (child_exited(s)) {
            reject(a, "TARGET_EXITED", "Target exited before the Scry.app hello");
            return false;
        }
        int ready = wait_ready(s->probe, POLLIN, deadline);
        if (ready < 0) {
            reject(a, "HANDSHAKE_TIMEOUT", "No Scry.app hello within %d ms", s->timeout_ms);
            return false;
        }
        if (!ready) {
            session_tick(s);
            continue;
        }
        json_t *frame = NULL;
        int rc = receive_json(s->probe, &s->line, &frame);
        if (!rc) continue;
        if (rc < 0) {
            reject(a, SCRY_GLASS_ERR_HOST_DISCONNECTED, "Scry.app closed the connection before hello");
            return false;
        }
        if (eq(str(frame, "type", ""), "host_terminated")) {
            host_frame(s, frame);
            json_decref(frame);
            reject(a, s->host_termination_code, "%s", s->host_termination_msg);
            return false;
        }
        if (json_is_boolean(GET(frame, "sandbox_enforced")))
            json_object_set(s->host_info, "sandbox_enforced", GET(frame, "sandbox_enforced"));
        return accept_hello(a, frame);
    }
}

json_t *host_sandbox_json(Session *s) {
    json_t *info = s->host_info;
    const char *attach = str(info, "attach_mode", "");
    json_t *enforced = GET(info, "sandbox_enforced");
    const char *note;
    json_t *value;
    if (eq(attach, "blackbox")) {
        value = json_false();
        note = "black-box session: no libscry_probe is injected, so the effect sandbox is not enforced; only the "
               "CFFIXED_USER_HOME/HOME isolation set by scryd at spawn applies";
    } else if (json_is_boolean(enforced)) {
        value = json_incref(enforced);
        note = json_is_true(enforced) ? "grey-box probe sandbox verified by Scry.app at attach (hello.sandbox_enforced)"
                                      : "grey-box probe reported the effect sandbox is NOT enforced";
    } else {
        value = json_null();
        note = "Scry.app did not report sandbox_enforced; the probe effect sandbox is unverified";
    }
    return json_pack("{s:s,s:s,s:o,s:s}", "attach_mode", attach, "sandbox_mode", str(info, "sandbox_mode", ""),
                     "enforced", value, "note", note);
}
