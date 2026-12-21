#define _DARWIN_C_SOURCE

#include "world_internal.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

void world_set_err(char *err_buf, size_t err_size, const char *fmt, ...) {
    if (!err_buf || err_size == 0) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err_buf, err_size, fmt, ap);
    va_end(ap);
}

static void clear_err(char *err_buf, size_t err_size) {
    if (err_buf && err_size > 0) {
        err_buf[0] = '\0';
    }
}

typedef struct {
    char *copy;
    char *seg[WORLD_MAX_PATH_SEGMENTS];
    size_t count;
} WorldPath;

static int path_split(const char *path, WorldPath *out) {
    out->copy = NULL;
    out->count = 0;
    if (!path) {
        return 0;
    }
    out->copy = strdup(path);
    if (!out->copy) {
        return -1;
    }
    bool slash_only = (out->copy[0] == '/');
    char *p = out->copy;
    while (*p) {
        while (*p == '/' || (!slash_only && *p == '.')) {
            *p++ = '\0';
        }
        if (*p == '\0') {
            break;
        }
        if (out->count >= WORLD_MAX_PATH_SEGMENTS) {
            free(out->copy);
            out->copy = NULL;
            errno = E2BIG;
            return -1;
        }
        out->seg[out->count++] = p;
        while (*p && *p != '/' && (slash_only || *p != '.')) {
            p++;
        }
    }
    return 0;
}

static void path_free(WorldPath *p) {
    free(p->copy);
    p->copy = NULL;
    p->count = 0;
}

static bool parse_index(const char *s, size_t *out) {
    if (!s || !*s) {
        return false;
    }
    size_t v = 0;
    for (const char *q = s; *q; q++) {
        if (!isdigit((unsigned char)*q)) {
            return false;
        }
        if (v > (SIZE_MAX - 9) / 10) {
            return false;
        }
        v = v * 10 + (size_t)(*q - '0');
    }
    *out = v;
    return true;
}

static json_t *child_get(json_t *node, const char *key) {
    if (json_is_object(node)) {
        return json_object_get(node, key);
    }
    size_t idx = 0;
    if (json_is_array(node) && parse_index(key, &idx)) {
        return json_array_get(node, idx);
    }
    return NULL;
}

json_t *world_json_get_path(json_t *root, const char *path) {
    WorldPath p;
    if (path_split(path, &p) != 0) {
        return NULL;
    }
    json_t *node = root;
    for (size_t i = 0; i < p.count && node; i++) {
        node = child_get(node, p.seg[i]);
    }
    path_free(&p);
    return node;
}

static int child_set(json_t *node, const char *key, json_t *value_stolen) {
    if (json_is_object(node)) {
        return json_object_set_new(node, key, value_stolen);
    }
    size_t idx = 0;
    if (json_is_array(node) && parse_index(key, &idx)) {
        size_t size = json_array_size(node);
        if (idx < size) {
            return json_array_set_new(node, idx, value_stolen);
        }
        if (idx == size) {
            return json_array_append_new(node, value_stolen);
        }
    }
    json_decref(value_stolen);
    errno = EINVAL;
    return -1;
}

int world_json_set_path(json_t *root, const char *path, json_t *value_stolen) {
    if (!root || !value_stolen) {
        json_decref(value_stolen);
        errno = EINVAL;
        return -1;
    }
    WorldPath p;
    if (path_split(path, &p) != 0) {
        json_decref(value_stolen);
        return -1;
    }
    if (p.count == 0) {
        path_free(&p);
        json_decref(value_stolen);
        errno = EINVAL;
        return -1;
    }
    json_t *node = root;
    for (size_t i = 0; i + 1 < p.count; i++) {
        json_t *next = child_get(node, p.seg[i]);
        if (!json_is_object(next) && !json_is_array(next)) {
            json_t *fresh = json_object();
            if (!fresh || child_set(node, p.seg[i], fresh) != 0) {
                path_free(&p);
                json_decref(value_stolen);
                errno = EINVAL;
                return -1;
            }
            next = child_get(node, p.seg[i]);
        }
        node = next;
    }
    int rc = child_set(node, p.seg[p.count - 1], value_stolen);
    path_free(&p);
    return rc;
}

int world_json_delete_path(json_t *root, const char *path) {
    WorldPath p;
    if (path_split(path, &p) != 0) {
        return -1;
    }
    if (p.count == 0) {
        path_free(&p);
        errno = EINVAL;
        return -1;
    }
    json_t *node = root;
    for (size_t i = 0; i + 1 < p.count && node; i++) {
        node = child_get(node, p.seg[i]);
    }
    int rc = -1;
    const char *last = p.seg[p.count - 1];
    size_t idx = 0;
    if (json_is_object(node) && json_object_get(node, last)) {
        rc = json_object_del(node, last);
    } else if (json_is_array(node) && parse_index(last, &idx) && idx < json_array_size(node)) {
        rc = json_array_remove(node, idx);
    } else {
        errno = ENOENT;
    }
    path_free(&p);
    return rc;
}

json_t *world_json_merge_patch(const json_t *target, const json_t *patch) {
    if (!json_is_object(patch)) {
        return patch ? json_deep_copy(patch) : json_null();
    }
    json_t *result = json_is_object(target) ? json_deep_copy(target) : json_object();
    if (!result) {
        return NULL;
    }
    const char *key;
    json_t *val;
    json_object_foreach((json_t *)patch, key, val) {
        if (json_is_null(val)) {
            json_object_del(result, key);
            continue;
        }
        json_t *merged = world_json_merge_patch(json_object_get(result, key), val);
        if (merged) {
            json_object_set_new(result, key, merged);
        }
    }
    return result;
}

void world_json_deep_merge(json_t *dst, const json_t *src) {
    if (!json_is_object(dst) || !json_is_object(src)) {
        return;
    }
    const char *key;
    json_t *val;
    json_object_foreach((json_t *)src, key, val) {
        json_t *cur = json_object_get(dst, key);
        if (json_is_object(cur) && json_is_object(val)) {
            world_json_deep_merge(cur, val);
        } else {
            json_object_set_new(dst, key, json_deep_copy(val));
        }
    }
}

json_t *world_parse_scalar(const char *text) {
    if (!text) {
        return json_null();
    }
    json_error_t jerr;
    json_t *v = json_loads(text, JSON_DECODE_ANY, &jerr);
    if (v) {
        return v;
    }
    return json_string(text);
}

void world_cache_put_locked(ScryWorld *w, const char *key, const json_t *value) {
    if (!key) {
        return;
    }
    json_object_set_new(w->cache, key, value ? json_deep_copy(value) : json_null());
    json_object_set_new(w->cache_meta, key, json_integer((json_int_t)world_now_locked(w)));
}

void world_cache_whole_locked(ScryWorld *w) {
    const char *key;
    json_t *val;
    json_object_foreach(w->truth, key, val) {
        world_cache_put_locked(w, key, val);
    }
}

static const char *const k_builtin_presets[] = {"default", "empty", "degraded", "offline", "slow"};

static const char *builtin_preset_text(const char *name) {
    if (strcmp(name, "default") == 0) {
        return "{\"preset\":\"default\",\"ground_truth\":{\"service\":{\"status\":\"running\",\"healthy\":true},"
               "\"network\":{\"online\":true},\"user\":{\"name\":\"scry\",\"signed_in\":true},\"items\":[]},"
               "\"endpoints\":{},\"rules\":[]}";
    }
    if (strcmp(name, "empty") == 0) {
        return "{\"preset\":\"empty\",\"ground_truth\":{},\"endpoints\":{},\"rules\":[]}";
    }
    if (strcmp(name, "degraded") == 0) {
        return "{\"preset\":\"degraded\",\"ground_truth\":{\"service\":{\"status\":\"degraded\",\"healthy\":false},"
               "\"network\":{\"online\":true},\"user\":{\"name\":\"scry\",\"signed_in\":true},\"items\":[]},"
               "\"endpoints\":{},\"rules\":[{\"target\":\"*\",\"delay_ms\":750,\"error\":null,\"drop\":false,"
               "\"once\":false}]}";
    }
    if (strcmp(name, "offline") == 0) {
        return "{\"preset\":\"offline\",\"ground_truth\":{\"service\":{\"status\":\"offline\",\"healthy\":false},"
               "\"network\":{\"online\":false},\"user\":{\"name\":\"scry\",\"signed_in\":false},\"items\":[]},"
               "\"endpoints\":{},\"rules\":[{\"target\":\"*\",\"delay_ms\":0,\"error\":null,\"drop\":true,"
               "\"once\":false}]}";
    }
    if (strcmp(name, "slow") == 0) {
        return "{\"preset\":\"slow\",\"ground_truth\":{\"service\":{\"status\":\"running\",\"healthy\":true},"
               "\"network\":{\"online\":true},\"user\":{\"name\":\"scry\",\"signed_in\":true},\"items\":[]},"
               "\"endpoints\":{},\"rules\":[{\"target\":\"*\",\"delay_ms\":2000,\"error\":null,\"drop\":false,"
               "\"once\":false}]}";
    }
    return NULL;
}

json_t *world_builtin_preset(const char *name) {
    if (!name) {
        return NULL;
    }
    const char *text = builtin_preset_text(name);
    if (!text) {
        return NULL;
    }
    json_error_t jerr;
    return json_loads(text, 0, &jerr);
}

static json_t *normalize_rule(const json_t *in, char *err_buf, size_t err_size) {
    if (!json_is_object(in)) {
        world_set_err(err_buf, err_size, "rule must be a JSON object");
        return NULL;
    }
    json_t *target = json_object_get(in, "target");
    if (!json_is_string(target) || json_string_length(target) == 0) {
        world_set_err(err_buf, err_size, "rule.target must be a non-empty string");
        return NULL;
    }
    json_t *delay = json_object_get(in, "delay_ms");
    json_int_t delay_ms = 0;
    if (delay && !json_is_null(delay)) {
        if (!json_is_integer(delay) || json_integer_value(delay) < 0) {
            world_set_err(err_buf, err_size, "rule.delay_ms must be a non-negative integer");
            return NULL;
        }
        delay_ms = json_integer_value(delay);
    }
    json_t *drop = json_object_get(in, "drop");
    json_t *once = json_object_get(in, "once");
    if ((drop && !json_is_boolean(drop) && !json_is_null(drop)) ||
        (once && !json_is_boolean(once) && !json_is_null(once))) {
        world_set_err(err_buf, err_size, "rule.drop and rule.once must be booleans");
        return NULL;
    }
    json_t *error = json_object_get(in, "error");
    return json_pack(
        "{s:s, s:I, s:O, s:b, s:b}",
        "target",
        json_string_value(target),
        "delay_ms",
        delay_ms,
        "error",
        error ? error : json_null(),
        "drop",
        json_is_true(drop),
        "once",
        json_is_true(once));
}

int world_validate_rules(const json_t *rules, char *err_buf, size_t err_size) {
    if (!json_is_array(rules)) {
        world_set_err(err_buf, err_size, "rules must be a JSON array");
        return -1;
    }
    size_t i;
    json_t *r;
    json_array_foreach((json_t *)rules, i, r) {
        json_t *n = normalize_rule(r, err_buf, err_size);
        if (!n) {
            return -1;
        }
        json_decref(n);
    }
    return 0;
}

int world_install_state_locked(ScryWorld *w, const json_t *doc, char *err_buf, size_t err_size) {
    if (!json_is_object(doc)) {
        world_set_err(err_buf, err_size, "world state must be a JSON object");
        return -1;
    }
    json_t *gt = json_object_get(doc, "ground_truth");
    json_t *eps = json_object_get(doc, "endpoints");
    json_t *rules = json_object_get(doc, "rules");
    json_t *preset = json_object_get(doc, "preset");
    if (gt && !json_is_null(gt) && !json_is_object(gt)) {
        world_set_err(err_buf, err_size, "ground_truth must be a JSON object");
        return -1;
    }
    if (eps && !json_is_null(eps) && !json_is_object(eps)) {
        world_set_err(err_buf, err_size, "endpoints must be a JSON object");
        return -1;
    }
    json_t *norm_rules = json_array();
    if (!norm_rules) {
        world_set_err(err_buf, err_size, "out of memory");
        return -1;
    }
    if (rules && !json_is_null(rules)) {
        if (!json_is_array(rules)) {
            json_decref(norm_rules);
            world_set_err(err_buf, err_size, "rules must be a JSON array");
            return -1;
        }
        size_t i;
        json_t *r;
        json_array_foreach(rules, i, r) {
            json_t *n = normalize_rule(r, err_buf, err_size);
            if (!n) {
                json_decref(norm_rules);
                return -1;
            }
            json_array_append_new(norm_rules, n);
        }
    }
    json_t *proxy_ov = json_object_get(doc, "proxy_overrides");
    if (proxy_ov && !json_is_null(proxy_ov) && !json_is_object(proxy_ov)) {
        json_decref(norm_rules);
        world_set_err(err_buf, err_size, "proxy_overrides must be a JSON object");
        return -1;
    }
    json_t *new_gt = json_is_object(gt) ? json_deep_copy(gt) : json_object();
    json_t *new_eps = json_is_object(eps) ? json_deep_copy(eps) : json_object();
    json_t *new_proxy_ov = json_is_object(proxy_ov) ? json_deep_copy(proxy_ov) : json_object();
    if (!new_gt || !new_eps || !new_proxy_ov) {
        json_decref(new_gt);
        json_decref(new_eps);
        json_decref(new_proxy_ov);
        json_decref(norm_rules);
        world_set_err(err_buf, err_size, "out of memory");
        return -1;
    }
    json_decref(w->truth);
    json_decref(w->overrides);
    json_decref(w->proxy_overrides);
    json_decref(w->rules);
    w->truth = new_gt;
    w->overrides = new_eps;
    w->proxy_overrides = new_proxy_ov;
    w->rules = norm_rules;
    json_object_clear(w->cache);
    json_object_clear(w->cache_meta);
    snprintf(w->preset, sizeof(w->preset), "%s", json_is_string(preset) ? json_string_value(preset) : "custom");
    return 0;
}

void world_snapshot_initial_locked(ScryWorld *w) {
    json_t *snap = json_pack(
        "{s:s, s:o, s:o, s:o, s:o}",
        "preset",
        w->preset,
        "ground_truth",
        json_deep_copy(w->truth),
        "endpoints",
        json_deep_copy(w->overrides),
        "proxy_overrides",
        json_deep_copy(w->proxy_overrides),
        "rules",
        json_deep_copy(w->rules));
    if (snap) {
        json_decref(w->initial);
        w->initial = snap;
    }
}

static char *read_file_text(const char *path, size_t max_bytes, char *err_buf, size_t err_size) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        world_set_err(err_buf, err_size, "cannot open %s: %s", path, strerror(errno));
        return NULL;
    }
    size_t cap = 4096;
    size_t len = 0;
    char *buf = malloc(cap);
    if (!buf) {
        fclose(f);
        world_set_err(err_buf, err_size, "out of memory");
        return NULL;
    }
    for (;;) {
        if (len + 1 >= cap) {
            if (cap >= max_bytes + 1) {
                free(buf);
                fclose(f);
                world_set_err(err_buf, err_size, "%s exceeds %zu bytes", path, max_bytes);
                return NULL;
            }
            size_t ncap = cap * 2;
            if (ncap > max_bytes + 1) {
                ncap = max_bytes + 1;
            }
            char *nb = realloc(buf, ncap);
            if (!nb) {
                free(buf);
                fclose(f);
                world_set_err(err_buf, err_size, "out of memory");
                return NULL;
            }
            buf = nb;
            cap = ncap;
        }
        size_t n = fread(buf + len, 1, cap - 1 - len, f);
        len += n;
        if (n == 0) {
            break;
        }
    }
    bool failed = ferror(f) != 0;
    fclose(f);
    if (failed) {
        free(buf);
        world_set_err(err_buf, err_size, "read error on %s", path);
        return NULL;
    }
    buf[len] = '\0';
    return buf;
}

static bool is_builtin_preset(const char *name) {
    for (size_t i = 0; i < sizeof(k_builtin_presets) / sizeof(k_builtin_presets[0]); i++) {
        if (strcmp(name, k_builtin_presets[i]) == 0) {
            return true;
        }
    }
    return false;
}

static json_t *resolve_preset_doc(const char *name_or_path, char *err_buf, size_t err_size) {
    if (!name_or_path || !*name_or_path) {
        world_set_err(err_buf, err_size, "preset name or path required");
        return NULL;
    }
    if (is_builtin_preset(name_or_path)) {
        return world_builtin_preset(name_or_path);
    }
    struct stat st;
    if (stat(name_or_path, &st) != 0 || !S_ISREG(st.st_mode)) {
        world_set_err(
            err_buf,
            err_size,
            "unknown preset '%s' (built-ins: default, empty, degraded, offline, slow; or a .json file path)",
            name_or_path);
        return NULL;
    }
    char *text = read_file_text(name_or_path, SCRY_MAX_LINE_BYTES * 4u, err_buf, err_size);
    if (!text) {
        return NULL;
    }
    json_error_t jerr;
    json_t *file = json_loads(text, 0, &jerr);
    free(text);
    if (!json_is_object(file)) {
        json_decref(file);
        world_set_err(err_buf, err_size, "%s: invalid preset JSON at line %d: %s", name_or_path, jerr.line, jerr.text);
        return NULL;
    }
    json_t *src = file;
    json_t *iw = json_object_get(file, "initial_world");
    if (json_is_object(iw)) {
        src = iw;
    }
    json_t *base_name = json_object_get(src, "preset");
    json_t *doc = NULL;
    if (json_is_string(base_name) && is_builtin_preset(json_string_value(base_name))) {
        doc = world_builtin_preset(json_string_value(base_name));
    } else {
        doc = json_pack("{s:o, s:o, s:o}", "ground_truth", json_object(), "endpoints", json_object(), "rules", json_array());
    }
    if (!doc) {
        json_decref(file);
        world_set_err(err_buf, err_size, "out of memory");
        return NULL;
    }
    const char *keys[] = {"ground_truth", "endpoints", "rules"};
    for (size_t i = 0; i < 3; i++) {
        json_t *v = json_object_get(src, keys[i]);
        if (v && !json_is_null(v)) {
            json_object_set(doc, keys[i], v);
        }
    }
    json_object_set_new(doc, "preset", json_string(name_or_path));
    json_decref(file);
    return doc;
}

int scry_world_preset_apply(ScryWorld *w, const char *name_or_path, char *err_buf, size_t err_size) {
    clear_err(err_buf, err_size);
    if (!w) {
        world_set_err(err_buf, err_size, "world is NULL");
        return -1;
    }
    json_t *doc = resolve_preset_doc(name_or_path, err_buf, err_size);
    if (!doc) {
        return -1;
    }
    pthread_mutex_lock(&w->mu);
    int rc = world_install_state_locked(w, doc, err_buf, err_size);
    if (rc == 0) {
        world_snapshot_initial_locked(w);
        world_emit_locked(w, "world.preset", name_or_path, "");
    }
    pthread_mutex_unlock(&w->mu);
    json_decref(doc);
    world_wake(w);
    world_flush_events(w);
    return rc;
}

int scry_world_reset(ScryWorld *w) {
    if (!w) {
        errno = EINVAL;
        return -1;
    }
    pthread_mutex_lock(&w->mu);
    json_t *snap = json_incref(w->initial);
    int rc = world_install_state_locked(w, snap, NULL, 0);
    if (rc == 0) {
        world_release_all_holds_locked(w, "reset");
        world_snapshot_initial_locked(w);
        world_emit_locked(w, "world.reset", w->preset, "");
    }
    pthread_mutex_unlock(&w->mu);
    json_decref(snap);
    world_wake(w);
    world_flush_events(w);
    return rc;
}

int scry_world_set_path(ScryWorld *w, const char *path_eq_val, char *err_buf, size_t err_size) {
    clear_err(err_buf, err_size);
    if (!w || !path_eq_val) {
        world_set_err(err_buf, err_size, "expected <path>=<value>");
        return -1;
    }
    const char *eq = strchr(path_eq_val, '=');
    if (!eq) {
        world_set_err(err_buf, err_size, "expected <path>=<value>, got '%s'", path_eq_val);
        return -1;
    }
    size_t plen = (size_t)(eq - path_eq_val);
    while (plen > 0 && isspace((unsigned char)path_eq_val[plen - 1])) {
        plen--;
    }
    const char *pstart = path_eq_val;
    while (plen > 0 && isspace((unsigned char)*pstart)) {
        pstart++;
        plen--;
    }
    char path[SCRY_MAX_PATH];
    if (plen == 0 || plen >= sizeof(path)) {
        world_set_err(err_buf, err_size, "path must be 1..%zu bytes", sizeof(path) - 1);
        return -1;
    }
    memcpy(path, pstart, plen);
    path[plen] = '\0';
    json_t *val = world_parse_scalar(eq + 1);
    if (!val) {
        world_set_err(err_buf, err_size, "out of memory");
        return -1;
    }
    char *dumped = json_dumps(val, JSON_ENCODE_ANY | JSON_COMPACT);
    pthread_mutex_lock(&w->mu);
    int rc = world_json_set_path(w->truth, path, val);
    if (rc == 0) {
        world_emit_locked(w, "world.set", path, dumped ? dumped : "");
    } else {
        world_set_err(err_buf, err_size, "cannot set '%s' (array index out of range or invalid path)", path);
    }
    pthread_mutex_unlock(&w->mu);
    free(dumped);
    world_flush_events(w);
    return rc;
}

static const char *strip_http_method(const char *key) {
    const char *sp = strchr(key, ' ');
    if (sp && sp[1] == '/') {
        bool upper = true;
        for (const char *p = key; p < sp; p++) {
            if (!isupper((unsigned char)*p)) {
                upper = false;
                break;
            }
        }
        if (upper) {
            return sp + 1;
        }
    }
    return key;
}

int scry_world_patch_endpoint(
    ScryWorld *w,
    const char *endpoint,
    const char *json_patch,
    char *err_buf,
    size_t err_size) {
    clear_err(err_buf, err_size);
    if (!w || !endpoint || !*endpoint || !json_patch) {
        world_set_err(err_buf, err_size, "expected <endpoint> '<json>'");
        return -1;
    }
    json_error_t jerr;
    json_t *patch = json_loads(json_patch, JSON_DECODE_ANY, &jerr);
    if (!patch) {
        world_set_err(err_buf, err_size, "invalid JSON merge patch: %s", jerr.text);
        return -1;
    }
    pthread_mutex_lock(&w->mu);
    const char *gt_key = strip_http_method(endpoint);
    json_t *gt_node = world_json_get_path(w->truth, gt_key);
    bool gt_match = gt_node != NULL && gt_node != w->truth;
    json_t *existing = json_object_get(w->overrides, endpoint);
    bool patched_override = false;
    if (existing || !gt_match) {
        json_t *merged = world_json_merge_patch(existing, patch);
        if (merged) {
            json_object_set_new(w->overrides, endpoint, merged);
            patched_override = true;
        }
    }
    if (gt_match) {
        json_t *merged = world_json_merge_patch(gt_node, patch);
        if (merged) {
            if (!existing) {
                json_object_set_new(w->proxy_overrides, endpoint, json_deep_copy(merged));
            }
            world_json_set_path(w->truth, gt_key, merged);
        }
    }
    char detail[128];
    snprintf(
        detail,
        sizeof(detail),
        "override=%s ground_truth=%s",
        patched_override ? "patched" : "unchanged",
        gt_match ? "patched" : "unchanged");
    world_emit_locked(w, "world.patch", endpoint, detail);
    pthread_mutex_unlock(&w->mu);
    json_decref(patch);
    world_flush_events(w);
    return 0;
}

int scry_world_add_rule(
    ScryWorld *w,
    const char *target,
    int64_t delay_ms,
    const char *error_json,
    bool drop_conn,
    bool once,
    char *err_buf,
    size_t err_size) {
    clear_err(err_buf, err_size);
    if (!w || !target || !*target) {
        world_set_err(err_buf, err_size, "rule target required");
        return -1;
    }
    if (delay_ms < 0) {
        world_set_err(err_buf, err_size, "delay must be >= 0 ms");
        return -1;
    }
    json_t *err_val = (error_json && *error_json) ? world_parse_scalar(error_json) : json_null();
    json_t *rule = json_pack(
        "{s:s, s:I, s:o, s:b, s:b}",
        "target",
        target,
        "delay_ms",
        (json_int_t)delay_ms,
        "error",
        err_val,
        "drop",
        drop_conn,
        "once",
        once);
    if (!rule) {
        world_set_err(err_buf, err_size, "out of memory");
        return -1;
    }
    char *dumped = json_dumps(rule, JSON_COMPACT);
    pthread_mutex_lock(&w->mu);
    json_array_append_new(w->rules, rule);
    world_emit_locked(w, "world.rule", target, dumped ? dumped : "");
    pthread_mutex_unlock(&w->mu);
    free(dumped);
    world_flush_events(w);
    return 0;
}

int scry_world_record_observation(ScryWorld *w, const char *key, const json_t *observed_val) {
    if (!w || !key || !*key) {
        errno = EINVAL;
        return -1;
    }
    pthread_mutex_lock(&w->mu);
    world_cache_put_locked(w, key, observed_val);
    world_emit_locked(w, "world.observe", key, "");
    pthread_mutex_unlock(&w->mu);
    world_flush_events(w);
    return 0;
}

json_t *scry_world_diff_truth_vs_cache(ScryWorld *w) {
    if (!w) {
        return NULL;
    }
    json_t *list = json_array();
    size_t checked = 0;
    pthread_mutex_lock(&w->mu);
    const char *key;
    json_t *cached;
    json_object_foreach(w->cache, key, cached) {
        checked++;
        json_t *truth = world_json_get_path(w->truth, key);
        if (truth && json_equal(truth, cached)) {
            continue;
        }
        json_t *meta = json_object_get(w->cache_meta, key);
        json_array_append_new(
            list,
            json_pack(
                "{s:s, s:O, s:O, s:b, s:O}",
                "key",
                key,
                "truth",
                truth ? truth : json_null(),
                "cached",
                cached,
                "truth_missing",
                truth == NULL,
                "observed_at_ns",
                meta ? meta : json_null()));
    }
    pthread_mutex_unlock(&w->mu);
    return json_pack(
        "{s:I, s:I, s:b, s:o}",
        "count",
        (json_int_t)json_array_size(list),
        "checked",
        (json_int_t)checked,
        "consistent",
        json_array_size(list) == 0,
        "discrepancies",
        list);
}

json_t *scry_world_export_initial(ScryWorld *w) {
    if (!w) {
        return NULL;
    }
    pthread_mutex_lock(&w->mu);
    json_t *copy = json_deep_copy(w->initial);
    pthread_mutex_unlock(&w->mu);
    return copy;
}

json_t *scry_world_export_frozen(ScryWorld *w) {
    if (!w) {
        return NULL;
    }
    pthread_mutex_lock(&w->mu);
    json_t *holds = json_array();
    for (size_t i = 0; i < w->hold_count; i++) {
        json_array_append_new(holds, json_pack("{s:s, s:s}", "id", w->holds[i].id, "target", w->holds[i].target));
    }
    json_t *out = json_pack(
        "{s:s, s:i, s:s, s:o, s:o, s:o, s:o, s:o, s:o, s:o, s:{s:b, s:I}}",
        "format",
        "scry-world-state",
        "v",
        1,
        "preset",
        w->preset,
        "ground_truth",
        json_deep_copy(w->truth),
        "endpoints",
        json_deep_copy(w->overrides),
        "proxy_overrides",
        json_deep_copy(w->proxy_overrides),
        "rules",
        json_deep_copy(w->rules),
        "holds",
        holds,
        "cached_observations",
        json_deep_copy(w->cache),
        "cached_observed_at_ns",
        json_deep_copy(w->cache_meta),
        "clock",
        "frozen",
        w->frozen,
        "virtual_ns",
        (json_int_t)world_now_locked(w));
    pthread_mutex_unlock(&w->mu);
    return out;
}

int scry_world_import_frozen(ScryWorld *w, const json_t *frozen, char *err_buf, size_t err_size) {
    clear_err(err_buf, err_size);
    if (!w || !json_is_object(frozen)) {
        world_set_err(err_buf, err_size, "frozen world must be a JSON object");
        return -1;
    }
    json_t *holds = json_object_get(frozen, "holds");
    json_t *cache = json_object_get(frozen, "cached_observations");
    json_t *cache_meta = json_object_get(frozen, "cached_observed_at_ns");
    json_t *clock = json_object_get(frozen, "clock");
    if (holds && !json_is_null(holds)) {
        if (!json_is_array(holds)) {
            world_set_err(err_buf, err_size, "holds must be a JSON array");
            return -1;
        }
        size_t i;
        json_t *h;
        json_array_foreach(holds, i, h) {
            json_t *id = json_object_get(h, "id");
            json_t *tg = json_object_get(h, "target");
            if (!json_is_string(id) || !json_is_string(tg) || json_string_length(id) == 0 ||
                json_string_length(id) >= SCRY_MAX_ID || json_string_length(tg) == 0 ||
                json_string_length(tg) >= SCRY_MAX_TEXT) {
                world_set_err(err_buf, err_size, "holds[%zu] needs non-empty string id and target", i);
                return -1;
            }
        }
    }
    if (cache && !json_is_null(cache) && !json_is_object(cache)) {
        world_set_err(err_buf, err_size, "cached_observations must be a JSON object");
        return -1;
    }
    json_t *vns = clock ? json_object_get(clock, "virtual_ns") : NULL;
    json_t *frz = clock ? json_object_get(clock, "frozen") : NULL;
    if (clock && !json_is_null(clock) &&
        (!json_is_object(clock) || (vns && (!json_is_integer(vns) || json_integer_value(vns) < 0)) ||
         (frz && !json_is_boolean(frz)))) {
        world_set_err(err_buf, err_size, "clock must be {\"frozen\":bool,\"virtual_ns\":uint}");
        return -1;
    }
    pthread_mutex_lock(&w->mu);
    int rc = world_install_state_locked(w, frozen, err_buf, err_size);
    if (rc == 0) {
        world_release_all_holds_locked(w, "import");
        if (json_is_array(holds)) {
            size_t i;
            json_t *h;
            json_array_foreach(holds, i, h) {
                if (w->hold_count == w->hold_cap) {
                    size_t ncap = w->hold_cap ? w->hold_cap * 2 : 8;
                    WorldHold *nh = realloc(w->holds, ncap * sizeof(*nh));
                    if (!nh) {
                        break;
                    }
                    w->holds = nh;
                    w->hold_cap = ncap;
                }
                WorldHold *dst = &w->holds[w->hold_count++];
                dst->captured = false;
                snprintf(dst->id, sizeof(dst->id), "%s", json_string_value(json_object_get(h, "id")));
                snprintf(dst->target, sizeof(dst->target), "%s", json_string_value(json_object_get(h, "target")));
            }
        }
        if (json_is_object(cache)) {
            json_object_update(w->cache, cache);
            if (json_is_object(cache_meta)) {
                json_object_update(w->cache_meta, cache_meta);
            }
        }
        if (json_is_object(clock)) {
            uint64_t mono = scry_monotonic_ns();
            if (json_is_integer(vns)) {
                w->virtual_ns = (uint64_t)json_integer_value(vns);
                w->wall_anchor_ns = mono;
            }
            if (json_is_boolean(frz)) {
                if (json_is_true(frz) && !w->frozen) {
                    w->virtual_ns = world_now_locked(w);
                }
                w->frozen = json_is_true(frz);
                w->wall_anchor_ns = mono;
            }
        }
        world_snapshot_initial_locked(w);
        world_emit_locked(w, "world.import", w->preset, "");
    }
    pthread_mutex_unlock(&w->mu);
    world_wake(w);
    world_flush_events(w);
    return rc;
}

int scry_world_parse_duration_ns(const char *spec, uint64_t *out_ns) {
    if (!spec || !out_ns) {
        errno = EINVAL;
        return -1;
    }
    const char *p = spec;
    while (isspace((unsigned char)*p)) {
        p++;
    }
    if (*p == '+') {
        p++;
    }
    uint64_t ip = 0;
    size_t int_digits = 0;
    while (isdigit((unsigned char)*p)) {
        uint64_t d = (uint64_t)(*p - '0');
        if (ip > (UINT64_MAX - d) / 10) {
            errno = ERANGE;
            return -1;
        }
        ip = ip * 10 + d;
        int_digits++;
        p++;
    }
    uint64_t frac = 0;
    uint64_t frac_scale = 1;
    size_t frac_digits = 0;
    if (*p == '.') {
        p++;
        while (isdigit((unsigned char)*p)) {
            if (frac_digits < 9) {
                frac = frac * 10 + (uint64_t)(*p - '0');
                frac_scale *= 10;
            }
            frac_digits++;
            p++;
        }
    }
    if (int_digits == 0 && frac_digits == 0) {
        errno = EINVAL;
        return -1;
    }
    char unit[8];
    size_t ul = 0;
    while (*p && !isspace((unsigned char)*p)) {
        if (ul + 1 >= sizeof(unit)) {
            errno = EINVAL;
            return -1;
        }
        unit[ul++] = *p++;
    }
    unit[ul] = '\0';
    while (isspace((unsigned char)*p)) {
        p++;
    }
    if (*p != '\0') {
        errno = EINVAL;
        return -1;
    }
    uint64_t mult;
    if (ul == 0 || strcmp(unit, "ms") == 0) {
        mult = 1000000ULL;
    } else if (strcmp(unit, "ns") == 0) {
        mult = 1ULL;
    } else if (strcmp(unit, "us") == 0 || strcmp(unit, "\xc2\xb5s") == 0) {
        mult = 1000ULL;
    } else if (strcmp(unit, "s") == 0) {
        mult = 1000000000ULL;
    } else {
        errno = EINVAL;
        return -1;
    }
    if (ip > UINT64_MAX / mult) {
        errno = ERANGE;
        return -1;
    }
    uint64_t ns = ip * mult;
    uint64_t frac_ns = (frac * mult) / frac_scale;
    if (ns > UINT64_MAX - frac_ns) {
        errno = ERANGE;
        return -1;
    }
    *out_ns = ns + frac_ns;
    return 0;
}

static char *trim(char *s) {
    while (isspace((unsigned char)*s)) {
        s++;
    }
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) {
        s[--n] = '\0';
    }
    return s;
}

static void strip_toml_comment(char *line) {
    char quote = 0;
    for (char *p = line; *p; p++) {
        if (quote == '"') {
            if (*p == '\\' && p[1]) {
                p++;
            } else if (*p == '"') {
                quote = 0;
            }
        } else if (quote == '\'') {
            if (*p == '\'') {
                quote = 0;
            }
        } else if (*p == '"' || *p == '\'') {
            quote = *p;
        } else if (*p == '#') {
            *p = '\0';
            return;
        }
    }
}

static int toml_key(char **cursor, char *out, size_t out_size) {
    char *p = *cursor;
    size_t n = 0;
    if (*p == '"') {
        char *q = p + 1;
        while (*q && *q != '"') {
            if (*q == '\\' && q[1]) {
                q++;
            }
            q++;
        }
        if (*q != '"') {
            return -1;
        }
        size_t raw_len = (size_t)(q - p + 1);
        json_error_t jerr;
        json_t *s = json_loadb(p, raw_len, JSON_DECODE_ANY, &jerr);
        if (!json_is_string(s) || json_string_length(s) >= out_size) {
            json_decref(s);
            return -1;
        }
        snprintf(out, out_size, "%s", json_string_value(s));
        json_decref(s);
        *cursor = q + 1;
        return 0;
    }
    if (*p == '\'') {
        char *q = strchr(p + 1, '\'');
        if (!q || (size_t)(q - p - 1) >= out_size) {
            return -1;
        }
        memcpy(out, p + 1, (size_t)(q - p - 1));
        out[q - p - 1] = '\0';
        *cursor = q + 1;
        return 0;
    }
    while (*p && (isalnum((unsigned char)*p) || *p == '_' || *p == '-' || *p == '.' || *p == '/' || *p == ':')) {
        if (n + 1 >= out_size) {
            return -1;
        }
        out[n++] = *p++;
    }
    out[n] = '\0';
    *cursor = p;
    return n > 0 ? 0 : -1;
}

static json_t *toml_value(char *text) {
    char *v = trim(text);
    size_t n = strlen(v);
    if (n == 0) {
        return NULL;
    }
    if (strncmp(v, "\"\"\"", 3) == 0 || strncmp(v, "'''", 3) == 0) {
        return NULL;
    }
    if (v[0] == '\'') {
        if (n < 2 || v[n - 1] != '\'') {
            return NULL;
        }
        v[n - 1] = '\0';
        return json_string(v + 1);
    }
    json_error_t jerr;
    return json_loads(v, JSON_DECODE_ANY, &jerr);
}

static json_t *ensure_obj(json_t *root, const char *key) {
    json_t *o = json_object_get(root, key);
    if (!json_is_object(o)) {
        o = json_object();
        json_object_set_new(root, key, o);
    }
    return o;
}

static int parse_toml(char *text, json_t **out, char *err_buf, size_t err_size) {
    json_t *root = json_object();
    char section[SCRY_MAX_PATH] = "";
    json_t *cur_rule = NULL;
    int lineno = 0;
    char *next_line = text;
    while (next_line) {
        char *line = next_line;
        char *nl = strchr(line, '\n');
        if (nl) {
            *nl = '\0';
            next_line = nl + 1;
        } else {
            next_line = NULL;
        }
        lineno++;
        strip_toml_comment(line);
        char *l = trim(line);
        if (*l == '\0') {
            continue;
        }
        if (l[0] == '[') {
            size_t n = strlen(l);
            if (l[1] == '[') {
                if (n < 4 || l[n - 1] != ']' || l[n - 2] != ']') {
                    world_set_err(err_buf, err_size, "line %d: malformed array table header", lineno);
                    json_decref(root);
                    return -1;
                }
                l[n - 2] = '\0';
                char *name = trim(l + 2);
                if (strcmp(name, "rules") != 0 && strcmp(name, "rule") != 0) {
                    world_set_err(err_buf, err_size, "line %d: unsupported array table [[%s]]", lineno, name);
                    json_decref(root);
                    return -1;
                }
                json_t *rules = json_object_get(root, "rules");
                if (!json_is_array(rules)) {
                    rules = json_array();
                    json_object_set_new(root, "rules", rules);
                }
                cur_rule = json_object();
                json_array_append_new(rules, cur_rule);
                snprintf(section, sizeof(section), "rules");
                continue;
            }
            if (l[n - 1] != ']') {
                world_set_err(err_buf, err_size, "line %d: malformed table header", lineno);
                json_decref(root);
                return -1;
            }
            l[n - 1] = '\0';
            snprintf(section, sizeof(section), "%s", trim(l + 1));
            cur_rule = NULL;
            continue;
        }
        char key[SCRY_MAX_PATH];
        char *cursor = l;
        if (toml_key(&cursor, key, sizeof(key)) != 0) {
            world_set_err(err_buf, err_size, "line %d: invalid key", lineno);
            json_decref(root);
            return -1;
        }
        while (isspace((unsigned char)*cursor)) {
            cursor++;
        }
        if (*cursor != '=') {
            world_set_err(err_buf, err_size, "line %d: expected '=' after key '%s'", lineno, key);
            json_decref(root);
            return -1;
        }
        json_t *val = toml_value(cursor + 1);
        if (!val) {
            world_set_err(
                err_buf,
                err_size,
                "line %d: unsupported value for '%s' (use JSON scalars, arrays, objects, or 'literal' strings)",
                lineno,
                key);
            json_decref(root);
            return -1;
        }
        if (section[0] == '\0' || strcmp(section, "world") == 0) {
            json_object_set_new(root, key, val);
        } else if (strcmp(section, "unix") == 0 || strcmp(section, "http") == 0 ||
                   strcmp(section, "endpoints") == 0) {
            json_object_set_new(ensure_obj(root, section), key, val);
        } else if (strcmp(section, "ground_truth") == 0 || strncmp(section, "ground_truth.", 13) == 0) {
            char full[SCRY_MAX_PATH * 2];
            if (section[12] == '.') {
                snprintf(full, sizeof(full), "%s.%s", section + 13, key);
            } else {
                snprintf(full, sizeof(full), "%s", key);
            }
            if (world_json_set_path(ensure_obj(root, "ground_truth"), full, val) != 0) {
                world_set_err(err_buf, err_size, "line %d: cannot set ground_truth path '%s'", lineno, full);
                json_decref(root);
                return -1;
            }
        } else if (strcmp(section, "rules") == 0 && cur_rule) {
            json_object_set_new(cur_rule, key, val);
        } else {
            json_decref(val);
        }
    }
    *out = root;
    return 0;
}

static int add_config_endpoints(
    ScryWorld *w,
    json_t *map,
    bool http,
    char *err_buf,
    size_t err_size) {
    const char *logical;
    json_t *v;
    json_object_foreach(map, logical, v) {
        const char *upstream = "";
        const char *name = NULL;
        if (json_is_string(v)) {
            upstream = json_string_value(v);
        } else if (json_is_object(v)) {
            json_t *u = json_object_get(v, "upstream");
            json_t *n = json_object_get(v, "name");
            if (json_is_string(u)) {
                upstream = json_string_value(u);
            }
            if (json_is_string(n)) {
                name = json_string_value(n);
            }
        }
        char bound[SCRY_MAX_PATH];
        int rc;
        if (http) {
            uint16_t port = 0;
            rc = scry_world_add_http_endpoint(w, name, logical, upstream, &port, bound, sizeof(bound));
        } else {
            rc = scry_world_add_unix_endpoint(w, name, logical, upstream, bound, sizeof(bound));
        }
        if (rc != 0) {
            world_set_err(
                err_buf,
                err_size,
                "cannot bind %s endpoint '%s': %s",
                http ? "http" : "unix",
                logical,
                strerror(errno));
            return -1;
        }
    }
    return 0;
}

static int validate_endpoint_map(const json_t *map, const char *section, char *err_buf, size_t err_size) {
    if (!map || json_is_null(map)) {
        return 0;
    }
    if (!json_is_object(map)) {
        world_set_err(err_buf, err_size, "[%s] must map logical endpoints to upstreams", section);
        return -1;
    }
    const char *k;
    json_t *v;
    json_object_foreach((json_t *)map, k, v) {
        if (!json_is_string(v) && !json_is_object(v)) {
            world_set_err(err_buf, err_size, "[%s] '%s' must be a string upstream (\"\" = mock) or object", section, k);
            return -1;
        }
    }
    return 0;
}

int scry_world_load_config(ScryWorld *w, const char *config_path, char *err_buf, size_t err_size) {
    clear_err(err_buf, err_size);
    if (!w || !config_path || !*config_path) {
        world_set_err(err_buf, err_size, "config path required");
        return -1;
    }
    char *text = read_file_text(config_path, SCRY_MAX_LINE_BYTES, err_buf, err_size);
    if (!text) {
        return -1;
    }
    const char *first = text;
    while (isspace((unsigned char)*first)) {
        first++;
    }
    size_t plen = strlen(config_path);
    bool is_json = *first == '{' || (plen > 5 && strcmp(config_path + plen - 5, ".json") == 0);
    json_t *cfg = NULL;
    if (is_json) {
        json_error_t jerr;
        cfg = json_loads(text, 0, &jerr);
        if (!json_is_object(cfg)) {
            json_decref(cfg);
            free(text);
            world_set_err(err_buf, err_size, "%s: invalid JSON at line %d: %s", config_path, jerr.line, jerr.text);
            return -1;
        }
    } else if (parse_toml(text, &cfg, err_buf, err_size) != 0) {
        free(text);
        return -1;
    }
    free(text);
    json_t *preset = json_object_get(cfg, "preset");
    json_t *gt = json_object_get(cfg, "ground_truth");
    json_t *eps = json_object_get(cfg, "endpoints");
    json_t *rules = json_object_get(cfg, "rules");
    json_t *unix_map = json_object_get(cfg, "unix");
    json_t *http_map = json_object_get(cfg, "http");
    int bad = 0;
    if (preset && !json_is_string(preset)) {
        world_set_err(err_buf, err_size, "preset must be a string");
        bad = 1;
    } else if (gt && !json_is_object(gt)) {
        world_set_err(err_buf, err_size, "ground_truth must be an object");
        bad = 1;
    } else if (eps && !json_is_object(eps)) {
        world_set_err(err_buf, err_size, "endpoints must be an object");
        bad = 1;
    } else if (rules && world_validate_rules(rules, err_buf, err_size) != 0) {
        bad = 1;
    } else if (validate_endpoint_map(unix_map, "unix", err_buf, err_size) != 0 ||
               validate_endpoint_map(http_map, "http", err_buf, err_size) != 0) {
        bad = 1;
    }
    if (bad) {
        json_decref(cfg);
        return -1;
    }
    json_t *doc = NULL;
    if (json_is_string(preset)) {
        const char *pname = json_string_value(preset);
        char resolved[PATH_MAX];
        if (!is_builtin_preset(pname) && pname[0] != '/') {
            const char *slash = strrchr(config_path, '/');
            if (slash) {
                snprintf(resolved, sizeof(resolved), "%.*s/%s", (int)(slash - config_path), config_path, pname);
                pname = resolved;
            }
        }
        doc = resolve_preset_doc(pname, err_buf, err_size);
        if (!doc) {
            json_decref(cfg);
            return -1;
        }
    } else {
        pthread_mutex_lock(&w->mu);
        doc = json_pack(
            "{s:s, s:o, s:o, s:o}",
            "preset",
            w->preset,
            "ground_truth",
            json_deep_copy(w->truth),
            "endpoints",
            json_deep_copy(w->overrides),
            "rules",
            json_deep_copy(w->rules));
        pthread_mutex_unlock(&w->mu);
    }
    if (gt) {
        world_json_deep_merge(json_object_get(doc, "ground_truth"), gt);
    }
    if (eps) {
        json_object_update(json_object_get(doc, "endpoints"), eps);
    }
    if (rules) {
        json_array_extend(json_object_get(doc, "rules"), rules);
    }
    pthread_mutex_lock(&w->mu);
    int rc = world_install_state_locked(w, doc, err_buf, err_size);
    if (rc == 0) {
        world_snapshot_initial_locked(w);
        world_emit_locked(w, "world.config", config_path, "");
    }
    pthread_mutex_unlock(&w->mu);
    json_decref(doc);
    if (rc == 0 && json_is_object(unix_map)) {
        rc = add_config_endpoints(w, unix_map, false, err_buf, err_size);
    }
    if (rc == 0 && json_is_object(http_map)) {
        rc = add_config_endpoints(w, http_map, true, err_buf, err_size);
    }
    json_decref(cfg);
    world_wake(w);
    world_flush_events(w);
    return rc;
}
