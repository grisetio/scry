#define _DARWIN_C_SOURCE

#include "world_internal.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define WORLD_MAX_CONNS 1024u
#define WORLD_ACCEPT_BURST 64
#define WORLD_IO_CHUNK 16384
#define WORLD_ADVANCE_GUARD 64
#define WORLD_MAX_BUFFERED (SCRY_MAX_LINE_BYTES + WORLD_MAX_HTTP_HEADER_BYTES)

typedef enum {
    TAG_WAKE = 0,
    TAG_LISTEN = 1,
    TAG_CLIENT = 2,
    TAG_UPSTREAM = 3
} TagKind;

typedef struct {
    TagKind kind;
    void *ptr;
} LoopTag;

int world_buf_append(WorldBuf *b, const void *data, size_t n) {
    if (n == 0) {
        return 0;
    }
    if (b->len + n + 1 > b->cap) {
        size_t ncap = b->cap ? b->cap : 4096;
        while (ncap < b->len + n + 1) {
            ncap *= 2;
        }
        char *nd = realloc(b->data, ncap);
        if (!nd) {
            return -1;
        }
        b->data = nd;
        b->cap = ncap;
    }
    memcpy(b->data + b->len, data, n);
    b->len += n;
    b->data[b->len] = '\0';
    return 0;
}

void world_buf_consume(WorldBuf *b, size_t n) {
    if (n >= b->len) {
        b->len = 0;
    } else {
        memmove(b->data, b->data + n, b->len - n);
        b->len -= n;
    }
    if (b->data) {
        b->data[b->len] = '\0';
    }
}

void world_buf_reset(WorldBuf *b) {
    b->len = 0;
    if (b->data) {
        b->data[0] = '\0';
    }
}

void world_buf_free(WorldBuf *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static const char *strip_method(const char *target) {
    const char *sp = strchr(target, ' ');
    if (sp && sp[1] == '/') {
        for (const char *p = target; p < sp; p++) {
            if (!isupper((unsigned char)*p)) {
                return target;
            }
        }
        return sp + 1;
    }
    return target;
}

bool world_target_matches(const char *pattern, const WorldEndpoint *ep, const char *target) {
    if (!pattern || !*pattern || !target) {
        return false;
    }
    if (strcmp(pattern, "*") == 0 || fnmatch(pattern, target, 0) == 0) {
        return true;
    }
    const char *bare = strip_method(target);
    if (bare != target && fnmatch(pattern, bare, 0) == 0) {
        return true;
    }
    if (!ep) {
        return false;
    }
    if (strcmp(pattern, ep->name) == 0 || strcmp(pattern, ep->logical) == 0) {
        return true;
    }
    size_t nl = strlen(ep->name);
    if (strncmp(pattern, ep->name, nl) == 0 && pattern[nl] == ':') {
        return world_target_matches(pattern + nl + 1, NULL, target);
    }
    return false;
}

static void set_sock_flags(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) {
        fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
}

static void conn_emit(ScryWorld *w, const WorldConn *c, const char *kind, const char *extra) {
    char detail[SCRY_MAX_TEXT];
    snprintf(
        detail,
        sizeof(detail),
        "endpoint=%s conn=%llu%s%s",
        c->ep->name,
        (unsigned long long)c->id,
        extra && *extra ? " " : "",
        extra ? extra : "");
    world_emit_locked(w, kind, c->target[0] ? c->target : c->ep->logical, detail);
}

static void conn_reset_request(WorldConn *c) {
    json_decref(c->req_id);
    json_decref(c->req_v);
    json_decref(c->req_params);
    json_decref(c->rule_error);
    c->req_id = NULL;
    c->req_v = NULL;
    c->req_params = NULL;
    c->rule_error = NULL;
    c->req_has_v = false;
    c->req_jsonrpc = false;
    c->drop = false;
    c->reply_ready = false;
    c->timer_armed = false;
    c->deadline_ns = 0;
    c->hold_id[0] = '\0';
    c->target[0] = '\0';
    c->method[0] = '\0';
    c->path[0] = '\0';
    c->cache_key[0] = '\0';
    c->cache_whole = false;
    world_buf_reset(&c->out);
    c->out_off = 0;
    world_buf_reset(&c->up_out);
    c->up_off = 0;
    c->up_deadline_mono = 0;
}

static void conn_set_writing(WorldConn *c, const char *data, size_t len) {
    world_buf_reset(&c->out);
    c->out_off = 0;
    if (world_buf_append(&c->out, data, len) != 0) {
        c->dead = true;
        return;
    }
    c->st = WORLD_CONN_WRITING;
}

static void unix_reply(ScryWorld *w, WorldConn *c, json_t *result, json_t *error, const char *source) {
    json_t *resp = json_object();
    if (c->req_jsonrpc) {
        json_object_set_new(resp, "jsonrpc", json_string("2.0"));
    }
    if (c->req_has_v && c->req_v) {
        json_object_set(resp, "v", c->req_v);
    }
    json_object_set(resp, "id", c->req_id ? c->req_id : json_null());
    if (error) {
        if (c->req_has_v) {
            json_object_set_new(resp, "ok", json_false());
            json_object_set_new(resp, "result", json_null());
        }
        json_object_set_new(resp, "error", error);
        json_decref(result);
    } else {
        if (c->req_has_v) {
            json_object_set_new(resp, "ok", json_true());
            json_object_set_new(resp, "error", json_null());
        }
        json_object_set_new(resp, "result", result ? result : json_null());
    }
    char *text = json_dumps(resp, JSON_COMPACT | JSON_ENCODE_ANY);
    json_decref(resp);
    if (!text) {
        c->dead = true;
        return;
    }
    size_t n = strlen(text);
    world_buf_reset(&c->out);
    c->out_off = 0;
    if (world_buf_append(&c->out, text, n) != 0 || world_buf_append(&c->out, "\n", 1) != 0) {
        c->dead = true;
    } else {
        c->st = WORLD_CONN_WRITING;
    }
    free(text);
    char extra[64];
    snprintf(extra, sizeof(extra), "source=%s ok=%s", source, error ? "false" : "true");
    conn_emit(w, c, "world.reply", extra);
}

static json_t *rpc_error(int code, const char *message) {
    return json_pack("{s:i, s:s}", "code", code, "message", message);
}

static const char *http_reason(int status) {
    switch (status) {
        case 200:
            return "OK";
        case 400:
            return "Bad Request";
        case 404:
            return "Not Found";
        case 405:
            return "Method Not Allowed";
        case 413:
            return "Payload Too Large";
        case 431:
            return "Request Header Fields Too Large";
        case 500:
            return "Internal Server Error";
        case 501:
            return "Not Implemented";
        case 502:
            return "Bad Gateway";
        case 503:
            return "Service Unavailable";
        case 504:
            return "Gateway Timeout";
        default:
            return "Status";
    }
}

static void http_reply(ScryWorld *w, WorldConn *c, int status, json_t *body, const char *source) {
    char *text = json_dumps(body ? body : json_null(), JSON_COMPACT | JSON_ENCODE_ANY);
    json_decref(body);
    size_t blen = text ? strlen(text) : 0;
    char head[512];
    int hn = snprintf(
        head,
        sizeof(head),
        "HTTP/1.1 %d %s\r\nContent-Type: application/json\r\nContent-Length: %zu\r\nConnection: close\r\n"
        "X-Scry-World: %s\r\n\r\n",
        status,
        http_reason(status),
        blen,
        source);
    world_buf_reset(&c->out);
    c->out_off = 0;
    bool head_only = strcmp(c->method, "HEAD") == 0;
    if (hn < 0 || (size_t)hn >= sizeof(head) || world_buf_append(&c->out, head, (size_t)hn) != 0 ||
        (!head_only && text && world_buf_append(&c->out, text, blen) != 0)) {
        c->dead = true;
    } else {
        c->st = WORLD_CONN_WRITING;
    }
    free(text);
    c->close_after_write = true;
    char extra[64];
    snprintf(extra, sizeof(extra), "source=%s status=%d", source, status);
    conn_emit(w, c, "world.reply", extra);
}

static void conn_fail(ScryWorld *w, WorldConn *c, int http_status, const char *message) {
    if (c->up_fd >= 0) {
        close(c->up_fd);
        c->up_fd = -1;
    }
    c->up_connecting = false;
    c->up_eof = false;
    world_buf_reset(&c->up_in);
    conn_emit(w, c, "world.upstream_error", message);
    if (c->ep->kind == WORLD_EP_HTTP) {
        http_reply(w, c, http_status, json_pack("{s:s, s:s}", "error", "upstream", "message", message), "error");
    } else {
        unix_reply(w, c, NULL, rpc_error(-32603, message), "error");
    }
}

static json_t *truth_node(ScryWorld *w, const char *path, bool *out_root) {
    json_t *v = world_json_get_path(w->truth, path);
    *out_root = (v == w->truth);
    return v;
}

static void cache_served(ScryWorld *w, WorldConn *c, const char *key, const json_t *value, bool root) {
    if (root) {
        c->cache_whole = true;
        world_cache_whole_locked(w);
        return;
    }
    snprintf(c->cache_key, sizeof(c->cache_key), "%s", key);
    world_cache_put_locked(w, key, value);
}

static const char *param_string(const json_t *params, const char *a, const char *b) {
    json_t *v = json_object_get(params, a);
    if (!json_is_string(v)) {
        v = json_object_get(params, b);
    }
    return json_is_string(v) ? json_string_value(v) : NULL;
}

static bool method_in(const char *m, const char *const *list) {
    for (size_t i = 0; list[i]; i++) {
        if (strcmp(m, list[i]) == 0) {
            return true;
        }
    }
    return false;
}

static const char *const k_get_methods[] = {"get", "read", "world.get", "state.get", NULL};
static const char *const k_set_methods[] = {"set", "write", "world.set", "state.set", NULL};

static void unix_mock(ScryWorld *w, WorldConn *c) {
    const char *m = c->target;
    json_t *ov = json_object_get(w->overrides, m);
    if (!ov && c->ep->upstream[0]) {
        ov = json_object_get(w->proxy_overrides, m);
    }
    if (ov) {
        unix_reply(w, c, json_deep_copy(ov), NULL, "override");
        return;
    }
    if (method_in(m, k_get_methods)) {
        const char *path = param_string(c->req_params, "path", "key");
        bool root = false;
        json_t *v = truth_node(w, path ? path : "", &root);
        if (!v) {
            unix_reply(w, c, NULL, rpc_error(-32004, "path not found in ground truth"), "truth");
            return;
        }
        cache_served(w, c, path ? path : "", v, root);
        unix_reply(w, c, json_deep_copy(v), NULL, "truth");
        return;
    }
    if (method_in(m, k_set_methods)) {
        const char *path = param_string(c->req_params, "path", "key");
        json_t *val = json_object_get(c->req_params, "value");
        if (!path || !*path) {
            unix_reply(w, c, NULL, rpc_error(-32602, "set requires params.path"), "truth");
            return;
        }
        json_t *copy = val ? json_deep_copy(val) : json_null();
        if (world_json_set_path(w->truth, path, json_incref(copy)) != 0) {
            json_decref(copy);
            unix_reply(w, c, NULL, rpc_error(-32602, "cannot set path"), "truth");
            return;
        }
        conn_emit(w, c, "world.app_write", path);
        unix_reply(w, c, copy, NULL, "truth");
        return;
    }
    bool root = false;
    json_t *v = truth_node(w, m, &root);
    if (v && !root) {
        cache_served(w, c, m, v, false);
        unix_reply(w, c, json_deep_copy(v), NULL, "truth");
        return;
    }
    char msg[SCRY_MAX_TEXT];
    snprintf(msg, sizeof(msg), "method not found: %s", m);
    unix_reply(w, c, NULL, rpc_error(-32601, msg), "mock");
}

static void http_mock(ScryWorld *w, WorldConn *c) {
    json_t *ov = json_object_get(w->overrides, c->target);
    if (!ov) {
        ov = json_object_get(w->overrides, c->path);
    }
    if (!ov && c->ep->upstream[0]) {
        ov = json_object_get(w->proxy_overrides, c->target);
        if (!ov) {
            ov = json_object_get(w->proxy_overrides, c->path);
        }
    }
    if (ov) {
        http_reply(w, c, 200, json_deep_copy(ov), "override");
        return;
    }
    bool root = false;
    bool read = strcmp(c->method, "GET") == 0 || strcmp(c->method, "HEAD") == 0;
    if (read) {
        json_t *v = truth_node(w, c->path, &root);
        if (!v) {
            http_reply(w, c, 404, json_pack("{s:s, s:s}", "error", "not found", "path", c->path), "truth");
            return;
        }
        if (strcmp(c->method, "GET") == 0) {
            cache_served(w, c, c->path, v, root);
        }
        http_reply(w, c, 200, json_deep_copy(v), "truth");
        return;
    }
    json_t *existing = truth_node(w, c->path, &root);
    if (root) {
        http_reply(w, c, 405, json_pack("{s:s}", "error", "cannot write the ground-truth root"), "truth");
        return;
    }
    if (strcmp(c->method, "PUT") == 0 || strcmp(c->method, "PATCH") == 0) {
        if (!c->req_params) {
            http_reply(w, c, 400, json_pack("{s:s}", "error", "body must be JSON"), "truth");
            return;
        }
        json_t *next = strcmp(c->method, "PATCH") == 0 ? world_json_merge_patch(existing, c->req_params)
                                                        : json_deep_copy(c->req_params);
        if (!next || world_json_set_path(w->truth, c->path, json_incref(next)) != 0) {
            json_decref(next);
            http_reply(w, c, 400, json_pack("{s:s}", "error", "cannot write path"), "truth");
            return;
        }
        conn_emit(w, c, "world.app_write", c->path);
        http_reply(w, c, 200, next, "truth");
        return;
    }
    if (strcmp(c->method, "DELETE") == 0) {
        if (!existing || world_json_delete_path(w->truth, c->path) != 0) {
            http_reply(w, c, 404, json_pack("{s:s, s:s}", "error", "not found", "path", c->path), "truth");
            return;
        }
        conn_emit(w, c, "world.app_write", c->path);
        http_reply(w, c, 200, json_pack("{s:s}", "deleted", c->path), "truth");
        return;
    }
    http_reply(w, c, 405, json_pack("{s:s, s:s}", "error", "method not allowed", "method", c->method), "mock");
}

static void rule_error_reply(ScryWorld *w, WorldConn *c) {
    json_t *err = c->rule_error;
    if (c->ep->kind == WORLD_EP_HTTP) {
        int status = 500;
        json_t *body = err;
        json_t *st = json_is_object(err) ? json_object_get(err, "status") : NULL;
        if (json_is_integer(st) && json_integer_value(st) >= 100 && json_integer_value(st) <= 599) {
            status = (int)json_integer_value(st);
            json_t *b = json_object_get(err, "body");
            if (b) {
                body = b;
            }
        }
        http_reply(w, c, status, json_deep_copy(body), "rule");
        return;
    }
    json_t *out;
    if (json_is_object(err)) {
        out = json_deep_copy(err);
    } else if (json_is_string(err)) {
        out = json_pack("{s:i, s:s}", "code", -32000, "message", json_string_value(err));
    } else {
        out = json_pack("{s:i, s:s, s:O}", "code", -32000, "message", "injected error", "data", err);
    }
    unix_reply(w, c, NULL, out, "rule");
}

static void conn_proceed(ScryWorld *w, WorldConn *c) {
    c->timer_armed = false;
    c->reply_ready = true;
    if (c->drop) {
        conn_emit(w, c, "world.drop", "");
        c->dead = true;
        return;
    }
    if (c->rule_error) {
        conn_emit(w, c, "world.error", "");
        rule_error_reply(w, c);
        return;
    }
    bool shadowed = json_object_get(w->overrides, c->target) != NULL ||
                    (c->ep->kind == WORLD_EP_HTTP && json_object_get(w->overrides, c->path) != NULL) ||
                    (c->ep->upstream[0] &&
                     (json_object_get(w->proxy_overrides, c->target) != NULL ||
                      (c->ep->kind == WORLD_EP_HTTP && json_object_get(w->proxy_overrides, c->path) != NULL)));
    if (c->ep->upstream[0] && !shadowed) {
        c->st = WORLD_CONN_UPSTREAM;
        c->up_deadline_mono = scry_monotonic_ns() + WORLD_UPSTREAM_TIMEOUT_NS;
        return;
    }
    if (c->ep->kind == WORLD_EP_HTTP) {
        http_mock(w, c);
    } else {
        unix_mock(w, c);
    }
}

static void conn_apply_rules(ScryWorld *w, WorldConn *c) {
    size_t n = json_array_size(w->rules);
    for (size_t k = n; k > 0; k--) {
        json_t *r = json_array_get(w->rules, k - 1);
        if (!world_target_matches(json_string_value(json_object_get(r, "target")), c->ep, c->target)) {
            continue;
        }
        json_int_t delay = json_integer_value(json_object_get(r, "delay_ms"));
        json_t *err = json_object_get(r, "error");
        c->drop = json_is_true(json_object_get(r, "drop"));
        if (err && !json_is_null(err)) {
            c->rule_error = json_incref(err);
        }
        char *dumped = json_dumps(r, JSON_COMPACT);
        conn_emit(w, c, "world.rule", dumped ? dumped : "");
        free(dumped);
        if (json_is_true(json_object_get(r, "once"))) {
            json_array_remove(w->rules, k - 1);
            conn_emit(w, c, "world.rule_consumed", "");
        }
        if (delay > 0) {
            uint64_t d = (uint64_t)delay;
            uint64_t delay_ns = d > UINT64_MAX / 1000000ULL ? UINT64_MAX : d * 1000000ULL;
            uint64_t now = world_now_locked(w);
            c->deadline_ns = delay_ns > UINT64_MAX - now ? UINT64_MAX : now + delay_ns;
            c->timer_armed = true;
            c->st = WORLD_CONN_PENDING;
            char extra[96];
            snprintf(
                extra,
                sizeof(extra),
                "delay_ms=%lld deadline_ns=%llu",
                (long long)delay,
                (unsigned long long)c->deadline_ns);
            conn_emit(w, c, "world.delay", extra);
            return;
        }
        break;
    }
    conn_proceed(w, c);
}

static void conn_dispatch(ScryWorld *w, WorldConn *c) {
    w->requests_total++;
    conn_emit(w, c, "world.request", "");
    for (size_t i = 0; i < w->hold_count; i++) {
        if (world_target_matches(w->holds[i].target, c->ep, c->target)) {
            snprintf(c->hold_id, sizeof(c->hold_id), "%s", w->holds[i].id);
            c->st = WORLD_CONN_PENDING;
            char extra[SCRY_MAX_ID + 8];
            snprintf(extra, sizeof(extra), "hold=%s", c->hold_id);
            conn_emit(w, c, "world.held", extra);
            return;
        }
    }
    conn_apply_rules(w, c);
}

size_t world_release_held_conns_locked(ScryWorld *w, const char *hold_id_or_null, const char *reason) {
    size_t released = 0;
    for (WorldConn *c = w->conns; c; c = c->next) {
        if (c->dead || !c->hold_id[0] || (hold_id_or_null && strcmp(c->hold_id, hold_id_or_null) != 0)) {
            continue;
        }
        char extra[SCRY_MAX_ID + 64];
        snprintf(extra, sizeof(extra), "hold=%s reason=%s", c->hold_id, reason ? reason : "release");
        c->hold_id[0] = '\0';
        conn_emit(w, c, "world.released", extra);
        conn_apply_rules(w, c);
        released++;
    }
    return released;
}

bool world_next_timer_locked(const ScryWorld *w, uint64_t *out_deadline_ns, size_t *out_armed) {
    bool has = false;
    uint64_t best = UINT64_MAX;
    size_t armed = 0;
    for (const WorldConn *c = w->conns; c; c = c->next) {
        if (c->dead || !c->timer_armed) {
            continue;
        }
        armed++;
        if (c->deadline_ns <= best) {
            best = c->deadline_ns;
            has = true;
        }
    }
    if (out_deadline_ns) {
        *out_deadline_ns = has ? best : 0;
    }
    if (out_armed) {
        *out_armed = armed;
    }
    return has;
}

size_t world_fire_due_timers_locked(ScryWorld *w) {
    uint64_t now = world_now_locked(w);
    size_t fired = 0;
    for (;;) {
        WorldConn *next = NULL;
        for (WorldConn *c = w->conns; c; c = c->next) {
            if (c->dead || !c->timer_armed || c->deadline_ns > now) {
                continue;
            }
            if (!next || c->deadline_ns < next->deadline_ns ||
                (c->deadline_ns == next->deadline_ns && c->id < next->id)) {
                next = c;
            }
        }
        if (!next) {
            break;
        }
        char extra[64];
        snprintf(extra, sizeof(extra), "deadline_ns=%llu", (unsigned long long)next->deadline_ns);
        conn_emit(w, next, "world.timer", extra);
        conn_proceed(w, next);
        fired++;
    }
    return fired;
}

static const char *conn_state_name(const WorldConn *c) {
    if (c->hold_id[0]) {
        return "held";
    }
    if (c->timer_armed) {
        return "delayed";
    }
    switch (c->st) {
        case WORLD_CONN_READING:
            return "reading";
        case WORLD_CONN_UPSTREAM:
            return "upstream";
        case WORLD_CONN_PENDING:
            return "pending";
        case WORLD_CONN_WRITING:
            return "writing";
    }
    return "unknown";
}

json_t *world_pending_json_locked(const ScryWorld *w) {
    json_t *arr = json_array();
    for (const WorldConn *c = w->conns; c; c = c->next) {
        if (c->dead || c->st == WORLD_CONN_READING) {
            continue;
        }
        json_array_append_new(
            arr,
            json_pack(
                "{s:I, s:s, s:s, s:s, s:s, s:o}",
                "conn",
                (json_int_t)c->id,
                "endpoint",
                c->ep->name,
                "target",
                c->target,
                "state",
                conn_state_name(c),
                "hold_id",
                c->hold_id,
                "deadline_ns",
                c->timer_armed ? json_integer((json_int_t)c->deadline_ns) : json_null()));
    }
    return arr;
}

static void conn_free(WorldConn *c) {
    if (c->fd >= 0) {
        close(c->fd);
    }
    if (c->up_fd >= 0) {
        close(c->up_fd);
    }
    world_buf_free(&c->in);
    world_buf_free(&c->out);
    world_buf_free(&c->up_out);
    world_buf_free(&c->up_in);
    json_decref(c->req_id);
    json_decref(c->req_v);
    json_decref(c->req_params);
    json_decref(c->rule_error);
    free(c);
}

static void conn_reap(ScryWorld *w, bool all, const char *reason) {
    WorldConn **pp = &w->conns;
    while (*pp) {
        WorldConn *c = *pp;
        if (!all && !c->dead) {
            pp = &c->next;
            continue;
        }
        bool interrupted = !c->dead && c->st != WORLD_CONN_READING;
        char extra[96];
        snprintf(extra, sizeof(extra), "state=%s reason=%s", conn_state_name(c), reason);
        conn_emit(w, c, interrupted ? "world.cancel" : "world.close", extra);
        *pp = c->next;
        w->conn_count--;
        conn_free(c);
    }
}

static void conn_accept(ScryWorld *w, WorldEndpoint *ep) {
    for (int i = 0; i < WORLD_ACCEPT_BURST; i++) {
        int fd = accept(ep->listen_fd, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            return;
        }
        if (w->conn_count >= WORLD_MAX_CONNS) {
            close(fd);
            world_emit_locked(w, "world.reject", ep->logical, "too many connections");
            continue;
        }
        set_sock_flags(fd);
        WorldConn *c = calloc(1, sizeof(*c));
        if (!c) {
            close(fd);
            continue;
        }
        c->id = w->next_conn_id++;
        c->ep = ep;
        c->fd = fd;
        c->up_fd = -1;
        c->st = WORLD_CONN_READING;
        c->next = w->conns;
        w->conns = c;
        w->conn_count++;
        conn_emit(w, c, "world.accept", "");
    }
}

static void conn_read(ScryWorld *w, WorldConn *c) {
    char tmp[WORLD_IO_CHUNK];
    while (!c->peer_eof && !c->dead) {
        if (c->in.len > WORLD_MAX_BUFFERED) {
            conn_emit(w, c, "world.overflow", "client buffered too much unread data");
            c->dead = true;
            return;
        }
        ssize_t n = recv(c->fd, tmp, sizeof(tmp), 0);
        if (n > 0) {
            if (world_buf_append(&c->in, tmp, (size_t)n) != 0) {
                c->dead = true;
            }
            continue;
        }
        if (n == 0) {
            c->peer_eof = true;
            return;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
            c->dead = true;
        }
        return;
    }
}

static void conn_write(ScryWorld *w, WorldConn *c) {
    while (c->out_off < c->out.len) {
        ssize_t n = send(c->fd, c->out.data + c->out_off, c->out.len - c->out_off, 0);
        if (n > 0) {
            c->out_off += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return;
        }
        conn_emit(w, c, "world.client_gone", "write failed");
        c->dead = true;
        return;
    }
    if (c->close_after_write) {
        shutdown(c->fd, SHUT_WR);
        c->dead = true;
        return;
    }
    conn_reset_request(c);
    c->st = WORLD_CONN_READING;
}

static int unix_parse(ScryWorld *w, WorldConn *c) {
    for (;;) {
        char *nl = c->in.len ? memchr(c->in.data, '\n', c->in.len) : NULL;
        size_t line_len;
        if (nl) {
            line_len = (size_t)(nl - c->in.data);
        } else if (c->in.len > SCRY_MAX_LINE_BYTES) {
            conn_reset_request(c);
            snprintf(c->target, sizeof(c->target), "<oversized>");
            world_buf_reset(&c->in);
            c->close_after_write = true;
            w->requests_total++;
            unix_reply(w, c, NULL, rpc_error(-32700, "request line exceeds 4 MiB"), "mock");
            return 1;
        } else if (c->peer_eof && c->in.len > 0) {
            line_len = c->in.len;
        } else {
            return 0;
        }
        if (line_len > SCRY_MAX_LINE_BYTES) {
            conn_reset_request(c);
            snprintf(c->target, sizeof(c->target), "<oversized>");
            world_buf_consume(&c->in, line_len + (nl ? 1 : 0));
            w->requests_total++;
            unix_reply(w, c, NULL, rpc_error(-32700, "request line exceeds 4 MiB"), "mock");
            return 1;
        }
        size_t eff = line_len;
        while (eff > 0 && isspace((unsigned char)c->in.data[eff - 1])) {
            eff--;
        }
        size_t start = 0;
        while (start < eff && isspace((unsigned char)c->in.data[start])) {
            start++;
        }
        if (start == eff) {
            world_buf_consume(&c->in, line_len + (nl ? 1 : 0));
            continue;
        }
        conn_reset_request(c);
        json_error_t jerr;
        json_t *req = json_loadb(c->in.data + start, eff - start, 0, &jerr);
        if (c->ep->upstream[0]) {
            world_buf_append(&c->up_out, c->in.data + start, eff - start);
            world_buf_append(&c->up_out, "\n", 1);
        }
        world_buf_consume(&c->in, line_len + (nl ? 1 : 0));
        if (!json_is_object(req)) {
            json_decref(req);
            snprintf(c->target, sizeof(c->target), "<parse-error>");
            w->requests_total++;
            unix_reply(w, c, NULL, rpc_error(-32700, "request must be a JSON object line"), "mock");
            return 1;
        }
        json_t *id = json_object_get(req, "id");
        c->req_id = id ? json_incref(id) : NULL;
        json_t *v = json_object_get(req, "v");
        c->req_has_v = v != NULL;
        c->req_v = v ? json_incref(v) : NULL;
        c->req_jsonrpc = json_object_get(req, "jsonrpc") != NULL;
        json_t *params = json_object_get(req, "params");
        if (!params) {
            params = json_object_get(req, "args");
        }
        c->req_params = params ? json_incref(params) : NULL;
        const char *keys[] = {"method", "cmd", "op", "type"};
        const char *method = NULL;
        for (size_t i = 0; i < 4 && !method; i++) {
            json_t *m = json_object_get(req, keys[i]);
            if (json_is_string(m) && json_string_length(m) > 0) {
                method = json_string_value(m);
            }
        }
        if (!method || strlen(method) >= sizeof(c->target)) {
            snprintf(c->target, sizeof(c->target), "<invalid-request>");
            json_decref(req);
            w->requests_total++;
            unix_reply(w, c, NULL, rpc_error(-32600, "request needs a string method"), "mock");
            return 1;
        }
        snprintf(c->target, sizeof(c->target), "%s", method);
        json_decref(req);
        conn_dispatch(w, c);
        return 1;
    }
}

static char *find_header_end(const char *data, size_t len, size_t *out_head_len) {
    for (size_t i = 0; i + 3 < len; i++) {
        if (data[i] == '\r' && data[i + 1] == '\n' && data[i + 2] == '\r' && data[i + 3] == '\n') {
            *out_head_len = i + 4;
            return (char *)data + i;
        }
    }
    return NULL;
}

static bool header_is(const char *line, size_t len, const char *name) {
    size_t n = strlen(name);
    return len > n && line[n] == ':' && strncasecmp(line, name, n) == 0;
}

static void http_bad(ScryWorld *w, WorldConn *c, int status, const char *msg) {
    conn_reset_request(c);
    snprintf(c->target, sizeof(c->target), "<bad-request>");
    snprintf(c->method, sizeof(c->method), "GET");
    world_buf_reset(&c->in);
    w->requests_total++;
    http_reply(w, c, status, json_pack("{s:s}", "error", msg), "mock");
}

static int http_parse(ScryWorld *w, WorldConn *c) {
    size_t head_len = 0;
    if (!find_header_end(c->in.data ? c->in.data : "", c->in.len, &head_len)) {
        if (c->in.len > WORLD_MAX_HTTP_HEADER_BYTES) {
            http_bad(w, c, 431, "request headers exceed 64 KiB");
            return 1;
        }
        if (c->peer_eof && c->in.len > 0) {
            http_bad(w, c, 400, "incomplete request headers");
            return 1;
        }
        return 0;
    }
    const char *data = c->in.data;
    const char *line_end = memchr(data, '\r', head_len);
    const char *sp1 = memchr(data, ' ', (size_t)(line_end - data));
    const char *sp2 = sp1 ? memchr(sp1 + 1, ' ', (size_t)(line_end - sp1 - 1)) : NULL;
    if (!sp1 || !sp2 || sp1 == data || (size_t)(sp1 - data) >= sizeof(c->method) ||
        strncmp(sp2 + 1, "HTTP/1.", 7) != 0) {
        http_bad(w, c, 400, "malformed request line");
        return 1;
    }
    for (const char *p = data; p < sp1; p++) {
        if (!isupper((unsigned char)*p)) {
            http_bad(w, c, 400, "malformed method");
            return 1;
        }
    }
    const char *uri = sp1 + 1;
    size_t uri_len = (size_t)(sp2 - uri);
    if (uri_len > 7 && strncmp(uri, "http://", 7) == 0) {
        const char *slash = memchr(uri + 7, '/', uri_len - 7);
        if (slash) {
            uri_len -= (size_t)(slash - uri);
            uri = slash;
        } else {
            uri = "/";
            uri_len = 1;
        }
    }
    if (uri_len == 0 || uri[0] != '/' || uri_len >= SCRY_MAX_PATH) {
        http_bad(w, c, 400, "request target must be an origin-form path");
        return 1;
    }
    size_t content_length = 0;
    bool chunked = false;
    const char *hdr = line_end + 2;
    const char *head_end = data + head_len - 2;
    while (hdr < head_end) {
        const char *eol = memchr(hdr, '\r', (size_t)(head_end - hdr));
        if (!eol) {
            break;
        }
        size_t hl = (size_t)(eol - hdr);
        if (header_is(hdr, hl, "Content-Length")) {
            char num[32];
            const char *vs = hdr + 15;
            while (vs < eol && isspace((unsigned char)*vs)) {
                vs++;
            }
            size_t nl = (size_t)(eol - vs);
            if (nl == 0 || nl >= sizeof(num)) {
                http_bad(w, c, 400, "invalid Content-Length");
                return 1;
            }
            memcpy(num, vs, nl);
            num[nl] = '\0';
            char *end = NULL;
            unsigned long long v = strtoull(num, &end, 10);
            while (end && isspace((unsigned char)*end)) {
                end++;
            }
            if (!end || *end || !isdigit((unsigned char)num[0])) {
                http_bad(w, c, 400, "invalid Content-Length");
                return 1;
            }
            if (v > SCRY_MAX_LINE_BYTES) {
                http_bad(w, c, 413, "request body exceeds 4 MiB");
                return 1;
            }
            content_length = (size_t)v;
        } else if (header_is(hdr, hl, "Transfer-Encoding")) {
            chunked = true;
        }
        hdr = eol + 2;
    }
    if (chunked) {
        http_bad(w, c, 501, "chunked request bodies are not supported");
        return 1;
    }
    if (c->in.len < head_len + content_length) {
        if (c->peer_eof) {
            http_bad(w, c, 400, "truncated request body");
            return 1;
        }
        return 0;
    }
    conn_reset_request(c);
    memcpy(c->method, data, (size_t)(sp1 - data));
    c->method[sp1 - data] = '\0';
    size_t path_len = strcspn(uri, "?# ");
    if (path_len > uri_len) {
        path_len = uri_len;
    }
    memcpy(c->path, uri, path_len);
    c->path[path_len] = '\0';
    snprintf(c->target, sizeof(c->target), "%s %s", c->method, c->path);
    const char *body = data + head_len;
    if (content_length > 0) {
        json_error_t jerr;
        c->req_params = json_loadb(body, content_length, JSON_DECODE_ANY, &jerr);
    }
    if (c->ep->upstream[0]) {
        char line[SCRY_MAX_PATH * 2 + 64];
        int ln = snprintf(
            line, sizeof(line), "%s %s%.*s HTTP/1.1\r\n", c->method, c->ep->up_prefix, (int)uri_len, uri);
        if (ln < 0 || (size_t)ln >= sizeof(line)) {
            http_bad(w, c, 400, "request target too long for upstream");
            return 1;
        }
        world_buf_append(&c->up_out, line, (size_t)ln);
        hdr = line_end + 2;
        while (hdr < head_end) {
            const char *eol = memchr(hdr, '\r', (size_t)(head_end - hdr));
            if (!eol) {
                break;
            }
            size_t hl = (size_t)(eol - hdr);
            if (!header_is(hdr, hl, "Host") && !header_is(hdr, hl, "Connection") &&
                !header_is(hdr, hl, "Keep-Alive") && !header_is(hdr, hl, "Proxy-Connection")) {
                world_buf_append(&c->up_out, hdr, hl + 2);
            }
            hdr = eol + 2;
        }
        char tail[96];
        int tn = snprintf(tail, sizeof(tail), "Host: 127.0.0.1:%u\r\nConnection: close\r\n\r\n", (unsigned)c->ep->up_port);
        world_buf_append(&c->up_out, tail, (size_t)tn);
        world_buf_append(&c->up_out, body, content_length);
    }
    world_buf_consume(&c->in, head_len + content_length);
    c->close_after_write = true;
    conn_dispatch(w, c);
    return 1;
}

static int upstream_begin(ScryWorld *w, WorldConn *c) {
    if (c->up_fd >= 0) {
        return 0;
    }
    int fd;
    int rc;
    if (c->ep->kind == WORLD_EP_UNIX) {
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        size_t len = strlen(c->ep->upstream);
        if (len >= sizeof(addr.sun_path)) {
            conn_fail(w, c, 502, "upstream socket path too long");
            return -1;
        }
        addr.sun_family = AF_UNIX;
        memcpy(addr.sun_path, c->ep->upstream, len + 1);
        fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) {
            conn_fail(w, c, 502, strerror(errno));
            return -1;
        }
        set_sock_flags(fd);
        rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    } else {
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_len = sizeof(addr);
        addr.sin_family = AF_INET;
        addr.sin_port = htons(c->ep->up_port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            conn_fail(w, c, 502, strerror(errno));
            return -1;
        }
        set_sock_flags(fd);
        rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    }
    if (rc != 0 && errno != EINPROGRESS) {
        char msg[SCRY_MAX_TEXT];
        snprintf(msg, sizeof(msg), "connect %s: %s", c->ep->upstream, strerror(errno));
        close(fd);
        conn_fail(w, c, 502, msg);
        return -1;
    }
    c->up_fd = fd;
    c->up_connecting = rc != 0;
    c->up_eof = false;
    conn_emit(w, c, "world.upstream_connect", c->ep->upstream);
    return 0;
}

static void upstream_step(ScryWorld *w, WorldConn *c, short revents) {
    if (c->st != WORLD_CONN_UPSTREAM || c->up_fd < 0 || c->dead) {
        return;
    }
    if (c->up_connecting) {
        if (!(revents & (POLLOUT | POLLERR | POLLHUP))) {
            return;
        }
        int so_err = 0;
        socklen_t sl = sizeof(so_err);
        if (getsockopt(c->up_fd, SOL_SOCKET, SO_ERROR, &so_err, &sl) != 0 || so_err != 0) {
            char msg[SCRY_MAX_TEXT];
            snprintf(msg, sizeof(msg), "connect %s: %s", c->ep->upstream, strerror(so_err ? so_err : errno));
            conn_fail(w, c, 502, msg);
            return;
        }
        c->up_connecting = false;
    }
    while (c->up_off < c->up_out.len) {
        ssize_t n = send(c->up_fd, c->up_out.data + c->up_off, c->up_out.len - c->up_off, 0);
        if (n > 0) {
            c->up_off += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return;
        }
        conn_fail(w, c, 502, "upstream write failed");
        return;
    }
    char tmp[WORLD_IO_CHUNK];
    while (!c->up_eof) {
        if (c->up_in.len > WORLD_MAX_BUFFERED) {
            conn_fail(w, c, 502, "upstream response exceeds limit");
            return;
        }
        ssize_t n = recv(c->up_fd, tmp, sizeof(tmp), 0);
        if (n > 0) {
            world_buf_append(&c->up_in, tmp, (size_t)n);
            continue;
        }
        if (n == 0) {
            c->up_eof = true;
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        }
        conn_fail(w, c, 502, "upstream read failed");
        return;
    }
    if (c->ep->kind == WORLD_EP_UNIX) {
        char *nl = c->up_in.len ? memchr(c->up_in.data, '\n', c->up_in.len) : NULL;
        if (nl) {
            size_t ll = (size_t)(nl - c->up_in.data) + 1;
            conn_set_writing(c, c->up_in.data, ll);
            world_buf_consume(&c->up_in, ll);
            conn_emit(w, c, "world.reply", "source=upstream ok=true");
            if (c->up_eof) {
                close(c->up_fd);
                c->up_fd = -1;
            }
            return;
        }
        if (c->up_eof) {
            conn_fail(w, c, 502, "upstream closed before replying");
        }
        return;
    }
    if (c->up_eof) {
        if (c->up_in.len == 0) {
            conn_fail(w, c, 502, "upstream closed without a response");
            return;
        }
        conn_set_writing(c, c->up_in.data, c->up_in.len);
        world_buf_reset(&c->up_in);
        close(c->up_fd);
        c->up_fd = -1;
        c->close_after_write = true;
        conn_emit(w, c, "world.reply", "source=upstream");
    }
}

static bool conn_advance(ScryWorld *w, WorldConn *c) {
    for (int guard = 0; guard < WORLD_ADVANCE_GUARD; guard++) {
        if (c->dead) {
            return false;
        }
        switch (c->st) {
            case WORLD_CONN_READING: {
                int r = c->ep->kind == WORLD_EP_UNIX ? unix_parse(w, c) : http_parse(w, c);
                if (r == 0) {
                    if (c->peer_eof) {
                        c->dead = true;
                    }
                    return false;
                }
                break;
            }
            case WORLD_CONN_UPSTREAM:
                if (c->up_fd < 0 && upstream_begin(w, c) != 0) {
                    break;
                }
                upstream_step(w, c, 0);
                if (c->st == WORLD_CONN_UPSTREAM) {
                    return false;
                }
                break;
            case WORLD_CONN_WRITING:
                conn_write(w, c);
                if (c->st == WORLD_CONN_WRITING) {
                    return false;
                }
                break;
            case WORLD_CONN_PENDING:
                return false;
        }
    }
    return true;
}

static int loop_timeout(const ScryWorld *w, bool again) {
    if (again) {
        return 0;
    }
    uint64_t best = UINT64_MAX;
    uint64_t now_v = world_now_locked(w);
    uint64_t mono = scry_monotonic_ns();
    for (const WorldConn *c = w->conns; c; c = c->next) {
        if (c->dead) {
            return 0;
        }
        if (c->timer_armed && !w->frozen) {
            uint64_t rem = c->deadline_ns > now_v ? c->deadline_ns - now_v : 0;
            if (rem < best) {
                best = rem;
            }
        }
        if (c->st == WORLD_CONN_UPSTREAM && c->up_deadline_mono) {
            uint64_t rem = c->up_deadline_mono > mono ? c->up_deadline_mono - mono : 0;
            if (rem < best) {
                best = rem;
            }
        }
    }
    if (best == UINT64_MAX) {
        return -1;
    }
    uint64_t ms = (best + 999999ULL) / 1000000ULL;
    return ms > (uint64_t)INT32_MAX ? INT32_MAX : (int)ms;
}

static void drain_wake(int fd) {
    char buf[256];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n > 0) {
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        return;
    }
}

static void check_upstream_timeouts(ScryWorld *w) {
    uint64_t mono = scry_monotonic_ns();
    for (WorldConn *c = w->conns; c; c = c->next) {
        if (!c->dead && c->st == WORLD_CONN_UPSTREAM && c->up_deadline_mono && mono >= c->up_deadline_mono) {
            conn_fail(w, c, 504, "upstream timed out after 30 s");
        }
    }
}

void *world_loop_main(void *arg) {
    ScryWorld *w = arg;
    struct pollfd *pfds = NULL;
    LoopTag *tags = NULL;
    size_t cap = 0;
    bool again = false;
    pthread_mutex_lock(&w->mu);
    while (!w->stopping) {
        size_t need = 1 + w->ep_count + 2 * w->conn_count;
        if (need > cap) {
            size_t ncap = need * 2;
            struct pollfd *np = realloc(pfds, ncap * sizeof(*np));
            if (np) {
                pfds = np;
            }
            LoopTag *nt = realloc(tags, ncap * sizeof(*nt));
            if (nt) {
                tags = nt;
            }
            if (!np || !nt) {
                w->loop_errno = ENOMEM;
                world_emit_locked(w, "world.loop_error", "poll", strerror(ENOMEM));
                break;
            }
            cap = ncap;
        }
        size_t n = 0;
        pfds[n] = (struct pollfd){.fd = w->wake_r, .events = POLLIN, .revents = 0};
        tags[n++] = (LoopTag){TAG_WAKE, NULL};
        for (size_t i = 0; i < w->ep_count; i++) {
            if (w->eps[i]->listen_fd >= 0) {
                pfds[n] = (struct pollfd){.fd = w->eps[i]->listen_fd, .events = POLLIN, .revents = 0};
                tags[n++] = (LoopTag){TAG_LISTEN, w->eps[i]};
            }
        }
        for (WorldConn *c = w->conns; c; c = c->next) {
            short ev = 0;
            if (!c->peer_eof) {
                ev |= POLLIN;
            }
            if (c->st == WORLD_CONN_WRITING) {
                ev |= POLLOUT;
            }
            pfds[n] = (struct pollfd){.fd = c->fd, .events = ev, .revents = 0};
            tags[n++] = (LoopTag){TAG_CLIENT, c};
            if (c->st == WORLD_CONN_UPSTREAM && c->up_fd >= 0) {
                short uev = (c->up_connecting || c->up_off < c->up_out.len) ? POLLOUT : POLLIN;
                pfds[n] = (struct pollfd){.fd = c->up_fd, .events = uev, .revents = 0};
                tags[n++] = (LoopTag){TAG_UPSTREAM, c};
            }
        }
        int timeout = loop_timeout(w, again);
        pthread_mutex_unlock(&w->mu);
        int pr = poll(pfds, (nfds_t)n, timeout);
        int perr = errno;
        pthread_mutex_lock(&w->mu);
        if (w->stopping) {
            break;
        }
        if (pr < 0 && perr != EINTR && perr != EAGAIN) {
            w->loop_errno = perr;
            world_emit_locked(w, "world.loop_error", "poll", strerror(perr));
            break;
        }
        for (size_t i = 0; pr > 0 && i < n; i++) {
            short re = pfds[i].revents;
            if (!re) {
                continue;
            }
            switch (tags[i].kind) {
                case TAG_WAKE:
                    drain_wake(w->wake_r);
                    break;
                case TAG_LISTEN:
                    conn_accept(w, tags[i].ptr);
                    break;
                case TAG_CLIENT: {
                    WorldConn *c = tags[i].ptr;
                    if (re & (POLLIN | POLLHUP | POLLERR)) {
                        conn_read(w, c);
                    }
                    if ((re & POLLOUT) && !c->dead && c->st == WORLD_CONN_WRITING) {
                        conn_write(w, c);
                    }
                    break;
                }
                case TAG_UPSTREAM:
                    upstream_step(w, tags[i].ptr, re);
                    break;
            }
        }
        world_fire_due_timers_locked(w);
        check_upstream_timeouts(w);
        again = false;
        for (WorldConn *c = w->conns; c; c = c->next) {
            again |= conn_advance(w, c);
        }
        conn_reap(w, false, "closed");
        pthread_mutex_unlock(&w->mu);
        world_flush_events(w);
        pthread_mutex_lock(&w->mu);
    }
    conn_reap(w, true, w->loop_errno ? "loop_error" : "stop");
    pthread_mutex_unlock(&w->mu);
    free(pfds);
    free(tags);
    world_flush_events(w);
    return NULL;
}
