#include "probe_internal.h"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static const char *const k_scry_system_sockets[] = {
    "/var/run/syslog",
    "/var/run/asl_input",
    "/var/run/com.apple.system.notification_center"
};

static const char *const k_scry_private_aliases[] = {
    "/private/tmp",
    "/private/var",
    "/private/etc"
};

static void scry_set_text(char *dst, size_t cap, const char *src)
{
    if (dst != NULL && cap > 0) {
        scry_utf8_copy(dst, cap, src != NULL ? src : "");
    }
}

static bool scry_path_normalize(const char *src, size_t src_len, char *dst, size_t cap)
{
    if (cap == 0) {
        return false;
    }
    size_t out = 0;
    bool prev_slash = false;
    for (size_t i = 0; i < src_len; i++) {
        char c = src[i];
        if (c == '\0') {
            return false;
        }
        if (c == '/' && prev_slash) {
            continue;
        }
        if (out + 1 >= cap) {
            return false;
        }
        dst[out++] = c;
        prev_slash = c == '/';
    }
    while (out > 1 && dst[out - 1] == '/') {
        out--;
    }
    dst[out] = '\0';
    return true;
}

static bool scry_path_key(const char *path, char *dst, size_t cap)
{
    char tmp[SCRY_MAX_PATH];
    if (path == NULL || !scry_path_normalize(path, strlen(path), tmp, sizeof(tmp))) {
        return false;
    }
    const char *src = tmp;
    for (size_t i = 0; i < sizeof(k_scry_private_aliases) / sizeof(k_scry_private_aliases[0]); i++) {
        const char *alias = k_scry_private_aliases[i];
        size_t alias_len = strlen(alias);
        if (strncmp(tmp, alias, alias_len) == 0 && (tmp[alias_len] == '\0' || tmp[alias_len] == '/')) {
            src = tmp + strlen("/private");
            break;
        }
    }
    size_t len = strlen(src);
    if (len + 1 > cap) {
        return false;
    }
    memcpy(dst, src, len + 1);
    return true;
}

static bool scry_path_equal(const char *a, const char *b)
{
    char ka[SCRY_MAX_PATH];
    char kb[SCRY_MAX_PATH];
    if (!scry_path_key(a, ka, sizeof(ka)) || !scry_path_key(b, kb, sizeof(kb))) {
        return false;
    }
    return strcmp(ka, kb) == 0;
}

static const char *scry_trim(const char *start, const char *end, size_t *len_out)
{
    while (start < end && (*start == ' ' || *start == '\t' || *start == '\n' || *start == '\r')) {
        start++;
    }
    while (end > start && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\n' || end[-1] == '\r')) {
        end--;
    }
    *len_out = (size_t)(end - start);
    return start;
}

static int scry_policy_parse_path(const char *raw, size_t raw_len, char *dst, size_t cap)
{
    if (raw_len == 0) {
        return -EINVAL;
    }
    if (!scry_path_normalize(raw, raw_len, dst, cap)) {
        return -ENAMETOOLONG;
    }
    if (strlen(dst) >= SCRY_PROBE_MAX_SUN_PATH) {
        return -ENAMETOOLONG;
    }
    return 0;
}

static int scry_policy_add_entry(ScrySandboxPolicy *policy, const char *orig, const char *proxy)
{
    for (size_t i = 0; i < policy->entry_count; i++) {
        if (scry_path_equal(policy->entries[i].original_path, orig)) {
            return scry_path_equal(policy->entries[i].proxy_path, proxy) ? 0 : -EINVAL;
        }
    }
    if (policy->entry_count == policy->entry_cap) {
        size_t next_cap = policy->entry_cap == 0 ? 4 : policy->entry_cap * 2;
        ScryWorldMapEntry *grown = realloc(policy->entries, next_cap * sizeof(*grown));
        if (grown == NULL) {
            return -ENOMEM;
        }
        policy->entries = grown;
        policy->entry_cap = next_cap;
    }
    ScryWorldMapEntry *entry = &policy->entries[policy->entry_count++];
    memset(entry, 0, sizeof(*entry));
    memcpy(entry->original_path, orig, strlen(orig) + 1);
    memcpy(entry->proxy_path, proxy, strlen(proxy) + 1);
    return 0;
}

static int scry_policy_add_unix(ScrySandboxPolicy *policy, const char *orig, size_t orig_len,
                                const char *proxy, size_t proxy_len)
{
    char from[SCRY_MAX_PATH], to[SCRY_MAX_PATH];
    int rc = scry_policy_parse_path(orig, orig_len, from, sizeof(from));
    if (!rc) rc = scry_policy_parse_path(proxy, proxy_len, to, sizeof(to));
    return rc ? rc : scry_policy_add_entry(policy, from, to);
}

static uint16_t scry_loopback_port(const char *address, bool url)
{
    if (!address) return 0;
    const char *v4 = "127.0.0.1:", *v6 = "[::1]:";
    if (!strncmp(address, v4, strlen(v4))) address += strlen(v4);
    else if (!strncmp(address, v6, strlen(v6))) address += strlen(v6);
    else return 0;
    unsigned port = 0;
    while (*address >= '0' && *address <= '9') {
        port = port * 10 + (unsigned)(*address++ - '0');
        if (port > UINT16_MAX) return 0;
    }
    return !*address || (url && strchr("/?#", *address)) ? (uint16_t)port : 0;
}

static int scry_policy_parse_json(ScrySandboxPolicy *policy, const char *map, size_t len)
{
    json_t *root = json_loadb(map, len, JSON_REJECT_DUPLICATES, NULL);
    if (!json_is_object(root)) {
        json_decref(root);
        return -EINVAL;
    }
    int rc = 0;
    const char *key;
    json_t *value;
    json_object_foreach(root, key, value) {
        const char *proxy = json_string_value(value);
        if (!*key || !proxy || !*proxy) {
            rc = -EINVAL;
        } else if (*key == '/') {
            rc = *proxy == '/' ? scry_policy_add_unix(policy, key, strlen(key), proxy, strlen(proxy)) : -EINVAL;
        } else if (!strncmp(proxy, "http://", 7)) {
            uint16_t port = scry_loopback_port(proxy + 7, true);
            if (!port) {
                rc = -EINVAL;
                break;
            }
            if (!policy->ports) policy->ports = calloc(json_object_size(root), sizeof(*policy->ports));
            if (!policy->ports) {
                rc = -ENOMEM;
                break;
            }
            policy->ports[policy->port_count++] = port;
        } else {
            rc = -EINVAL;
        }
        if (rc) break;
    }
    json_decref(root);
    return rc;
}

static int scry_policy_parse_world_map(ScrySandboxPolicy *policy, const char *map)
{
    size_t len;
    const char *cursor = scry_trim(map, map + strlen(map), &len);
    if (*cursor == '{') return scry_policy_parse_json(policy, cursor, len);
    while (*cursor != '\0') {
        const char *seg_end = cursor;
        while (*seg_end != '\0' && *seg_end != ',' && *seg_end != ';') {
            seg_end++;
        }
        size_t seg_len = 0;
        const char *seg = scry_trim(cursor, seg_end, &seg_len);
        if (seg_len > 0) {
            const char *eq = memchr(seg, '=', seg_len);
            if (eq == NULL || memchr(eq + 1, '=', (size_t)(seg + seg_len - eq - 1)) != NULL) {
                return -EINVAL;
            }
            size_t orig_len = 0;
            size_t proxy_len = 0;
            const char *orig = scry_trim(seg, eq, &orig_len);
            const char *proxy = scry_trim(eq + 1, seg + seg_len, &proxy_len);
            int rc = scry_policy_add_unix(policy, orig, orig_len, proxy, proxy_len);
            if (rc != 0) {
                return rc;
            }
        }
        cursor = *seg_end == '\0' ? seg_end : seg_end + 1;
    }
    return 0;
}

int scry_sandbox_policy_init(
    ScrySandboxPolicy *policy,
    ScrySandboxMode mode,
    uint32_t flags,
    const char *control_socket,
    const char *evidence_dir,
    const char *world_map_str
)
{
    if (policy == NULL) {
        return -EINVAL;
    }
    memset(policy, 0, sizeof(*policy));
    if (mode != SCRY_SANDBOX_DENY && mode != SCRY_SANDBOX_RECORD && mode != SCRY_SANDBOX_OFF) {
        return -EINVAL;
    }
    policy->mode = mode;
    policy->flags = flags;
    if (control_socket != NULL && control_socket[0] != '\0') {
        if (strlen(control_socket) >= SCRY_PROBE_MAX_SUN_PATH) {
            return -ENAMETOOLONG;
        }
        if (!scry_path_normalize(control_socket, strlen(control_socket), policy->control_socket, sizeof(policy->control_socket))) {
            return -EINVAL;
        }
    }
    if (evidence_dir != NULL && evidence_dir[0] != '\0') {
        if (strlen(evidence_dir) >= sizeof(policy->evidence_dir)) {
            return -ENAMETOOLONG;
        }
        if (!scry_path_normalize(evidence_dir, strlen(evidence_dir), policy->evidence_dir, sizeof(policy->evidence_dir))) {
            return -EINVAL;
        }
    }
    if (world_map_str != NULL) {
        int rc = scry_policy_parse_world_map(policy, world_map_str);
        if (rc != 0) {
            scry_sandbox_policy_destroy(policy);
            return rc;
        }
    }
    return 0;
}

void scry_sandbox_policy_destroy(ScrySandboxPolicy *policy)
{
    if (policy == NULL) {
        return;
    }
    free(policy->entries);
    free(policy->ports);
    memset(policy, 0, sizeof(*policy));
}

static ScryPolicyDecision scry_decision(ScryPolicyAction action, const char *redirect, const char *fmt, const char *a, const char *b)
{
    ScryPolicyDecision d;
    memset(&d, 0, sizeof(d));
    d.action = action;
    scry_set_text(d.redirect_path, sizeof(d.redirect_path), redirect);
    char reason[SCRY_MAX_TEXT];
    snprintf(reason, sizeof(reason), fmt, a != NULL ? a : "", b != NULL ? b : "");
    scry_set_text(d.reason, sizeof(d.reason), reason);
    return d;
}

static ScryPolicyAction scry_mode_action(ScrySandboxMode mode)
{
    switch (mode) {
    case SCRY_SANDBOX_OFF:
        return SCRY_POLICY_ALLOW;
    case SCRY_SANDBOX_RECORD:
        return SCRY_POLICY_RECORD;
    case SCRY_SANDBOX_DENY:
    default:
        return SCRY_POLICY_DENY;
    }
}

static bool scry_is_system_socket(const char *path)
{
    for (size_t i = 0; i < sizeof(k_scry_system_sockets) / sizeof(k_scry_system_sockets[0]); i++) {
        if (scry_path_equal(path, k_scry_system_sockets[i])) {
            return true;
        }
    }
    return false;
}

ScryPolicyDecision scry_sandbox_eval_unix_connect(const ScrySandboxPolicy *policy, const char *path)
{
    if (policy == NULL) {
        return scry_decision(SCRY_POLICY_DENY, NULL, "unix connect %s denied: sandbox policy unavailable%s", path, "");
    }
    if (policy->mode == SCRY_SANDBOX_OFF) {
        return scry_decision(SCRY_POLICY_ALLOW, NULL, "sandbox off: unix connect %s%s", path, "");
    }
    if (path == NULL || path[0] == '\0') {
        return scry_decision(scry_mode_action(policy->mode), NULL, "unix connect with empty socket path%s%s", "", "");
    }
    if (policy->control_socket[0] != '\0' && scry_path_equal(path, policy->control_socket)) {
        return scry_decision(SCRY_POLICY_ALLOW, NULL, "probe control socket %s%s", path, "");
    }
    for (size_t i = 0; i < policy->entry_count; i++) {
        const ScryWorldMapEntry *entry = &policy->entries[i];
        if (scry_path_equal(path, entry->original_path)) {
            return scry_decision(SCRY_POLICY_REDIRECT, entry->proxy_path, "world map redirects %s to %s", path, entry->proxy_path);
        }
    }
    for (size_t i = 0; i < policy->entry_count; i++) {
        if (scry_path_equal(path, policy->entries[i].proxy_path)) {
            return scry_decision(SCRY_POLICY_ALLOW, NULL, "world proxy socket %s%s", path, "");
        }
    }
    if (scry_is_system_socket(path)) {
        return scry_decision(SCRY_POLICY_ALLOW, NULL, "system runtime socket %s%s", path, "");
    }
    if (policy->mode == SCRY_SANDBOX_RECORD) {
        return scry_decision(SCRY_POLICY_RECORD, NULL, "unmapped unix socket %s (not in SCRY_WORLD_MAP)%s", path, "");
    }
    return scry_decision(SCRY_POLICY_DENY, NULL, "unmapped unix socket %s denied (not in SCRY_WORLD_MAP)%s", path, "");
}

ScryPolicyDecision scry_sandbox_eval_inet_connect(const ScrySandboxPolicy *policy, const char *addr_desc)
{
    ScrySandboxMode mode = policy != NULL ? policy->mode : SCRY_SANDBOX_DENY;
    if (policy && policy->port_count) {
        uint16_t port = scry_loopback_port(addr_desc, false);
        for (size_t i = 0; i < policy->port_count; ++i) {
            if (policy->ports[i] == port)
                return scry_decision(SCRY_POLICY_ALLOW, NULL, "world proxy %s%s", addr_desc, "");
        }
    }
    ScryPolicyAction action = scry_mode_action(mode);
    const char *verb = action == SCRY_POLICY_ALLOW ? "allowed (sandbox off)" : action == SCRY_POLICY_RECORD ? "recorded" : "denied";
    return scry_decision(action, NULL, "network connect %s %s", addr_desc != NULL ? addr_desc : "?", verb);
}

ScryPolicyDecision scry_sandbox_eval_effect(
    const ScrySandboxPolicy *policy,
    const char *category,
    const char *target
)
{
    ScrySandboxMode mode = policy != NULL ? policy->mode : SCRY_SANDBOX_DENY;
    ScryPolicyAction action = scry_mode_action(mode);
    const char *verb = action == SCRY_POLICY_ALLOW ? "allowed (sandbox off)" : action == SCRY_POLICY_RECORD ? "recorded" : "denied";
    char subject[SCRY_MAX_TEXT];
    snprintf(subject, sizeof(subject), "%s %s", category != NULL && category[0] != '\0' ? category : "effect", target != NULL ? target : "");
    return scry_decision(action, NULL, "external effect %s %s", subject, verb);
}

static bool scry_has_dotdot_component(const char *path)
{
    const char *p = path;
    while (*p != '\0') {
        while (*p == '/') {
            p++;
        }
        const char *start = p;
        while (*p != '\0' && *p != '/') {
            p++;
        }
        if (p - start == 2 && start[0] == '.' && start[1] == '.') {
            return true;
        }
    }
    return false;
}

static bool scry_out_fail(char *err_out, size_t err_cap, const char *msg)
{
    scry_set_text(err_out, err_cap, msg);
    return false;
}

bool scry_sandbox_validate_out_path(
    const ScrySandboxPolicy *policy,
    const char *path,
    char *resolved_out,
    size_t resolved_cap,
    char *err_out,
    size_t err_cap
)
{
    if (resolved_out != NULL && resolved_cap > 0) {
        resolved_out[0] = '\0';
    }
    scry_set_text(err_out, err_cap, "");
    if (path == NULL || path[0] == '\0') {
        return scry_out_fail(err_out, err_cap, "out_path is empty");
    }
    size_t path_len = strnlen(path, SCRY_MAX_PATH);
    if (path_len >= SCRY_MAX_PATH) {
        return scry_out_fail(err_out, err_cap, "out_path is too long");
    }
    if (path[0] != '/') {
        return scry_out_fail(err_out, err_cap, "out_path must be absolute");
    }
    if (scry_has_dotdot_component(path)) {
        return scry_out_fail(err_out, err_cap, "out_path must not contain '..' components");
    }
    if (policy == NULL || policy->evidence_dir[0] == '\0') {
        return scry_out_fail(err_out, err_cap, "out_path requires SCRY_PROBE_EVIDENCE_DIR; omit out_path for inline png_base64");
    }
    char normalized[SCRY_MAX_PATH];
    if (!scry_path_normalize(path, path_len, normalized, sizeof(normalized))) {
        return scry_out_fail(err_out, err_cap, "out_path is invalid");
    }
    char *slash = strrchr(normalized, '/');
    const char *base = slash + 1;
    if (base[0] == '\0' || strcmp(base, ".") == 0) {
        return scry_out_fail(err_out, err_cap, "out_path must name a file");
    }
    char parent[SCRY_MAX_PATH];
    if (slash == normalized) {
        memcpy(parent, "/", 2);
    } else {
        size_t parent_len = (size_t)(slash - normalized);
        memcpy(parent, normalized, parent_len);
        parent[parent_len] = '\0';
    }
    char canon_root[PATH_MAX];
    char canon_parent[PATH_MAX];
    char msg[SCRY_MAX_TEXT];
    if (realpath(policy->evidence_dir, canon_root) == NULL) {
        snprintf(msg, sizeof(msg), "evidence dir %s unavailable: %s", policy->evidence_dir, strerror(errno));
        return scry_out_fail(err_out, err_cap, msg);
    }
    if (realpath(parent, canon_parent) == NULL) {
        snprintf(msg, sizeof(msg), "out_path parent %s unavailable: %s", parent, strerror(errno));
        return scry_out_fail(err_out, err_cap, msg);
    }
    size_t root_len = strlen(canon_root);
    bool inside = false;
    if (strcmp(canon_root, "/") == 0) {
        inside = true;
    } else if (strncmp(canon_parent, canon_root, root_len) == 0
               && (canon_parent[root_len] == '\0' || canon_parent[root_len] == '/')) {
        inside = true;
    }
    if (!inside) {
        snprintf(msg, sizeof(msg), "out_path %s escapes evidence dir %s", path, canon_root);
        return scry_out_fail(err_out, err_cap, msg);
    }
    char resolved[PATH_MAX];
    int n = snprintf(resolved, sizeof(resolved), "%s%s%s", canon_parent, strcmp(canon_parent, "/") == 0 ? "" : "/", base);
    if (n < 0 || (size_t)n >= sizeof(resolved) || (size_t)n >= SCRY_MAX_PATH) {
        return scry_out_fail(err_out, err_cap, "resolved out_path is too long");
    }
    struct stat st;
    if (lstat(resolved, &st) == 0) {
        if (S_ISLNK(st.st_mode)) {
            return scry_out_fail(err_out, err_cap, "out_path must not be a symlink");
        }
        if (!S_ISREG(st.st_mode)) {
            return scry_out_fail(err_out, err_cap, "out_path exists and is not a regular file");
        }
    }
    if (resolved_out == NULL || resolved_cap <= (size_t)n) {
        return scry_out_fail(err_out, err_cap, "resolved out_path buffer too small");
    }
    memcpy(resolved_out, resolved, (size_t)n + 1);
    return true;
}

static pthread_rwlock_t g_sandbox_rw = PTHREAD_RWLOCK_INITIALIZER;
static ScrySandboxPolicy g_sandbox_policy;
static bool g_sandbox_configured = false;

int scry_sandbox_global_configure(
    ScrySandboxMode mode,
    uint32_t flags,
    const char *control_socket,
    const char *evidence_dir,
    const char *world_map_str
)
{
    ScrySandboxPolicy fresh;
    int rc = scry_sandbox_policy_init(&fresh, mode, flags, control_socket, evidence_dir, world_map_str);
    if (rc != 0) {
        return rc;
    }
    pthread_rwlock_wrlock(&g_sandbox_rw);
    ScrySandboxPolicy old = g_sandbox_policy;
    g_sandbox_policy = fresh;
    g_sandbox_configured = true;
    pthread_rwlock_unlock(&g_sandbox_rw);
    scry_sandbox_policy_destroy(&old);
    return 0;
}

void scry_sandbox_global_reset(void)
{
    pthread_rwlock_wrlock(&g_sandbox_rw);
    ScrySandboxPolicy old = g_sandbox_policy;
    memset(&g_sandbox_policy, 0, sizeof(g_sandbox_policy));
    g_sandbox_policy.mode = SCRY_SANDBOX_DENY;
    g_sandbox_configured = false;
    pthread_rwlock_unlock(&g_sandbox_rw);
    scry_sandbox_policy_destroy(&old);
}

ScrySandboxMode scry_sandbox_global_mode(void)
{
    pthread_rwlock_rdlock(&g_sandbox_rw);
    ScrySandboxMode mode = g_sandbox_policy.mode;
    pthread_rwlock_unlock(&g_sandbox_rw);
    return mode;
}

uint32_t scry_sandbox_global_flags(void)
{
    pthread_rwlock_rdlock(&g_sandbox_rw);
    uint32_t flags = g_sandbox_policy.flags;
    pthread_rwlock_unlock(&g_sandbox_rw);
    return flags;
}

static ScryPolicyDecision scry_unconfigured_note(ScryPolicyDecision d)
{
    if (!g_sandbox_configured && d.action == SCRY_POLICY_DENY) {
        char reason[SCRY_MAX_TEXT];
        snprintf(reason, sizeof(reason), "%s (sandbox not configured)", d.reason);
        scry_set_text(d.reason, sizeof(d.reason), reason);
    }
    return d;
}

ScryPolicyDecision scry_sandbox_global_eval_unix_connect(const char *path)
{
    pthread_rwlock_rdlock(&g_sandbox_rw);
    ScryPolicyDecision d = scry_unconfigured_note(scry_sandbox_eval_unix_connect(&g_sandbox_policy, path));
    pthread_rwlock_unlock(&g_sandbox_rw);
    return d;
}

ScryPolicyDecision scry_sandbox_global_eval_inet_connect(const char *addr_desc)
{
    pthread_rwlock_rdlock(&g_sandbox_rw);
    ScryPolicyDecision d = scry_unconfigured_note(scry_sandbox_eval_inet_connect(&g_sandbox_policy, addr_desc));
    pthread_rwlock_unlock(&g_sandbox_rw);
    return d;
}

ScryPolicyDecision scry_sandbox_global_eval_effect(const char *category, const char *target)
{
    pthread_rwlock_rdlock(&g_sandbox_rw);
    ScryPolicyDecision d = scry_unconfigured_note(scry_sandbox_eval_effect(&g_sandbox_policy, category, target));
    pthread_rwlock_unlock(&g_sandbox_rw);
    return d;
}

bool scry_sandbox_global_validate_out_path(
    const char *path,
    char *resolved_out,
    size_t resolved_cap,
    char *err_out,
    size_t err_cap
)
{
    pthread_rwlock_rdlock(&g_sandbox_rw);
    bool ok = scry_sandbox_validate_out_path(&g_sandbox_policy, path, resolved_out, resolved_cap, err_out, err_cap);
    pthread_rwlock_unlock(&g_sandbox_rw);
    return ok;
}
