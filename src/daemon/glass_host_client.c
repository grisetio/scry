#define _DARWIN_C_SOURCE

#include "glass_host_client.h"

#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <pwd.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static void put(char *buf, size_t cap, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

static void put(char *buf, size_t cap, const char *fmt, ...) {
    if (!buf || !cap) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, cap, fmt, ap);
    va_end(ap);
}

static void fail(char *code, size_t cc, const char *value, char *msg, size_t mc, const char *text) {
    put(code, cc, "%s", value);
    put(msg, mc, "%s", text);
}

bool scry_test_build(void) {
#ifdef SCRY_TEST_BUILD
    return true;
#else
    return false;
#endif
}

bool scry_mock_glass_host_enabled(void) {
#ifdef SCRY_TEST_BUILD
    const char *v = getenv(SCRY_ENV_ALLOW_MOCK_GLASS_HOST);
    return v && strcmp(v, "1") == 0;
#else
    return false;
#endif
}

bool scry_direct_glass_mock_enabled(void) {
#ifdef SCRY_TEST_BUILD
    const char *v = getenv(SCRY_ENV_ALLOW_DIRECT_GLASS_MOCK);
    return v && strcmp(v, "1") == 0;
#else
    return false;
#endif
}

void scry_secret_zero(void *ptr, size_t len) {
    volatile unsigned char *p = (volatile unsigned char *)ptr;
    while (p && len--) *p++ = 0;
}

void scry_secret_zero_json(json_t *obj, const char *key) {
    json_t *value = json_object_get(obj, key);
    if (json_is_string(value)) {
        char *text = (char *)json_string_value(value);
        scry_secret_zero(text, json_string_length(value));
    }
    json_object_del(obj, key);
}

bool scry_secret_valid(const char *secret) {
    if (!secret || !secret[0] || strlen(secret) >= SCRY_HOST_TOKEN_CAP) return false;
    for (const char *p = secret; *p; p++) {
        unsigned char ch = (unsigned char)*p;
        bool ok = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '-' ||
                  ch == '_' || ch == '.' || ch == ':' || ch == '+' || ch == '/' || ch == '=';
        if (!ok) return false;
    }
    return true;
}

char *scry_json_splice_secret(const char *compact, const char *key, const char *secret) {
    if (!compact || !key || !scry_secret_valid(secret)) return NULL;
    size_t n = strlen(compact);
    if (n < 3 || compact[n - 1] != '}' || compact[n - 2] != '}') return NULL;
    bool empty = compact[n - 3] == '{';
    size_t cap = n + strlen(key) + strlen(secret) + 16;
    char *out = malloc(cap);
    if (!out) return NULL;
    memcpy(out, compact, n - 2);
    int w = snprintf(out + n - 2, cap - (n - 2), "%s\"%s\":\"%s\"}}", empty ? "" : ",", key, secret);
    if (w < 0 || (size_t)w >= cap - (n - 2)) {
        scry_secret_zero(out, cap);
        free(out);
        return NULL;
    }
    return out;
}

bool scry_bundle_prefix(const ScryPeerIdentity *self, const char *suffix, char *out, size_t cap) {
    const char *id = self ? self->signing_id : "";
    size_t n = strlen(id), s = suffix ? strlen(suffix) : 0;
    if (s && n > s + 1 && id[n - s - 1] == '.' && strcmp(id + n - s, suffix) == 0) {
        if (n - s - 1 >= cap) return false;
        memcpy(out, id, n - s - 1);
        out[n - s - 1] = '\0';
        return true;
    }
    return snprintf(out, cap, "%s", SCRY_DEFAULT_BUNDLE_ID) < (int)cap;
}

bool scry_peer_same_session(const ScryPeerIdentity *a, const ScryPeerIdentity *b, char *reason, size_t cap) {
    if (a->euid != b->euid) {
        put(reason, cap, "peer pid %d runs as uid %u, expected uid %u", (int)a->pid, (unsigned)a->euid, (unsigned)b->euid);
        return false;
    }
    if (a->asid != b->asid) {
        put(reason, cap, "peer pid %d is in audit session %d, expected audit session %d", (int)a->pid, (int)a->asid,
            (int)b->asid);
        return false;
    }
    return true;
}

static void cf_string(CFTypeRef value, char *out, size_t cap) {
    out[0] = '\0';
    if (!value || CFGetTypeID(value) != CFStringGetTypeID()) return;
    if (!CFStringGetCString((CFStringRef)value, out, (CFIndex)cap, kCFStringEncodingUTF8)) out[0] = '\0';
}

static void read_info_plist(const char *bundle, ScryAppInstall *out) {
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(kCFAllocatorDefault, (const UInt8 *)bundle,
                                                           (CFIndex)strlen(bundle), true);
    if (!url) return;
    CFBundleRef ref = CFBundleCreate(kCFAllocatorDefault, url);
    CFRelease(url);
    if (!ref) return;
    char id[SCRY_MAX_ID];
    cf_string(CFBundleGetIdentifier(ref), id, sizeof(id));
    if (id[0]) snprintf(out->bundle_id, sizeof(out->bundle_id), "%s", id);
    cf_string(CFBundleGetValueForInfoDictionaryKey(ref, CFSTR("CFBundleShortVersionString")), out->version,
              sizeof(out->version));
    CFRelease(ref);
}

static bool select_bundle(const char *path, const char *source, ScryAppInstall *out) {
    out->selected = true;
    snprintf(out->source, sizeof(out->source), "%s", source);
    snprintf(out->app_path, sizeof(out->app_path), "%s", path);
    char canon[PATH_MAX];
    struct stat st;
    if (!realpath(path, canon) || stat(canon, &st) != 0 || !S_ISDIR(st.st_mode)) {
        put(out->reason, sizeof(out->reason), "%s is not an app bundle directory", path);
        return false;
    }
    snprintf(out->app_path, sizeof(out->app_path), "%s", canon);
    char exec[SCRY_MAX_PATH], real[PATH_MAX];
    if (snprintf(exec, sizeof(exec), "%s/Contents/MacOS/%s", canon, SCRY_APP_EXECUTABLE_NAME) >= (int)sizeof(exec)) {
        put(out->reason, sizeof(out->reason), "%s is too long", canon);
        return false;
    }
    if (!realpath(exec, real) || stat(real, &st) != 0 || !S_ISREG(st.st_mode)) {
        snprintf(out->exec_path, sizeof(out->exec_path), "%s", exec);
        put(out->reason, sizeof(out->reason), "%s has no executable %s", canon, exec);
        return false;
    }
    snprintf(out->exec_path, sizeof(out->exec_path), "%s", real);
    read_info_plist(canon, out);
    out->installed = true;
    out->reason[0] = '\0';
    return true;
}

static bool enclosing_bundle(char *out, size_t cap) {
    char raw[PATH_MAX], real[PATH_MAX];
    uint32_t size = sizeof(raw);
    if (_NSGetExecutablePath(raw, &size) != 0 || !realpath(raw, real)) return false;
    char *marker = strstr(real, ".app/Contents/MacOS/");
    if (!marker) return false;
    size_t n = (size_t)(marker - real) + 4;
    if (n >= cap) return false;
    memcpy(out, real, n);
    out[n] = '\0';
    return true;
}

int scry_app_discover(const char *override_path, ScryAppInstall *out) {
    if (!out) return -EINVAL;
    memset(out, 0, sizeof(*out));
    snprintf(out->bundle_id, sizeof(out->bundle_id), "%s", SCRY_DEFAULT_BUNDLE_ID);
    snprintf(out->source, sizeof(out->source), "none");
    if (override_path && override_path[0]) return select_bundle(override_path, "flag", out) ? 0 : -ENOENT;
    const char *env = getenv(SCRY_ENV_APP_BUNDLE);
    const char *disable = getenv(SCRY_ENV_DISABLE_DEFAULT_APP_DISCOVERY);
    bool disabled = disable && strcmp(disable, "1") == 0;
    if (env && env[0]) return select_bundle(env, "env", out) ? 0 : -ENOENT;
    if (!(env && disabled)) {
        char enclosing[SCRY_MAX_PATH];
        if (enclosing_bundle(enclosing, sizeof(enclosing))) {
            if (select_bundle(enclosing, "enclosing", out)) return 0;
            memset(out, 0, sizeof(*out));
            snprintf(out->bundle_id, sizeof(out->bundle_id), "%s", SCRY_DEFAULT_BUNDLE_ID);
        }
    }
    if (disabled) {
        snprintf(out->source, sizeof(out->source), "none");
        put(out->reason, sizeof(out->reason), "default Scry.app discovery is disabled by %s=1 and %s is empty",
            SCRY_ENV_DISABLE_DEFAULT_APP_DISCOVERY, SCRY_ENV_APP_BUNDLE);
        return -ENOENT;
    }
    if (select_bundle("/Applications/Scry.app", "applications", out)) return 0;
    const char *home = getenv("HOME");
    if (!home || home[0] != '/') {
        struct passwd *pw = getpwuid(geteuid());
        home = pw ? pw->pw_dir : NULL;
    }
    char user_app[SCRY_MAX_PATH];
    if (home && snprintf(user_app, sizeof(user_app), "%s/Applications/Scry.app", home) < (int)sizeof(user_app)) {
        memset(out, 0, sizeof(*out));
        snprintf(out->bundle_id, sizeof(out->bundle_id), "%s", SCRY_DEFAULT_BUNDLE_ID);
        if (select_bundle(user_app, "home", out)) return 0;
    }
    memset(out, 0, sizeof(*out));
    snprintf(out->bundle_id, sizeof(out->bundle_id), "%s", SCRY_DEFAULT_BUNDLE_ID);
    snprintf(out->source, sizeof(out->source), "none");
    put(out->reason, sizeof(out->reason), "Scry.app is not installed in /Applications or ~/Applications");
    return -ENOENT;
}

void scry_host_conn_init(ScryHostConn *c) {
    memset(c, 0, sizeof(*c));
    c->fd = -1;
}

void scry_host_close(ScryHostConn *c) {
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
}

int scry_host_take_fd(ScryHostConn *c) {
    int fd = c->fd;
    c->fd = -1;
    return fd;
}

static bool harden_fd(int fd) {
    int one = 1;
    int flags = fcntl(fd, F_GETFL);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0 && fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 &&
           setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) == 0;
}

static void evaluate_trust(ScryHostConn *c, const ScryAppInstall *app) {
    char reason[SCRY_HOST_MSG_CAP] = "";
    c->trusted = false;
    if (!c->self_inspected || !c->peer_inspected) {
        fail(c->trust_code, sizeof(c->trust_code), SCRY_GLASS_ERR_HOST_INSTALLATION_MISMATCH, c->trust_reason,
             sizeof(c->trust_reason), "cannot inspect the process serving glass-host.sock (LOCAL_PEERTOKEN unavailable)");
        return;
    }
    c->same_user = scry_peer_same_session(&c->peer, &c->self, reason, sizeof(reason));
    if (!c->same_user) {
        fail(c->trust_code, sizeof(c->trust_code), SCRY_GLASS_ERR_HOST_INSTALLATION_MISMATCH, c->trust_reason,
             sizeof(c->trust_reason), reason);
        return;
    }
    c->mock_host = scry_mock_glass_host_enabled();
    if (app && app->installed) {
        c->installation_checked = true;
        c->installation_match = strcmp(c->peer.path, app->exec_path) == 0;
    }
    if (c->mock_host) {
        c->signature_ok = true;
    } else {
        const char *expected = app && app->bundle_id[0] ? app->bundle_id : SCRY_DEFAULT_BUNDLE_ID;
        const char *team = c->self.is_adhoc ? NULL : c->self.team_id;
        c->signature_ok = scry_peer_matches_signed(&c->peer, expected, team, reason, sizeof(reason));
        if (!c->signature_ok) {
            put(c->trust_code, sizeof(c->trust_code), "%s", SCRY_GLASS_ERR_HOST_INSTALLATION_MISMATCH);
            put(c->trust_reason, sizeof(c->trust_reason), "glass-host.sock is answered by %s (pid %d), not a trusted %s: %s",
                c->peer.path, (int)c->peer.pid, expected, reason);
            return;
        }
    }
    if (c->installation_checked && !c->installation_match) {
        put(c->trust_code, sizeof(c->trust_code), "%s", SCRY_GLASS_ERR_HOST_INSTALLATION_MISMATCH);
        put(c->trust_reason, sizeof(c->trust_reason),
            "glass-host.sock is answered by %s (pid %d), but the selected installation is %s (%s); quit the other copy and run `scry host start`",
            c->peer.path, (int)c->peer.pid, app->exec_path, app->source);
        return;
    }
    c->trusted = true;
    c->trust_code[0] = '\0';
    c->trust_reason[0] = '\0';
}

bool scry_host_connect(ScryHostConn *c, const ScryAppInstall *app, int timeout_ms) {
    scry_host_close(c);
    c->reachable = c->peer_inspected = c->trusted = false;
    int rc = scry_glass_host_resolve_socket(c->socket_path, sizeof(c->socket_path));
    if (rc < 0) {
        c->connect_errno = -rc;
        return false;
    }
    int fd = scry_ipc_connect_unix(c->socket_path, timeout_ms);
    if (fd < 0) {
        c->connect_errno = errno ? errno : ECONNREFUSED;
        return false;
    }
    if (!harden_fd(fd)) {
        c->connect_errno = errno;
        close(fd);
        return false;
    }
    c->fd = fd;
    c->reachable = true;
    c->self_inspected = scry_peer_inspect_self(&c->self) == 0;
    c->peer_inspected = scry_peer_inspect_fd(fd, &c->peer) == 0;
    evaluate_trust(c, app);
    return true;
}

bool scry_host_require_trusted(const ScryHostConn *c, const ScryAppInstall *app, char *code, size_t cc, char *msg, size_t mc) {
    if (!c->reachable) {
        if (app && app->installed) {
            put(code, cc, "%s", SCRY_GLASS_ERR_HOST_NOT_RUNNING);
            put(msg, mc, "Scry.app is installed at %s but nothing serves %s (%s); run `scry host start`", app->app_path,
                c->socket_path, strerror(c->connect_errno ? c->connect_errno : ECONNREFUSED));
        } else {
            put(code, cc, "%s", SCRY_GLASS_ERR_HOST_APP_MISSING);
            put(msg, mc, "Scry.app is not installed (%s) and nothing serves %s; install Scry.app or set %s",
                app && app->reason[0] ? app->reason : "no installation selected", c->socket_path, SCRY_ENV_APP_BUNDLE);
        }
        return false;
    }
    if (!c->mock_host && !(app && app->installed)) {
        put(code, cc, "%s", SCRY_GLASS_ERR_HOST_APP_MISSING);
        put(msg, mc, "Scry.app installation is missing (%s); refusing to use %s serving %s without a selected installation",
            app && app->reason[0] ? app->reason : "no installation selected", c->peer.path, c->socket_path);
        return false;
    }
    if (!c->trusted) {
        put(code, cc, "%s", c->trust_code[0] ? c->trust_code : SCRY_GLASS_ERR_HOST_INSTALLATION_MISMATCH);
        put(msg, mc, "%s", c->trust_reason[0] ? c->trust_reason : "glass-host.sock peer is not trusted");
        return false;
    }
    return true;
}

json_t *scry_host_base_params(const char *role) {
    json_t *p = json_object();
    json_object_set_new(p, "protocol_version", json_integer(SCRY_GLASS_HOST_PROTOCOL_VERSION));
    json_object_set_new(p, "client_version", json_string(SCRY_APP_VERSION));
    if (role) json_object_set_new(p, "client_role", json_string(role));
    return p;
}

json_t *scry_host_call(
    ScryHostConn *c,
    const char *op,
    json_t *params,
    const char *secret_key,
    const char *secret,
    int timeout_ms,
    char *code,
    size_t cc,
    char *msg,
    size_t mc) {
    if (c->fd < 0) {
        fail(code, cc, SCRY_GLASS_ERR_HOST_DISCONNECTED, msg, mc, "no connection to Scry.app");
        return NULL;
    }
    json_int_t id = (json_int_t)++c->next_id;
    json_t *req = json_pack("{s:i,s:I,s:s,s:o}", "v", 1, "id", id, "op", op, "params",
                            params ? json_incref(params) : json_object());
    char *text = req ? json_dumps(req, JSON_COMPACT) : NULL;
    json_decref(req);
    if (!text) {
        fail(code, cc, "ENCODE_ERROR", msg, mc, "cannot encode host request");
        return NULL;
    }
    char *wire = text;
    if (secret && secret[0]) {
        wire = scry_json_splice_secret(text, secret_key, secret);
        free(text);
        if (!wire) {
            fail(code, cc, "INVALID_ARGUMENT", msg, mc, "authorization token has invalid characters or length");
            return NULL;
        }
    }
    size_t wire_len = strlen(wire);
    int wrc = scry_ipc_write_line(c->fd, wire, wire_len);
    int werr = errno;
    scry_secret_zero(wire, wire_len);
    free(wire);
    if (wrc != 0) {
        put(code, cc, "%s", SCRY_GLASS_ERR_HOST_DISCONNECTED);
        put(msg, mc, "cannot send %s to Scry.app: %s", op, strerror(werr));
        return NULL;
    }
    char *line = NULL;
    ssize_t n = scry_ipc_read_line(c->fd, &line, SCRY_MAX_LINE_BYTES, timeout_ms);
    int rerr = errno;
    if (n <= 0 || !line) {
        free(line);
        put(code, cc, "%s", SCRY_GLASS_ERR_HOST_DISCONNECTED);
        put(msg, mc, "Scry.app closed or did not answer %s: %s", op, n == 0 ? "connection closed" : strerror(rerr));
        return NULL;
    }
    json_t *reply = json_loads(line, JSON_REJECT_DUPLICATES, NULL);
    scry_secret_zero(line, (size_t)n);
    free(line);
    if (!json_is_object(reply)) {
        json_decref(reply);
        put(code, cc, "%s", "HOST_PROTOCOL");
        put(msg, mc, "Scry.app sent invalid JSON for %s", op);
        return NULL;
    }
    const char *type = json_string_value(json_object_get(reply, "type"));
    if (type && strcmp(type, "host_terminated") == 0) {
        const char *rc = json_string_value(json_object_get(reply, "reason_code"));
        const char *rm = json_string_value(json_object_get(reply, "message"));
        put(code, cc, "%s", rc && rc[0] ? rc : SCRY_GLASS_ERR_HOST_DISCONNECTED);
        put(msg, mc, "%s", rm ? rm : "Scry.app terminated the connection");
        json_decref(reply);
        return NULL;
    }
    if (json_integer_value(json_object_get(reply, "v")) != 1 || json_integer_value(json_object_get(reply, "id")) != id ||
        !json_is_boolean(json_object_get(reply, "ok"))) {
        json_decref(reply);
        put(code, cc, "%s", "HOST_PROTOCOL");
        put(msg, mc, "Scry.app sent an uncorrelated or malformed reply to %s", op);
        return NULL;
    }
    if (!json_is_true(json_object_get(reply, "ok"))) {
        json_t *err = json_object_get(reply, "error");
        const char *ec = json_string_value(json_object_get(err, "code"));
        const char *em = json_string_value(json_object_get(err, "message"));
        put(code, cc, "%s", ec && ec[0] ? ec : "HOST_ERROR");
        put(msg, mc, "%s", em ? em : "Scry.app rejected the request");
        json_decref(reply);
        return NULL;
    }
    json_t *data = json_object_get(reply, "data");
    json_t *out = json_is_object(data) ? json_incref(data) : json_object();
    json_decref(reply);
    return out;
}

bool scry_host_version_compatible(json_t *status, char *code, size_t cc, char *msg, size_t mc) {
    json_int_t proto = json_integer_value(json_object_get(status, "protocol_version"));
    const char *version = json_string_value(json_object_get(status, "app_version"));
    if (json_is_integer(json_object_get(status, "protocol_version")) && proto == SCRY_GLASS_HOST_PROTOCOL_VERSION &&
        version && strcmp(version, SCRY_APP_VERSION) == 0)
        return true;
    put(code, cc, "%s", SCRY_GLASS_ERR_HOST_VERSION_MISMATCH);
    put(msg, mc, "Scry.app reports protocol %lld app %s; this client requires protocol %d app %s (install matching Scry.app and scry)",
        (long long)proto, version ? version : "(missing)", SCRY_GLASS_HOST_PROTOCOL_VERSION, SCRY_APP_VERSION);
    return false;
}

bool scry_host_verify_status(ScryHostConn *c, const ScryAppInstall *app, const char *role, json_t **status_out,
                             char *code, size_t cc, char *msg, size_t mc) {
    if (status_out) *status_out = NULL;
    if (!scry_host_require_trusted(c, app, code, cc, msg, mc)) return false;
    json_t *params = scry_host_base_params(role);
    json_t *status = scry_host_call(c, "host.status", params, NULL, NULL, SCRY_HOST_CONTROL_TIMEOUT_MS, code, cc, msg, mc);
    json_decref(params);
    if (!status) return false;
    json_t *pid = json_object_get(status, "pid");
    if (json_is_integer(pid) && json_integer_value(pid) != (json_int_t)c->peer.pid) {
        put(code, cc, "%s", SCRY_GLASS_ERR_HOST_INSTALLATION_MISMATCH);
        put(msg, mc, "host.status reports pid %lld but glass-host.sock peer is pid %d", (long long)json_integer_value(pid),
            (int)c->peer.pid);
        json_decref(status);
        return false;
    }
    bool ok = scry_host_version_compatible(status, code, cc, msg, mc);
    if (status_out) *status_out = status;
    else json_decref(status);
    return ok;
}
