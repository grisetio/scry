#define _DARWIN_C_SOURCE

#include "world_internal.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static _Thread_local int t_flush_depth;

uint64_t world_now_locked(const ScryWorld *w) {
    if (w->frozen) {
        return w->virtual_ns;
    }
    uint64_t mono = scry_monotonic_ns();
    uint64_t elapsed = mono > w->wall_anchor_ns ? mono - w->wall_anchor_ns : 0;
    return w->virtual_ns + elapsed;
}

void world_wake(ScryWorld *w) {
    if (!w || w->wake_w < 0) {
        return;
    }
    char b = 1;
    ssize_t n;
    do {
        n = write(w->wake_w, &b, 1);
    } while (n < 0 && errno == EINTR);
}

void world_emit_locked(ScryWorld *w, const char *kind, const char *target, const char *detail) {
    WorldEvent *e = calloc(1, sizeof(*e));
    if (!e) {
        return;
    }
    e->kind = strdup(kind ? kind : "");
    e->target = strdup(target ? target : "");
    e->detail = strdup(detail ? detail : "");
    if (!e->kind || !e->target || !e->detail) {
        free(e->kind);
        free(e->target);
        free(e->detail);
        free(e);
        return;
    }
    e->virtual_ns = world_now_locked(w);
    if (w->ev_tail) {
        w->ev_tail->next = e;
    } else {
        w->ev_head = e;
    }
    w->ev_tail = e;
}

static void free_events(WorldEvent *e) {
    while (e) {
        WorldEvent *next = e->next;
        free(e->kind);
        free(e->target);
        free(e->detail);
        free(e);
        e = next;
    }
}

void world_flush_events(ScryWorld *w) {
    if (!w || t_flush_depth > 0) {
        return;
    }
    t_flush_depth++;
    pthread_mutex_lock(&w->cb_mu);
    for (;;) {
        pthread_mutex_lock(&w->mu);
        WorldEvent *head = w->ev_head;
        w->ev_head = NULL;
        w->ev_tail = NULL;
        pthread_mutex_unlock(&w->mu);
        if (!head) {
            break;
        }
        for (WorldEvent *e = head; e; e = e->next) {
            if (w->cb) {
                w->cb(w->cb_ctx, e->kind, e->target, e->detail, e->virtual_ns);
            }
        }
        free_events(head);
    }
    pthread_mutex_unlock(&w->cb_mu);
    t_flush_depth--;
}

void scry_world_set_event_callback(ScryWorld *w, ScryWorldEventFn fn, void *ctx) {
    if (!w) {
        return;
    }
    pthread_mutex_lock(&w->cb_mu);
    w->cb = fn;
    w->cb_ctx = ctx;
    pthread_mutex_unlock(&w->cb_mu);
}

static int set_fd_flags(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0) {
        return -1;
    }
    return fcntl(fd, F_SETFD, FD_CLOEXEC);
}

ScryWorld *scry_world_create(const char *socket_dir, const char *state_dir) {
    if (!socket_dir || !*socket_dir) {
        errno = EINVAL;
        return NULL;
    }
    if (!state_dir || !*state_dir) {
        state_dir = socket_dir;
    }
    if (strlen(socket_dir) >= PATH_MAX || strlen(state_dir) >= PATH_MAX) {
        errno = ENAMETOOLONG;
        return NULL;
    }
    ScryWorld *w = calloc(1, sizeof(*w));
    if (!w) {
        return NULL;
    }
    w->wake_r = -1;
    w->wake_w = -1;
    if (pthread_mutex_init(&w->mu, NULL) != 0) {
        free(w);
        return NULL;
    }
    if (pthread_mutex_init(&w->cb_mu, NULL) != 0) {
        pthread_mutex_destroy(&w->mu);
        free(w);
        return NULL;
    }
    snprintf(w->socket_dir, sizeof(w->socket_dir), "%s", socket_dir);
    snprintf(w->state_dir, sizeof(w->state_dir), "%s", state_dir);
    int fds[2];
    if (pipe(fds) != 0) {
        goto fail;
    }
    w->wake_r = fds[0];
    w->wake_w = fds[1];
    if (set_fd_flags(w->wake_r) != 0 || set_fd_flags(w->wake_w) != 0) {
        goto fail;
    }
    w->truth = json_object();
    w->overrides = json_object();
    w->proxy_overrides = json_object();
    w->rules = json_array();
    w->cache = json_object();
    w->cache_meta = json_object();
    if (!w->truth || !w->overrides || !w->proxy_overrides || !w->rules || !w->cache || !w->cache_meta) {
        errno = ENOMEM;
        goto fail;
    }
    w->next_conn_id = 1;
    w->wall_anchor_ns = scry_monotonic_ns();
    json_t *preset = world_builtin_preset("default");
    if (!preset) {
        errno = ENOMEM;
        goto fail;
    }
    pthread_mutex_lock(&w->mu);
    int rc = world_install_state_locked(w, preset, NULL, 0);
    if (rc == 0) {
        world_snapshot_initial_locked(w);
    }
    pthread_mutex_unlock(&w->mu);
    json_decref(preset);
    if (rc != 0 || !w->initial) {
        errno = ENOMEM;
        goto fail;
    }
    return w;
fail: {
    int saved = errno;
    scry_world_destroy(w);
    errno = saved;
    return NULL;
}
}

static void endpoint_close(WorldEndpoint *ep) {
    if (ep->listen_fd >= 0) {
        close(ep->listen_fd);
        ep->listen_fd = -1;
    }
    if (ep->kind == WORLD_EP_UNIX && ep->bound[0]) {
        scry_ipc_cleanup_socket(ep->bound, ep->link);
    }
}

void scry_world_destroy(ScryWorld *w) {
    if (!w) {
        return;
    }
    scry_world_stop(w);
    world_flush_events(w);
    for (size_t i = 0; i < w->ep_count; i++) {
        endpoint_close(w->eps[i]);
        free(w->eps[i]);
    }
    free(w->eps);
    free(w->holds);
    free_events(w->ev_head);
    json_decref(w->truth);
    json_decref(w->overrides);
    json_decref(w->proxy_overrides);
    json_decref(w->rules);
    json_decref(w->cache);
    json_decref(w->cache_meta);
    json_decref(w->initial);
    if (w->wake_r >= 0) {
        close(w->wake_r);
    }
    if (w->wake_w >= 0) {
        close(w->wake_w);
    }
    pthread_mutex_destroy(&w->cb_mu);
    pthread_mutex_destroy(&w->mu);
    free(w);
}

int scry_world_start(ScryWorld *w) {
    if (!w) {
        errno = EINVAL;
        return -1;
    }
    pthread_mutex_lock(&w->mu);
    if (w->running) {
        pthread_mutex_unlock(&w->mu);
        return 0;
    }
    w->stopping = false;
    w->loop_errno = 0;
    int rc = pthread_create(&w->thread, NULL, world_loop_main, w);
    if (rc != 0) {
        pthread_mutex_unlock(&w->mu);
        errno = rc;
        return -1;
    }
    w->running = true;
    world_emit_locked(w, "world.start", w->preset, "");
    pthread_mutex_unlock(&w->mu);
    world_flush_events(w);
    return 0;
}

void scry_world_stop(ScryWorld *w) {
    if (!w) {
        return;
    }
    pthread_mutex_lock(&w->mu);
    if (!w->running) {
        pthread_mutex_unlock(&w->mu);
        return;
    }
    w->stopping = true;
    pthread_t th = w->thread;
    pthread_mutex_unlock(&w->mu);
    world_wake(w);
    pthread_join(th, NULL);
    pthread_mutex_lock(&w->mu);
    w->running = false;
    w->stopping = false;
    world_emit_locked(w, "world.stop", w->preset, "");
    pthread_mutex_unlock(&w->mu);
    world_flush_events(w);
}

static WorldEndpoint *endpoint_alloc_locked(ScryWorld *w) {
    if (w->ep_count == w->ep_cap) {
        size_t ncap = w->ep_cap ? w->ep_cap * 2 : 4;
        WorldEndpoint **n = realloc(w->eps, ncap * sizeof(*n));
        if (!n) {
            return NULL;
        }
        w->eps = n;
        w->ep_cap = ncap;
    }
    WorldEndpoint *ep = calloc(1, sizeof(*ep));
    if (ep) {
        ep->listen_fd = -1;
    }
    return ep;
}

static bool endpoint_conflict_locked(const ScryWorld *w, const char *name, const char *logical) {
    for (size_t i = 0; i < w->ep_count; i++) {
        if (strcmp(w->eps[i]->name, name) == 0 || strcmp(w->eps[i]->logical, logical) == 0) {
            return true;
        }
    }
    return false;
}

static void derive_name(const char *explicit_name, const char *logical, const char *fallback, char *out, size_t out_size) {
    const char *src = (explicit_name && *explicit_name) ? explicit_name : NULL;
    if (!src) {
        const char *slash = strrchr(logical, '/');
        src = (slash && slash[1]) ? slash + 1 : logical;
    }
    if (!src || !*src) {
        src = fallback;
    }
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 1 < out_size; i++) {
        unsigned char ch = (unsigned char)src[i];
        out[j++] = (isalnum(ch) || ch == '-' || ch == '_' || ch == '.') ? (char)ch : '_';
    }
    out[j] = '\0';
    if (j == 0) {
        snprintf(out, out_size, "%s", fallback);
    }
}

static bool copy_checked(char *dst, size_t dst_size, const char *src) {
    int n = snprintf(dst, dst_size, "%s", src ? src : "");
    return n >= 0 && (size_t)n < dst_size;
}

static void install_endpoint_locked(ScryWorld *w, WorldEndpoint *ep) {
    w->eps[w->ep_count++] = ep;
    char detail[SCRY_MAX_PATH * 2];
    snprintf(
        detail,
        sizeof(detail),
        "kind=%s mode=%s bound=%s",
        ep->kind == WORLD_EP_UNIX ? "unix" : "http",
        ep->upstream[0] ? "proxy" : "mock",
        ep->bound);
    world_emit_locked(w, "world.endpoint", ep->logical, detail);
}

int scry_world_add_unix_endpoint(
    ScryWorld *w,
    const char *name,
    const char *logical_path,
    const char *upstream_path,
    char *out_bound_path,
    size_t out_size) {
    if (!w || !logical_path || !*logical_path) {
        errno = EINVAL;
        return -1;
    }
    char ep_name[SCRY_MAX_ID];
    derive_name(name, logical_path, "unix", ep_name, sizeof(ep_name));
    WorldEndpoint tmp;
    memset(&tmp, 0, sizeof(tmp));
    tmp.kind = WORLD_EP_UNIX;
    tmp.listen_fd = -1;
    if (!copy_checked(tmp.name, sizeof(tmp.name), ep_name) ||
        !copy_checked(tmp.logical, sizeof(tmp.logical), logical_path) ||
        !copy_checked(tmp.upstream, sizeof(tmp.upstream), upstream_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    pthread_mutex_lock(&w->mu);
    bool conflict = endpoint_conflict_locked(w, tmp.name, tmp.logical);
    pthread_mutex_unlock(&w->mu);
    if (conflict) {
        errno = EEXIST;
        return -1;
    }
    char sock_name[SCRY_MAX_ID + 16];
    snprintf(sock_name, sizeof(sock_name), "world-%s.sock", tmp.name);
    if (scry_ipc_resolve_socket_path(
            w->socket_dir, sock_name, tmp.bound, sizeof(tmp.bound), tmp.link, sizeof(tmp.link)) != 0) {
        return -1;
    }
    int fd = scry_ipc_listen_unix(tmp.bound, 64);
    if (fd < 0) {
        return -1;
    }
    if (set_fd_flags(fd) != 0) {
        int saved = errno;
        close(fd);
        scry_ipc_cleanup_socket(tmp.bound, NULL);
        errno = saved;
        return -1;
    }
    tmp.listen_fd = fd;
    if (tmp.link[0]) {
        unlink(tmp.link);
        if (symlink(tmp.bound, tmp.link) != 0) {
            tmp.link[0] = '\0';
        }
    }
    if (out_bound_path && out_size > 0 && !copy_checked(out_bound_path, out_size, tmp.bound)) {
        endpoint_close(&tmp);
        errno = ENAMETOOLONG;
        return -1;
    }
    pthread_mutex_lock(&w->mu);
    WorldEndpoint *ep = endpoint_conflict_locked(w, tmp.name, tmp.logical) ? NULL : endpoint_alloc_locked(w);
    if (!ep) {
        int saved = endpoint_conflict_locked(w, tmp.name, tmp.logical) ? EEXIST : ENOMEM;
        pthread_mutex_unlock(&w->mu);
        endpoint_close(&tmp);
        errno = saved;
        return -1;
    }
    *ep = tmp;
    install_endpoint_locked(w, ep);
    pthread_mutex_unlock(&w->mu);
    world_wake(w);
    world_flush_events(w);
    return 0;
}

static int parse_loopback_url(const char *url, uint16_t *out_port, char *out_prefix, size_t prefix_size) {
    if (strncmp(url, "http://", 7) != 0) {
        errno = EINVAL;
        return -1;
    }
    const char *host = url + 7;
    const char *host_end = host + strcspn(host, ":/");
    size_t host_len = (size_t)(host_end - host);
    bool loopback = (host_len == 9 && strncmp(host, "127.0.0.1", 9) == 0) ||
                    (host_len == 9 && strncmp(host, "localhost", 9) == 0);
    if (!loopback) {
        errno = EADDRNOTAVAIL;
        return -1;
    }
    unsigned long port = 80;
    const char *rest = host_end;
    if (*rest == ':') {
        char *end = NULL;
        errno = 0;
        port = strtoul(rest + 1, &end, 10);
        if (errno != 0 || end == rest + 1 || port > 65535) {
            errno = EINVAL;
            return -1;
        }
        rest = end;
    }
    if (*rest && *rest != '/') {
        errno = EINVAL;
        return -1;
    }
    if (out_prefix) {
        size_t plen = strlen(rest);
        while (plen > 0 && rest[plen - 1] == '/') {
            plen--;
        }
        if (plen >= prefix_size) {
            errno = ENAMETOOLONG;
            return -1;
        }
        memcpy(out_prefix, rest, plen);
        out_prefix[plen] = '\0';
    }
    *out_port = (uint16_t)port;
    return 0;
}

int scry_world_add_http_endpoint(
    ScryWorld *w,
    const char *name,
    const char *logical_url,
    const char *upstream_url,
    uint16_t *out_port,
    char *out_bound_url,
    size_t out_size) {
    if (!w || !logical_url || strncmp(logical_url, "http://", 7) != 0) {
        errno = EINVAL;
        return -1;
    }
    WorldEndpoint tmp;
    memset(&tmp, 0, sizeof(tmp));
    tmp.kind = WORLD_EP_HTTP;
    tmp.listen_fd = -1;
    size_t llen = strlen(logical_url);
    while (llen > 7 && logical_url[llen - 1] == '/') {
        llen--;
    }
    if (llen >= sizeof(tmp.logical)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(tmp.logical, logical_url, llen);
    tmp.logical[llen] = '\0';
    if (upstream_url && *upstream_url) {
        if (!copy_checked(tmp.upstream, sizeof(tmp.upstream), upstream_url)) {
            errno = ENAMETOOLONG;
            return -1;
        }
        if (parse_loopback_url(upstream_url, &tmp.up_port, tmp.up_prefix, sizeof(tmp.up_prefix)) != 0) {
            return -1;
        }
        if (tmp.up_port == 0) {
            errno = EINVAL;
            return -1;
        }
    }
    char ep_name[SCRY_MAX_ID];
    if (name && *name) {
        derive_name(name, "", "http", ep_name, sizeof(ep_name));
    } else {
        derive_name(NULL, tmp.logical + 7, "http", ep_name, sizeof(ep_name));
    }
    snprintf(tmp.name, sizeof(tmp.name), "%s", ep_name);
    pthread_mutex_lock(&w->mu);
    bool conflict = endpoint_conflict_locked(w, tmp.name, tmp.logical);
    pthread_mutex_unlock(&w->mu);
    if (conflict) {
        errno = EEXIST;
        return -1;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_len = sizeof(addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons(0);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t alen = sizeof(addr);
    if (set_fd_flags(fd) != 0 || bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 64) != 0 ||
        getsockname(fd, (struct sockaddr *)&addr, &alen) != 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    tmp.listen_fd = fd;
    tmp.port = ntohs(addr.sin_port);
    snprintf(tmp.bound, sizeof(tmp.bound), "http://127.0.0.1:%u", (unsigned)tmp.port);
    if (out_bound_url && out_size > 0 && !copy_checked(out_bound_url, out_size, tmp.bound)) {
        close(fd);
        errno = ENAMETOOLONG;
        return -1;
    }
    if (out_port) {
        *out_port = tmp.port;
    }
    pthread_mutex_lock(&w->mu);
    WorldEndpoint *ep = endpoint_conflict_locked(w, tmp.name, tmp.logical) ? NULL : endpoint_alloc_locked(w);
    if (!ep) {
        int saved = endpoint_conflict_locked(w, tmp.name, tmp.logical) ? EEXIST : ENOMEM;
        pthread_mutex_unlock(&w->mu);
        close(fd);
        errno = saved;
        return -1;
    }
    *ep = tmp;
    install_endpoint_locked(w, ep);
    pthread_mutex_unlock(&w->mu);
    world_wake(w);
    world_flush_events(w);
    return 0;
}

void scry_world_set_home(ScryWorld *w, const char *home) {
    if (!w) {
        return;
    }
    pthread_mutex_lock(&w->mu);
    snprintf(w->home, sizeof(w->home), "%s", home ? home : "");
    pthread_mutex_unlock(&w->mu);
}

static const char *home_relative(const char *logical) {
    if (strncmp(logical, "~/", 2) == 0) {
        return logical + 1;
    }
    if (strncmp(logical, "$HOME/", 6) == 0) {
        return logical + 5;
    }
    return NULL;
}

json_t *scry_world_build_map_json(ScryWorld *w) {
    if (!w) {
        errno = EINVAL;
        return NULL;
    }
    json_t *map = json_object();
    if (!map) {
        return NULL;
    }
    pthread_mutex_lock(&w->mu);
    for (size_t i = 0; i < w->ep_count; i++) {
        const WorldEndpoint *ep = w->eps[i];
        const char *rest = ep->kind == WORLD_EP_UNIX && w->home[0] ? home_relative(ep->logical) : NULL;
        char expanded[PATH_MAX + SCRY_MAX_PATH];
        if (rest) {
            snprintf(expanded, sizeof(expanded), "%s%s", w->home, rest);
        }
        json_object_set_new(map, rest ? expanded : ep->logical, json_string(ep->bound));
    }
    pthread_mutex_unlock(&w->mu);
    return map;
}

static size_t hold_index_locked(const ScryWorld *w, const char *id) {
    for (size_t i = 0; i < w->hold_count; i++) {
        if (strcmp(w->holds[i].id, id) == 0) {
            return i;
        }
    }
    return SIZE_MAX;
}

int scry_world_hold(ScryWorld *w, const char *target, const char *hold_id, char *err_buf, size_t err_size) {
    if (err_buf && err_size) {
        err_buf[0] = '\0';
    }
    if (!w || !target || !*target) {
        world_set_err(err_buf, err_size, "hold target required");
        errno = EINVAL;
        return -1;
    }
    if (!hold_id || !*hold_id) {
        hold_id = target;
    }
    if (strlen(hold_id) >= SCRY_MAX_ID || strlen(target) >= SCRY_MAX_TEXT) {
        world_set_err(err_buf, err_size, "hold id must be < %d bytes and target < %d bytes", SCRY_MAX_ID, SCRY_MAX_TEXT);
        errno = ENAMETOOLONG;
        return -1;
    }
    if (strcmp(hold_id, "*") == 0) {
        world_set_err(err_buf, err_size, "hold id '*' is reserved for release-all");
        errno = EINVAL;
        return -1;
    }
    pthread_mutex_lock(&w->mu);
    size_t idx = hold_index_locked(w, hold_id);
    if (idx != SIZE_MAX) {
        bool same = strcmp(w->holds[idx].target, target) == 0;
        char existing[SCRY_MAX_TEXT];
        snprintf(existing, sizeof(existing), "%s", w->holds[idx].target);
        pthread_mutex_unlock(&w->mu);
        if (same) {
            return 0;
        }
        world_set_err(err_buf, err_size, "hold '%s' already active on target '%s'", hold_id, existing);
        errno = EEXIST;
        return -1;
    }
    if (w->hold_count == w->hold_cap) {
        size_t ncap = w->hold_cap ? w->hold_cap * 2 : 8;
        WorldHold *n = realloc(w->holds, ncap * sizeof(*n));
        if (!n) {
            pthread_mutex_unlock(&w->mu);
            world_set_err(err_buf, err_size, "out of memory");
            errno = ENOMEM;
            return -1;
        }
        w->holds = n;
        w->hold_cap = ncap;
    }
    WorldHold *h = &w->holds[w->hold_count++];
    h->captured = false;
    snprintf(h->id, sizeof(h->id), "%s", hold_id);
    snprintf(h->target, sizeof(h->target), "%s", target);
    char detail[SCRY_MAX_ID + 8];
    snprintf(detail, sizeof(detail), "id=%s", hold_id);
    world_emit_locked(w, "world.hold", target, detail);
    pthread_mutex_unlock(&w->mu);
    world_flush_events(w);
    return 0;
}

int scry_world_release(ScryWorld *w, const char *hold_id, size_t *out_released, char *err_buf, size_t err_size) {
    if (err_buf && err_size) {
        err_buf[0] = '\0';
    }
    if (out_released) {
        *out_released = 0;
    }
    if (!w || !hold_id || !*hold_id) {
        world_set_err(err_buf, err_size, "hold id required");
        errno = EINVAL;
        return -1;
    }
    bool all = strcmp(hold_id, "*") == 0;
    pthread_mutex_lock(&w->mu);
    size_t idx = all ? SIZE_MAX : hold_index_locked(w, hold_id);
    bool held_conn = false;
    for (WorldConn *c = w->conns; c && !held_conn; c = c->next) {
        held_conn = c->hold_id[0] && (all || strcmp(c->hold_id, hold_id) == 0);
    }
    if (!all && idx == SIZE_MAX && !held_conn) {
        pthread_mutex_unlock(&w->mu);
        world_set_err(err_buf, err_size, "no active hold '%s'", hold_id);
        errno = ENOENT;
        return -1;
    }
    if (all) {
        w->hold_count = 0;
    } else if (idx != SIZE_MAX) {
        memmove(&w->holds[idx], &w->holds[idx + 1], (w->hold_count - idx - 1) * sizeof(WorldHold));
        w->hold_count--;
    }
    size_t released = world_release_held_conns_locked(w, all ? NULL : hold_id, "release");
    char detail[64];
    snprintf(detail, sizeof(detail), "released=%zu", released);
    world_emit_locked(w, "world.release", hold_id, detail);
    pthread_mutex_unlock(&w->mu);
    if (out_released) {
        *out_released = released;
    }
    world_wake(w);
    world_flush_events(w);
    return 0;
}

void world_release_all_holds_locked(ScryWorld *w, const char *reason) {
    w->hold_count = 0;
    size_t released = world_release_held_conns_locked(w, NULL, reason);
    if (released > 0) {
        char detail[64];
        snprintf(detail, sizeof(detail), "released=%zu", released);
        world_emit_locked(w, "world.release", reason ? reason : "*", detail);
    }
}

json_t *scry_world_clock_json(ScryWorld *w) {
    if (!w) {
        errno = EINVAL;
        return NULL;
    }
    pthread_mutex_lock(&w->mu);
    uint64_t deadline = 0;
    size_t armed = 0;
    bool has = world_next_timer_locked(w, &deadline, &armed);
    json_t *out = json_pack(
        "{s:b, s:I, s:s, s:I, s:o}",
        "frozen",
        w->frozen,
        "virtual_ns",
        (json_int_t)world_now_locked(w),
        "source",
        w->frozen ? "virtual" : "wall",
        "pending_timers",
        (json_int_t)armed,
        "next_timer_ns",
        has ? json_integer((json_int_t)deadline) : json_null());
    pthread_mutex_unlock(&w->mu);
    return out;
}

uint64_t scry_world_clock_now_ns(ScryWorld *w, bool *out_frozen) {
    if (!w) {
        if (out_frozen) {
            *out_frozen = false;
        }
        return 0;
    }
    pthread_mutex_lock(&w->mu);
    uint64_t now = world_now_locked(w);
    if (out_frozen) {
        *out_frozen = w->frozen;
    }
    pthread_mutex_unlock(&w->mu);
    return now;
}

int scry_world_clock_freeze(ScryWorld *w) {
    if (!w) {
        errno = EINVAL;
        return -1;
    }
    pthread_mutex_lock(&w->mu);
    if (!w->frozen) {
        w->virtual_ns = world_now_locked(w);
        w->frozen = true;
        world_emit_locked(w, "clock.freeze", "clock", "");
    }
    pthread_mutex_unlock(&w->mu);
    world_wake(w);
    world_flush_events(w);
    return 0;
}

int scry_world_clock_resume(ScryWorld *w) {
    if (!w) {
        errno = EINVAL;
        return -1;
    }
    pthread_mutex_lock(&w->mu);
    if (w->frozen) {
        w->wall_anchor_ns = scry_monotonic_ns();
        w->frozen = false;
        world_emit_locked(w, "clock.resume", "clock", "");
    }
    pthread_mutex_unlock(&w->mu);
    world_wake(w);
    world_flush_events(w);
    return 0;
}

static int advance_locked(ScryWorld *w, uint64_t delta_ns) {
    if (delta_ns > UINT64_MAX - world_now_locked(w)) {
        errno = ERANGE;
        return -1;
    }
    w->virtual_ns += delta_ns;
    return 0;
}

int scry_world_clock_step_ns(ScryWorld *w, uint64_t delta_ns, size_t *out_fired_timers) {
    if (out_fired_timers) {
        *out_fired_timers = 0;
    }
    if (!w) {
        errno = EINVAL;
        return -1;
    }
    pthread_mutex_lock(&w->mu);
    if (advance_locked(w, delta_ns) != 0) {
        pthread_mutex_unlock(&w->mu);
        return -1;
    }
    size_t fired = world_fire_due_timers_locked(w);
    char detail[96];
    snprintf(detail, sizeof(detail), "delta_ns=%llu fired=%zu", (unsigned long long)delta_ns, fired);
    world_emit_locked(w, "clock.step", "clock", detail);
    pthread_mutex_unlock(&w->mu);
    if (out_fired_timers) {
        *out_fired_timers = fired;
    }
    world_wake(w);
    world_flush_events(w);
    return 0;
}

int scry_world_clock_fire_next_timer(ScryWorld *w, uint64_t *out_new_ns, size_t *out_fired_timers) {
    if (out_fired_timers) {
        *out_fired_timers = 0;
    }
    if (!w) {
        errno = EINVAL;
        return -1;
    }
    pthread_mutex_lock(&w->mu);
    uint64_t deadline = 0;
    size_t armed = 0;
    size_t fired = 0;
    if (world_next_timer_locked(w, &deadline, &armed)) {
        uint64_t now = world_now_locked(w);
        if (deadline > now && advance_locked(w, deadline - now) != 0) {
            pthread_mutex_unlock(&w->mu);
            return -1;
        }
        fired = world_fire_due_timers_locked(w);
    }
    uint64_t now = world_now_locked(w);
    char detail[96];
    snprintf(detail, sizeof(detail), "virtual_ns=%llu fired=%zu", (unsigned long long)now, fired);
    world_emit_locked(w, "clock.fire_next_timer", "clock", detail);
    pthread_mutex_unlock(&w->mu);
    if (out_new_ns) {
        *out_new_ns = now;
    }
    if (out_fired_timers) {
        *out_fired_timers = fired;
    }
    world_wake(w);
    world_flush_events(w);
    return 0;
}

static json_t *endpoints_json_locked(const ScryWorld *w) {
    json_t *arr = json_array();
    for (size_t i = 0; i < w->ep_count; i++) {
        const WorldEndpoint *ep = w->eps[i];
        json_array_append_new(
            arr,
            json_pack(
                "{s:s, s:s, s:s, s:s, s:s, s:s, s:s, s:I}",
                "name",
                ep->name,
                "kind",
                ep->kind == WORLD_EP_UNIX ? "unix" : "http",
                "mode",
                ep->upstream[0] ? "proxy" : "mock",
                "logical",
                ep->logical,
                "upstream",
                ep->upstream,
                "bound",
                ep->bound,
                "link",
                ep->link,
                "port",
                (json_int_t)ep->port));
    }
    return arr;
}

json_t *scry_world_show_json(ScryWorld *w) {
    if (!w) {
        errno = EINVAL;
        return NULL;
    }
    json_t *clock = scry_world_clock_json(w);
    json_t *diff = scry_world_diff_truth_vs_cache(w);
    pthread_mutex_lock(&w->mu);
    json_t *holds = json_array();
    for (size_t i = 0; i < w->hold_count; i++) {
        size_t pending = 0;
        for (WorldConn *c = w->conns; c; c = c->next) {
            pending += strcmp(c->hold_id, w->holds[i].id) == 0;
        }
        json_array_append_new(
            holds,
            json_pack(
                "{s:s, s:s, s:I}", "id", w->holds[i].id, "target", w->holds[i].target, "pending", (json_int_t)pending));
    }
    json_t *out = json_pack(
        "{s:s, s:o, s:o, s:o, s:o, s:o, s:o, s:o, s:o, s:o, s:o, s:I, s:I, s:b, s:o}",
        "preset",
        w->preset,
        "ground_truth",
        json_deep_copy(w->truth),
        "endpoints",
        json_deep_copy(w->overrides),
        "rules",
        json_deep_copy(w->rules),
        "holds",
        holds,
        "pending",
        world_pending_json_locked(w),
        "bound_endpoints",
        endpoints_json_locked(w),
        "cached_observations",
        json_deep_copy(w->cache),
        "cached_observed_at_ns",
        json_deep_copy(w->cache_meta),
        "truth_vs_cache",
        diff ? diff : json_null(),
        "clock",
        clock ? clock : json_null(),
        "requests_total",
        (json_int_t)w->requests_total,
        "open_connections",
        (json_int_t)w->conn_count,
        "running",
        w->running,
        "loop_error",
        w->loop_errno ? json_string(strerror(w->loop_errno)) : json_null());
    pthread_mutex_unlock(&w->mu);
    return out;
}
