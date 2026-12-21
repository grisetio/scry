#include "scry/glass_host.h"

#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *const FORBIDDEN_BUNDLES[] = {
    "com.apple.loginwindow",
    "com.apple.SecurityAgent",
    "com.apple.UserNotificationCenter",
    "com.apple.systempreferences",
    "com.apple.controlcenter",
    "com.apple.dock",
    "com.apple.WindowServer",
};

static const char *const FORBIDDEN_SYSTEM_EXECUTABLES[] = {
    "WindowServer", "loginwindow", "SecurityAgent", "UserNotificationCenter", "System Settings", "ControlCenter", "Dock",
};

static const char *const EMBEDDED_OPS[] = {
    "ping", "see", "look", "film", "click", "down", "up", "hover", "press", "type",
    "drag", "scroll", "resize", "modal", "clock", "metrics", "lease.status", "lease.resume", "lease.release", "quit",
};

static void put_err(char *err, size_t cap, const char *fmt, const char *a, const char *b) {
    if (err && cap) snprintf(err, cap, fmt, a ? a : "", b ? b : "");
}

static const char *base_name(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

const char *scry_glass_target_path_forbidden_reason(const char *canon_path, const char *self_path) {
    if (!canon_path || canon_path[0] != '/') return "target executable path is unknown or not canonical";
    if (self_path && self_path[0] && !strcmp(canon_path, self_path)) return "target is the Scry host executable itself";
    if (!strncmp(canon_path, "/System/", 8)) {
        const char *name = base_name(canon_path);
        for (size_t i = 0; i < sizeof(FORBIDDEN_SYSTEM_EXECUTABLES) / sizeof(FORBIDDEN_SYSTEM_EXECUTABLES[0]); i++) {
            if (!strcmp(name, FORBIDDEN_SYSTEM_EXECUTABLES[i])) return "target is a protected system UI process";
        }
    }
    return NULL;
}

const char *scry_glass_target_forbidden_reason(
    pid_t pid,
    pid_t self_pid,
    const char *canon_path,
    const char *self_path,
    const char *bundle_id,
    const char *self_bundle_id
) {
    if (pid <= 1) return "target pid must be greater than 1";
    if (pid == self_pid) return "target is the Scry host process itself";
    const char *path_reason = scry_glass_target_path_forbidden_reason(canon_path, self_path);
    if (path_reason) return path_reason;
    if (bundle_id && bundle_id[0]) {
        if (self_bundle_id && self_bundle_id[0]) {
            size_t n = strlen(self_bundle_id);
            if (!strcmp(bundle_id, self_bundle_id)) return "target shares the Scry host bundle identifier";
            if (!strncmp(bundle_id, self_bundle_id, n) && bundle_id[n] == '.') return "target is a Scry host component";
        }
        for (size_t i = 0; i < sizeof(FORBIDDEN_BUNDLES) / sizeof(FORBIDDEN_BUNDLES[0]); i++) {
            if (!strcmp(bundle_id, FORBIDDEN_BUNDLES[i])) return "target is a protected system UI bundle";
        }
    }
    return NULL;
}

bool scry_glass_target_is_forbidden(
    pid_t pid,
    pid_t self_pid,
    const char *canon_path,
    const char *self_path,
    const char *bundle_id,
    const char *self_bundle_id
) {
    return scry_glass_target_forbidden_reason(pid, self_pid, canon_path, self_path, bundle_id, self_bundle_id) != NULL;
}

static bool fits_probe_tree(const char *dir) {
    return strlen(dir) + SCRY_GLASS_HOST_PROBE_SUFFIX_BYTES < SCRY_GLASS_HOST_SUN_PATH_CAP;
}

int scry_glass_host_select_dir(const char *home, const char *temp_dir, char *out, size_t out_cap) {
    if (!out || out_cap == 0) return -EINVAL;
    out[0] = '\0';
    char candidate[SCRY_MAX_PATH];
    if (home && home[0] == '/') {
        size_t hl = strlen(home);
        while (hl > 1 && home[hl - 1] == '/') hl--;
        int n = snprintf(candidate, sizeof(candidate), "%.*s/%s", (int)hl, home, SCRY_GLASS_HOST_APP_SUPPORT_SUBDIR);
        if (n > 0 && (size_t)n < sizeof(candidate) && fits_probe_tree(candidate)) {
            if ((size_t)n >= out_cap) return -ENAMETOOLONG;
            memcpy(out, candidate, (size_t)n + 1);
            return 0;
        }
    }
    if (!temp_dir || temp_dir[0] != '/') return -ENAMETOOLONG;
    size_t tl = strlen(temp_dir);
    while (tl > 1 && temp_dir[tl - 1] == '/') tl--;
    int n = snprintf(candidate, sizeof(candidate), "%.*s/%s", (int)tl, temp_dir, SCRY_GLASS_HOST_TEMP_SUBDIR);
    if (n <= 0 || (size_t)n >= sizeof(candidate) || !fits_probe_tree(candidate)) return -ENAMETOOLONG;
    if ((size_t)n >= out_cap) return -ENAMETOOLONG;
    memcpy(out, candidate, (size_t)n + 1);
    return 1;
}

int scry_glass_host_default_dir(char *out, size_t out_cap) {
    const char *home = getenv("HOME");
    if (!home || home[0] != '/') {
        struct passwd *pw = getpwuid(geteuid());
        home = pw ? pw->pw_dir : NULL;
    }
    char temp[SCRY_MAX_PATH] = "";
    size_t n = confstr(_CS_DARWIN_USER_TEMP_DIR, temp, sizeof(temp));
    if (n == 0 || n > sizeof(temp)) temp[0] = '\0';
    return scry_glass_host_select_dir(home, temp[0] ? temp : NULL, out, out_cap);
}

int scry_glass_host_resolve_socket(char *out, size_t out_cap) {
    if (!out || out_cap == 0) return -EINVAL;
    const char *env = getenv(SCRY_ENV_GLASS_HOST_SOCKET);
    if (env && env[0]) {
        if (env[0] != '/') return -EINVAL;
        if (strlen(env) >= SCRY_GLASS_HOST_SUN_PATH_CAP || strlen(env) >= out_cap) return -ENAMETOOLONG;
        memcpy(out, env, strlen(env) + 1);
        return 1;
    }
    char dir[SCRY_MAX_PATH];
    int rc = scry_glass_host_default_dir(dir, sizeof(dir));
    if (rc < 0) return rc;
    int n = snprintf(out, out_cap, "%s/%s", dir, SCRY_GLASS_HOST_SOCKET_NAME);
    if (n < 0 || (size_t)n >= out_cap || (size_t)n >= SCRY_GLASS_HOST_SUN_PATH_CAP) return -ENAMETOOLONG;
    return 0;
}

int scry_glass_host_resolve_lock(char *out, size_t out_cap) {
    char sock[SCRY_MAX_PATH];
    int rc = scry_glass_host_resolve_socket(sock, sizeof(sock));
    if (rc < 0) return rc;
    char *slash = strrchr(sock, '/');
    if (!slash || slash == sock) return -EINVAL;
    *slash = '\0';
    int n = snprintf(out, out_cap, "%s/%s", sock, SCRY_GLASS_HOST_LOCK_NAME);
    return (n < 0 || (size_t)n >= out_cap) ? -ENAMETOOLONG : 0;
}

static int check_private_dir(const char *dir, char *err, size_t err_cap) {
    struct stat st;
    if (lstat(dir, &st) != 0) {
        int e = errno;
        put_err(err, err_cap, "lstat %s: %s", dir, strerror(e));
        return -e;
    }
    if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) {
        put_err(err, err_cap, "%s%s is not a real directory", dir, "");
        return -ENOTDIR;
    }
    if (st.st_uid != geteuid()) {
        put_err(err, err_cap, "%s%s is not owned by the current user", dir, "");
        return -EPERM;
    }
    if ((st.st_mode & 0777) != 0700 && chmod(dir, 0700) != 0) {
        int e = errno;
        put_err(err, err_cap, "chmod 0700 %s: %s", dir, strerror(e));
        return -e;
    }
    return 0;
}

int scry_glass_host_ensure_private_dir(const char *dir, char *err, size_t err_cap) {
    if (!dir || dir[0] != '/' || strlen(dir) >= SCRY_MAX_PATH) {
        put_err(err, err_cap, "runtime dir %s%s must be an absolute path", dir, "");
        return -EINVAL;
    }
    char parent[SCRY_MAX_PATH];
    memcpy(parent, dir, strlen(dir) + 1);
    char *slash = strrchr(parent, '/');
    if (slash && slash != parent) {
        *slash = '\0';
        struct stat pst;
        if (stat(parent, &pst) != 0) {
            if (errno != ENOENT) {
                int e = errno;
                put_err(err, err_cap, "stat %s: %s", parent, strerror(e));
                return -e;
            }
            int rc = scry_glass_host_ensure_private_dir(parent, err, err_cap);
            if (rc) return rc;
        } else if (!S_ISDIR(pst.st_mode)) {
            put_err(err, err_cap, "%s%s is not a directory", parent, "");
            return -ENOTDIR;
        }
    }
    mode_t old = umask(0077);
    int mk = mkdir(dir, 0700);
    int e = errno;
    umask(old);
    if (mk != 0 && e != EEXIST) {
        put_err(err, err_cap, "mkdir %s: %s", dir, strerror(e));
        return -e;
    }
    return check_private_dir(dir, err, err_cap);
}

static void random_hex(char *out, size_t hex_chars) {
    static const char digits[] = "0123456789abcdef";
    uint8_t bytes[32];
    size_t nbytes = (hex_chars + 1) / 2;
    if (nbytes > sizeof(bytes)) nbytes = sizeof(bytes);
    arc4random_buf(bytes, nbytes);
    for (size_t i = 0; i < hex_chars && i / 2 < nbytes; i++) out[i] = digits[(bytes[i / 2] >> ((i % 2) ? 0 : 4)) & 0xF];
    out[hex_chars] = '\0';
}

int scry_glass_host_create_probe_dir(
    const char *runtime_dir,
    char *dir_out,
    size_t dir_cap,
    char *socket_out,
    size_t socket_cap,
    char *err,
    size_t err_cap
) {
    if (!runtime_dir || !dir_out || !socket_out) return -EINVAL;
    char parent[SCRY_MAX_PATH];
    int n = snprintf(parent, sizeof(parent), "%s/%s", runtime_dir, SCRY_GLASS_HOST_PROBE_PARENT);
    if (n < 0 || (size_t)n >= sizeof(parent)) return -ENAMETOOLONG;
    int rc = scry_glass_host_ensure_private_dir(runtime_dir, err, err_cap);
    if (rc) return rc;
    rc = scry_glass_host_ensure_private_dir(parent, err, err_cap);
    if (rc) return rc;
    for (int attempt = 0; attempt < 8; attempt++) {
        char token[SCRY_GLASS_HOST_PROBE_TOKEN_HEX + 1];
        random_hex(token, SCRY_GLASS_HOST_PROBE_TOKEN_HEX);
        char dir[SCRY_MAX_PATH], sock[SCRY_MAX_PATH];
        int dn = snprintf(dir, sizeof(dir), "%s/%s", parent, token);
        int sn = snprintf(sock, sizeof(sock), "%s/%s", dir, SCRY_GLASS_HOST_PROBE_SOCKET_NAME);
        if (dn < 0 || sn < 0 || (size_t)sn >= SCRY_GLASS_HOST_SUN_PATH_CAP || (size_t)dn >= dir_cap || (size_t)sn >= socket_cap) {
            put_err(err, err_cap, "probe socket under %s%s exceeds the sockaddr_un limit", runtime_dir, "");
            return -ENAMETOOLONG;
        }
        mode_t old = umask(0077);
        int mk = mkdir(dir, 0700);
        int e = errno;
        umask(old);
        if (mk != 0) {
            if (e == EEXIST) continue;
            put_err(err, err_cap, "mkdir %s: %s", dir, strerror(e));
            return -e;
        }
        rc = check_private_dir(dir, err, err_cap);
        if (rc) {
            rmdir(dir);
            return rc;
        }
        memcpy(dir_out, dir, (size_t)dn + 1);
        memcpy(socket_out, sock, (size_t)sn + 1);
        return 0;
    }
    put_err(err, err_cap, "could not allocate a unique probe directory under %s%s", parent, "");
    return -EEXIST;
}

int scry_glass_host_cleanup_probe_dir(const char *dir, const char *socket_path) {
    int rc = 0;
    if (socket_path && socket_path[0]) {
        struct stat st;
        if (lstat(socket_path, &st) == 0) {
            if (S_ISSOCK(st.st_mode) && st.st_uid == geteuid()) {
                if (unlink(socket_path) != 0) rc = -errno;
            } else {
                rc = -EPERM;
            }
        }
    }
    if (dir && dir[0]) {
        struct stat st;
        if (lstat(dir, &st) == 0) {
            if (S_ISDIR(st.st_mode) && st.st_uid == geteuid()) {
                if (rmdir(dir) != 0 && !rc) rc = -errno;
            } else if (!rc) {
                rc = -EPERM;
            }
        }
    }
    return rc;
}

static bool mode_is(const char *mode, const char *a, const char *b) {
    return mode && (!strcmp(mode, a) || (b && !strcmp(mode, b)));
}

bool scry_glass_sandbox_mode_requires_probe(const char *requested_sandbox_mode) {
    return mode_is(requested_sandbox_mode, "deny-default", "deny") || mode_is(requested_sandbox_mode, "observe", "record");
}

bool scry_glass_sandbox_hello_matches(
    const char *requested_sandbox_mode,
    const char *hello_sandbox,
    bool hello_posix_interpose,
    char *err,
    size_t err_cap
) {
    const char *want = NULL;
    if (!requested_sandbox_mode || !requested_sandbox_mode[0] || mode_is(requested_sandbox_mode, "none", "off")) return true;
    if (mode_is(requested_sandbox_mode, "deny-default", "deny")) want = "deny";
    else if (mode_is(requested_sandbox_mode, "observe", "record")) want = "record";
    if (!want) {
        put_err(err, err_cap, "unknown requested sandbox mode %s%s", requested_sandbox_mode, "");
        return false;
    }
    if (!hello_sandbox || strcmp(hello_sandbox, want)) {
        if (err && err_cap) {
            snprintf(err, err_cap, "probe hello sandbox=%s does not match requested %s (expected %s)",
                     hello_sandbox ? hello_sandbox : "(missing)", requested_sandbox_mode, want);
        }
        return false;
    }
    if (!hello_posix_interpose) {
        put_err(err, err_cap, "probe hello posix_interpose is not true; %s sandbox is not enforced%s", requested_sandbox_mode, "");
        return false;
    }
    return true;
}

bool scry_glass_embedded_op_allowed(const char *op) {
    if (!op) return false;
    for (size_t i = 0; i < sizeof(EMBEDDED_OPS) / sizeof(EMBEDDED_OPS[0]); i++) {
        if (!strcmp(op, EMBEDDED_OPS[i])) return true;
    }
    return false;
}

static void add_blocker(ScryGlassReadinessVerdict *v, uint32_t bit, const char *code, const char *dimension, const char *message) {
    v->blocker_mask |= bit;
    if (v->blocker_count < SCRY_READINESS_MAX_BLOCKERS) {
        v->blockers[v->blocker_count++] = (ScryGlassReadinessItem){bit, code, dimension, message};
    }
    bool permission = (bit & SCRY_READINESS_PERMISSION_MASK) != 0;
    if (permission && !v->permissions_code) {
        v->permissions_code = code;
        v->permissions_message = message;
    }
    if (!permission && !v->availability_code) {
        v->availability_code = code;
        v->availability_message = message;
    }
}

void scry_glass_readiness_classify(const ScryGlassHostReadiness *in, ScryGlassReadinessVerdict *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    ScryGlassHostReadiness none;
    memset(&none, 0, sizeof(none));
    none.screen_locked = -1;
    const ScryGlassHostReadiness *r = in ? in : &none;
    const char *tcc = "TCC_PREFLIGHT_DENIED";
    const char *display = SCRY_GLASS_ERR_HOST_DISPLAY_UNAVAILABLE;
    const char *session = SCRY_GLASS_ERR_HOST_SESSION_LOCKED;
    if (!r->probed) add_blocker(out, SCRY_READINESS_TCC_NOT_PROBED, tcc, "permissions", "TCC preflights were not evaluated in the host process");
    if (!r->accessibility) add_blocker(out, SCRY_READINESS_ACCESSIBILITY, tcc, "permissions", "Accessibility is not granted to the host process");
    if (!r->screen_recording) add_blocker(out, SCRY_READINESS_SCREEN_RECORDING, tcc, "permissions", "Screen Recording is not granted to the host process");
    if (!r->post_event) add_blocker(out, SCRY_READINESS_POST_EVENT, tcc, "permissions", "PostEvent is not granted to the host process");
    if (!r->listen_event) add_blocker(out, SCRY_READINESS_LISTEN_EVENT, tcc, "permissions", "Input Monitoring is not granted to the host process");
    if (!r->gui_available) add_blocker(out, SCRY_READINESS_NO_GUI_SESSION, session, "availability", "no GUI login session dictionary is available");
    else {
        if (!r->on_console) add_blocker(out, SCRY_READINESS_OFF_CONSOLE, session, "availability", "the GUI session is not on the console (fast user switching or remote)");
        if (!r->login_done) add_blocker(out, SCRY_READINESS_LOGIN_INCOMPLETE, session, "availability", "the GUI session has not finished logging in");
        if (!r->uid_matches) add_blocker(out, SCRY_READINESS_UID_MISMATCH, session, "availability", "the console GUI session belongs to a different user");
    }
    if (r->screen_locked == 1) add_blocker(out, SCRY_READINESS_SCREEN_LOCKED, session, "availability", "the screen is locked");
    if (!r->display_online) add_blocker(out, SCRY_READINESS_DISPLAY_OFFLINE, display, "availability", "the capture display is offline");
    if (!r->display_active) add_blocker(out, SCRY_READINESS_DISPLAY_INACTIVE, display, "availability", "the capture display is inactive (mirrored or sleeping)");
    if (r->display_asleep) add_blocker(out, SCRY_READINESS_DISPLAY_ASLEEP, display, "availability", "the capture display is asleep");
    out->permissions_ready = (out->blocker_mask & SCRY_READINESS_PERMISSION_MASK) == 0;
    out->availability_ready = (out->blocker_mask & ~(uint32_t)SCRY_READINESS_PERMISSION_MASK) == 0;
    out->ready = out->permissions_ready && out->availability_ready;
    out->lock_state_verified = r->screen_locked == 0 || r->screen_locked == 1;
    out->screen_locked = r->screen_locked == 1 ? "locked" : r->screen_locked == 0 ? "unlocked" : "unknown";
    if (!out->lock_state_verified) {
        out->gaps[out->gap_count++] = "screen lock state is unknown: CGSSessionScreenIsLocked is absent, so unlocked is not verified";
    }
}
