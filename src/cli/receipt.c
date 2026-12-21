#define _DARWIN_C_SOURCE

#include "cli.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char **items;
    size_t count;
    size_t cap;
} LineBuf;

static void lb_free(LineBuf *lb) {
    if (!lb) {
        return;
    }
    for (size_t i = 0; i < lb->count; i++) {
        free(lb->items[i]);
    }
    free(lb->items);
    lb->items = NULL;
    lb->count = 0;
    lb->cap = 0;
}

static void sanitize_single_line(char *s) {
    if (!s) {
        return;
    }
    for (size_t i = 0; s[i] != '\0'; i++) {
        if (s[i] == '\n' || s[i] == '\r') {
            s[i] = ' ';
        }
    }
}

static void lb_push(LineBuf *lb, const char *fmt, ...) {
    if (!lb || !fmt) {
        return;
    }
    char stack_buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(stack_buf, sizeof(stack_buf), fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    char *copy = NULL;
    if ((size_t)n < sizeof(stack_buf)) {
        copy = strdup(stack_buf);
    } else {
        copy = (char *)malloc((size_t)n + 1);
        if (!copy) {
            return;
        }
        va_start(ap, fmt);
        vsnprintf(copy, (size_t)n + 1, fmt, ap);
        va_end(ap);
    }
    if (!copy) {
        return;
    }
    sanitize_single_line(copy);
    if (lb->count >= lb->cap) {
        size_t next = (lb->cap == 0) ? 32 : (lb->cap * 2);
        char **ni = (char **)realloc(lb->items, next * sizeof(char *));
        if (!ni) {
            free(copy);
            return;
        }
        lb->items = ni;
        lb->cap = next;
    }
    lb->items[lb->count++] = copy;
}

static const char *jstr(const json_t *obj, const char *key, const char *fallback) {
    if (!obj || !json_is_object(obj)) {
        return fallback;
    }
    const json_t *v = json_object_get(obj, key);
    if (v && json_is_string(v)) {
        const char *s = json_string_value(v);
        return s ? s : fallback;
    }
    return fallback;
}

static json_int_t jint(const json_t *obj, const char *key, json_int_t fallback) {
    if (!obj || !json_is_object(obj)) {
        return fallback;
    }
    const json_t *v = json_object_get(obj, key);
    if (v && json_is_integer(v)) {
        return json_integer_value(v);
    }
    return fallback;
}

static double jnum(const json_t *obj, const char *key, double fallback) {
    if (!obj || !json_is_object(obj)) {
        return fallback;
    }
    const json_t *v = json_object_get(obj, key);
    if (v && json_is_number(v)) {
        return json_number_value(v);
    }
    return fallback;
}

static void format_json_compact_value(const json_t *v, char *buf, size_t size) {
    if (!buf || size == 0) {
        return;
    }
    if (!v || json_is_null(v)) {
        snprintf(buf, size, "null");
        return;
    }
    if (json_is_string(v)) {
        snprintf(buf, size, "\"%s\"", json_string_value(v));
        return;
    }
    char *dumped = json_dumps(v, JSON_COMPACT | JSON_ENCODE_ANY);
    if (!dumped) {
        snprintf(buf, size, "?");
        return;
    }
    snprintf(buf, size, "%s", dumped);
    free(dumped);
}

static void format_cap_array_or_mask(
    const json_t *fidelity,
    const char *arr_key,
    const char *mask_key,
    uint32_t default_mask,
    char *buf,
    size_t buf_size) {
    buf[0] = '\0';
    if (fidelity && json_is_object(fidelity)) {
        const json_t *arr = json_object_get(fidelity, arr_key);
        if (arr && json_is_array(arr)) {
            size_t pos = 0;
            size_t n = json_array_size(arr);
            for (size_t i = 0; i < n; i++) {
                const json_t *item = json_array_get(arr, i);
                if (!item || !json_is_string(item)) {
                    continue;
                }
                int w = snprintf(
                    buf + pos,
                    buf_size - pos,
                    "%s%s",
                    pos == 0 ? "" : ",",
                    json_string_value(item));
                if (w < 0 || (size_t)w >= buf_size - pos) {
                    break;
                }
                pos += (size_t)w;
            }
            return;
        }
        const json_t *mv = json_object_get(fidelity, mask_key);
        if (mv && json_is_integer(mv)) {
            scry_format_cap_mask((uint32_t)json_integer_value(mv), buf, buf_size);
            return;
        }
    }
    scry_format_cap_mask(default_mask, buf, buf_size);
}

static void format_fidelity_footer(
    const json_t *fidelity,
    char *stamp_buf,
    size_t stamp_size,
    char *ver_buf,
    size_t ver_size,
    char *unver_buf,
    size_t unver_size) {
    const uint32_t all_caps =
        SCRY_CAP_GEOMETRY | SCRY_CAP_SEMANTICS | SCRY_CAP_CA_COMMITS |
        SCRY_CAP_SCHEDULE | SCRY_CAP_LAYER_PIXELS | SCRY_CAP_COMPOSITED_GLASS |
        SCRY_CAP_LIVE_BACKDROP | SCRY_CAP_HID_ROUTING | SCRY_CAP_REAL_POPOVER |
        SCRY_CAP_STATUSBAR | SCRY_CAP_MODALS | SCRY_CAP_PROMOTION_120HZ;

    const char *stamp = jstr(fidelity, "stamp", NULL);
    if (stamp && stamp[0] != '\0') {
        snprintf(stamp_buf, stamp_size, "%s", stamp);
    } else {
        const char *stage = jstr(fidelity, "stage", "layout");
        const char *input = jstr(fidelity, "input", "in-process");
        const char *capture = jstr(fidelity, "capture", "layer");
        const char *time_s = jstr(fidelity, "time", "virtual");
        const char *host = jstr(fidelity, "host", "local");
        snprintf(
            stamp_buf,
            stamp_size,
            "[stage=%s | input=%s | capture=%s | time=%s | host=%s]",
            stage,
            input,
            capture,
            time_s,
            host);
    }
    format_cap_array_or_mask(fidelity, "verified", "verified_mask", 0u, ver_buf, ver_size);
    format_cap_array_or_mask(fidelity, "unverified", "unverified_mask", all_caps, unver_buf, unver_size);
}

static bool finding_is_fail(const json_t *f) {
    if (!f || !json_is_object(f)) {
        return false;
    }
    const json_t *sev = json_object_get(f, "severity");
    if (!sev) {
        return false;
    }
    if (json_is_string(sev)) {
        const char *s = json_string_value(sev);
        return s && (strcasecmp(s, "fail") == 0);
    }
    if (json_is_integer(sev)) {
        return json_integer_value(sev) == SCRY_SEVERITY_FAIL;
    }
    return false;
}

static const char *severity_upper(const json_t *f) {
    const json_t *sev = f ? json_object_get(f, "severity") : NULL;
    if (sev && json_is_string(sev)) {
        const char *s = json_string_value(sev);
        if (s && strcasecmp(s, "fail") == 0) {
            return "FAIL";
        }
        if (s && strcasecmp(s, "warn") == 0) {
            return "WARN";
        }
        return "INFO";
    }
    if (sev && json_is_integer(sev)) {
        json_int_t n = json_integer_value(sev);
        if (n == SCRY_SEVERITY_FAIL) {
            return "FAIL";
        }
        if (n == SCRY_SEVERITY_WARN) {
            return "WARN";
        }
    }
    return "INFO";
}

typedef struct {
    uint32_t flag;
    const char *name;
    const char *default_gap;
} CapSpec;

static const CapSpec k_verdict_caps[] = {
    {SCRY_CAP_GEOMETRY, "geometry", "no active probe geometry snapshot"},
    {SCRY_CAP_SEMANTICS, "semantics", "no active probe accessibility tree"},
    {SCRY_CAP_CA_COMMITS, "ca_commits", "no CoreAnimation commit observer events"},
    {SCRY_CAP_SCHEDULE, "schedule", "no virtual clock or schedule trace"},
    {SCRY_CAP_LAYER_PIXELS, "layer_pixels", "no layer pixel capture recorded"},
    {SCRY_CAP_COMPOSITED_GLASS, "composited_glass", "requires stage=glass (WindowServer compositing)"},
    {SCRY_CAP_LIVE_BACKDROP, "live_backdrop", "requires stage=glass (live backdrop vibrancy)"},
    {SCRY_CAP_HID_ROUTING, "hid_routing", "requires stage=glass (CGEventPost HID routing)"},
    {SCRY_CAP_REAL_POPOVER, "real_popover", "requires stage=glass (real NSPopover windowing)"},
    {SCRY_CAP_STATUSBAR, "statusbar", "requires stage=glass (live NSStatusBar host)"},
    {SCRY_CAP_MODALS, "modals", "no modal run-loop observation"},
    {SCRY_CAP_PROMOTION_120HZ, "promotion_120hz", "requires stage=glass with 120Hz ProMotion capture"},
};

static bool cap_in_fidelity_verified(const json_t *fidelity, const CapSpec *cap) {
    if (!fidelity || !json_is_object(fidelity)) {
        return false;
    }
    const json_t *ver = json_object_get(fidelity, "verified");
    if (ver && json_is_array(ver)) {
        size_t n = json_array_size(ver);
        for (size_t i = 0; i < n; i++) {
            const json_t *it = json_array_get(ver, i);
            if (it && json_is_string(it) && strcmp(json_string_value(it), cap->name) == 0) {
                return true;
            }
        }
        return false;
    }
    const json_t *mask = json_object_get(fidelity, "verified_mask");
    if (mask && json_is_integer(mask)) {
        return (((uint32_t)json_integer_value(mask)) & cap->flag) != 0;
    }
    return false;
}

static const json_t *find_verdict_row(const json_t *data, const char *cap_name) {
    if (!data || !json_is_object(data)) {
        return NULL;
    }
    const char *keys[] = {"capabilities", "claims", "table", "verdict"};
    for (size_t k = 0; k < sizeof(keys) / sizeof(keys[0]); k++) {
        const json_t *c = json_object_get(data, keys[k]);
        if (!c) {
            continue;
        }
        if (json_is_object(c)) {
            const json_t *entry = json_object_get(c, cap_name);
            if (entry && json_is_object(entry)) {
                return entry;
            }
        } else if (json_is_array(c)) {
            size_t n = json_array_size(c);
            for (size_t i = 0; i < n; i++) {
                const json_t *entry = json_array_get(c, i);
                if (!entry || !json_is_object(entry)) {
                    continue;
                }
                const char *nm = jstr(entry, "capability", jstr(entry, "name", ""));
                if (strcmp(nm, cap_name) == 0) {
                    return entry;
                }
            }
        }
    }
    return NULL;
}

static void render_verdict_body(const json_t *data, const json_t *fidelity, LineBuf *body) {
    lb_push(body, "%-18s %-11s %s", "CAPABILITY", "STATUS", "EVIDENCE / GAP");
    size_t n = sizeof(k_verdict_caps) / sizeof(k_verdict_caps[0]);
    for (size_t i = 0; i < n; i++) {
        const CapSpec *cap = &k_verdict_caps[i];
        const json_t *row = find_verdict_row(data, cap->name);
        bool verified = cap_in_fidelity_verified(fidelity, cap);
        const char *evidence = "";
        const char *gap = "";
        if (row) {
            const json_t *vj = json_object_get(row, "verified");
            if (vj && json_is_boolean(vj)) {
                verified = json_is_true(vj);
            } else {
                const char *st = jstr(row, "status", NULL);
                if (st) {
                    verified = (strcasecmp(st, "verified") == 0);
                }
            }
            evidence = jstr(row, "evidence", jstr(row, "evidence_path", ""));
            gap = jstr(row, "gap", jstr(row, "reason", ""));
        }
        if (verified) {
            const char *ev_text = (evidence && evidence[0]) ? evidence : "observed in session trace";
            lb_push(body, "%-18s %-11s %s", cap->name, "VERIFIED", ev_text);
        } else {
            const char *gap_text = (gap && gap[0]) ? gap : cap->default_gap;
            lb_push(body, "%-18s %-11s %s", cap->name, "UNVERIFIED", gap_text);
        }
    }
}

static void render_see_body(const json_t *data, LineBuf *body) {
    const json_t *elems = data ? json_object_get(data, "elements") : NULL;
    if (!elems || !json_is_array(elems)) {
        return;
    }
    size_t n = json_array_size(elems);
    for (size_t i = 0; i < n; i++) {
        const json_t *el = json_array_get(elems, i);
        if (!el || !json_is_object(el)) {
            continue;
        }
        const char *ref = jstr(el, "ref", "?");
        const char *role = jstr(el, "role", "");
        const char *title = jstr(el, "title", "");
        const char *ident = jstr(el, "identifier", "");
        const char *val = jstr(el, "value", "");
        const json_t *fr = json_object_get(el, "frame");
        if (!fr) {
            fr = json_object_get(el, "frame_pt");
        }
        double x = jnum(fr, "x", 0.0);
        double y = jnum(fr, "y", 0.0);
        double w = jnum(fr, "w", 0.0);
        double h = jnum(fr, "h", 0.0);
        char flags[64];
        flags[0] = '\0';
        if (json_is_false(json_object_get(el, "enabled"))) {
            strncat(flags, " disabled", sizeof(flags) - strlen(flags) - 1);
        }
        if (json_is_true(json_object_get(el, "focused"))) {
            strncat(flags, " focused", sizeof(flags) - strlen(flags) - 1);
        }
        if (json_is_true(json_object_get(el, "occluded"))) {
            strncat(flags, " occluded", sizeof(flags) - strlen(flags) - 1);
        }
        if (val[0] != '\0') {
            lb_push(
                body,
                "%s %s \"%s\" val=\"%s\" id=%s (%.0f,%.0f %.0fx%.0f)%s",
                ref,
                role,
                title,
                val,
                ident,
                x,
                y,
                w,
                h,
                flags);
        } else {
            lb_push(
                body,
                "%s %s \"%s\" id=%s (%.0f,%.0f %.0fx%.0f)%s",
                ref,
                role,
                title,
                ident,
                x,
                y,
                w,
                h,
                flags);
        }
    }
}

static void render_status_body(const json_t *data, LineBuf *body) {
    if (!data || !json_is_object(data)) {
        return;
    }
    const char *state = jstr(data, "state", NULL);
    const char *binary = jstr(data, "binary", NULL);
    json_int_t pid = jint(data, "pid", 0);
    const char *stage = jstr(data, "stage", NULL);
    if (state || binary || pid > 0) {
        lb_push(
            body,
            "session=%s state=%s pid=%lld stage=%s binary=%s",
            jstr(data, "session", jstr(data, "name", "default")),
            state ? state : "unknown",
            (long long)pid,
            stage ? stage : "layout",
            binary ? binary : "");
    }
    const json_t *gen = json_object_get(data, "generation");
    const json_t *actions = json_object_get(data, "actions");
    const json_t *events = json_object_get(data, "events");
    if (gen || actions || events) {
        lb_push(
            body,
            "gen=%lld actions=%lld events=%lld findings=%lld",
            (long long)jint(data, "generation", 0),
            (long long)jint(data, "actions", jint(data, "action_count", 0)),
            (long long)jint(data, "events", jint(data, "event_count", 0)),
            (long long)jint(data, "findings", jint(data, "finding_count", 0)));
    }
    const json_t *exit_info = json_object_get(data, "exit");
    if (!exit_info) {
        exit_info = json_object_get(data, "exit_info");
    }
    if (exit_info && json_is_object(exit_info)) {
        char buf[256];
        format_json_compact_value(exit_info, buf, sizeof(buf));
        lb_push(body, "exit: %s", buf);
    }
    const json_t *sessions = json_object_get(data, "sessions");
    if (sessions && json_is_array(sessions)) {
        size_t n = json_array_size(sessions);
        for (size_t i = 0; i < n; i++) {
            const json_t *s = json_array_get(sessions, i);
            if (!s || !json_is_object(s)) {
                continue;
            }
            lb_push(
                body,
                "session %s: state=%s pid=%lld stage=%s",
                jstr(s, "name", jstr(s, "session", "?")),
                jstr(s, "state", "?"),
                (long long)jint(s, "pid", 0),
                jstr(s, "stage", "layout"));
        }
    }
}

static void render_why_or_trace_body(const json_t *data, LineBuf *body) {
    if (!data || !json_is_object(data)) {
        return;
    }
    const json_t *list = json_object_get(data, "steps");
    if (!list || !json_is_array(list)) {
        list = json_object_get(data, "events");
    }
    if (!list || !json_is_array(list)) {
        list = json_object_get(data, "chain");
    }
    if (!list || !json_is_array(list)) {
        return;
    }
    size_t n = json_array_size(list);
    for (size_t i = 0; i < n; i++) {
        const json_t *ev = json_array_get(list, i);
        if (!ev || !json_is_object(ev)) {
            continue;
        }
        json_int_t seq = jint(ev, "seq", (json_int_t)(i + 1));
        const char *kind = jstr(ev, "kind", "event");
        const char *target = jstr(ev, "target_id", jstr(ev, "target", ""));
        const char *detail = jstr(ev, "detail", "");
        const char *loc = jstr(ev, "source_loc", "");
        json_int_t dur = jint(ev, "duration_us", -1);
        if (dur >= 0 && loc[0] != '\0') {
            lb_push(body, "#%lld +%lldus %s %s [%s] %s", (long long)seq, (long long)dur, kind, target, loc, detail);
        } else if (dur >= 0) {
            lb_push(body, "#%lld +%lldus %s %s %s", (long long)seq, (long long)dur, kind, target, detail);
        } else if (loc[0] != '\0') {
            lb_push(body, "#%lld %s %s [%s] %s", (long long)seq, kind, target, loc, detail);
        } else {
            lb_push(body, "#%lld %s %s %s", (long long)seq, kind, target, detail);
        }
    }
}

static void render_world_show_body(const json_t *data, LineBuf *body) {
    if (!data || !json_is_object(data)) {
        return;
    }
    const char *preset = jstr(data, "preset", NULL);
    if (preset) {
        lb_push(body, "world preset=%s", preset);
    }
    const json_t *clock_obj = json_object_get(data, "clock");
    if (clock_obj && json_is_object(clock_obj)) {
        json_int_t clock_ns = json_object_get(clock_obj, "virtual_ns")
            ? jint(clock_obj, "virtual_ns", 0)
            : jint(clock_obj, "now_ns", 0);
        lb_push(
            body,
            "clock: virtual_ns=%lld frozen=%s",
            (long long)clock_ns,
            json_is_true(json_object_get(clock_obj, "frozen")) ? "true" : "false");
    }
    const json_t *endpoints = json_object_get(data, "endpoints");
    if (endpoints && json_is_object(endpoints)) {
        lb_push(body, "endpoints: %zu configured", json_object_size(endpoints));
    } else if (endpoints && json_is_array(endpoints)) {
        lb_push(body, "endpoints: %zu configured", json_array_size(endpoints));
    }
    const json_t *rules = json_object_get(data, "rules");
    if (rules && json_is_array(rules)) {
        lb_push(body, "rules: %zu active", json_array_size(rules));
    }
    const json_t *holds = json_object_get(data, "holds");
    if (holds && json_is_array(holds)) {
        lb_push(body, "holds: %zu active", json_array_size(holds));
    } else if (holds && json_is_object(holds)) {
        lb_push(body, "holds: %zu active", json_object_size(holds));
    }
    const json_t *truth = json_object_get(data, "ground_truth");
    if (truth && json_is_object(truth) && json_object_size(truth) > 0) {
        char buf[384];
        format_json_compact_value(truth, buf, sizeof(buf));
        lb_push(body, "truth: %s", buf);
    }
}

static void render_verify_body(const json_t *data, LineBuf *body) {
    if (!data || !json_is_object(data)) {
        return;
    }
    const json_t *checks = json_object_get(data, "checks");
    if (!checks || !json_is_array(checks)) {
        checks = json_object_get(data, "results");
    }
    if (checks && json_is_array(checks)) {
        size_t n = json_array_size(checks);
        for (size_t i = 0; i < n; i++) {
            const json_t *c = json_array_get(checks, i);
            if (!c || !json_is_object(c)) {
                continue;
            }
            bool cok = json_is_true(json_object_get(c, "ok"));
            const char *path = jstr(c, "path", jstr(c, "name", "?"));
            const char *msg = jstr(c, "summary", jstr(c, "message", ""));
            lb_push(body, "check %s: %s %s", cok ? "PASS" : "FAIL", path, msg);
        }
    }
    const json_t *passed = json_object_get(data, "passed");
    const json_t *failed = json_object_get(data, "failed");
    if (passed || failed) {
        lb_push(
            body,
            "verify summary: passed=%lld failed=%lld",
            (long long)jint(data, "passed", 0),
            (long long)jint(data, "failed", 0));
    }
}

static void render_generic_data_body(const char *cmd, const json_t *data, LineBuf *body) {
    if (!data || !json_is_object(data)) {
        return;
    }
    const json_t *frame = json_object_get(data, "frame");
    if (frame && json_is_object(frame)) {
        const char *fpath = jstr(frame, "path", "");
        if (fpath[0] != '\0') {
            lb_push(
                body,
                "frame: %s (%lldx%lld @%.1fx rev=%lld)",
                fpath,
                (long long)jint(frame, "width", 0),
                (long long)jint(frame, "height", 0),
                jnum(frame, "backing_scale", 1.0),
                (long long)jint(frame, "image_rev", 0));
        }
    }
    const char *path = jstr(data, "path", jstr(data, "out", NULL));
    if (path && path[0] != '\0') {
        lb_push(body, "artifact: %s", path);
    }
    if (strcmp(cmd, "diff") == 0) {
        if (json_object_get(data, "changed_pixel_ratio") || json_object_get(data, "local_ssim")) {
            char line[384];
            size_t pos = 0;
            pos += (size_t)snprintf(
                line + pos,
                sizeof(line) - pos,
                "diff: changed=%.4f",
                jnum(data, "changed_pixel_ratio", 0.0));
            if (json_object_get(data, "local_ssim") && pos < sizeof(line)) {
                pos += (size_t)snprintf(
                    line + pos,
                    sizeof(line) - pos,
                    " ssim=%.4f",
                    jnum(data, "local_ssim", 0.0));
            }
            if (json_object_get(data, "oklab_delta_e") && pos < sizeof(line)) {
                pos += (size_t)snprintf(
                    line + pos,
                    sizeof(line) - pos,
                    " delta_e=%.4f",
                    jnum(data, "oklab_delta_e", 0.0));
            }
            if (json_object_get(data, "flash_score") && pos < sizeof(line)) {
                pos += (size_t)snprintf(
                    line + pos,
                    sizeof(line) - pos,
                    " flash=%.4f",
                    jnum(data, "flash_score", 0.0));
            }
            const json_t *unv = json_object_get(data, "unverified");
            if (unv && json_is_array(unv) && json_array_size(unv) > 0 && pos < sizeof(line)) {
                char ubuf[160];
                ubuf[0] = '\0';
                size_t upos = 0;
                size_t un = json_array_size(unv);
                for (size_t i = 0; i < un; i++) {
                    const char *s = json_string_value(json_array_get(unv, i));
                    if (!s || s[0] == '\0') {
                        continue;
                    }
                    int wn = snprintf(
                        ubuf + upos,
                        sizeof(ubuf) - upos,
                        "%s%s",
                        upos > 0 ? "," : "",
                        s);
                    if (wn < 0 || (size_t)wn >= sizeof(ubuf) - upos) {
                        break;
                    }
                    upos += (size_t)wn;
                }
                if (upos > 0) {
                    snprintf(line + pos, sizeof(line) - pos, " unavailable=[%s]", ubuf);
                }
            }
            lb_push(body, "%s", line);
        }
    } else if (strcmp(cmd, "measure") == 0) {
        if (json_object_get(data, "distance") || json_object_get(data, "dx")) {
            lb_push(
                body,
                "measure: dx=%.1f dy=%.1f dist=%.1f",
                jnum(data, "dx", 0.0),
                jnum(data, "dy", 0.0),
                jnum(data, "distance", 0.0));
        }
    } else if (strcmp(cmd, "do") == 0) {
        if (json_object_get(data, "executed") || json_object_get(data, "total")) {
            lb_push(
                body,
                "batch: executed=%lld failed=%lld total=%lld",
                (long long)jint(data, "executed", 0),
                (long long)jint(data, "failed", 0),
                (long long)jint(data, "total", 0));
        }
    } else if (strcmp(cmd, "keep") == 0) {
        const json_t *steps = json_object_get(data, "step_count");
        if (steps && json_is_integer(steps)) {
            lb_push(body, "promoted steps=%lld", (long long)json_integer_value(steps));
        }
    }
}

static void render_stale_diffs(const json_t *data, LineBuf *body) {
    if (!data || !json_is_object(data)) {
        return;
    }
    const json_t *stale = json_object_get(data, "stale_diffs");
    if (!stale) {
        return;
    }
    if (json_is_array(stale)) {
        size_t n = json_array_size(stale);
        for (size_t i = 0; i < n; i++) {
            const json_t *item = json_array_get(stale, i);
            if (!item || !json_is_object(item)) {
                continue;
            }
            char tb[128];
            char cb[128];
            const json_t *tv = json_object_get(item, "truth");
            const json_t *cv = json_object_get(item, "cache");
            if (!cv) {
                cv = json_object_get(item, "observed");
            }
            format_json_compact_value(tv, tb, sizeof(tb));
            format_json_compact_value(cv, cb, sizeof(cb));
            lb_push(
                body,
                "WARN world truth!=cache: %s truth=%s cache=%s",
                jstr(item, "key", "?"),
                tb,
                cb);
        }
    } else if (json_is_object(stale)) {
        const char *k = NULL;
        json_t *v = NULL;
        json_object_foreach((json_t *)stale, k, v) {
            char buf[256];
            format_json_compact_value(v, buf, sizeof(buf));
            lb_push(body, "WARN world truth!=cache: %s %s", k, buf);
        }
    }
}

int scry_cli_render_receipt(const json_t *response, bool json_output, bool verbose) {
    if (!response || !json_is_object(response)) {
        if (json_output) {
            fputs("{\"v\":1,\"id\":0,\"ok\":false,\"error\":{\"code\":\"INVALID_RESPONSE\",\"message\":\"empty response\"},\"result\":null}\n", stdout);
        } else {
            fputs("FAIL invalid daemon response\n", stdout);
        }
        return 1;
    }

    bool ok = json_is_true(json_object_get(response, "ok"));
    const json_t *err_obj = json_object_get(response, "error");
    const json_t *res = json_object_get(response, "result");
    const json_t *findings = (res && json_is_object(res)) ? json_object_get(res, "findings") : NULL;
    bool has_fail_finding = false;
    if (findings && json_is_array(findings)) {
        size_t fn = json_array_size(findings);
        for (size_t i = 0; i < fn; i++) {
            if (finding_is_fail(json_array_get(findings, i))) {
                has_fail_finding = true;
                break;
            }
        }
    }
    int exit_code = (ok && !has_fail_finding) ? 0 : 1;

    if (json_output) {
        char *dumped = json_dumps(response, JSON_INDENT(2));
        if (dumped) {
            fputs(dumped, stdout);
            fputc('\n', stdout);
            free(dumped);
        }
        return exit_code;
    }

    const char *cmd = jstr(res, "cmd", "");
    const char *summary = jstr(res, "summary", "");
    const char *err_code = jstr(err_obj, "code", "");
    const char *err_msg = jstr(err_obj, "message", "");
    json_int_t action_id = jint(res, "action_id", 0);
    json_int_t generation = jint(res, "generation", 0);
    json_int_t duration_us = jint(res, "duration_us", 0);

    const char *headline = summary;
    if (!headline || headline[0] == '\0') {
        if (!ok && err_msg[0] != '\0') {
            headline = err_msg;
        } else if (!ok && err_code[0] != '\0') {
            headline = err_code;
        } else if (cmd[0] != '\0') {
            headline = cmd;
        } else {
            headline = ok ? "done" : "failed";
        }
    }

    char header[512];
    snprintf(
        header,
        sizeof(header),
        "%s %s · %lldus · action #%lld · gen %lld",
        (exit_code == 0) ? "OK" : "FAIL",
        headline,
        (long long)duration_us,
        (long long)action_id,
        (long long)generation);
    sanitize_single_line(header);

    LineBuf body = {0};

    if (!ok && err_msg[0] != '\0' && strcmp(err_msg, headline) != 0) {
        if (err_code[0] != '\0') {
            lb_push(&body, "error: [%s] %s", err_code, err_msg);
        } else {
            lb_push(&body, "error: %s", err_msg);
        }
    }

    const json_t *deltas = (res && json_is_object(res)) ? json_object_get(res, "deltas") : NULL;
    const json_t *data = (res && json_is_object(res)) ? json_object_get(res, "data") : NULL;
    const json_t *fidelity = (res && json_is_object(res)) ? json_object_get(res, "fidelity") : NULL;
    bool is_verdict = (strcmp(cmd, "verdict") == 0);

    if (is_verdict) {
        render_verdict_body(data, fidelity, &body);
    }

    if (findings && json_is_array(findings)) {
        size_t fn = json_array_size(findings);
        for (int pass = 0; pass < 2; pass++) {
            for (size_t i = 0; i < fn; i++) {
                const json_t *f = json_array_get(findings, i);
                if (!f || !json_is_object(f)) {
                    continue;
                }
                const char *sev = severity_upper(f);
                bool is_fail = (strcmp(sev, "FAIL") == 0);
                if ((pass == 0 && !is_fail) || (pass == 1 && is_fail)) {
                    continue;
                }
                const char *code = jstr(f, "code", "DEFECT");
                const char *target = jstr(f, "target_id", "");
                const char *loc = jstr(f, "source_loc", "");
                const char *fsum = jstr(f, "summary", "");
                const char *evp = jstr(f, "evidence_path", "");
                if (loc[0] != '\0') {
                    lb_push(&body, "%s %s %s [%s] %s", sev, code, target[0] ? target : "-", loc, fsum);
                } else {
                    lb_push(&body, "%s %s %s %s", sev, code, target[0] ? target : "-", fsum);
                }
                if (evp[0] != '\0') {
                    lb_push(&body, "  evidence: %s", evp);
                }
            }
        }
    }

    if (deltas && json_is_array(deltas)) {
        size_t dn = json_array_size(deltas);
        for (size_t i = 0; i < dn; i++) {
            const json_t *d = json_array_get(deltas, i);
            if (!d || !json_is_object(d)) {
                continue;
            }
            const char *target = jstr(d, "ref", "");
            if (target[0] == '\0') {
                target = jstr(d, "locator", "?");
            }
            const char *field = jstr(d, "field", "value");
            char before_buf[256];
            char after_buf[256];
            format_json_compact_value(json_object_get(d, "before"), before_buf, sizeof(before_buf));
            format_json_compact_value(json_object_get(d, "after"), after_buf, sizeof(after_buf));
            lb_push(&body, "delta: %s %s %s -> %s", target, field, before_buf, after_buf);
        }
    }

    render_stale_diffs(data, &body);

    if (is_verdict) {
    } else if (strcmp(cmd, "see") == 0) {
        render_see_body(data, &body);
    } else if (strcmp(cmd, "status") == 0) {
        render_status_body(data, &body);
    } else if (strcmp(cmd, "why") == 0 || strcmp(cmd, "trace") == 0) {
        render_why_or_trace_body(data, &body);
    } else if (strcmp(cmd, "world.show") == 0) {
        render_world_show_body(data, &body);
    } else if (strcmp(cmd, "verify") == 0) {
        render_verify_body(data, &body);
    } else {
        render_generic_data_body(cmd, data, &body);
    }

    char stamp[256];
    char ver_caps[256];
    char unver_caps[256];
    format_fidelity_footer(
        fidelity,
        stamp,
        sizeof(stamp),
        ver_caps,
        sizeof(ver_caps),
        unver_caps,
        sizeof(unver_caps));
    sanitize_single_line(stamp);
    sanitize_single_line(ver_caps);
    sanitize_single_line(unver_caps);

    puts(header);

    const size_t reserved_lines = 4u;
    const size_t max_body = (SCRY_MAX_RECEIPT_LINES > reserved_lines)
        ? (SCRY_MAX_RECEIPT_LINES - reserved_lines)
        : 0u;

    if (verbose || body.count <= max_body) {
        for (size_t i = 0; i < body.count; i++) {
            puts(body.items[i]);
        }
    } else {
        size_t show = (max_body > 0) ? (max_body - 1u) : 0u;
        for (size_t i = 0; i < show; i++) {
            puts(body.items[i]);
        }
        size_t omitted = body.count - show;
        printf("... (+%zu more lines; use scry trace or --json)\n", omitted);
    }

    printf("%s\n", stamp);
    printf("verified=[%s]\n", ver_caps);
    printf("unverified=[%s]\n", unver_caps);

    lb_free(&body);
    return exit_code;
}
