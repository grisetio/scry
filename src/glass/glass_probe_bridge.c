#include "glass_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/ucred.h>
#include <sys/un.h>
#include <unistd.h>

#define LINE_CHUNK 65536u

static int remaining_ms(uint64_t deadline) {
    uint64_t now = scry_glass_now_monotonic_ns();
    if (now >= deadline) return 0;
    uint64_t ms = (deadline - now + 999999ULL) / 1000000ULL;
    return ms > 60000 ? 60000 : (int)ms;
}

static uint64_t deadline_after(int timeout_ms) {
    return scry_glass_now_monotonic_ns() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 0) * 1000000ULL;
}

static int set_flags(int fd) {
    int one = 1;
    int fl = fcntl(fd, F_GETFL);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) return -errno;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    return 0;
}

void scry_glass_linebuf_free(ScryGlassLineBuf *lb) {
    if (!lb) return;
    free(lb->buf);
    lb->buf = NULL;
    lb->len = lb->cap = 0;
}

int scry_glass_linebuf_take(ScryGlassLineBuf *lb, char **line_out, size_t *len_out) {
    *line_out = NULL;
    *len_out = 0;
    if (!lb->buf || lb->len == 0) return 0;
    char *nl = memchr(lb->buf, '\n', lb->len);
    if (!nl) return 0;
    size_t n = (size_t)(nl - lb->buf);
    char *line = malloc(n + 1);
    if (!line) return -ENOMEM;
    memcpy(line, lb->buf, n);
    line[n] = '\0';
    memmove(lb->buf, nl + 1, lb->len - n - 1);
    lb->len -= n + 1;
    *line_out = line;
    *len_out = n;
    return 1;
}

int scry_glass_linebuf_fill(int fd, ScryGlassLineBuf *lb, size_t max_bytes) {
    if (lb->len >= max_bytes + 1) return -E2BIG;
    if (lb->cap - lb->len < LINE_CHUNK) {
        size_t cap = lb->cap ? lb->cap * 2 : LINE_CHUNK * 2;
        while (cap - lb->len < LINE_CHUNK) cap *= 2;
        if (cap > max_bytes + LINE_CHUNK * 2) cap = max_bytes + LINE_CHUNK * 2;
        char *buf = realloc(lb->buf, cap);
        if (!buf) return -ENOMEM;
        lb->buf = buf;
        lb->cap = cap;
    }
    ssize_t n = read(fd, lb->buf + lb->len, lb->cap - lb->len);
    if (n < 0) return (errno == EAGAIN || errno == EINTR) ? -EAGAIN : -errno;
    if (n == 0) return 0;
    lb->len += (size_t)n;
    return (int)n;
}

static int read_line_impl(int fd, ScryGlassLineBuf *lb, size_t max_bytes, int timeout_ms, int cancel_fd, char **line_out, size_t *len_out) {
    uint64_t deadline = deadline_after(timeout_ms);
    for (;;) {
        int rc = scry_glass_linebuf_take(lb, line_out, len_out);
        if (rc != 0) return rc;
        if (lb->len > max_bytes) return -E2BIG;
        struct pollfd p[2] = {{fd, POLLIN, 0}, {cancel_fd, POLLIN, 0}};
        nfds_t n = cancel_fd >= 0 ? 2 : 1;
        int wait = remaining_ms(deadline);
        int pr = poll(p, n, wait);
        if (pr < 0 && errno == EINTR) continue;
        if (pr < 0) return -errno;
        if (n == 2 && (p[1].revents & (POLLIN | POLLHUP | POLLERR))) return -ECANCELED;
        if (pr == 0) return timeout_ms == 0 ? 0 : -ETIMEDOUT;
        rc = scry_glass_linebuf_fill(fd, lb, max_bytes);
        if (rc == 0) return -EPIPE;
        if (rc < 0 && rc != -EAGAIN) return rc;
    }
}

int scry_glass_read_line(int fd, ScryGlassLineBuf *lb, size_t max_bytes, int timeout_ms, char **line_out, size_t *len_out) {
    return read_line_impl(fd, lb, max_bytes, timeout_ms, -1, line_out, len_out);
}

int scry_glass_peek_line(int fd, size_t max_bytes, char **line_out, size_t *len_out) {
    *line_out = NULL;
    *len_out = 0;
    size_t cap = 4096;
    char *buf = NULL;
    for (;;) {
        char *next = realloc(buf, cap);
        if (!next) {
            free(buf);
            return -ENOMEM;
        }
        buf = next;
        ssize_t n = recv(fd, buf, cap, MSG_PEEK);
        if (n < 0) {
            int e = errno;
            free(buf);
            return (e == EAGAIN || e == EINTR) ? -EAGAIN : -e;
        }
        if (n == 0) {
            free(buf);
            return 0;
        }
        char *nl = memchr(buf, '\n', (size_t)n);
        size_t len = nl ? (size_t)(nl - buf) : (size_t)n;
        if (len > max_bytes) {
            free(buf);
            return -E2BIG;
        }
        if (nl) {
            buf[len] = '\0';
            *line_out = buf;
            *len_out = len;
            return 1;
        }
        if ((size_t)n < cap) {
            free(buf);
            return -EAGAIN;
        }
        cap *= 2;
    }
}

int scry_glass_consume_bytes(int fd, size_t len) {
    char sink[4096];
    while (len > 0) {
        ssize_t n = recv(fd, sink, len < sizeof(sink) ? len : sizeof(sink), 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n == 0 ? -EPIPE : -errno;
        len -= (size_t)n;
    }
    return 0;
}

int scry_glass_write_all(int fd, const char *bytes, size_t len, int timeout_ms) {
    uint64_t deadline = deadline_after(timeout_ms);
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, bytes + off, len - off);
        if (n > 0) {
            off += (size_t)n;
            continue;
        }
        if (n < 0 && errno != EAGAIN && errno != EINTR) return -errno;
        int wait = remaining_ms(deadline);
        if (wait == 0) return -ETIMEDOUT;
        struct pollfd p = {fd, POLLOUT, 0};
        if (poll(&p, 1, wait) < 0 && errno != EINTR) return -errno;
    }
    return 0;
}

int scry_glass_peer_check(int fd, pid_t *peer_pid_out) {
    struct xucred cred;
    memset(&cred, 0, sizeof(cred));
    socklen_t len = sizeof(cred);
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERCRED, &cred, &len) != 0) return -errno;
    if (cred.cr_version != XUCRED_VERSION || cred.cr_uid != geteuid()) return -EACCES;
    if (peer_pid_out) {
        pid_t pid = 0;
        socklen_t plen = sizeof(pid);
        *peer_pid_out = 0;
        if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &pid, &plen) != 0) return -errno;
        if (pid <= 0) return -ESRCH;
        *peer_pid_out = pid;
    }
    return 0;
}

int scry_glass_listen_unix(const char *path, char *err, size_t err_cap) {
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    if (!path || !*path || strlen(path) >= sizeof(addr.sun_path)) {
        if (err) snprintf(err, err_cap, "socket path must be 1..%zu bytes", sizeof(addr.sun_path) - 1);
        return -ENAMETOOLONG;
    }
    struct stat st;
    if (lstat(path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode) || st.st_uid != geteuid()) {
            if (err) snprintf(err, err_cap, "refusing to replace non-socket or foreign path %s", path);
            return -EEXIST;
        }
        unlink(path);
    }
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        if (err) snprintf(err, err_cap, "socket: %s", strerror(errno));
        return -errno;
    }
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, strlen(path) + 1);
    addr.sun_len = (unsigned char)SUN_LEN(&addr);
    mode_t old = umask(0077);
    int rc = bind(fd, (struct sockaddr *)&addr, (socklen_t)SUN_LEN(&addr));
    int e = errno;
    umask(old);
    if (rc != 0 || chmod(path, 0600) != 0 || listen(fd, 8) != 0 || set_flags(fd) != 0) {
        if (rc == 0) e = errno;
        if (err) snprintf(err, err_cap, "listen %s: %s", path, strerror(e));
        close(fd);
        if (rc == 0) unlink(path);
        return -e;
    }
    return fd;
}

void scry_glass_bridge_init(ScryGlassProbeBridge *b) {
    memset(b, 0, sizeof(*b));
    b->listen_fd = -1;
    b->fd = -1;
}

void scry_glass_bridge_expect_sandbox(ScryGlassProbeBridge *b, const char *sandbox_mode) {
    snprintf(b->expect_sandbox, sizeof(b->expect_sandbox), "%s", sandbox_mode ? sandbox_mode : "");
}

int scry_glass_bridge_listen(ScryGlassProbeBridge *b, const char *path, char *err, size_t err_cap) {
    scry_glass_bridge_close(b);
    int fd = scry_glass_listen_unix(path, err, err_cap);
    if (fd < 0) return fd;
    b->listen_fd = fd;
    b->listen_mode = true;
    b->owns_socket_path = true;
    snprintf(b->socket_path, sizeof(b->socket_path), "%s", path);
    return 0;
}

int scry_glass_bridge_connect(ScryGlassProbeBridge *b, const char *path, pid_t expected_pid, int timeout_ms, char *err, size_t err_cap) {
    scry_glass_bridge_close(b);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    if (!path || !*path || strlen(path) >= sizeof(addr.sun_path)) {
        if (err) snprintf(err, err_cap, "probe socket path too long");
        return -ENAMETOOLONG;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -errno;
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, strlen(path) + 1);
    addr.sun_len = (unsigned char)SUN_LEN(&addr);
    if (connect(fd, (struct sockaddr *)&addr, (socklen_t)SUN_LEN(&addr)) != 0 || set_flags(fd) != 0) {
        int e = errno;
        if (err) snprintf(err, err_cap, "connect %s: %s", path, strerror(e));
        close(fd);
        return -e;
    }
    pid_t peer = 0;
    int rc = scry_glass_peer_check(fd, &peer);
    if (rc) {
        if (err) snprintf(err, err_cap, "probe peer credential check failed: %s", strerror(-rc));
        close(fd);
        return rc;
    }
    b->fd = fd;
    b->peer_pid = peer;
    b->listen_mode = false;
    snprintf(b->socket_path, sizeof(b->socket_path), "%s", path);
    int src = scry_glass_bridge_service(b, expected_pid > 0 ? expected_pid : 0, timeout_ms, -1, err, err_cap);
    if (src == 1) return 0;
    if (src == 0) {
        if (err) snprintf(err, err_cap, "no libscry_probe hello on %s within %d ms", path, timeout_ms);
        scry_glass_bridge_disconnect(b);
    }
    return -EPROTO;
}

bool scry_glass_bridge_connected(const ScryGlassProbeBridge *b) {
    return b && b->fd >= 0 && b->hello != NULL;
}

static void handle_async(ScryGlassProbeBridge *b, const char *line, size_t len, json_t *frame) {
    const char *type = json_string_value(json_object_get(frame, "type"));
    if (type && !strcmp(type, "event")) {
        json_t *inner = json_object_get(frame, "event");
        const char *kind = json_string_value(json_object_get(json_is_object(inner) ? inner : frame, "kind"));
        if (kind) {
            if (!strcmp(kind, "ca_commit") || !strcmp(kind, "ca.commit")) b->ca_commits_observed = true;
            if (!strncmp(kind, "clock", 5) || !strncmp(kind, "timer", 5) || !strncmp(kind, "main_thread_stall", 17) ||
                !strncmp(kind, "layout", 6)) b->schedule_observed = true;
            if (!strncmp(kind, "modal", 5)) b->modals_observed = true;
        }
    }
    char *normalized = scry_glass_normalize_probe_frame(line, len, b->active_action_id, b->generation);
    if (!normalized) {
        b->frames_rejected++;
        return;
    }
    if (b->sink) {
        b->sink(b->sink_ctx, normalized, strlen(normalized));
        b->frames_forwarded++;
    } else {
        b->sink_dropped_frames++;
    }
    free(normalized);
}

static int next_frame(ScryGlassProbeBridge *b, int timeout_ms, int cancel_fd, char **line, size_t *len, json_t **frame) {
    *frame = NULL;
    int rc = read_line_impl(b->fd, &b->line, SCRY_MAX_LINE_BYTES, timeout_ms, cancel_fd, line, len);
    if (rc <= 0) return rc;
    *frame = json_loadb(*line, *len, JSON_REJECT_DUPLICATES, NULL);
    if (!json_is_object(*frame)) {
        json_decref(*frame);
        *frame = NULL;
    }
    return 1;
}

static int reject_hello(ScryGlassProbeBridge *b, json_t *frame, char *err, size_t err_cap, const char *text) {
    if (err) snprintf(err, err_cap, "%s", text);
    json_decref(frame);
    scry_glass_bridge_disconnect(b);
    return -EPROTO;
}

int scry_glass_bridge_service(ScryGlassProbeBridge *b, pid_t expected_pid, int timeout_ms, int cancel_wake_fd, char *err, size_t err_cap) {
    if (scry_glass_bridge_connected(b)) return 1;
    uint64_t deadline = deadline_after(timeout_ms);
    if (b->fd < 0) {
        if (b->listen_fd < 0) return 0;
        struct pollfd p[2] = {{b->listen_fd, POLLIN, 0}, {cancel_wake_fd, POLLIN, 0}};
        nfds_t n = cancel_wake_fd >= 0 ? 2 : 1;
        int pr = poll(p, n, remaining_ms(deadline));
        if (n == 2 && (p[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            if (err) snprintf(err, err_cap, "probe attach cancelled");
            return -ECANCELED;
        }
        if (pr <= 0 || !(p[0].revents & POLLIN)) return 0;
        int fd = accept(b->listen_fd, NULL, NULL);
        if (fd < 0) return 0;
        pid_t peer = 0;
        int rc = scry_glass_peer_check(fd, &peer);
        if (rc || set_flags(fd)) {
            if (err) snprintf(err, err_cap, "rejected probe peer: %s", strerror(rc ? -rc : errno));
            close(fd);
            return -EACCES;
        }
        b->fd = fd;
        b->peer_pid = peer;
    }
    char *line = NULL;
    size_t len = 0;
    json_t *frame = NULL;
    int rc = next_frame(b, remaining_ms(deadline), cancel_wake_fd, &line, &len, &frame);
    if (rc == 0) {
        free(line);
        return 0;
    }
    free(line);
    if (rc == -ECANCELED) {
        if (err) snprintf(err, err_cap, "probe attach cancelled");
        json_decref(frame);
        scry_glass_bridge_disconnect(b);
        return -ECANCELED;
    }
    const char *type = json_string_value(json_object_get(frame, "type"));
    json_t *pid = json_object_get(frame, "pid");
    json_t *protocol = json_object_get(frame, "protocol");
    bool ok = rc == 1 && frame && json_integer_value(json_object_get(frame, "v")) == SCRY_IPC_VERSION && type &&
              !strcmp(type, "hello") && json_is_integer(pid) && json_integer_value(pid) > 0 &&
              (!protocol || (json_is_string(protocol) && !strcmp(json_string_value(protocol), SCRY_PROBE_PROTOCOL_NAME))) &&
              b->peer_pid > 0 && json_integer_value(pid) == b->peer_pid &&
              (expected_pid <= 0 || json_integer_value(pid) == expected_pid);
    char text[SCRY_MAX_TEXT];
    if (!ok) {
        snprintf(text, sizeof(text), "invalid libscry_probe hello (pid %lld, peer %d, expected %d)", (long long)json_integer_value(pid),
                 (int)b->peer_pid, (int)expected_pid);
        return reject_hello(b, frame, err, err_cap, text);
    }
    json_t *offscreen = json_object_get(frame, "offscreen");
    if (!json_is_boolean(offscreen)) {
        return reject_hello(b, frame, err, err_cap,
                            "probe hello lacks an explicit offscreen=false; launch target with SCRY_PROBE_DISABLE_OFFSCREEN=1 for stage=glass");
    }
    if (json_is_true(offscreen)) {
        return reject_hello(b, frame, err, err_cap, "probe reports offscreen=true; launch target with SCRY_PROBE_DISABLE_OFFSCREEN=1 for stage=glass");
    }
    const char *sandbox = json_string_value(json_object_get(frame, "sandbox"));
    bool interpose = json_is_true(json_object_get(frame, "posix_interpose"));
    char why[SCRY_MAX_TEXT] = "";
    if (b->expect_sandbox[0] && !scry_glass_sandbox_hello_matches(b->expect_sandbox, sandbox, interpose, why, sizeof(why))) {
        snprintf(text, sizeof(text), "probe sandbox mismatch: %s", why);
        return reject_hello(b, frame, err, err_cap, text);
    }
    snprintf(b->sandbox_mode, sizeof(b->sandbox_mode), "%s", sandbox ? sandbox : "");
    b->posix_interpose = interpose;
    b->sandbox_enforced = b->expect_sandbox[0] && scry_glass_sandbox_mode_requires_probe(b->expect_sandbox);
    b->hello = frame;
    return 1;
}

static void note_reply(ScryGlassProbeBridge *b, json_t *data) {
    json_t *gen = json_object_get(data, "generation");
    if (json_is_integer(gen) && json_integer_value(gen) >= 0 && json_integer_value(gen) <= UINT32_MAX) {
        b->generation = (uint32_t)json_integer_value(gen);
    }
    static const char *const keys[] = {"dropped_frames", "ipc_dropped_frames"};
    for (size_t i = 0; i < 2; i++) {
        json_t *d = json_object_get(data, keys[i]);
        if (json_is_integer(d) && json_integer_value(d) >= 0 && (uint64_t)json_integer_value(d) > b->probe_dropped_frames) {
            b->probe_dropped_frames = (uint64_t)json_integer_value(d);
        }
    }
    json_t *commits = json_object_get(data, "ca_commits");
    if (json_is_integer(commits) && json_integer_value(commits) > 0) b->ca_commits_observed = true;
}

json_t *scry_glass_bridge_call(
    ScryGlassProbeBridge *b,
    const char *op,
    json_t *params,
    uint64_t action_id,
    int timeout_ms,
    int cancel_wake_fd,
    char *code,
    size_t code_cap,
    char *msg,
    size_t msg_cap
) {
    if (!scry_glass_bridge_connected(b)) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_PROBE_BRIDGE, "libscry_probe is not attached");
        return NULL;
    }
    int64_t id = ++b->next_id;
    b->active_action_id = action_id;
    json_t *empty = params ? NULL : json_object();
    json_t *req = json_pack("{s:i,s:I,s:s,s:I,s:O}", "v", SCRY_IPC_VERSION, "id", (json_int_t)id, "op", op, "action_id",
                            (json_int_t)action_id, "params", params ? params : empty);
    json_decref(empty);
    char *text = req ? json_dumps(req, JSON_COMPACT) : NULL;
    json_decref(req);
    if (!text) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_PROBE_BRIDGE, "cannot encode %s request", op);
        return NULL;
    }
    size_t len = strlen(text);
    char *line = realloc(text, len + 2);
    if (!line) {
        free(text);
        return NULL;
    }
    line[len] = '\n';
    int wrc = scry_glass_write_all(b->fd, line, len + 1, timeout_ms);
    free(line);
    if (wrc) {
        scry_glass_bridge_disconnect(b);
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_PROBE_BRIDGE, "probe write failed: %s", strerror(-wrc));
        return NULL;
    }
    uint64_t deadline = deadline_after(timeout_ms);
    for (;;) {
        int wait = remaining_ms(deadline);
        if (wait == 0) break;
        char *raw = NULL;
        size_t raw_len = 0;
        json_t *frame = NULL;
        int rc = next_frame(b, wait, cancel_wake_fd, &raw, &raw_len, &frame);
        if (rc == 0 || rc == -ETIMEDOUT) {
            free(raw);
            break;
        }
        if (rc == -ECANCELED) {
            free(raw);
            scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_CANCELLED, "session cancelled during probe %s", op);
            return NULL;
        }
        if (rc < 0) {
            scry_glass_bridge_disconnect(b);
            scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_PROBE_BRIDGE, "probe disconnected during %s", op);
            return NULL;
        }
        if (!frame) {
            b->frames_rejected++;
            free(raw);
            continue;
        }
        json_t *type = json_object_get(frame, "type");
        bool reply = json_object_get(frame, "ok") && (!type || (json_is_string(type) && !strcmp(json_string_value(type), "reply")));
        if (!reply) {
            handle_async(b, raw, raw_len, frame);
            json_decref(frame);
            free(raw);
            continue;
        }
        if (json_integer_value(json_object_get(frame, "id")) != id) {
            b->stale_replies++;
            json_decref(frame);
            free(raw);
            continue;
        }
        json_decref(frame);
        char *norm = scry_glass_normalize_probe_frame(raw, raw_len, action_id, b->generation);
        free(raw);
        json_t *out = norm ? json_loads(norm, 0, NULL) : NULL;
        free(norm);
        if (!out) {
            scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_PROBE_BRIDGE, "malformed probe reply to %s", op);
            return NULL;
        }
        json_t *result = NULL;
        if (json_is_true(json_object_get(out, "ok"))) {
            result = json_incref(json_object_get(out, "data"));
            note_reply(b, result);
        } else {
            json_t *e = json_object_get(out, "error");
            const char *text = json_string_value(json_object_get(e, "message"));
            scry_glass_set_error(code, code_cap, msg, msg_cap, json_string_value(json_object_get(e, "code")), "%s",
                                 text ? text : "probe rejected operation");
        }
        json_decref(out);
        return result;
    }
    scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_PROBE_BRIDGE, "timed out waiting for probe %s", op);
    return NULL;
}

int scry_glass_bridge_drain(ScryGlassProbeBridge *b) {
    if (!scry_glass_bridge_connected(b)) return 0;
    int handled = 0;
    for (int i = 0; i < 4096; i++) {
        char *raw = NULL;
        size_t raw_len = 0;
        json_t *frame = NULL;
        int rc = next_frame(b, 0, -1, &raw, &raw_len, &frame);
        if (rc == 0) {
            free(raw);
            break;
        }
        if (rc < 0) {
            free(raw);
            scry_glass_bridge_disconnect(b);
            return -1;
        }
        if (!frame) b->frames_rejected++;
        else if (json_object_get(frame, "ok") && json_object_get(frame, "id")) b->stale_replies++;
        else handle_async(b, raw, raw_len, frame);
        json_decref(frame);
        free(raw);
        handled++;
    }
    return handled;
}

void scry_glass_bridge_disconnect(ScryGlassProbeBridge *b) {
    if (b->fd >= 0) close(b->fd);
    b->fd = -1;
    b->peer_pid = 0;
    json_decref(b->hello);
    b->hello = NULL;
    b->sandbox_enforced = false;
    b->posix_interpose = false;
    b->sandbox_mode[0] = '\0';
    scry_glass_linebuf_free(&b->line);
}

void scry_glass_bridge_close(ScryGlassProbeBridge *b) {
    scry_glass_bridge_disconnect(b);
    if (b->listen_fd >= 0) close(b->listen_fd);
    b->listen_fd = -1;
    if (b->owns_socket_path && b->socket_path[0]) unlink(b->socket_path);
    b->owns_socket_path = false;
}

json_t *scry_glass_bridge_status_json(const ScryGlassProbeBridge *b) {
    json_t *out = json_pack("{s:b,s:s,s:s,s:I,s:b,s:b,s:b,s:I,s:I,s:I,s:I,s:I}", "connected", scry_glass_bridge_connected(b),
                     "mode", b->listen_mode ? "listen" : "connect", "socket", b->socket_path, "peer_pid",
                     (json_int_t)b->peer_pid, "ca_commits_observed", b->ca_commits_observed, "schedule_observed",
                     b->schedule_observed, "modals_observed", b->modals_observed, "frames_forwarded",
                     (json_int_t)b->frames_forwarded, "frames_rejected", (json_int_t)b->frames_rejected, "stale_replies",
                     (json_int_t)b->stale_replies, "sink_dropped_frames", (json_int_t)b->sink_dropped_frames,
                     "probe_dropped_frames", (json_int_t)b->probe_dropped_frames);
    if (!out) return NULL;
    json_object_set_new(out, "sandbox", json_string(b->sandbox_mode));
    json_object_set_new(out, "expected_sandbox", json_string(b->expect_sandbox));
    json_object_set_new(out, "sandbox_enforced", json_boolean(b->sandbox_enforced));
    json_object_set_new(out, "posix_interpose", json_boolean(b->posix_interpose));
    return out;
}
