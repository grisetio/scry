#include "probe_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/ucred.h>
#include <sys/un.h>
#include <unistd.h>

#define SCRY_IPC_QUEUE_SOFT_CAP (32u * 1024u * 1024u)
#define SCRY_IPC_QUEUE_HARD_CAP (64u * 1024u * 1024u)
#define SCRY_IPC_CONNECT_TIMEOUT_MS 5000
#define SCRY_IPC_READ_CHUNK 65536u
#define SCRY_IPC_OP_CAP 128u

typedef struct ScryIpcFrame {
    struct ScryIpcFrame *next;
    size_t len;
    size_t off;
    char data[];
} ScryIpcFrame;

typedef struct {
    bool started;
    bool connected;
    bool stop_requested;
    pthread_t thread;
    int fd;
    int wake_rd;
    int wake_wr;
    ScryIpcFrame *head;
    ScryIpcFrame *tail;
    size_t queued_bytes;
    uint64_t dropped_frames;
    ScryIpcRequestFn on_request;
    void *ctx;
} ScryIpcState;

static pthread_mutex_t g_ipc_life = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_ipc_lock = PTHREAD_MUTEX_INITIALIZER;
static ScryIpcState g_ipc = {
    .fd = -1,
    .wake_rd = -1,
    .wake_wr = -1
};

static void scry_ipc_close_fd(int *fd)
{
    if (*fd >= 0) {
        close(*fd);
        *fd = -1;
    }
}

static void scry_ipc_free_queue_locked(void)
{
    ScryIpcFrame *f = g_ipc.head;
    while (f != NULL) {
        ScryIpcFrame *next = f->next;
        free(f);
        f = next;
    }
    g_ipc.head = NULL;
    g_ipc.tail = NULL;
    g_ipc.queued_bytes = 0;
}

static void scry_ipc_wake_locked(void)
{
    if (g_ipc.wake_wr >= 0) {
        char b = 1;
        ssize_t n;
        do {
            n = write(g_ipc.wake_wr, &b, 1);
        } while (n < 0 && errno == EINTR);
    }
}

static int scry_ipc_set_flags(int fd)
{
    int fl = fcntl(fd, F_GETFL);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) {
        return -errno;
    }
    int fdfl = fcntl(fd, F_GETFD);
    if (fdfl < 0 || fcntl(fd, F_SETFD, fdfl | FD_CLOEXEC) < 0) {
        return -errno;
    }
    return 0;
}

static int scry_ipc_enqueue_locked(const char *line, size_t len, bool essential)
{
    if (!g_ipc.started || !g_ipc.connected) {
        return -ENOTCONN;
    }
    bool needs_nl = len == 0 || line[len - 1] != '\n';
    size_t total = len + (needs_nl ? 1 : 0);
    size_t cap = essential ? SCRY_IPC_QUEUE_HARD_CAP : SCRY_IPC_QUEUE_SOFT_CAP;
    if (total > cap || g_ipc.queued_bytes > cap - total) {
        g_ipc.dropped_frames++;
        return -ENOBUFS;
    }
    ScryIpcFrame *f = malloc(sizeof(*f) + total);
    if (f == NULL) {
        g_ipc.dropped_frames++;
        return -ENOMEM;
    }
    f->next = NULL;
    f->len = total;
    f->off = 0;
    if (len > 0) {
        memcpy(f->data, line, len);
    }
    if (needs_nl) {
        f->data[len] = '\n';
    }
    if (g_ipc.tail != NULL) {
        g_ipc.tail->next = f;
    } else {
        g_ipc.head = f;
    }
    g_ipc.tail = f;
    g_ipc.queued_bytes += total;
    scry_ipc_wake_locked();
    return 0;
}

static int scry_ipc_enqueue(const char *line, size_t len, bool essential)
{
    if (line == NULL) {
        return -EINVAL;
    }
    pthread_mutex_lock(&g_ipc_lock);
    int rc = scry_ipc_enqueue_locked(line, len, essential);
    pthread_mutex_unlock(&g_ipc_lock);
    return rc;
}

int scry_ipc_send_line(const char *line, size_t len)
{
    return scry_ipc_enqueue(line, len, false);
}

int scry_ipc_send_response_line(const char *line, size_t len)
{
    return scry_ipc_enqueue(line, len, true);
}

int scry_ipc_send_reply(int64_t req_id, uint64_t action_id, const char *code, const char *message, json_t *data_steal)
{
    size_t len = 0;
    char *line = scry_ipc_encode_reply(req_id, action_id, code, message, data_steal, &len);
    json_decref(data_steal);
    if (!line) return -ENOMEM;
    int rc = scry_ipc_send_response_line(line, len);
    free(line);
    return rc;
}

int scry_ipc_send_ok(int64_t req_id, uint64_t action_id, json_t *data_steal)
{
    return scry_ipc_send_reply(req_id, action_id, NULL, NULL, data_steal);
}

int scry_ipc_send_error(int64_t req_id, uint64_t action_id, const char *error_msg)
{
    return scry_ipc_send_reply(req_id, action_id, "PROBE_ERROR", error_msg, NULL);
}

bool scry_ipc_is_connected(void)
{
    pthread_mutex_lock(&g_ipc_lock);
    bool c = g_ipc.started && g_ipc.connected;
    pthread_mutex_unlock(&g_ipc_lock);
    return c;
}

uint64_t scry_ipc_dropped_frames(void)
{
    pthread_mutex_lock(&g_ipc_lock);
    uint64_t d = g_ipc.dropped_frames;
    pthread_mutex_unlock(&g_ipc_lock);
    return d;
}

typedef enum {
    SCRY_FLUSH_OK = 0,
    SCRY_FLUSH_BLOCKED = 1,
    SCRY_FLUSH_FAILED = 2
} ScryFlushResult;

static ScryFlushResult scry_ipc_flush(int fd)
{
    for (;;) {
        pthread_mutex_lock(&g_ipc_lock);
        ScryIpcFrame *f = g_ipc.head;
        pthread_mutex_unlock(&g_ipc_lock);
        if (f == NULL) {
            return SCRY_FLUSH_OK;
        }
        while (f->off < f->len) {
            ssize_t n = write(fd, f->data + f->off, f->len - f->off);
            if (n > 0) {
                f->off += (size_t)n;
                continue;
            }
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                return SCRY_FLUSH_BLOCKED;
            }
            return SCRY_FLUSH_FAILED;
        }
        pthread_mutex_lock(&g_ipc_lock);
        g_ipc.head = f->next;
        if (g_ipc.head == NULL) {
            g_ipc.tail = NULL;
        }
        g_ipc.queued_bytes -= f->len;
        pthread_mutex_unlock(&g_ipc_lock);
        free(f);
    }
}

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
    size_t scanned;
} ScryReadBuf;

static void scry_ipc_handle_line(const char *line, size_t len, ScryIpcRequestFn on_request, void *ctx)
{
    while (len > 0 && line[len - 1] == '\r') {
        len--;
    }
    if (len == 0) {
        return;
    }
    int64_t id = 0;
    uint64_t action_id = 0;
    char op[SCRY_IPC_OP_CAP];
    json_t *params = NULL;
    char err[SCRY_MAX_TEXT];
    int rc = scry_ipc_parse_request(line, len, &id, &action_id, op, sizeof(op), &params, err, sizeof(err));
    if (rc != 0) {
        scry_ipc_send_error(id, action_id, err);
        return;
    }
    if (on_request == NULL) {
        json_decref(params);
        scry_ipc_send_error(id, action_id, "probe has no request handler");
        return;
    }
    on_request(id, action_id, op, params, ctx);
}

static bool scry_ipc_read_ready(int fd, ScryReadBuf *rb, ScryIpcRequestFn on_request, void *ctx, bool *overflow)
{
    for (;;) {
        if (rb->cap - rb->len < SCRY_IPC_READ_CHUNK) {
            size_t next = rb->cap == 0 ? SCRY_IPC_READ_CHUNK * 2 : rb->cap * 2;
            char *grown = realloc(rb->buf, next);
            if (grown == NULL) {
                return false;
            }
            rb->buf = grown;
            rb->cap = next;
        }
        ssize_t n = read(fd, rb->buf + rb->len, SCRY_IPC_READ_CHUNK);
        if (n == 0) {
            return false;
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return errno == EAGAIN || errno == EWOULDBLOCK;
        }
        rb->len += (size_t)n;
        size_t start = 0;
        for (size_t i = rb->scanned; i < rb->len; i++) {
            if (rb->buf[i] == '\n') {
                scry_ipc_handle_line(rb->buf + start, i - start, on_request, ctx);
                start = i + 1;
            }
        }
        if (start > 0) {
            memmove(rb->buf, rb->buf + start, rb->len - start);
            rb->len -= start;
        }
        rb->scanned = rb->len;
        if (rb->len > SCRY_PROBE_MAX_FRAME_BYTES) {
            char msg[96];
            snprintf(msg, sizeof(msg), "request frame exceeds %u bytes; disconnecting", (unsigned)SCRY_PROBE_MAX_FRAME_BYTES);
            scry_ipc_send_error(0, 0, msg);
            *overflow = true;
            return true;
        }
        if (rb->cap > SCRY_IPC_READ_CHUNK * 4 && rb->len < SCRY_IPC_READ_CHUNK) {
            char *shrunk = realloc(rb->buf, SCRY_IPC_READ_CHUNK * 2);
            if (shrunk != NULL) {
                rb->buf = shrunk;
                rb->cap = SCRY_IPC_READ_CHUNK * 2;
            }
        }
    }
}

static void scry_ipc_drain_wake(int fd)
{
    char buf[64];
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

static void *scry_ipc_thread_main(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&g_ipc_lock);
    int fd = g_ipc.fd;
    int wake_rd = g_ipc.wake_rd;
    ScryIpcRequestFn on_request = g_ipc.on_request;
    void *ctx = g_ipc.ctx;
    pthread_mutex_unlock(&g_ipc_lock);
    ScryReadBuf rb = {NULL, 0, 0, 0};
    bool draining = false;
    for (;;) {
        pthread_mutex_lock(&g_ipc_lock);
        bool stop = g_ipc.stop_requested;
        bool want_write = g_ipc.head != NULL;
        pthread_mutex_unlock(&g_ipc_lock);
        if (stop) {
            break;
        }
        if (draining && !want_write) {
            break;
        }
        struct pollfd pfd[2];
        pfd[0].fd = fd;
        pfd[0].events = (short)((draining ? 0 : POLLIN) | (want_write ? POLLOUT : 0));
        pfd[0].revents = 0;
        pfd[1].fd = wake_rd;
        pfd[1].events = POLLIN;
        pfd[1].revents = 0;
        int pr = poll(pfd, 2, -1);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (pfd[1].revents & POLLIN) {
            scry_ipc_drain_wake(wake_rd);
        }
        if (pfd[0].revents & POLLNVAL) {
            break;
        }
        if (want_write && scry_ipc_flush(fd) == SCRY_FLUSH_FAILED) {
            break;
        }
        if (draining) {
            if (pfd[0].revents & (POLLHUP | POLLERR)) {
                break;
            }
            continue;
        }
        if (pfd[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            bool overflow = false;
            if (!scry_ipc_read_ready(fd, &rb, on_request, ctx, &overflow)) {
                break;
            }
            draining = overflow;
        }
        if (scry_ipc_flush(fd) == SCRY_FLUSH_FAILED) {
            break;
        }
    }
    free(rb.buf);
    pthread_mutex_lock(&g_ipc_lock);
    g_ipc.connected = false;
    scry_ipc_free_queue_locked();
    pthread_mutex_unlock(&g_ipc_lock);
    shutdown(fd, SHUT_RDWR);
    return NULL;
}

static int scry_ipc_connect(const char *socket_path, int *fd_out)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return -errno;
    }
    int one = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) < 0) {
        int e = errno;
        close(fd);
        return -e;
    }
    int rc = scry_ipc_set_flags(fd);
    if (rc != 0) {
        close(fd);
        return rc;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    size_t path_len = strlen(socket_path);
    memcpy(addr.sun_path, socket_path, path_len + 1);
    addr.sun_len = (unsigned char)(offsetof(struct sockaddr_un, sun_path) + path_len + 1);
    int cr;
    do {
        cr = connect(fd, (const struct sockaddr *)&addr, (socklen_t)sizeof(addr));
    } while (cr < 0 && errno == EINTR);
    if (cr < 0 && errno != EINPROGRESS) {
        int e = errno;
        close(fd);
        return -e;
    }
    if (cr < 0) {
        struct pollfd pfd = {fd, POLLOUT, 0};
        int pr;
        do {
            pr = poll(&pfd, 1, SCRY_IPC_CONNECT_TIMEOUT_MS);
        } while (pr < 0 && errno == EINTR);
        if (pr <= 0) {
            close(fd);
            return pr == 0 ? -ETIMEDOUT : -errno;
        }
        int soerr = 0;
        socklen_t sl = sizeof(soerr);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) < 0 || soerr != 0) {
            int e = soerr != 0 ? soerr : errno;
            close(fd);
            return -e;
        }
    }
    struct xucred cred;
    memset(&cred, 0, sizeof(cred));
    socklen_t cred_len = sizeof(cred);
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERCRED, &cred, &cred_len) < 0) {
        int e = errno;
        close(fd);
        return -e;
    }
    if (cred.cr_version != XUCRED_VERSION || cred.cr_uid != geteuid()) {
        close(fd);
        return -EACCES;
    }
    *fd_out = fd;
    return 0;
}

static json_t *scry_ipc_build_hello(json_t *hello_payload, const char *auth_token)
{
    json_t *hello = json_is_object(hello_payload) ? json_deep_copy(hello_payload) : json_object();
    if (hello == NULL) {
        return NULL;
    }
    bool ok = true;
    if (json_object_get(hello, "v") == NULL) {
        ok = ok && json_object_set_new(hello, "v", json_integer(SCRY_IPC_VERSION)) == 0;
    }
    if (json_object_get(hello, "type") == NULL) {
        ok = ok && json_object_set_new(hello, "type", json_string("hello")) == 0;
    }
    ok = ok && json_object_set_new(hello, "protocol", json_string("scry-probe")) == 0;
    if (auth_token != NULL && auth_token[0] != '\0') {
        ok = ok && json_object_set_new(hello, "auth_token", json_string(auth_token)) == 0;
    }
    if (!ok) {
        json_decref(hello);
        return NULL;
    }
    return hello;
}

int scry_ipc_start(
    const char *socket_path,
    const char *auth_token,
    json_t *hello_payload,
    ScryIpcRequestFn on_request,
    void *ctx
)
{
    if (socket_path == NULL || socket_path[0] == '\0') {
        return -EINVAL;
    }
    if (strlen(socket_path) >= SCRY_PROBE_MAX_SUN_PATH) {
        return -ENAMETOOLONG;
    }
    if (hello_payload != NULL && !json_is_object(hello_payload)) {
        return -EINVAL;
    }
    pthread_mutex_lock(&g_ipc_life);
    pthread_mutex_lock(&g_ipc_lock);
    bool already = g_ipc.started;
    pthread_mutex_unlock(&g_ipc_lock);
    if (already) {
        pthread_mutex_unlock(&g_ipc_life);
        return -EALREADY;
    }
    json_t *hello = scry_ipc_build_hello(hello_payload, auth_token);
    size_t hello_len = 0;
    char *hello_line = hello != NULL ? scry_ipc_encode_line(hello, &hello_len) : NULL;
    json_decref(hello);
    if (hello_line == NULL) {
        pthread_mutex_unlock(&g_ipc_life);
        return -ENOMEM;
    }
    int fd = -1;
    int rc = scry_ipc_connect(socket_path, &fd);
    if (rc != 0) {
        free(hello_line);
        pthread_mutex_unlock(&g_ipc_life);
        return rc;
    }
    int wake[2] = {-1, -1};
    if (pipe(wake) != 0) {
        rc = -errno;
    } else if ((rc = scry_ipc_set_flags(wake[0])) == 0) {
        rc = scry_ipc_set_flags(wake[1]);
    }
    if (rc != 0) {
        scry_ipc_close_fd(&wake[0]);
        scry_ipc_close_fd(&wake[1]);
        close(fd);
        free(hello_line);
        pthread_mutex_unlock(&g_ipc_life);
        return rc;
    }
    pthread_mutex_lock(&g_ipc_lock);
    g_ipc.fd = fd;
    g_ipc.wake_rd = wake[0];
    g_ipc.wake_wr = wake[1];
    g_ipc.stop_requested = false;
    g_ipc.on_request = on_request;
    g_ipc.ctx = ctx;
    g_ipc.dropped_frames = 0;
    g_ipc.started = true;
    g_ipc.connected = true;
    rc = scry_ipc_enqueue_locked(hello_line, hello_len, true);
    if (rc == 0) {
        pthread_t thread;
        rc = -pthread_create(&thread, NULL, scry_ipc_thread_main, NULL);
        if (rc == 0) {
            g_ipc.thread = thread;
        }
    }
    pthread_mutex_unlock(&g_ipc_lock);
    free(hello_line);
    if (rc != 0) {
        pthread_mutex_lock(&g_ipc_lock);
        g_ipc.started = false;
        g_ipc.connected = false;
        scry_ipc_free_queue_locked();
        scry_ipc_close_fd(&g_ipc.fd);
        scry_ipc_close_fd(&g_ipc.wake_rd);
        scry_ipc_close_fd(&g_ipc.wake_wr);
        g_ipc.on_request = NULL;
        g_ipc.ctx = NULL;
        pthread_mutex_unlock(&g_ipc_lock);
    }
    pthread_mutex_unlock(&g_ipc_life);
    return rc;
}

void scry_ipc_stop(void)
{
    pthread_mutex_lock(&g_ipc_lock);
    bool started = g_ipc.started;
    bool self = started && pthread_equal(pthread_self(), g_ipc.thread);
    if (started) {
        g_ipc.stop_requested = true;
        scry_ipc_wake_locked();
    }
    pthread_mutex_unlock(&g_ipc_lock);
    if (!started || self) {
        return;
    }
    pthread_mutex_lock(&g_ipc_life);
    pthread_mutex_lock(&g_ipc_lock);
    started = g_ipc.started;
    pthread_t thread = g_ipc.thread;
    pthread_mutex_unlock(&g_ipc_lock);
    if (!started) {
        pthread_mutex_unlock(&g_ipc_life);
        return;
    }
    pthread_join(thread, NULL);
    pthread_mutex_lock(&g_ipc_lock);
    g_ipc.started = false;
    g_ipc.connected = false;
    g_ipc.stop_requested = false;
    scry_ipc_free_queue_locked();
    scry_ipc_close_fd(&g_ipc.fd);
    scry_ipc_close_fd(&g_ipc.wake_rd);
    scry_ipc_close_fd(&g_ipc.wake_wr);
    g_ipc.on_request = NULL;
    g_ipc.ctx = NULL;
    pthread_mutex_unlock(&g_ipc_lock);
    pthread_mutex_unlock(&g_ipc_life);
}
