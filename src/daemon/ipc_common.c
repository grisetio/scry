#define _DARWIN_C_SOURCE

#include "scry/ipc.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static const ScryOracleHooks *g_registered_oracle_hooks = NULL;

uint64_t scry_monotonic_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

uint64_t scry_fnv1a_64(const void *data, size_t len) {
    const uint8_t *bytes = (const uint8_t *)data;
    uint64_t hash = 14695981039346656037ULL;
    for (size_t i = 0; i < len; i++) {
        hash ^= (uint64_t)bytes[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

const char *scry_ipc_stage_name(ScryStage stage) {
    switch (stage) {
        case SCRY_STAGE_LAYOUT:
            return "layout";
        case SCRY_STAGE_GLASS_VM:
        case SCRY_STAGE_GLASS_HOST:
            return "glass";
    }
    return "layout";
}

const char *scry_stage_host_name(ScryStage stage) {
    switch (stage) {
        case SCRY_STAGE_GLASS_VM:
            return "vm";
        case SCRY_STAGE_LAYOUT:
        case SCRY_STAGE_GLASS_HOST:
            return "local";
    }
    return "local";
}

const char *scry_ipc_input_path_name(ScryInputPath path) {
    switch (path) {
        case SCRY_INPUT_IN_PROCESS:
            return "in-process";
        case SCRY_INPUT_HID:
            return "hid";
    }
    return "in-process";
}

const char *scry_ipc_capture_path_name(ScryCapturePath path) {
    switch (path) {
        case SCRY_CAPTURE_LAYER:
            return "layer";
        case SCRY_CAPTURE_SCSTREAM_SELF:
            return "scstream";
        case SCRY_CAPTURE_DISPLAY_60:
            return "display@60";
        case SCRY_CAPTURE_DISPLAY_120:
            return "display@120";
    }
    return "layer";
}

const char *scry_ipc_time_source_name(ScryTimeSource src) {
    switch (src) {
        case SCRY_TIME_VIRTUAL:
            return "virtual";
        case SCRY_TIME_WALL:
            return "wall";
    }
    return "virtual";
}

const char *scry_ipc_severity_name(ScrySeverity sev) {
    switch (sev) {
        case SCRY_SEVERITY_INFO:
            return "info";
        case SCRY_SEVERITY_WARN:
            return "warn";
        case SCRY_SEVERITY_FAIL:
            return "fail";
    }
    return "info";
}

static const struct {
    ScryDefectCode code;
    const char *name;
} k_defect_names[] = {
    {SCRY_DEFECT_NONE, "NONE"},
    {SCRY_DEFECT_NO_EFFECT, "NO_EFFECT"},
    {SCRY_DEFECT_OCCLUDED_TARGET, "OCCLUDED_TARGET"},
    {SCRY_DEFECT_STALE_TARGET, "STALE_TARGET"},
    {SCRY_DEFECT_TARGET_MOVED_RACE, "TARGET_MOVED_RACE"},
    {SCRY_DEFECT_IDENTITY_CHANGE, "IDENTITY_CHANGE"},
    {SCRY_DEFECT_STATE_REVERSAL, "STATE_REVERSAL"},
    {SCRY_DEFECT_TRANSIENT_FLASH, "TRANSIENT_FLASH"},
    {SCRY_DEFECT_LAYOUT_THRASH, "LAYOUT_THRASH"},
    {SCRY_DEFECT_SIBLING_OVERLAP, "SIBLING_OVERLAP"},
    {SCRY_DEFECT_ANCESTOR_CLIP, "ANCESTOR_CLIP"},
    {SCRY_DEFECT_TEXT_TRUNCATION, "TEXT_TRUNCATION"},
    {SCRY_DEFECT_CLIPPED_GLYPH, "CLIPPED_GLYPH"},
    {SCRY_DEFECT_SUBPIXEL_BLUR, "SUBPIXEL_BLUR"},
    {SCRY_DEFECT_ALIGNMENT_DRIFT, "ALIGNMENT_DRIFT"},
    {SCRY_DEFECT_SPACING_RHYTHM, "SPACING_RHYTHM"},
    {SCRY_DEFECT_LOW_CONTRAST, "LOW_CONTRAST"},
    {SCRY_DEFECT_COLOR_ONLY_SIGNAL, "COLOR_ONLY_SIGNAL"},
    {SCRY_DEFECT_UNLABELED_INK, "UNLABELED_INK"},
    {SCRY_DEFECT_VIEW_CHURN, "VIEW_CHURN"},
    {SCRY_DEFECT_TOOLTIP_DROP, "TOOLTIP_DROP"},
    {SCRY_DEFECT_FOCUS_LOSS, "FOCUS_LOSS"},
    {SCRY_DEFECT_MAIN_THREAD_STALL, "MAIN_THREAD_STALL"},
    {SCRY_DEFECT_ANIMATION_JANK, "ANIMATION_JANK"},
    {SCRY_DEFECT_DROPPED_VSYNC, "DROPPED_VSYNC"},
    {SCRY_DEFECT_MODAL_DEADLOCK, "MODAL_DEADLOCK"},
    {SCRY_DEFECT_AMBIGUOUS_LAYOUT, "AMBIGUOUS_LAYOUT"},
    {SCRY_DEFECT_RESOURCE_LEAK, "RESOURCE_LEAK"},
    {SCRY_DEFECT_ENERGY_WAKEUP, "ENERGY_WAKEUP"},
    {SCRY_DEFECT_MAIN_THREAD_VIOLATION, "MAIN_THREAD_VIOLATION"},
    {SCRY_DEFECT_DENIED_EFFECT, "DENIED_EFFECT"},
    {SCRY_DEFECT_STAGE_DIVERGENCE, "STAGE_DIVERGENCE"},
};

const char *scry_defect_name(ScryDefectCode code) {
    size_t count = sizeof(k_defect_names) / sizeof(k_defect_names[0]);
    for (size_t i = 0; i < count; i++) {
        if (k_defect_names[i].code == code) {
            return k_defect_names[i].name;
        }
    }
    return "NONE";
}

ScryDefectCode scry_defect_from_name(const char *name) {
    if (!name) {
        return SCRY_DEFECT_NONE;
    }
    size_t count = sizeof(k_defect_names) / sizeof(k_defect_names[0]);
    for (size_t i = 0; i < count; i++) {
        if (strcmp(k_defect_names[i].name, name) == 0) {
            return k_defect_names[i].code;
        }
    }
    return SCRY_DEFECT_NONE;
}

static const struct {
    uint32_t flag;
    const char *name;
} k_cap_names[] = {
    {SCRY_CAP_GEOMETRY, "geometry"},
    {SCRY_CAP_SEMANTICS, "semantics"},
    {SCRY_CAP_CA_COMMITS, "ca_commits"},
    {SCRY_CAP_SCHEDULE, "schedule"},
    {SCRY_CAP_LAYER_PIXELS, "layer_pixels"},
    {SCRY_CAP_COMPOSITED_GLASS, "composited_glass"},
    {SCRY_CAP_LIVE_BACKDROP, "live_backdrop"},
    {SCRY_CAP_HID_ROUTING, "hid_routing"},
    {SCRY_CAP_REAL_POPOVER, "real_popover"},
    {SCRY_CAP_STATUSBAR, "statusbar"},
    {SCRY_CAP_MODALS, "modals"},
    {SCRY_CAP_PROMOTION_120HZ, "promotion_120hz"},
};

int scry_format_cap_mask(uint32_t mask, char *buf, size_t buf_size) {
    if (!buf || buf_size == 0) {
        return -1;
    }
    buf[0] = '\0';
    size_t pos = 0;
    size_t count = sizeof(k_cap_names) / sizeof(k_cap_names[0]);
    bool first = true;
    for (size_t i = 0; i < count; i++) {
        if ((mask & k_cap_names[i].flag) == 0) {
            continue;
        }
        int n = snprintf(
            buf + pos,
            buf_size - pos,
            "%s%s",
            first ? "" : ",",
            k_cap_names[i].name);
        if (n < 0 || (size_t)n >= buf_size - pos) {
            return -1;
        }
        pos += (size_t)n;
        first = false;
    }
    return (int)pos;
}

int scry_format_fidelity_stamp(
    const ScryFidelityLedger *ledger,
    const char *host_override,
    char *buf,
    size_t buf_size) {
    if (!ledger || !buf || buf_size == 0) {
        return -1;
    }
    const char *host = (host_override && host_override[0] != '\0')
        ? host_override
        : scry_stage_host_name(ledger->stage);
    int n = snprintf(
        buf,
        buf_size,
        "[stage=%s | input=%s | capture=%s | time=%s | host=%s]",
        scry_ipc_stage_name(ledger->stage),
        scry_ipc_input_path_name(ledger->input_path),
        scry_ipc_capture_path_name(ledger->capture_path),
        scry_ipc_time_source_name(ledger->time_source),
        host);
    if (n < 0 || (size_t)n >= buf_size) {
        return -1;
    }
    return n;
}

int scry_build_semantic_locator(
    const ScryElementSnapshot *elem,
    char *out_buf,
    size_t out_size) {
    if (!elem || !out_buf || out_size == 0) {
        return -1;
    }
    out_buf[0] = '\0';
    size_t pos = 0;
    const struct {
        const char *key;
        const char *val;
    } parts[] = {
        {"role", elem->role},
        {"id", elem->identifier},
        {"title", elem->title},
        {"ivar", elem->owning_ivar},
    };
    bool first = true;
    for (size_t i = 0; i < 4; i++) {
        if (!parts[i].val || parts[i].val[0] == '\0') {
            continue;
        }
        int n = snprintf(
            out_buf + pos,
            out_size - pos,
            "%s%s=%s",
            first ? "" : ";",
            parts[i].key,
            parts[i].val);
        if (n < 0 || (size_t)n >= out_size - pos) {
            return -1;
        }
        pos += (size_t)n;
        first = false;
    }
    if (first && elem->ref[0] != '\0') {
        int n = snprintf(out_buf, out_size, "ref=%s", elem->ref);
        if (n < 0 || (size_t)n >= out_size) {
            return -1;
        }
        pos = (size_t)n;
    }
    return (int)pos;
}

int scry_ipc_mkdir_p(const char *path, mode_t mode) {
    if (!path || path[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    char tmp[SCRY_MAX_PATH];
    size_t len = strlen(path);
    if (len >= sizeof(tmp)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(tmp, path, len + 1);
    while (len > 1 && tmp[len - 1] == '/') {
        tmp[len - 1] = '\0';
        len--;
    }
    for (char *p = tmp + 1; *p != '\0'; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
                return -1;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

int scry_ipc_rm_rf(const char *path) {
    if (!path || path[0] == '\0' || strcmp(path, "/") == 0 || strcmp(path, "/tmp") == 0) {
        errno = EINVAL;
        return -1;
    }
    struct stat st;
    if (lstat(path, &st) != 0) {
        return (errno == ENOENT) ? 0 : -1;
    }
    if (!S_ISDIR(st.st_mode)) {
        return unlink(path);
    }
    DIR *dir = opendir(path);
    if (!dir) {
        return -1;
    }
    int rc = 0;
    struct dirent *ent = NULL;
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        char child[SCRY_MAX_PATH];
        int n = snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
        if (n < 0 || (size_t)n >= sizeof(child)) {
            rc = -1;
            continue;
        }
        if (scry_ipc_rm_rf(child) != 0) {
            rc = -1;
        }
    }
    closedir(dir);
    if (rmdir(path) != 0) {
        rc = -1;
    }
    return rc;
}

int scry_ipc_resolve_state_dir(const char *override_dir, char *out_dir, size_t out_size) {
    if (!out_dir || out_size == 0) {
        errno = EINVAL;
        return -1;
    }
    if (override_dir && override_dir[0] != '\0') {
        int n = snprintf(out_dir, out_size, "%s", override_dir);
        return (n < 0 || (size_t)n >= out_size) ? -1 : 0;
    }
    const char *env_dir = getenv(SCRY_ENV_STATE_DIR);
    if (env_dir && env_dir[0] != '\0') {
        int n = snprintf(out_dir, out_size, "%s", env_dir);
        return (n < 0 || (size_t)n >= out_size) ? -1 : 0;
    }
    char cwd[SCRY_MAX_PATH];
    if (!getcwd(cwd, sizeof(cwd))) {
        return -1;
    }
    char probe[SCRY_MAX_PATH];
    snprintf(probe, sizeof(probe), "%s", cwd);
    for (;;) {
        char git_path[SCRY_MAX_PATH];
        int gn = snprintf(git_path, sizeof(git_path), "%s/.git", probe);
        struct stat st;
        if (gn > 0 && (size_t)gn < sizeof(git_path) && lstat(git_path, &st) == 0) {
            int n = snprintf(out_dir, out_size, "%s/.run/scry", probe);
            return (n < 0 || (size_t)n >= out_size) ? -1 : 0;
        }
        char *slash = strrchr(probe, '/');
        if (!slash || slash == probe) {
            break;
        }
        *slash = '\0';
    }
    int n = snprintf(out_dir, out_size, "%s/.run/scry", cwd);
    return (n < 0 || (size_t)n >= out_size) ? -1 : 0;
}

static void sanitize_name(const char *name, char *out, size_t out_size) {
    size_t j = 0;
    for (size_t i = 0; name[i] != '\0' && j + 1 < out_size; i++) {
        unsigned char c = (unsigned char)name[i];
        if (isalnum(c) || c == '-' || c == '_' || c == '.') {
            out[j++] = (char)c;
        } else {
            out[j++] = '_';
        }
    }
    out[j] = '\0';
}

int scry_ipc_resolve_socket_path(
    const char *state_dir,
    const char *name,
    char *out_sock_path,
    size_t out_size,
    char *out_link_path,
    size_t link_size) {
    if (!state_dir || !name || name[0] == '\0' || !out_sock_path || out_size == 0) {
        errno = EINVAL;
        return -1;
    }
    if (out_link_path && link_size > 0) {
        out_link_path[0] = '\0';
    }
    if (scry_ipc_mkdir_p(state_dir, 0700) != 0) {
        return -1;
    }
    char canon[PATH_MAX];
    const char *base_dir = state_dir;
    if (realpath(state_dir, canon) != NULL) {
        base_dir = canon;
    }
    bool simple_name = (strchr(name, '/') == NULL && strstr(name, "..") == NULL);
    struct sockaddr_un dummy;
    size_t max_sun = sizeof(dummy.sun_path);
    if (max_sun > SCRY_SUN_PATH_SAFE_MAX) {
        max_sun = SCRY_SUN_PATH_SAFE_MAX;
    }
    if (simple_name) {
        int dn = snprintf(out_sock_path, out_size, "%s/%s", base_dir, name);
        if (dn > 0 && (size_t)dn < out_size && (size_t)dn < max_sun) {
            return 0;
        }
    }
    uint64_t h_dir = scry_fnv1a_64(base_dir, strlen(base_dir));
    uint64_t h_name = scry_fnv1a_64(name, strlen(name));
    char short_dir[64];
    snprintf(short_dir, sizeof(short_dir), "/tmp/scry-%08x", (unsigned int)(h_dir & 0xffffffffULL));
    if (scry_ipc_mkdir_p(short_dir, 0700) != 0) {
        return -1;
    }
    int sn = snprintf(
        out_sock_path,
        out_size,
        "%s/%016llx.sock",
        short_dir,
        (unsigned long long)h_name);
    if (sn < 0 || (size_t)sn >= out_size || (size_t)sn >= sizeof(dummy.sun_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    if (out_link_path && link_size > 0) {
        char safe[128];
        sanitize_name(name, safe, sizeof(safe));
        snprintf(out_link_path, link_size, "%s/%s", base_dir, safe);
    }
    return 0;
}

void scry_ipc_cleanup_socket(const char *sock_path, const char *link_path) {
    if (link_path && link_path[0] != '\0') {
        unlink(link_path);
    }
    if (sock_path && sock_path[0] != '\0') {
        unlink(sock_path);
        if (strncmp(sock_path, "/tmp/scry-", 10) == 0) {
            const char *slash = strchr(sock_path + 10, '/');
            if (slash) {
                char dir[64];
                size_t dlen = (size_t)(slash - sock_path);
                if (dlen < sizeof(dir)) {
                    memcpy(dir, sock_path, dlen);
                    dir[dlen] = '\0';
                    rmdir(dir);
                }
            }
        }
    }
}

int scry_ipc_listen_unix(const char *sock_path, int backlog) {
    if (!sock_path || sock_path[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    size_t len = strlen(sock_path);
    if (len >= sizeof(addr.sun_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, sock_path, len + 1);
    unlink(sock_path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    chmod(sock_path, 0700);
    if (listen(fd, backlog > 0 ? backlog : 32) != 0) {
        int saved = errno;
        close(fd);
        unlink(sock_path);
        errno = saved;
        return -1;
    }
    return fd;
}

int scry_ipc_connect_unix(const char *sock_path, int timeout_ms) {
    if (!sock_path || sock_path[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    size_t len = strlen(sock_path);
    if (len >= sizeof(addr.sun_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, sock_path, len + 1);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    int flags = fcntl(fd, F_GETFL, 0);
    if (timeout_ms >= 0 && flags >= 0) {
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
    int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (rc != 0) {
        if (errno == EINPROGRESS && timeout_ms >= 0) {
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            int pr = poll(&pfd, 1, timeout_ms);
            if (pr <= 0) {
                int saved = (pr == 0) ? ETIMEDOUT : errno;
                close(fd);
                errno = saved;
                return -1;
            }
            int so_err = 0;
            socklen_t so_len = sizeof(so_err);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &so_len) != 0 || so_err != 0) {
                close(fd);
                errno = so_err ? so_err : ECONNREFUSED;
                return -1;
            }
        } else {
            int saved = errno;
            close(fd);
            errno = saved;
            return -1;
        }
    }
    if (timeout_ms >= 0 && flags >= 0) {
        fcntl(fd, F_SETFL, flags);
    }
    return fd;
}

static int write_all(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pfd;
                pfd.fd = fd;
                pfd.events = POLLOUT;
                pfd.revents = 0;
                if (poll(&pfd, 1, 5000) <= 0) {
                    return -1;
                }
                continue;
            }
            return -1;
        }
        if (n == 0) {
            errno = EPIPE;
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

int scry_ipc_write_line(int fd, const char *json_line, size_t len) {
    if (fd < 0 || !json_line) {
        errno = EINVAL;
        return -1;
    }
    if (len > SCRY_MAX_LINE_BYTES) {
        errno = EMSGSIZE;
        return -1;
    }
    if (write_all(fd, json_line, len) != 0) {
        return -1;
    }
    if (len == 0 || json_line[len - 1] != '\n') {
        if (write_all(fd, "\n", 1) != 0) {
            return -1;
        }
    }
    return 0;
}

ssize_t scry_ipc_read_line(int fd, char **out_buf, size_t max_bytes, int timeout_ms) {
    if (fd < 0 || !out_buf) {
        errno = EINVAL;
        return -1;
    }
    if (max_bytes == 0 || max_bytes > SCRY_MAX_LINE_BYTES) {
        max_bytes = SCRY_MAX_LINE_BYTES;
    }
    size_t cap = 4096;
    if (cap > max_bytes + 1) {
        cap = max_bytes + 1;
    }
    char *buf = (char *)malloc(cap);
    if (!buf) {
        return -1;
    }
    size_t len = 0;
    uint64_t deadline_ns = 0;
    if (timeout_ms >= 0) {
        deadline_ns = scry_monotonic_ns() + (uint64_t)timeout_ms * 1000000ULL;
    }
    char peek_buf[4096];
    for (;;) {
        int wait_ms = -1;
        if (timeout_ms >= 0) {
            uint64_t now = scry_monotonic_ns();
            if (now >= deadline_ns) {
                free(buf);
                errno = ETIMEDOUT;
                return -1;
            }
            uint64_t rem_ms = (deadline_ns - now) / 1000000ULL;
            wait_ms = (rem_ms > (uint64_t)INT_MAX) ? INT_MAX : (int)rem_ms;
            if (wait_ms == 0) {
                wait_ms = 1;
            }
        }
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            free(buf);
            return -1;
        }
        if (pr == 0) {
            free(buf);
            errno = ETIMEDOUT;
            return -1;
        }
        ssize_t pn = recv(fd, peek_buf, sizeof(peek_buf), MSG_PEEK);
        if (pn < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == ENOTSOCK) {
                char ch = 0;
                ssize_t rn = read(fd, &ch, 1);
                if (rn == 0) {
                    if (len == 0) {
                        free(buf);
                        *out_buf = NULL;
                        return 0;
                    }
                    buf[len] = '\0';
                    *out_buf = buf;
                    return (ssize_t)len;
                }
                if (rn < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    free(buf);
                    return -1;
                }
                if (ch == '\n') {
                    if (len > 0 && buf[len - 1] == '\r') {
                        len--;
                    }
                    buf[len] = '\0';
                    *out_buf = buf;
                    return (ssize_t)len;
                }
                if (len + 1 > max_bytes) {
                    free(buf);
                    errno = EMSGSIZE;
                    return -1;
                }
                if (len + 2 > cap) {
                    size_t next_cap = cap * 2;
                    if (next_cap > max_bytes + 1) {
                        next_cap = max_bytes + 1;
                    }
                    char *nb = (char *)realloc(buf, next_cap);
                    if (!nb) {
                        free(buf);
                        return -1;
                    }
                    buf = nb;
                    cap = next_cap;
                }
                buf[len++] = ch;
                continue;
            }
            free(buf);
            return -1;
        }
        if (pn == 0) {
            if (len == 0) {
                free(buf);
                *out_buf = NULL;
                return 0;
            }
            buf[len] = '\0';
            *out_buf = buf;
            return (ssize_t)len;
        }
        char *nl = (char *)memchr(peek_buf, '\n', (size_t)pn);
        size_t take = nl ? (size_t)(nl - peek_buf + 1) : (size_t)pn;
        if (len + take > max_bytes + (nl ? 1 : 0)) {
            free(buf);
            errno = EMSGSIZE;
            return -1;
        }
        if (len + take + 1 > cap) {
            size_t next_cap = cap;
            while (next_cap < len + take + 1) {
                next_cap *= 2;
            }
            if (next_cap > max_bytes + 2) {
                next_cap = max_bytes + 2;
            }
            char *nb = (char *)realloc(buf, next_cap);
            if (!nb) {
                free(buf);
                return -1;
            }
            buf = nb;
            cap = next_cap;
        }
        size_t got = 0;
        while (got < take) {
            ssize_t rn = recv(fd, buf + len + got, take - got, 0);
            if (rn < 0) {
                if (errno == EINTR) {
                    continue;
                }
                free(buf);
                return -1;
            }
            if (rn == 0) {
                break;
            }
            got += (size_t)rn;
        }
        len += got;
        if (nl) {
            if (len > 0 && buf[len - 1] == '\n') {
                len--;
            }
            if (len > 0 && buf[len - 1] == '\r') {
                len--;
            }
            buf[len] = '\0';
            *out_buf = buf;
            return (ssize_t)len;
        }
    }
}

static void push_finding(
    ScryFinding *out_findings,
    size_t max_findings,
    size_t *count,
    const ScryFinding *f) {
    if (!out_findings || !count || *count >= max_findings) {
        return;
    }
    out_findings[*count] = *f;
    (*count)++;
}

static bool rects_overlap(ScryRect a, ScryRect b) {
    if (a.w <= 0.0 || a.h <= 0.0 || b.w <= 0.0 || b.h <= 0.0) {
        return false;
    }
    double ox = fmin(a.x + a.w, b.x + b.w) - fmax(a.x, b.x);
    double oy = fmin(a.y + a.h, b.y + b.h) - fmax(a.y, b.y);
    return ox > 1.0 && oy > 1.0;
}

static int builtin_analyze_action(
    void *ctx,
    uint64_t action_id,
    const ScryEvent *events,
    size_t event_count,
    const ScryFrameView *frames,
    size_t frame_count,
    const ScryElementSnapshot *before_elems,
    size_t before_count,
    const ScryElementSnapshot *after_elems,
    size_t after_count,
    ScryFinding *out_findings,
    size_t max_findings,
    size_t *out_count) {
    (void)ctx;
    (void)frames;
    (void)frame_count;
    (void)before_elems;
    (void)before_count;
    size_t count = 0;
    for (size_t i = 0; i < event_count; i++) {
        const ScryEvent *ev = &events[i];
        if (strcmp(ev->kind, "sandbox.denied") == 0 || strcmp(ev->kind, "DENIED_EFFECT") == 0) {
            ScryFinding f;
            memset(&f, 0, sizeof(f));
            f.code = SCRY_DEFECT_DENIED_EFFECT;
            f.severity = SCRY_SEVERITY_FAIL;
            f.action_id = action_id;
            f.start_seq = ev->seq;
            f.end_seq = ev->seq;
            snprintf(f.target_id, sizeof(f.target_id), "%s", ev->target_id);
            snprintf(f.source_loc, sizeof(f.source_loc), "%s", ev->source_loc);
            snprintf(
                f.summary,
                sizeof(f.summary),
                "DENIED_EFFECT %s",
                ev->detail[0] ? ev->detail : ev->target_id);
            push_finding(out_findings, max_findings, &count, &f);
        } else if (strcmp(ev->kind, "stall") == 0 || strcmp(ev->kind, "main.stall") == 0) {
            ScryFinding f;
            memset(&f, 0, sizeof(f));
            f.code = SCRY_DEFECT_MAIN_THREAD_STALL;
            f.severity = SCRY_SEVERITY_WARN;
            f.action_id = action_id;
            f.start_seq = ev->seq;
            f.end_seq = ev->seq;
            f.threshold_value = 8.0;
            snprintf(f.target_id, sizeof(f.target_id), "%s", ev->target_id);
            snprintf(f.source_loc, sizeof(f.source_loc), "%s", ev->source_loc);
            snprintf(
                f.summary,
                sizeof(f.summary),
                "MAIN_THREAD_STALL %s",
                ev->detail[0] ? ev->detail : "exceeded 8 ms");
            push_finding(out_findings, max_findings, &count, &f);
        } else if (strcmp(ev->kind, "layout.ambiguous") == 0) {
            ScryFinding f;
            memset(&f, 0, sizeof(f));
            f.code = SCRY_DEFECT_AMBIGUOUS_LAYOUT;
            f.severity = SCRY_SEVERITY_FAIL;
            f.action_id = action_id;
            f.start_seq = ev->seq;
            f.end_seq = ev->seq;
            snprintf(f.target_id, sizeof(f.target_id), "%s", ev->target_id);
            snprintf(f.source_loc, sizeof(f.source_loc), "%s", ev->source_loc);
            snprintf(
                f.summary,
                sizeof(f.summary),
                "AMBIGUOUS_LAYOUT %s",
                ev->detail[0] ? ev->detail : ev->target_id);
            push_finding(out_findings, max_findings, &count, &f);
        }
    }
    for (size_t i = 0; i < after_count; i++) {
        if (!after_elems[i].visible) {
            continue;
        }
        for (size_t j = i + 1; j < after_count; j++) {
            if (!after_elems[j].visible) {
                continue;
            }
            if (strcmp(after_elems[i].role, after_elems[j].role) == 0 &&
                strcmp(after_elems[i].role, "AXButton") == 0 &&
                rects_overlap(after_elems[i].frame_pt, after_elems[j].frame_pt)) {
                ScryFinding f;
                memset(&f, 0, sizeof(f));
                f.code = SCRY_DEFECT_SIBLING_OVERLAP;
                f.severity = SCRY_SEVERITY_WARN;
                f.action_id = action_id;
                f.region_pt = after_elems[i].frame_pt;
                snprintf(f.target_id, sizeof(f.target_id), "%s", after_elems[i].ref);
                snprintf(f.ivar_name, sizeof(f.ivar_name), "%s", after_elems[i].owning_ivar);
                snprintf(f.source_loc, sizeof(f.source_loc), "%s", after_elems[i].source_loc);
                snprintf(
                    f.summary,
                    sizeof(f.summary),
                    "SIBLING_OVERLAP %s overlaps %s",
                    after_elems[i].ref,
                    after_elems[j].ref);
                push_finding(out_findings, max_findings, &count, &f);
            }
        }
    }
    if (out_count) {
        *out_count = count;
    }
    return 0;
}

static int builtin_analyze_frame(
    void *ctx,
    const ScryFrameView *frame,
    const ScryElementSnapshot *elements,
    size_t element_count,
    ScryFinding *out_findings,
    size_t max_findings,
    size_t *out_count) {
    (void)ctx;
    (void)frame;
    size_t count = 0;
    for (size_t i = 0; i < element_count; i++) {
        if (elements[i].visible && elements[i].occluded) {
            ScryFinding f;
            memset(&f, 0, sizeof(f));
            f.code = SCRY_DEFECT_OCCLUDED_TARGET;
            f.severity = SCRY_SEVERITY_WARN;
            f.region_pt = elements[i].frame_pt;
            snprintf(f.target_id, sizeof(f.target_id), "%s", elements[i].ref);
            snprintf(f.ivar_name, sizeof(f.ivar_name), "%s", elements[i].owning_ivar);
            snprintf(f.source_loc, sizeof(f.source_loc), "%s", elements[i].source_loc);
            snprintf(
                f.summary,
                sizeof(f.summary),
                "OCCLUDED_TARGET %s (%s)",
                elements[i].ref,
                elements[i].title);
            push_finding(out_findings, max_findings, &count, &f);
        }
    }
    if (out_count) {
        *out_count = count;
    }
    return 0;
}

static int builtin_diff_frames(
    void *ctx,
    const ScryFrameView *frame_a,
    const ScryFrameView *frame_b,
    ScryDiffMetrics *out_metrics) {
    (void)ctx;
    if (!frame_a || !frame_b || !out_metrics) {
        return -1;
    }
    memset(out_metrics, 0, sizeof(*out_metrics));
    out_metrics->computed_by_core = false;
    if (!frame_a->rgba || !frame_b->rgba || frame_a->width == 0 || frame_a->height == 0 ||
        frame_a->width != frame_b->width || frame_a->height != frame_b->height) {
        return -1;
    }
    uint64_t changed = 0;
    uint64_t total = (uint64_t)frame_a->width * (uint64_t)frame_a->height;
    for (uint32_t y = 0; y < frame_a->height; y++) {
        const uint8_t *row_a = frame_a->rgba + (size_t)y * frame_a->stride_bytes;
        const uint8_t *row_b = frame_b->rgba + (size_t)y * frame_b->stride_bytes;
        for (uint32_t x = 0; x < frame_a->width; x++) {
            size_t off = (size_t)x * 4u;
            if (row_a[off] != row_b[off] || row_a[off + 1] != row_b[off + 1] ||
                row_a[off + 2] != row_b[off + 2] || row_a[off + 3] != row_b[off + 3]) {
                changed++;
            }
        }
    }
    out_metrics->changed_pixel_ratio = total ? ((double)changed / (double)total) : 0.0;
    out_metrics->local_ssim = 1.0 - out_metrics->changed_pixel_ratio;
    return 0;
}

static int builtin_compose_evidence(
    void *ctx,
    const char *kind,
    const char *out_path,
    const ScryFrameView *frames,
    size_t frame_count,
    const ScryRect *roi) {
    (void)ctx;
    (void)kind;
    (void)out_path;
    (void)frames;
    (void)frame_count;
    (void)roi;
    errno = ENOTSUP;
    return -1;
}

static const ScryOracleHooks k_builtin_oracle_hooks = {
    .ctx = NULL,
    .analyze_action = builtin_analyze_action,
    .analyze_frame = builtin_analyze_frame,
    .diff_frames = builtin_diff_frames,
    .compose_evidence = builtin_compose_evidence,
};

void scry_oracle_register_hooks(const ScryOracleHooks *hooks) {
    g_registered_oracle_hooks = hooks;
}

const ScryOracleHooks *scry_oracle_builtin_hooks(void) {
    return &k_builtin_oracle_hooks;
}

const ScryOracleHooks *scry_oracle_get_hooks(void) {
    return g_registered_oracle_hooks ? g_registered_oracle_hooks : &k_builtin_oracle_hooks;
}
