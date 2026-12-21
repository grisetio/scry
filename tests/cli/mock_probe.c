#define _DARWIN_C_SOURCE

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <jansson.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define MAX_ELEMS 512
#define CTL_POLL_MS 15

typedef struct {
    char ref[16];
    char role[32];
    char title[64];
    char ident[32];
    char ivar[32];
    char loc[64];
    char value[160];
    double x, y, w, h;
    bool enabled;
    bool visible;
    uint8_t ink[3];
} Elem;

static Elem elems[MAX_ELEMS];
static size_t elem_count;
static unsigned generation = 1;
static unsigned image_rev = 1;
static unsigned clicks;
static int probe_fd = -1;
static char ctl_dir[1024];
static char stage[16] = "layout";
static char host[16] = "local";
static bool diverge_glass;
static char world_unix[1024];
static char world_http_host[64] = "127.0.0.1";
static int world_http_port;
static bool pointer_down;
static double pointer_x, pointer_y;
static char pointer_ref[16];
static unsigned long long last_action_id;
static bool pixels;
static bool leak;
static unsigned metric_calls;
static pthread_mutex_t file_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t apply_mu = PTHREAD_MUTEX_INITIALIZER;
static json_t *pending_applies;

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void ctl_path(char *out, size_t size, const char *name) {
    snprintf(out, size, "%s/%s", ctl_dir, name);
}

static void write_atomic(const char *path, const char *text) {
    char tmp[1200];
    snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid());
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fputs(text, f);
    fclose(f);
    rename(tmp, path);
}

static void write_json_file(const char *path, json_t *value) {
    char *text = json_dumps(value, JSON_COMPACT | JSON_SORT_KEYS);
    if (text) write_atomic(path, text);
    free(text);
}

static void log_op(json_t *req) {
    if (!ctl_dir[0]) return;
    char path[1200];
    ctl_path(path, sizeof(path), "ops.log");
    json_t *line = json_pack("{s:i,s:s,s:O,s:O,s:O,s:s}", "pid", (int)getpid(),
        "op", json_string_value(json_object_get(req, "op")) ? json_string_value(json_object_get(req, "op")) : "",
        "id", json_object_get(req, "id") ? json_object_get(req, "id") : json_null(),
        "action_id", json_object_get(req, "action_id") ? json_object_get(req, "action_id") : json_null(),
        "params", json_object_get(req, "params") ? json_object_get(req, "params") : json_null(),
        "stage", stage);
    char *text = json_dumps(line, JSON_COMPACT | JSON_SORT_KEYS);
    json_decref(line);
    if (!text) return;
    pthread_mutex_lock(&file_mu);
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd >= 0) {
        size_t n = strlen(text);
        text[n] = '\n';
        ssize_t w = write(fd, text, n + 1);
        (void)w;
        close(fd);
    }
    pthread_mutex_unlock(&file_mu);
    free(text);
}

static Elem *add_elem(const char *role, const char *title, const char *ident, const char *ivar,
                      const char *loc, double x, double y, double w, double h) {
    if (elem_count >= MAX_ELEMS) return NULL;
    Elem *e = &elems[elem_count];
    memset(e, 0, sizeof(*e));
    snprintf(e->ref, sizeof(e->ref), "@e%zu", elem_count + 1);
    snprintf(e->role, sizeof(e->role), "%s", role);
    snprintf(e->title, sizeof(e->title), "%s", title);
    snprintf(e->ident, sizeof(e->ident), "%s", ident);
    snprintf(e->ivar, sizeof(e->ivar), "%s", ivar);
    snprintf(e->loc, sizeof(e->loc), "%s", loc);
    e->x = x;
    e->y = y;
    e->w = w;
    e->h = h;
    e->enabled = true;
    e->visible = true;
    e->ink[0] = e->ink[1] = e->ink[2] = 0x20;
    elem_count++;
    return e;
}

static void build_ui(int extra) {
    add_elem("AXButton", "Stop", "stop", "stopButton", "Controls.m:42", 10, 20, 80, 24);
    Elem *status = add_elem("AXStaticText", "Status", "status", "statusLabel", "Controls.m:57", 102, 20, 160, 24);
    snprintf(status->value, sizeof(status->value), "idle");
    add_elem("AXButton", "Toggle", "toggle", "toggleButton", "Controls.m:63", 10, 60, 80, 24);
    add_elem("AXButton", "Fetch", "fetch", "fetchButton", "Network.m:18", 102, 60, 80, 24);
    add_elem("AXButton", "Animate", "animate", "animateButton", "Motion.m:31", 194, 60, 80, 24);
    add_elem("AXButton", "Crash", "crash", "crashButton", "Crash.m:9", 10, 100, 80, 24);
    add_elem("AXButton", "Exit", "exit", "exitButton", "Crash.m:21", 102, 100, 80, 24);
    add_elem("AXButton", "Share", "share", "shareButton", "Share.m:12", 194, 100, 80, 24);
    for (int i = 0; i < extra; i++) {
        char title[32], ident[32];
        snprintf(title, sizeof(title), "Row %d", i + 1);
        snprintf(ident, sizeof(ident), "row-%d", i + 1);
        add_elem("AXStaticText", title, ident, "", "Rows.m:7", 302, 20 + i * 20.0, 200, 16);
    }
}

static Elem *by_ref(const char *ref) {
    if (!ref) return NULL;
    for (size_t i = 0; i < elem_count; i++) {
        if (strcmp(elems[i].ref, ref) == 0) return &elems[i];
    }
    return NULL;
}

static Elem *by_ident(const char *ident) {
    for (size_t i = 0; i < elem_count; i++) {
        if (strcmp(elems[i].ident, ident) == 0) return &elems[i];
    }
    return NULL;
}

static Elem *hit_test(double x, double y) {
    Elem *best = NULL;
    for (size_t i = 0; i < elem_count; i++) {
        Elem *e = &elems[i];
        if (!e->visible || x < e->x || x >= e->x + e->w || y < e->y || y >= e->y + e->h) continue;
        if (!best || e->w * e->h <= best->w * best->h) best = e;
    }
    return best;
}

static void bump(void) {
    generation++;
    image_rev++;
}

static json_t *elem_json(const Elem *e) {
    json_t *v = json_pack("{s:s,s:s,s:s,s:s,s:{s:f,s:f,s:f,s:f},s:b,s:b}", "ref", e->ref, "role", e->role,
        "title", e->title, "identifier", e->ident, "frame", "x", e->x, "y", e->y, "w", e->w, "h", e->h,
        "visible", e->visible, "enabled", e->enabled);
    if (e->ivar[0]) json_object_set_new(v, "owning_ivar", json_string(e->ivar));
    if (e->loc[0]) json_object_set_new(v, "source_loc", json_string(e->loc));
    if (e->value[0]) json_object_set_new(v, "value", json_string(e->value));
    if (strcmp(e->role, "AXStaticText") == 0) json_object_set_new(v, "is_text", json_true());
    return v;
}

static json_t *tree_json(void) {
    json_t *list = json_array();
    for (size_t i = 0; i < elem_count; i++) json_array_append_new(list, elem_json(&elems[i]));
    return json_pack("{s:i,s:i,s:f,s:o}", "generation", (int)generation, "image_rev", (int)image_rev,
                     "backing_scale", 2.0, "elements", list);
}

static int send_json(json_t *value) {
    char *text = json_dumps(value, JSON_COMPACT);
    if (!text) return -1;
    size_t n = strlen(text);
    char *line = malloc(n + 2);
    if (!line) {
        free(text);
        return -1;
    }
    memcpy(line, text, n);
    line[n++] = '\n';
    free(text);
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(probe_fd, line + off, n - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) {
            free(line);
            return -1;
        }
        off += (size_t)w;
    }
    free(line);
    return 0;
}

static void send_frame(json_t *frame) {
    if (!json_object_get(frame, "v")) json_object_set_new(frame, "v", json_integer(1));
    send_json(frame);
}

static void emit_event(const char *kind, const char *target, const char *detail, const char *loc,
                       long long duration_us, unsigned long long action_id) {
    json_t *frame = json_pack("{s:i,s:s,s:I,s:{s:s,s:s,s:s,s:s,s:I,s:I}}", "v", 1, "type", "event",
        "action_id", (json_int_t)action_id, "event", "kind", kind, "target_id", target, "detail", detail,
        "source_loc", loc, "monotonic_ns", (json_int_t)now_ns(), "duration_us", (json_int_t)duration_us);
    send_frame(frame);
    json_decref(frame);
}

static int connect_unix(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) {
        close(fd);
        errno = ENAMETOOLONG;
        return -1;
    }
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    return fd;
}

static int connect_tcp(const char *ip, int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, ip, &addr.sin_addr);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    return fd;
}

static bool write_all(int fd, const char *data, size_t n) {
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(fd, data + off, n - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        off += (size_t)w;
    }
    return true;
}

static char *read_until(int fd, bool line_only, int timeout_ms, size_t *out_len, bool *timed_out) {
    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    uint64_t deadline = now_ns() + (uint64_t)timeout_ms * 1000000ull;
    *timed_out = false;
    for (;;) {
        uint64_t now = now_ns();
        if (now >= deadline) {
            *timed_out = true;
            break;
        }
        struct pollfd p = {.fd = fd, .events = POLLIN};
        int rc = poll(&p, 1, (int)((deadline - now) / 1000000ull) + 1);
        if (rc < 0 && errno == EINTR) continue;
        if (rc == 0) continue;
        if (rc < 0) break;
        if (len + 1024 >= cap) {
            cap *= 2;
            char *next = realloc(buf, cap);
            if (!next) break;
            buf = next;
        }
        ssize_t r = read(fd, buf + len, cap - len - 1);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        len += (size_t)r;
        if (line_only && memchr(buf, '\n', len)) break;
    }
    buf[len] = 0;
    *out_len = len;
    return buf;
}

static json_t *rpc_call(const char *method, json_t *params, int timeout_ms) {
    uint64_t start = now_ns();
    json_t *result = json_pack("{s:s,s:s}", "kind", "unix", "method", method);
    int fd = world_unix[0] ? connect_unix(world_unix) : -1;
    if (fd < 0) {
        json_object_set_new(result, "error", json_string(strerror(errno)));
        json_object_set_new(result, "ok", json_false());
        return result;
    }
    static int next_id = 100;
    json_t *req = json_pack("{s:i,s:s,s:O}", "id", __atomic_add_fetch(&next_id, 1, __ATOMIC_SEQ_CST),
                            "method", method, "params", params ? params : json_object());
    if (!params) json_decref(json_object_get(req, "params"));
    char *text = json_dumps(req, JSON_COMPACT);
    json_decref(req);
    size_t n = strlen(text);
    char *line = malloc(n + 2);
    memcpy(line, text, n);
    line[n] = '\n';
    free(text);
    bool sent = write_all(fd, line, n + 1);
    free(line);
    size_t len = 0;
    bool timed_out = false;
    char *reply = sent ? read_until(fd, true, timeout_ms, &len, &timed_out) : NULL;
    close(fd);
    json_t *parsed = reply && len ? json_loads(reply, JSON_DISABLE_EOF_CHECK, NULL) : NULL;
    free(reply);
    json_object_set_new(result, "ok", json_boolean(parsed != NULL));
    json_object_set_new(result, "dropped", json_boolean(sent && !parsed && !timed_out));
    json_object_set_new(result, "timed_out", json_boolean(timed_out));
    json_object_set_new(result, "reply", parsed ? parsed : json_null());
    json_object_set_new(result, "elapsed_ms", json_real((double)(now_ns() - start) / 1e6));
    return result;
}

static json_t *http_call(const char *method, const char *path, const char *body, int timeout_ms) {
    uint64_t start = now_ns();
    json_t *result = json_pack("{s:s,s:s,s:s}", "kind", "http", "method", method, "path", path);
    int fd = world_http_port ? connect_tcp(world_http_host, world_http_port) : -1;
    if (fd < 0) {
        json_object_set_new(result, "error", json_string(strerror(errno)));
        json_object_set_new(result, "ok", json_false());
        return result;
    }
    char head[2048];
    size_t blen = body ? strlen(body) : 0;
    int hn = snprintf(head, sizeof(head),
        "%s %s HTTP/1.1\r\nHost: %s:%d\r\nConnection: close\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n\r\n",
        method, path, world_http_host, world_http_port, blen);
    bool sent = write_all(fd, head, (size_t)hn) && (!blen || write_all(fd, body, blen));
    size_t len = 0;
    bool timed_out = false;
    char *reply = sent ? read_until(fd, false, timeout_ms, &len, &timed_out) : NULL;
    close(fd);
    int status = 0;
    if (reply && len > 12 && sscanf(reply, "HTTP/1.%*d %d", &status) != 1) status = 0;
    char *split = reply ? strstr(reply, "\r\n\r\n") : NULL;
    json_t *parsed = split ? json_loads(split + 4, JSON_DECODE_ANY, NULL) : NULL;
    json_object_set_new(result, "ok", json_boolean(status > 0));
    json_object_set_new(result, "status", json_integer(status));
    json_object_set_new(result, "dropped", json_boolean(sent && status == 0 && !timed_out));
    json_object_set_new(result, "timed_out", json_boolean(timed_out));
    json_object_set_new(result, "body", parsed ? parsed : json_string(split ? split + 4 : ""));
    json_object_set_new(result, "elapsed_ms", json_real((double)(now_ns() - start) / 1e6));
    free(reply);
    return result;
}

static void *async_request(void *arg) {
    json_t *cmd = arg;
    const char *name = json_string_value(json_object_get(cmd, "name"));
    const char *op = json_string_value(json_object_get(cmd, "op"));
    int timeout = (int)json_integer_value(json_object_get(cmd, "timeout_ms"));
    if (timeout <= 0) timeout = 8000;
    json_t *result;
    uint64_t started = now_ns();
    if (op && strcmp(op, "http") == 0) {
        const char *method = json_string_value(json_object_get(cmd, "method"));
        const char *path = json_string_value(json_object_get(cmd, "path"));
        const char *body = json_string_value(json_object_get(cmd, "body"));
        result = http_call(method ? method : "GET", path ? path : "/", body, timeout);
    } else {
        const char *method = json_string_value(json_object_get(cmd, "method"));
        result = rpc_call(method ? method : "get", json_object_get(cmd, "params"), timeout);
    }
    json_t *apply = json_object_get(cmd, "apply");
    if (json_is_object(apply)) {
        pthread_mutex_lock(&apply_mu);
        if (!pending_applies) pending_applies = json_array();
        json_array_append(pending_applies, apply);
        pthread_mutex_unlock(&apply_mu);
    }
    json_object_set_new(result, "name", json_string(name ? name : "anon"));
    json_object_set_new(result, "started_ns", json_integer((json_int_t)started));
    json_object_set_new(result, "finished_ns", json_integer((json_int_t)now_ns()));
    char file[256], path[1400];
    snprintf(file, sizeof(file), "res-%s.json", name ? name : "anon");
    ctl_path(path, sizeof(path), file);
    write_json_file(path, result);
    json_decref(result);
    json_decref(cmd);
    return NULL;
}

static void fetch_into_status(void) {
    Elem *status = by_ident("status");
    json_t *params = json_pack("{s:s}", "path", "service.status");
    json_t *res = rpc_call("get", params, 3000);
    json_decref(params);
    json_t *reply = json_object_get(res, "reply");
    json_t *err = json_object_get(reply, "error");
    json_t *val = json_object_get(reply, "result");
    if (json_is_true(json_object_get(res, "dropped"))) snprintf(status->value, sizeof(status->value), "fetch:dropped");
    else if (err && !json_is_null(err)) {
        json_t *code = json_object_get(err, "code");
        snprintf(status->value, sizeof(status->value), "fetch:error:%lld",
                 json_is_integer(code) ? (long long)json_integer_value(code) : -1LL);
    } else if (json_is_string(val)) snprintf(status->value, sizeof(status->value), "fetch:%s", json_string_value(val));
    else if (!json_is_true(json_object_get(res, "ok"))) snprintf(status->value, sizeof(status->value), "fetch:failed");
    else {
        char *dump = json_dumps(val, JSON_COMPACT | JSON_ENCODE_ANY);
        snprintf(status->value, sizeof(status->value), "fetch:%s", dump ? dump : "?");
        free(dump);
    }
    json_decref(res);
}

static bool glass_diverges(void) {
    return diverge_glass && strcmp(stage, "glass") == 0;
}

static json_t *activate(Elem *target, unsigned long long action_id) {
    Elem *status = by_ident("status");
    if (!target) return json_pack("{s:n}", "hit");
    if (strcmp(target->ident, "stop") == 0) {
        clicks++;
        if (glass_diverges()) snprintf(status->value, sizeof(status->value), "glass diverged #%u", clicks);
        else snprintf(status->value, sizeof(status->value), "clicked %s #%u", target->title, clicks);
    } else if (strcmp(target->ident, "toggle") == 0) {
        Elem *stop = by_ident("stop");
        snprintf(stop->title, sizeof(stop->title), "%s", strcmp(stop->title, "Stop") == 0 ? "Start" : "Stop");
    } else if (strcmp(target->ident, "fetch") == 0) {
        fetch_into_status();
    } else if (strcmp(target->ident, "animate") == 0) {
        emit_event("ipc.dispatch", target->ref, "mouseDown/mouseUp delivered", target->loc, 40, action_id);
        emit_event("layout.pass", target->ref, "layoutSubtreeIfNeeded", target->loc, 900, action_id);
        emit_event("ca.commit", target->ref, "commit order=2000001", target->loc, 300, action_id);
        emit_event("main.stall", target->ref, "main thread blocked 12ms", target->loc, 12000, action_id);
        clicks++;
        snprintf(status->value, sizeof(status->value), "animated #%u", clicks);
    } else if (strcmp(target->ident, "share") == 0) {
        emit_event("sandbox.denied", target->ref, "NSWorkspace openURL https://example.invalid", target->loc, 0,
                   action_id);
        snprintf(status->value, sizeof(status->value), "share refused");
    } else if (strcmp(target->ident, "crash") == 0) {
        fprintf(stderr, "mock_probe: deliberate abort from Crash button marker=CRASH-7731\n");
        fflush(stderr);
        signal(SIGABRT, SIG_DFL);
        abort();
    } else if (strcmp(target->ident, "exit") == 0) {
        fprintf(stderr, "mock_probe: deliberate exit 7 marker=EXIT-4410\n");
        fflush(stderr);
        _exit(7);
    } else {
        return json_pack("{s:s,s:b}", "hit", target->ref, "effect", false);
    }
    bump();
    return json_pack("{s:s}", "hit", target->ref);
}


#define SCALE 2

static void canvas_size(uint32_t *w, uint32_t *h) {
    double right = 0, bottom = 0;
    for (size_t i = 0; i < elem_count; i++) {
        if (elems[i].x + elems[i].w > right) right = elems[i].x + elems[i].w;
        if (elems[i].y + elems[i].h > bottom) bottom = elems[i].y + elems[i].h;
    }
    *w = (uint32_t)(right + 8) * SCALE;
    *h = (uint32_t)(bottom + 8) * SCALE;
}

static void fill(uint8_t *rgba, uint32_t w, uint32_t h, double x, double y, double rw, double rh, const uint8_t c[3]) {
    for (uint32_t py = (uint32_t)(y * SCALE); py < (uint32_t)((y + rh) * SCALE) && py < h; py++) {
        for (uint32_t px = (uint32_t)(x * SCALE); px < (uint32_t)((x + rw) * SCALE) && px < w; px++) {
            uint8_t *p = rgba + ((size_t)py * w + px) * 4;
            p[0] = c[0];
            p[1] = c[1];
            p[2] = c[2];
            p[3] = 255;
        }
    }
}

static uint8_t *render(uint32_t *w, uint32_t *h, const Elem *blank) {
    canvas_size(w, h);
    uint8_t *rgba = malloc((size_t)*w * *h * 4);
    if (!rgba) return NULL;
    memset(rgba, 255, (size_t)*w * *h * 4);
    const uint8_t black[3] = {0, 0, 0};
    for (size_t i = 0; i < elem_count; i++) {
        const Elem *e = &elems[i];
        if (!e->visible || strcmp(e->role, "AXStaticText") != 0) continue;
        if (e == blank) {
            fill(rgba, *w, *h, e->x, e->y, e->w, e->h, black);
            continue;
        }
        for (double gx = e->x + 4; gx + 2 <= e->x + e->w - 4; gx += 5)
            fill(rgba, *w, *h, gx, e->y + e->h * 0.25, 2, e->h * 0.5, e->ink);
    }
    return rgba;
}

static json_t *write_frame(const char *path, const Elem *blank) {
    uint32_t w, h;
    uint8_t *rgba = render(&w, &h, blank);
    FILE *f = rgba && path ? fopen(path, "wb") : NULL;
    bool ok = f && fwrite(rgba, 4, (size_t)w * h, f) == (size_t)w * h;
    if (f) fclose(f);
    free(rgba);
    if (!ok) return NULL;
    uint64_t now = now_ns();
    return json_pack("{s:s,s:s,s:i,s:i,s:i,s:f,s:i,s:I,s:I}", "path", path, "format", "rgba", "width", (int)w,
                     "height", (int)h, "stride_bytes", (int)w * 4, "backing_scale", (double)SCALE,
                     "image_rev", (int)image_rev, "capture_ns", (json_int_t)now, "display_time_ns", (json_int_t)now);
}

static json_t *film_frame(const char *dir, size_t index, const Elem *blank) {
    char path[1400];
    snprintf(path, sizeof(path), "%s/mock-film-%zu.rgba", dir, index);
    return write_frame(path, blank);
}

static void parse_ink(Elem *e, const char *hex) {
    unsigned value;
    if (!hex || hex[0] != '#' || sscanf(hex + 1, "%6x", &value) != 1) return;
    e->ink[0] = (uint8_t)(value >> 16);
    e->ink[1] = (uint8_t)(value >> 8);
    e->ink[2] = (uint8_t)value;
}

static bool point_of(json_t *params, double *x, double *y) {
    json_t *jx = json_object_get(params, "x"), *jy = json_object_get(params, "y");
    if (json_is_number(jx) && json_is_number(jy)) {
        *x = json_number_value(jx);
        *y = json_number_value(jy);
        return true;
    }
    json_t *at = json_object_get(params, "at");
    if (json_is_object(at) && json_is_number(json_object_get(at, "x"))) {
        *x = json_number_value(json_object_get(at, "x"));
        *y = json_number_value(json_object_get(at, "y"));
        return true;
    }
    return false;
}

static Elem *target_of(json_t *params, double *x, double *y) {
    Elem *e = by_ref(json_string_value(json_object_get(params, "ref")));
    if (e) {
        *x = e->x + e->w / 2;
        *y = e->y + e->h / 2;
        return e;
    }
    if (point_of(params, x, y)) return hit_test(*x, *y);
    return NULL;
}

static void reply(json_t *req, json_t *data, const char *err_code, const char *err_msg) {
    json_t *out = json_pack("{s:i,s:s,s:O,s:O,s:b}", "v", 1, "type", "reply", "id", json_object_get(req, "id"),
                            "action_id", json_object_get(req, "action_id"), "ok", err_code == NULL);
    if (err_code) {
        json_object_set_new(out, "error", json_pack("{s:s,s:s}", "code", err_code, "message", err_msg));
        json_decref(data);
    } else {
        json_object_set_new(out, "error", json_null());
        json_object_set_new(out, "data", data ? data : json_object());
    }
    send_json(out);
    json_decref(out);
}

static void handle(json_t *req) {
    log_op(req);
    const char *op = json_string_value(json_object_get(req, "op"));
    json_t *params = json_object_get(req, "params");
    unsigned long long action_id = (unsigned long long)json_integer_value(json_object_get(req, "action_id"));
    last_action_id = action_id;
    double x = 0, y = 0;
    if (!op) {
        reply(req, NULL, "BAD_REQUEST", "missing op");
    } else if (strcmp(op, "ping") == 0) {
        reply(req, json_pack("{s:b,s:i}", "pong", 1, "pid", (int)getpid()), NULL, NULL);
    } else if (strcmp(op, "see") == 0) {
        reply(req, tree_json(), NULL, NULL);
    } else if (strcmp(op, "click") == 0 || strcmp(op, "press") == 0) {
        Elem *target = target_of(params, &x, &y);
        const char *dir = json_string_value(json_object_get(params, "out_dir"));
        bool film = pixels && dir && json_is_true(json_object_get(params, "film"));
        json_t *frames = film ? json_array() : NULL;
        if (film) json_array_append_new(frames, film_frame(dir, 0, NULL));
        bool flash = film && target && strcmp(target->ident, "animate") == 0;
        json_t *data = activate(target, action_id);
        if (flash) json_array_append_new(frames, film_frame(dir, 1, by_ident("status")));
        if (film) json_array_append_new(frames, film_frame(dir, json_array_size(frames), NULL));
        if (frames) json_object_set_new(data, "frames", frames);
        json_object_set_new(data, "x", json_real(x));
        json_object_set_new(data, "y", json_real(y));
        reply(req, data, NULL, NULL);
    } else if (strcmp(op, "down") == 0) {
        Elem *target = target_of(params, &x, &y);
        pointer_down = true;
        pointer_x = x;
        pointer_y = y;
        snprintf(pointer_ref, sizeof(pointer_ref), "%s", target ? target->ref : "");
        reply(req, json_pack("{s:f,s:f,s:s}", "x", x, "y", y, "hit", pointer_ref), NULL, NULL);
    } else if (strcmp(op, "up") == 0) {
        if (!point_of(params, &x, &y)) {
            x = pointer_x;
            y = pointer_y;
        }
        Elem *now = hit_test(x, y);
        Elem *status = by_ident("status");
        snprintf(status->value, sizeof(status->value), "up at %.0f,%.0f on %s", x, y, now ? now->title : "nothing");
        pointer_down = false;
        bump();
        reply(req, json_pack("{s:f,s:f,s:s}", "x", x, "y", y, "hit", now ? now->ref : ""), NULL, NULL);
    } else if (strcmp(op, "drag") == 0) {
        Elem *src = target_of(params, &x, &y);
        Elem *dst = by_ref(json_string_value(json_object_get(params, "to_ref")));
        Elem *status = by_ident("status");
        if (glass_diverges()) snprintf(status->value, sizeof(status->value), "glass drag diverged");
        else snprintf(status->value, sizeof(status->value), "dropped %s on %s", src ? src->title : "nothing",
                      dst ? dst->title : "nothing");
        bump();
        reply(req, json_pack("{s:s,s:s}", "from", src ? src->ref : "", "to", dst ? dst->ref : ""), NULL, NULL);
    } else if (strcmp(op, "type") == 0) {
        Elem *status = by_ident("status");
        const char *text = json_string_value(json_object_get(params, "text"));
        snprintf(status->value, sizeof(status->value), "typed %s", text ? text : "");
        bump();
        reply(req, NULL, NULL, NULL);
    } else if (strcmp(op, "clock") == 0) {
        json_t *data = json_pack("{s:b,s:O}", "acknowledged", 1, "clock",
                                 json_object_get(params, "clock") ? json_object_get(params, "clock") : json_null());
        reply(req, data, NULL, NULL);
    } else if (strcmp(op, "metrics") == 0 && leak) {
        const char *axis = json_string_value(json_object_get(params, "axis"));
        unsigned n = ++metric_calls;
        reply(req, json_pack("{s:s,s:b,s:i,s:i,s:s,s:i}", "axis", axis ? axis : "", "checked", 1,
                             "live_views", 10 + (int)n * 3, "detached_views", (int)n * 3, "leak_owner_id", "status",
                             "main_thread_violations", 0), NULL, NULL);
    } else if (strcmp(op, "hover") == 0 || strcmp(op, "scroll") == 0 || strcmp(op, "resize") == 0 ||
               strcmp(op, "modal") == 0 || strcmp(op, "metrics") == 0) {
        reply(req, json_pack("{s:b}", "effect", 0), NULL, NULL);
    } else if (strcmp(op, "look") == 0 && pixels) {
        json_t *frame = write_frame(json_string_value(json_object_get(params, "out_path")), NULL);
        if (frame) reply(req, json_pack("{s:o,s:i}", "frame", frame, "window_number", 1), NULL, NULL);
        else reply(req, NULL, "CAPTURE_FAILED", "mock_probe requires a writable out_path");
    } else if (strcmp(op, "look") == 0) {
        reply(req, NULL, "UNSUPPORTED", "mock_probe captures no pixels");
    } else if (strcmp(op, "quit") == 0) {
        reply(req, NULL, NULL, NULL);
        _exit(0);
    } else {
        reply(req, NULL, "UNKNOWN_OP", op);
    }
}

static void apply_ctl(json_t *cmd, json_t *ack) {
    const char *op = json_string_value(json_object_get(cmd, "op"));
    if (!op) return;
    if (strcmp(op, "set") == 0) {
        Elem *e = by_ref(json_string_value(json_object_get(cmd, "ref")));
        if (!e) {
            json_object_set_new(ack, "error", json_string("unknown ref"));
            return;
        }
        const char *title = json_string_value(json_object_get(cmd, "title"));
        const char *value = json_string_value(json_object_get(cmd, "value"));
        if (title) snprintf(e->title, sizeof(e->title), "%s", title);
        if (value) snprintf(e->value, sizeof(e->value), "%s", value);
        if (json_is_boolean(json_object_get(cmd, "enabled"))) e->enabled = json_is_true(json_object_get(cmd, "enabled"));
        parse_ink(e, json_string_value(json_object_get(cmd, "ink")));
        bump();
        json_object_set_new(ack, "generation", json_integer(generation));
    } else if (strcmp(op, "frames") == 0) {
        size_t i;
        json_t *frame;
        json_array_foreach(json_object_get(cmd, "frames"), i, frame) {
            json_t *copy = json_deep_copy(frame);
            json_t *aid = json_object_get(copy, "action_id");
            if (json_is_string(aid) && strcmp(json_string_value(aid), "last") == 0)
                json_object_set_new(copy, "action_id", json_integer((json_int_t)last_action_id));
            send_frame(copy);
            json_decref(copy);
        }
        json_object_set_new(ack, "last_action_id", json_integer((json_int_t)last_action_id));
    } else if (strcmp(op, "rpc") == 0 || strcmp(op, "http") == 0) {
        pthread_t thread;
        json_t *copy = json_deep_copy(cmd);
        if (pthread_create(&thread, NULL, async_request, copy) == 0) pthread_detach(thread);
        else json_decref(copy);
    } else if (strcmp(op, "abort") == 0) {
        const char *msg = json_string_value(json_object_get(cmd, "stderr"));
        fprintf(stderr, "%s\n", msg ? msg : "mock_probe: ctl abort");
        fflush(stderr);
        signal(SIGABRT, SIG_DFL);
        abort();
    } else if (strcmp(op, "exit") == 0) {
        const char *msg = json_string_value(json_object_get(cmd, "stderr"));
        fprintf(stderr, "%s\n", msg ? msg : "mock_probe: ctl exit");
        fflush(stderr);
        _exit((int)json_integer_value(json_object_get(cmd, "code")));
    }
}

static int name_cmp(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static void apply_pending(void) {
    pthread_mutex_lock(&apply_mu);
    json_t *list = pending_applies;
    pending_applies = NULL;
    pthread_mutex_unlock(&apply_mu);
    size_t i;
    json_t *apply;
    json_array_foreach(list, i, apply) {
        Elem *e = by_ref(json_string_value(json_object_get(apply, "ref")));
        const char *value = json_string_value(json_object_get(apply, "value"));
        if (!e || !value) continue;
        snprintf(e->value, sizeof(e->value), "%s", value);
        bump();
    }
    json_decref(list);
}

static void poll_ctl(void) {
    apply_pending();
    if (!ctl_dir[0]) return;
    char in_dir[1200];
    ctl_path(in_dir, sizeof(in_dir), "in");
    DIR *d = opendir(in_dir);
    if (!d) return;
    char *names[256];
    size_t count = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) && count < 256) {
        size_t n = strlen(ent->d_name);
        if (n > 5 && strcmp(ent->d_name + n - 5, ".json") == 0) names[count++] = strdup(ent->d_name);
    }
    closedir(d);
    qsort(names, count, sizeof(names[0]), name_cmp);
    for (size_t i = 0; i < count; i++) {
        char path[1400], ack_path[1400];
        snprintf(path, sizeof(path), "%s/%s", in_dir, names[i]);
        snprintf(ack_path, sizeof(ack_path), "%s/%.*s.ack", in_dir, (int)(strlen(names[i]) - 5), names[i]);
        json_t *cmd = json_load_file(path, 0, NULL);
        unlink(path);
        json_t *ack = json_pack("{s:i,s:b}", "pid", (int)getpid(), "ok", cmd != NULL);
        const char *op = json_string_value(json_object_get(cmd, "op"));
        bool terminal = op && (strcmp(op, "abort") == 0 || strcmp(op, "exit") == 0);
        if (terminal) write_json_file(ack_path, ack);
        if (cmd) apply_ctl(cmd, ack);
        write_json_file(ack_path, ack);
        json_decref(ack);
        json_decref(cmd);
        free(names[i]);
    }
}

static void parse_world_map(const char *raw) {
    json_t *map = raw ? json_loads(raw, 0, NULL) : NULL;
    const char *key;
    json_t *value;
    json_object_foreach(map, key, value) {
        const char *v = json_string_value(value);
        if (!v) continue;
        if (v[0] == '/' && !world_unix[0]) snprintf(world_unix, sizeof(world_unix), "%s", v);
        if (strncmp(v, "http://", 7) == 0 && !world_http_port) {
            const char *hostp = v + 7;
            const char *colon = strrchr(hostp, ':');
            if (colon) {
                snprintf(world_http_host, sizeof(world_http_host), "%.*s", (int)(colon - hostp), hostp);
                world_http_port = atoi(colon + 1);
            }
        }
    }
    json_decref(map);
}

static void write_env_report(int argc, char **argv, const char *marker) {
    if (!ctl_dir[0]) return;
    const char *keys[] = {"CFFIXED_USER_HOME", "HOME", "SCRY_PROBE_SOCKET", "SCRY_WORLD_MAP", "SCRY_SANDBOX_MODE",
                          "SCRY_STAGE", "SCRY_HOST", "DYLD_INSERT_LIBRARIES", "SCRY_MOCK_INJECTED",
                          "SCRY_PROBE_EVIDENCE_DIR", "SCRY_MOCK_EXTRA", "SCRY_GLASS_AUTH_TOKEN",
                          "SCRY_PROBE_DISABLE_OFFSCREEN", "SCRY_GLASS_HOST_SOCKET"};
    json_t *env = json_object();
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        const char *v = getenv(keys[i]);
        json_object_set_new(env, keys[i], v ? json_string(v) : json_null());
    }
    json_t *args = json_array();
    for (int i = 0; i < argc; i++) json_array_append_new(args, json_string(argv[i]));
    json_t *report = json_pack("{s:i,s:o,s:o,s:s,s:s,s:i,s:s}", "pid", (int)getpid(), "env", env, "argv", args,
                               "marker", marker, "world_unix", world_unix, "world_http_port", world_http_port,
                               "world_http_host", world_http_host);
    char file[64], path[1200];
    snprintf(file, sizeof(file), "env-%d.json", (int)getpid());
    ctl_path(path, sizeof(path), file);
    write_json_file(path, report);
    json_decref(report);
}

int main(int argc, char **argv) {
    int extra = 0, exit_before_hello = -1;
    bool no_hello = false, bad_hello = false;
    long long caps = 4095;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--ctl") == 0 && i + 1 < argc) snprintf(ctl_dir, sizeof(ctl_dir), "%s", argv[++i]);
        else if (strcmp(argv[i], "--elements") == 0 && i + 1 < argc) extra = atoi(argv[++i]);
        else if (strcmp(argv[i], "--caps") == 0 && i + 1 < argc) caps = atoll(argv[++i]);
        else if (strcmp(argv[i], "--exit-before-hello") == 0 && i + 1 < argc) exit_before_hello = atoi(argv[++i]);
        else if (strcmp(argv[i], "--no-hello") == 0) no_hello = true;
        else if (strcmp(argv[i], "--bad-hello") == 0) bad_hello = true;
        else if (strcmp(argv[i], "--diverge-glass") == 0) diverge_glass = true;
        else if (strcmp(argv[i], "--pixels") == 0) pixels = true;
        else if (strcmp(argv[i], "--leak") == 0) leak = true;
        else {
            fprintf(stderr, "mock_probe: unknown argument %s\n", argv[i]);
            return 64;
        }
    }
    signal(SIGPIPE, SIG_IGN);
    const char *env_stage = getenv("SCRY_STAGE");
    const char *env_host = getenv("SCRY_HOST");
    if (env_stage && *env_stage) snprintf(stage, sizeof(stage), "%s", env_stage);
    if (env_host && *env_host) snprintf(host, sizeof(host), "%s", env_host);
    parse_world_map(getenv("SCRY_WORLD_MAP"));
    char marker[1200] = "";
    const char *home = getenv("CFFIXED_USER_HOME");
    if (home && *home) {
        snprintf(marker, sizeof(marker), "%s/mock_probe.marker", home);
        FILE *f = fopen(marker, "w");
        if (f) {
            fprintf(f, "pid=%d\n", (int)getpid());
            fclose(f);
        } else {
            marker[0] = 0;
        }
    }
    build_ui(extra);
    write_env_report(argc, argv, marker);
    if (exit_before_hello >= 0) {
        fprintf(stderr, "mock_probe: exiting %d before hello\n", exit_before_hello);
        return exit_before_hello;
    }
    const char *sock = getenv("SCRY_PROBE_SOCKET");
    const char *hosted = getenv("SCRY_PROBE_DISABLE_OFFSCREEN");
    if ((!sock || !*sock) && hosted && strcmp(hosted, "1") == 0) {
        for (;;) {
            usleep(CTL_POLL_MS * 1000);
            poll_ctl();
        }
    }
    if (!sock || !*sock) {
        fprintf(stderr, "mock_probe: SCRY_PROBE_SOCKET is not set\n");
        return 65;
    }
    probe_fd = connect_unix(sock);
    if (probe_fd < 0) {
        fprintf(stderr, "mock_probe: cannot connect %s: %s\n", sock, strerror(errno));
        return 66;
    }
    if (no_hello) {
        for (;;) pause();
    }
    json_t *hello = json_pack("{s:i,s:s,s:s,s:i,s:s,s:s,s:s,s:f,s:i,s:I,s:[ss]}", "v", 1, "type", "hello",
        "protocol", "scry-probe", "pid", bad_hello ? (int)getpid() + 100000 : (int)getpid(),
        "bundle_id", "dev.scry.mock-probe", "stage", stage, "host", host, "backing_scale", 2.0,
        "nominal_hz", 60, "capabilities", (json_int_t)caps, "stages", "layout", "glass");
    send_json(hello);
    json_decref(hello);
    size_t cap = 65536, len = 0;
    char *buf = malloc(cap);
    for (;;) {
        struct pollfd p = {.fd = probe_fd, .events = POLLIN};
        int rc = poll(&p, 1, CTL_POLL_MS);
        if (rc < 0 && errno != EINTR) break;
        if (rc > 0) {
            if (len + 8192 > cap) {
                cap *= 2;
                buf = realloc(buf, cap);
            }
            ssize_t r = read(probe_fd, buf + len, cap - len);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) break;
            len += (size_t)r;
            char *nl;
            while ((nl = memchr(buf, '\n', len))) {
                size_t line_len = (size_t)(nl - buf);
                json_t *req = json_loadb(buf, line_len, 0, NULL);
                memmove(buf, nl + 1, len - line_len - 1);
                len -= line_len + 1;
                if (req) handle(req);
                json_decref(req);
            }
        }
        poll_ctl();
    }
    free(buf);
    return 0;
}
