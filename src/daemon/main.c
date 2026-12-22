#include "daemon.h"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>

char state_dir[SCRY_MAX_PATH];
volatile sig_atomic_t stopping;
uint64_t ttl_ms;
ScryPeerIdentity daemon_self;
bool daemon_self_known;

static void stop_signal(int signo) {
    (void)signo;
    stopping = 1;
}

uint64_t parse_ms(const char *raw, uint64_t fallback) {
    if (!raw || !*raw) return fallback;
    char *end;
    unsigned long long value = strtoull(raw, &end, 10);
    return *end || *raw == '-' || value > UINT64_MAX / NS_PER_MS ? 0 : value;
}

bool ensure_parent(const char *path) {
    char dir[SCRY_MAX_PATH];
    if (!path || !*path || strlen(path) >= sizeof(dir)) return false;
    COPY(dir, path);
    char *p = strrchr(dir, '/');
    if (!p || p == dir) return true;
    *p = 0;
    return scry_ipc_mkdir_p(dir, 0700) == 0;
}

static int nonblocking(int fd) {
    if (fd < 0) return -1;
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 ||
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

int accept_peer(int fd) {
    return nonblocking(accept(fd, NULL, NULL));
}

int listen_owned(const char *socket, const char *link) {
    struct stat st;
    if (lstat(socket, &st) == 0) {
        if (!S_ISSOCK(st.st_mode) || st.st_uid != geteuid()) {
            errno = EEXIST;
            return -1;
        }
        int live = scry_ipc_connect_unix(socket, 100);
        if (live >= 0) {
            close(live);
            errno = EADDRINUSE;
            return -1;
        }
        if (errno != ECONNREFUSED && errno != ENOENT) return -1;
    } else if (errno != ENOENT) return -1;
    int fd = scry_ipc_listen_unix(socket, 32);
    if (fd < 0) return -1;
    fd = nonblocking(fd);
    if (fd < 0) {
        scry_ipc_cleanup_socket(socket, NULL);
        return -1;
    }
    if (*link && symlink(socket, link) != 0) {
        char target[SCRY_MAX_PATH];
        ssize_t n = readlink(link, target, sizeof(target));
        if (n != (ssize_t)strlen(socket) || memcmp(target, socket, (size_t)n)) {
            close(fd);
            scry_ipc_cleanup_socket(socket, NULL);
            errno = EEXIST;
            return -1;
        }
    }
    return fd;
}

int receive_json(int fd, Line *line, json_t **value) {
    *value = NULL;
    char buf[8192];
    for (;;) {
        ssize_t n = recv(fd, buf, sizeof(buf), MSG_PEEK);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        if (n <= 0) return -1;
        char *end = memchr(buf, '\n', (size_t)n);
        size_t count = end ? (size_t)(end - buf + 1) : (size_t)n;
        if (line->used + count > SCRY_MAX_LINE_BYTES + (end ? 1u : 0u)) return -2;
        if (line->used + count > line->capacity) {
            size_t cap = line->capacity ? line->capacity * 2 : sizeof(buf);
            char *bytes = realloc(line->bytes, cap);
            if (!bytes) return -1;
            line->capacity = cap;
            line->bytes = bytes;
        }
        n = recv(fd, line->bytes + line->used, count, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        line->used += (size_t)n;
        if (line->bytes[line->used - 1] == '\n') {
            *value = json_loadb(line->bytes, line->used, JSON_REJECT_DUPLICATES, NULL);
            line->used = 0;
            return 1;
        }
    }
}

int wait_ready(int fd, short events, uint64_t deadline) {
    uint64_t now = scry_monotonic_ns();
    if (stopping || deadline <= now) return -1;
    uint64_t ms = (deadline - now + NS_PER_MS - 1) / NS_PER_MS;
    struct pollfd p = {.fd = fd, .events = events};
    int ready = poll(&p, 1, ms > 25 ? 25 : (int)ms);
    return ready < 0 && errno == EINTR ? 0 : ready;
}

typedef struct {
    Line input;
    char *output;
    size_t sent, len;
    uint64_t deadline;
    Caller caller;
} Client;

static void client_release(Client *c) {
    if (c->input.bytes) scry_secret_zero(c->input.bytes, c->input.capacity);
    free(c->input.bytes);
    free(c->output);
}

static bool serve(struct pollfd *p, Client *c) {
    if (!p->revents) return scry_monotonic_ns() < c->deadline;
    if (!c->output) {
        json_t *request = NULL;
        int rc = receive_json(p->fd, &c->input, &request);
        if (rc == -1) return false;
        if (!rc) return true;
        if (c->input.bytes) scry_secret_zero(c->input.bytes, c->input.capacity);
        json_t *reply = dispatch(request, &c->caller);
        json_decref(request);
        c->output = json_dumps(reply, JSON_COMPACT);
        if (!c->output || strlen(c->output) > SCRY_MAX_LINE_BYTES) {
            free(c->output);
            json_t *result = GET(reply, "result");
            PUT(reply, "ok", json_false());
            PUT(reply, "error", json_pack("{s:s,s:s}", "code", "RECEIPT_TOO_LARGE",
                                         "message", "Receipt exceeds IPC limit; narrow the request"));
            PUT(result, "summary", json_string("Receipt exceeds IPC limit"));
            PUT(result, "data", json_object());
            PUT(result, "deltas", json_array());
            PUT(result, "findings", json_array());
            c->output = json_dumps(reply, JSON_COMPACT);
        }
        json_decref(reply);
        if (!c->output) return false;
        c->len = strlen(c->output) + 1;
        c->output[c->len - 1] = '\n';
        c->deadline = scry_monotonic_ns() + 5000 * NS_PER_MS;
        p->events = POLLOUT;
    }
    ssize_t n = write(p->fd, c->output + c->sent, c->len - c->sent);
    if (n < 0) return errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK;
    c->sent += (size_t)n;
    return c->sent < c->len;
}

static int server(int listener) {
    struct pollfd fds[65] = {{.fd = listener, .events = POLLIN}};
    Client clients[COUNT(fds)] = {0};
    nfds_t count = 1;
    int result = 0;
    while (!stopping) {
        fds[0].events = count < COUNT(fds) ? POLLIN : 0;
        int n = poll(fds, count, 100);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            result = 1;
            break;
        }
        session_tick(NULL);
        for (nfds_t i = count - 1; i > 0 && !stopping; i--) {
            if (serve(&fds[i], &clients[i])) continue;
            close(fds[i].fd);
            client_release(&clients[i]);
            count--;
            fds[i] = fds[count];
            clients[i] = clients[count];
        }
        if (!stopping && (fds[0].revents & POLLIN) && count < COUNT(fds)) {
            int fd = accept_peer(listener);
            if (fd < 0) continue;
            fds[count] = (struct pollfd){.fd = fd, .events = POLLIN};
            clients[count] = (Client){.deadline = scry_monotonic_ns() + 5000 * NS_PER_MS};
            clients[count].caller.inspected = scry_peer_inspect_fd(fd, &clients[count].caller.peer) == 0;
            count++;
        }
    }
    for (nfds_t i = 1; i < count; i++) {
        close(fds[i].fd);
        client_release(&clients[i]);
    }
    return result;
}

int main(int argc, char **argv) {
    unsetenv(SCRY_ENV_GLASS_AUTH_TOKEN);
    const char *dir = NULL, *path = getenv(SCRY_ENV_SOCKET), *ttl = getenv(SCRY_ENV_SESSION_TTL_MS);
    for (int i = 1; i < argc; i++) {
        if (eq(argv[i], "--foreground")) continue;
        if (i + 1 < argc && eq(argv[i], "--state-dir")) dir = argv[++i];
        else if (i + 1 < argc && eq(argv[i], "--socket")) path = argv[++i];
        else if (i + 1 < argc && eq(argv[i], "--ttl-ms")) ttl = argv[++i];
        else {
            fprintf(stderr, "usage: scryd [--state-dir PATH] [--socket PATH] [--ttl-ms N] [--foreground]\n");
            return 2;
        }
    }
    ttl_ms = parse_ms(ttl, SCRY_DEFAULT_SESSION_TTL_MS);
    daemon_self_known = scry_peer_inspect_self(&daemon_self) == 0;
    register_core_hooks();
    char raw[SCRY_MAX_PATH], pid[SCRY_MAX_PATH], socket[SCRY_MAX_PATH], link[SCRY_MAX_PATH] = "";
    umask(0077);
    if (!ttl_ms || scry_ipc_resolve_state_dir(dir, raw, sizeof(raw)) ||
        scry_ipc_mkdir_p(raw, 0700) || !realpath(raw, state_dir) ||
        snprintf(pid, sizeof(pid), "%s/scryd.pid", state_dir) >= (int)sizeof(pid)) {
        fprintf(stderr, "scryd: invalid state directory or TTL\n");
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, stop_signal);
    signal(SIGTERM, stop_signal);
    int lock = open(pid, O_CREAT | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB) < 0) {
        perror("scryd.pid");
        return 1;
    }
    int result = 1;
    if (path && *path) {
        if (!ensure_parent(path)) goto done;
        COPY(socket, path);
    } else if (scry_ipc_resolve_socket_path(state_dir, "scryd.sock", socket, sizeof(socket), link, sizeof(link))) goto done;
    int listener = listen_owned(socket, link);
    if (listener < 0) {
        perror("scryd socket");
        goto done;
    }
    if (ftruncate(lock, 0) == 0 && dprintf(lock, "%d\n", getpid()) > 0) result = server(listener);
    close(listener);
    session_shutdown();
    scry_ipc_cleanup_socket(socket, link);
done:
    unlink(pid);
    close(lock);
    return result;
}
