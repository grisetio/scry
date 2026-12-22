#define _DARWIN_C_SOURCE

#include "cli.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char *resolve_caller_path(
    const char *path,
    bool bare_is_path,
    char *buf,
    size_t buf_size) {
    if (!path || path[0] == '\0' || path[0] == '/') {
        return path;
    }
    if (!bare_is_path && strchr(path, '/') == NULL) {
        return path;
    }
    char cwd[SCRY_MAX_PATH];
    if (!getcwd(cwd, sizeof(cwd))) {
        return path;
    }
    int n = snprintf(buf, buf_size, "%s/%s", cwd, path);
    if (n < 0 || (size_t)n >= buf_size) {
        return path;
    }
    return buf;
}

static void set_err(char *buf, size_t size, const char *fmt, ...) {
    if (!buf || size == 0) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, size, fmt, ap);
    va_end(ap);
}

static bool match_flag(const char *arg, const char *name, const char **out_inline) {
    size_t n = strlen(name);
    if (strcmp(arg, name) == 0) {
        if (out_inline) {
            *out_inline = NULL;
        }
        return true;
    }
    if (strncmp(arg, name, n) == 0 && arg[n] == '=') {
        if (out_inline) {
            *out_inline = arg + n + 1;
        }
        return true;
    }
    return false;
}

static int take_val(
    int argc,
    char **argv,
    int *idx,
    const char *inline_val,
    const char *flag_name,
    const char **out_val,
    char *err,
    size_t err_size) {
    if (inline_val) {
        *out_val = inline_val;
        return 0;
    }
    if (*idx + 1 >= argc) {
        set_err(err, err_size, "missing value for %s", flag_name);
        return -1;
    }
    *idx += 1;
    *out_val = argv[*idx];
    return 0;
}

static int parse_i64(const char *s, int64_t *out) {
    if (!s || s[0] == '\0') {
        return -1;
    }
    errno = 0;
    char *end = NULL;
    long long v = strtoll(s, &end, 10);
    if (errno != 0 || !end || *end != '\0') {
        return -1;
    }
    *out = (int64_t)v;
    return 0;
}

static int parse_f64(const char *s, double *out) {
    if (!s || s[0] == '\0') {
        return -1;
    }
    errno = 0;
    char *end = NULL;
    double v = strtod(s, &end);
    if (errno != 0 || !end || *end != '\0' || !isfinite(v)) {
        return -1;
    }
    *out = v;
    return 0;
}

static int parse_pair_f64(const char *s, double *out_a, double *out_b) {
    if (!s) {
        return -1;
    }
    const char *comma = strchr(s, ',');
    if (!comma || strchr(comma + 1, ',') != NULL) {
        return -1;
    }
    size_t len_a = (size_t)(comma - s);
    if (len_a == 0 || len_a >= 128) {
        return -1;
    }
    char buf_a[128];
    memcpy(buf_a, s, len_a);
    buf_a[len_a] = '\0';
    if (parse_f64(buf_a, out_a) != 0 || parse_f64(comma + 1, out_b) != 0) {
        return -1;
    }
    return 0;
}

static json_t *split_csv(const char *s) {
    json_t *arr = json_array();
    if (!arr || !s || s[0] == '\0') {
        return arr;
    }
    const char *p = s;
    while (*p != '\0') {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        while (len > 0 && isspace((unsigned char)*p)) {
            p++;
            len--;
        }
        while (len > 0 && isspace((unsigned char)p[len - 1])) {
            len--;
        }
        if (len > 0) {
            json_array_append_new(arr, json_stringn(p, len));
        }
        if (!comma) {
            break;
        }
        p = comma + 1;
    }
    return arr;
}

static int parse_duration_ns(const char *spec, uint64_t *out_ns) {
    if (!spec || spec[0] == '\0' || !out_ns) {
        return -1;
    }
    const char *p = spec;
    if (*p == '+') {
        p++;
    }
    if (*p == '\0' || *p == '-') {
        return -1;
    }
    errno = 0;
    char *end = NULL;
    double val = strtod(p, &end);
    if (errno != 0 || end == p || !isfinite(val) || val < 0.0) {
        return -1;
    }
    double mult = 0.0;
    if (strcmp(end, "ns") == 0) {
        mult = 1.0;
    } else if (strcmp(end, "us") == 0) {
        mult = 1000.0;
    } else if (strcmp(end, "ms") == 0) {
        mult = 1000000.0;
    } else if (strcmp(end, "s") == 0) {
        mult = 1000000000.0;
    } else if (strcmp(end, "m") == 0) {
        mult = 60000000000.0;
    } else {
        return -1;
    }
    double total = val * mult;
    if (!isfinite(total) || total > (double)UINT64_MAX) {
        return -1;
    }
    *out_ns = (uint64_t)(total + 0.5);
    return 0;
}

static bool valid_stage(const char *s) {
    return s && (strcmp(s, "layout") == 0 || strcmp(s, "glass") == 0);
}

static bool valid_host(const char *s) {
    return s && (strcmp(s, "vm") == 0 || strcmp(s, "local") == 0);
}

static bool valid_sandbox(const char *s) {
    return s && (strcmp(s, "deny-default") == 0 || strcmp(s, "observe") == 0);
}

static int parse_auth_flag(
    int argc,
    char **argv,
    int *idx,
    json_t *args,
    bool *handled,
    char *err,
    size_t err_size) {
    const char *arg = argv[*idx];
    const char *inl = NULL;
    const char *val = NULL;
    *handled = true;
    if (match_flag(arg, "--auth-token", NULL)) {
        set_err(err, err_size, "--auth-token is not supported; pass --auth-token-fd N or set %s", SCRY_ENV_GLASS_AUTH_TOKEN);
        return -1;
    }
    if (match_flag(arg, "--auth-token-fd", &inl)) {
        int64_t fd = -1;
        if (take_val(argc, argv, idx, inl, "--auth-token-fd", &val, err, err_size) != 0) {
            return -1;
        }
        if (parse_i64(val, &fd) != 0 || fd < 0 || fd > INT_MAX) {
            set_err(err, err_size, "invalid --auth-token-fd '%s'", val);
            return -1;
        }
        json_object_set_new(args, "auth_token_fd", json_integer(fd));
        return 0;
    }
    if (strcmp(arg, "--non-interactive") == 0) {
        json_object_set_new(args, "non_interactive", json_true());
        return 0;
    }
    if (match_flag(arg, "--auth-wait-ms", &inl)) {
        int64_t ms = 0;
        if (take_val(argc, argv, idx, inl, "--auth-wait-ms", &val, err, err_size) != 0) {
            return -1;
        }
        if (parse_i64(val, &ms) != 0 || ms < 0 || (uint64_t)ms > SCRY_GLASS_HOST_MAX_TTL_MS) {
            set_err(err, err_size, "invalid --auth-wait-ms '%s'", val);
            return -1;
        }
        json_object_set_new(args, "auth_wait_ms", json_integer(ms));
        return 0;
    }
    *handled = false;
    return 0;
}

static int parse_action_selector(const char *arg, json_t *args, char *err, size_t err_size) {
    if (!arg || strcmp(arg, "last") == 0) {
        json_object_set_new(args, "action", json_string("last"));
        if (arg) {
            json_object_set_new(args, "selector_explicit", json_true());
        }
        return 0;
    }
    int64_t id = 0;
    if (parse_i64(arg, &id) != 0 || id < 0) {
        set_err(err, err_size, "invalid action id '%s' (expected integer or 'last')", arg);
        return -1;
    }
    json_object_set_new(args, "action", json_string(arg));
    json_object_set_new(args, "action_id", json_integer(id));
    return 0;
}

static int parse_open(int argc, char **argv, json_t *args, char *err, size_t err_size) {
    const char *binary = NULL;
    const char *stage = "layout";
    const char *host = NULL;
    const char *world = NULL;
    const char *session = NULL;
    const char *probe_dylib = NULL;
    const char *sandbox = "deny-default";
    bool has_ttl = false;
    int64_t ttl_ms = 0;
    bool has_hs = false;
    int64_t hs_ms = 0;
    json_t *target_argv = json_array();
    json_t *target_env = json_object();
    if (!target_argv || !target_env) {
        json_decref(target_argv);
        json_decref(target_env);
        set_err(err, err_size, "out of memory");
        return -1;
    }
    bool after_dd = false;
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (after_dd) {
            json_array_append_new(target_argv, json_string(arg));
            continue;
        }
        if (strcmp(arg, "--") == 0) {
            after_dd = true;
            continue;
        }
        const char *val = NULL;
        const char *inl = NULL;
        bool auth_handled = false;
        if (parse_auth_flag(argc, argv, &i, args, &auth_handled, err, err_size) != 0) {
            goto fail;
        }
        if (auth_handled) {
            continue;
        }
        if (match_flag(arg, "--stage", &inl)) {
            if (take_val(argc, argv, &i, inl, "--stage", &val, err, err_size) != 0) {
                goto fail;
            }
            if (!valid_stage(val)) {
                set_err(err, err_size, "invalid --stage '%s' (expected layout|glass)", val);
                goto fail;
            }
            stage = val;
        } else if (match_flag(arg, "--host", &inl)) {
            if (take_val(argc, argv, &i, inl, "--host", &val, err, err_size) != 0) {
                goto fail;
            }
            if (!valid_host(val)) {
                set_err(err, err_size, "invalid --host '%s' (expected vm|local)", val);
                goto fail;
            }
            host = val;
        } else if (match_flag(arg, "--world", &inl)) {
            if (take_val(argc, argv, &i, inl, "--world", &val, err, err_size) != 0) {
                goto fail;
            }
            world = val;
        } else if (match_flag(arg, "--session", &inl)) {
            if (take_val(argc, argv, &i, inl, "--session", &val, err, err_size) != 0) {
                goto fail;
            }
            session = val;
        } else if (match_flag(arg, "--probe-dylib", &inl)) {
            if (take_val(argc, argv, &i, inl, "--probe-dylib", &val, err, err_size) != 0) {
                goto fail;
            }
            probe_dylib = val;
        } else if (match_flag(arg, "--env", &inl)) {
            if (take_val(argc, argv, &i, inl, "--env", &val, err, err_size) != 0) {
                goto fail;
            }
            const char *eqs = strchr(val, '=');
            if (!eqs || eqs == val) {
                set_err(err, err_size, "invalid --env '%s' (expected NAME=VALUE)", val);
                goto fail;
            }
            char name[256];
            size_t name_len = (size_t)(eqs - val);
            if (name_len >= sizeof(name)) {
                set_err(err, err_size, "--env name too long");
                goto fail;
            }
            memcpy(name, val, name_len);
            name[name_len] = '\0';
            json_object_set_new(target_env, name, json_string(eqs + 1));
        } else if (match_flag(arg, "--ttl-ms", &inl)) {
            if (take_val(argc, argv, &i, inl, "--ttl-ms", &val, err, err_size) != 0) {
                goto fail;
            }
            if (parse_i64(val, &ttl_ms) != 0 || ttl_ms < 0) {
                set_err(err, err_size, "invalid --ttl-ms '%s'", val);
                goto fail;
            }
            has_ttl = true;
        } else if (match_flag(arg, "--sandbox", &inl)) {
            if (take_val(argc, argv, &i, inl, "--sandbox", &val, err, err_size) != 0) {
                goto fail;
            }
            if (!valid_sandbox(val)) {
                set_err(err, err_size, "invalid --sandbox '%s' (expected deny-default|observe)", val);
                goto fail;
            }
            sandbox = val;
        } else if (match_flag(arg, "--handshake-timeout-ms", &inl)) {
            if (take_val(argc, argv, &i, inl, "--handshake-timeout-ms", &val, err, err_size) != 0) {
                goto fail;
            }
            if (parse_i64(val, &hs_ms) != 0 || hs_ms <= 0) {
                set_err(err, err_size, "invalid --handshake-timeout-ms '%s'", val);
                goto fail;
            }
            has_hs = true;
        } else if (arg[0] == '-') {
            set_err(err, err_size, "unknown option '%s' for open", arg);
            goto fail;
        } else if (!binary) {
            binary = arg;
        } else {
            set_err(err, err_size, "unexpected positional argument '%s' for open (use -- for target args)", arg);
            goto fail;
        }
    }
    if (!binary || binary[0] == '\0') {
        set_err(err, err_size, "open requires <binary>");
        goto fail;
    }
    if (!host) {
        host = (strcmp(stage, "glass") == 0) ? "vm" : "local";
    }
    char bin_buf[SCRY_MAX_PATH];
    char world_buf[SCRY_MAX_PATH];
    char dylib_buf[SCRY_MAX_PATH];
    json_object_set_new(
        args,
        "binary",
        json_string(resolve_caller_path(binary, false, bin_buf, sizeof(bin_buf))));
    json_object_set_new(args, "stage", json_string(stage));
    json_object_set_new(args, "host", json_string(host));
    json_object_set_new(args, "sandbox", json_string(sandbox));
    json_object_set_new(args, "sandbox_mode", json_string(sandbox));
    json_object_set_new(args, "argv", target_argv);
    if (world) {
        json_object_set_new(
            args,
            "world",
            json_string(resolve_caller_path(world, true, world_buf, sizeof(world_buf))));
    }
    if (session) {
        json_object_set_new(args, "session", json_string(session));
    }
    if (!probe_dylib) {
        const char *env_dylib = getenv(SCRY_ENV_PROBE_DYLIB);
        if (env_dylib && env_dylib[0]) {
            probe_dylib = env_dylib;
        }
    }
    if (probe_dylib) {
        json_object_set_new(
            args,
            "probe_dylib",
            json_string(strcmp(probe_dylib, SCRY_PROBE_DYLIB_NONE) == 0 ?
                            SCRY_PROBE_DYLIB_NONE :
                            resolve_caller_path(probe_dylib, true, dylib_buf, sizeof(dylib_buf))));
    }
    if (json_object_size(target_env)) {
        json_object_set_new(args, "env", target_env);
    } else {
        json_decref(target_env);
    }
    target_env = NULL;
    if (has_ttl) {
        json_object_set_new(args, "ttl_ms", json_integer(ttl_ms));
    }
    if (has_hs) {
        json_object_set_new(args, "handshake_timeout_ms", json_integer(hs_ms));
    }
    return 0;

fail:
    json_decref(target_argv);
    json_decref(target_env);
    return -1;
}

static int parse_reload(int argc, char **argv, json_t *args, char *err, size_t err_size) {
    const char *build_cmd = NULL;
    bool replay = false;
    for (int i = 1; i < argc; i++) {
        const char *inl = NULL;
        const char *val = NULL;
        if (match_flag(argv[i], "--build", &inl)) {
            if (take_val(argc, argv, &i, inl, "--build", &val, err, err_size) != 0) {
                return -1;
            }
            build_cmd = val;
        } else if (strcmp(argv[i], "--replay") == 0) {
            replay = true;
        } else {
            set_err(err, err_size, "unknown argument '%s' for reload", argv[i]);
            return -1;
        }
    }
    if (build_cmd) {
        json_object_set_new(args, "build", json_string(build_cmd));
    }
    json_object_set_new(args, "replay", json_boolean(replay));
    return 0;
}

static int parse_stage(int argc, char **argv, json_t *args, char *err, size_t err_size) {
    const char *stage = NULL;
    const char *host = NULL;
    for (int i = 1; i < argc; i++) {
        const char *inl = NULL;
        const char *val = NULL;
        bool auth_handled = false;
        if (parse_auth_flag(argc, argv, &i, args, &auth_handled, err, err_size) != 0) {
            return -1;
        }
        if (auth_handled) {
            continue;
        }
        if (match_flag(argv[i], "--host", &inl)) {
            if (take_val(argc, argv, &i, inl, "--host", &val, err, err_size) != 0) {
                return -1;
            }
            if (!valid_host(val)) {
                set_err(err, err_size, "invalid --host '%s' (expected vm|local)", val);
                return -1;
            }
            host = val;
        } else if (argv[i][0] == '-') {
            set_err(err, err_size, "unknown option '%s' for stage", argv[i]);
            return -1;
        } else if (!stage) {
            stage = argv[i];
        } else {
            set_err(err, err_size, "unexpected argument '%s' for stage", argv[i]);
            return -1;
        }
    }
    if (!valid_stage(stage)) {
        set_err(err, err_size, "stage requires layout|glass");
        return -1;
    }
    if (!host) {
        host = (strcmp(stage, "glass") == 0) ? "vm" : "local";
    }
    json_object_set_new(args, "stage", json_string(stage));
    json_object_set_new(args, "host", json_string(host));
    return 0;
}

static int parse_close(int argc, char **argv, json_t *args, char *err, size_t err_size) {
    bool all = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--all") == 0) {
            all = true;
        } else {
            set_err(err, err_size, "unknown argument '%s' for close", argv[i]);
            return -1;
        }
    }
    json_object_set_new(args, "all", json_boolean(all));
    return 0;
}

static int parse_no_args(const char *verb, int argc, char **argv, char *err, size_t err_size) {
    if (argc > 1) {
        set_err(err, err_size, "unexpected argument '%s' for %s", argv[1], verb);
        return -1;
    }
    return 0;
}

static int parse_see(int argc, char **argv, json_t *args, char *err, size_t err_size) {
    const char *ref = NULL;
    bool interactive = false;
    bool diff = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-i") == 0 || strcmp(argv[i], "--interactive") == 0) {
            interactive = true;
        } else if (strcmp(argv[i], "--diff") == 0) {
            diff = true;
        } else if (argv[i][0] == '-') {
            set_err(err, err_size, "unknown option '%s' for see", argv[i]);
            return -1;
        } else if (!ref) {
            ref = argv[i];
        } else {
            set_err(err, err_size, "unexpected argument '%s' for see", argv[i]);
            return -1;
        }
    }
    if (ref) {
        json_object_set_new(args, "ref", json_string(ref));
    }
    json_object_set_new(args, "interactive", json_boolean(interactive));
    json_object_set_new(args, "diff", json_boolean(diff));
    return 0;
}

static int parse_look(int argc, char **argv, json_t *args, char *err, size_t err_size) {
    const char *ref = NULL;
    const char *out_path = NULL;
    bool annotate = false;
    bool raw = false;
    for (int i = 1; i < argc; i++) {
        const char *inl = NULL;
        const char *val = NULL;
        if (strcmp(argv[i], "--annotate") == 0) {
            annotate = true;
        } else if (strcmp(argv[i], "--raw") == 0) {
            raw = true;
        } else if (match_flag(argv[i], "--out", &inl)) {
            if (take_val(argc, argv, &i, inl, "--out", &val, err, err_size) != 0) {
                return -1;
            }
            out_path = val;
        } else if (argv[i][0] == '-') {
            set_err(err, err_size, "unknown option '%s' for look", argv[i]);
            return -1;
        } else if (!ref) {
            ref = argv[i];
        } else {
            set_err(err, err_size, "unexpected argument '%s' for look", argv[i]);
            return -1;
        }
    }
    if (ref) {
        json_object_set_new(args, "ref", json_string(ref));
    }
    if (out_path) {
        char out_buf[SCRY_MAX_PATH];
        json_object_set_new(
            args,
            "out",
            json_string(resolve_caller_path(out_path, true, out_buf, sizeof(out_buf))));
    }
    json_object_set_new(args, "annotate", json_boolean(annotate));
    json_object_set_new(args, "raw", json_boolean(raw));
    return 0;
}

static int parse_film(int argc, char **argv, json_t *args, char *err, size_t err_size) {
    const char *action = NULL;
    const char *stage = NULL;
    const char *world = NULL;
    bool live = false;
    int64_t duration_ms = -1;
    for (int i = 1; i < argc; i++) {
        const char *inl = NULL;
        const char *val = NULL;
        if (strcmp(argv[i], "--live") == 0) {
            live = true;
        } else if (match_flag(argv[i], "--duration-ms", &inl)) {
            if (take_val(argc, argv, &i, inl, "--duration-ms", &val, err, err_size) != 0) {
                return -1;
            }
            if (parse_i64(val, &duration_ms) != 0 || duration_ms < 0 || duration_ms > 10000) {
                set_err(err, err_size, "invalid --duration-ms '%s' (expected 0..10000)", val);
                return -1;
            }
        } else if (match_flag(argv[i], "--stage", &inl)) {
            if (take_val(argc, argv, &i, inl, "--stage", &val, err, err_size) != 0) {
                return -1;
            }
            if (!valid_stage(val)) {
                set_err(err, err_size, "invalid --stage '%s' (expected layout|glass)", val);
                return -1;
            }
            stage = val;
        } else if (match_flag(argv[i], "--world", &inl)) {
            if (take_val(argc, argv, &i, inl, "--world", &val, err, err_size) != 0) {
                return -1;
            }
            world = val;
        } else if (argv[i][0] == '-') {
            set_err(err, err_size, "unknown option '%s' for film", argv[i]);
            return -1;
        } else if (!action) {
            action = argv[i];
        } else {
            set_err(err, err_size, "unexpected argument '%s' for film", argv[i]);
            return -1;
        }
    }
    if (live && (action || stage || world)) {
        set_err(err, err_size, "film --live captures a fresh burst; it cannot take an action id, --stage or --world");
        return -1;
    }
    if (duration_ms >= 0 && !live) {
        set_err(err, err_size, "film --duration-ms requires --live");
        return -1;
    }
    if (parse_action_selector(action, args, err, err_size) != 0) {
        return -1;
    }
    if (live) {
        json_object_set_new(args, "live", json_true());
    }
    if (duration_ms >= 0) {
        json_object_set_new(args, "duration_ms", json_integer(duration_ms));
    }
    if (stage) {
        json_object_set_new(args, "stage", json_string(stage));
    }
    if (world) {
        char world_buf[SCRY_MAX_PATH];
        json_object_set_new(
            args,
            "world",
            json_string(resolve_caller_path(world, true, world_buf, sizeof(world_buf))));
    }
    return 0;
}

static int parse_zoom(int argc, char **argv, json_t *args, char *err, size_t err_size) {
    const char *ref = NULL;
    int64_t scale = 4;
    bool grid = false;
    for (int i = 1; i < argc; i++) {
        const char *inl = NULL;
        const char *val = NULL;
        if (match_flag(argv[i], "--scale", &inl)) {
            if (take_val(argc, argv, &i, inl, "--scale", &val, err, err_size) != 0) {
                return -1;
            }
            if (parse_i64(val, &scale) != 0 || (scale != 4 && scale != 8)) {
                set_err(err, err_size, "invalid --scale '%s' (expected 4 or 8)", val);
                return -1;
            }
        } else if (strcmp(argv[i], "--grid") == 0) {
            grid = true;
        } else if (argv[i][0] == '-') {
            set_err(err, err_size, "unknown option '%s' for zoom", argv[i]);
            return -1;
        } else if (!ref) {
            ref = argv[i];
        } else {
            set_err(err, err_size, "unexpected argument '%s' for zoom", argv[i]);
            return -1;
        }
    }
    if (!ref) {
        set_err(err, err_size, "zoom requires @REF");
        return -1;
    }
    json_object_set_new(args, "ref", json_string(ref));
    json_object_set_new(args, "scale", json_integer(scale));
    json_object_set_new(args, "grid", json_boolean(grid));
    return 0;
}

static int parse_diff(int argc, char **argv, json_t *args, char *err, size_t err_size) {
    if (argc != 3) {
        set_err(err, err_size, "diff requires <imgA> <imgB>");
        return -1;
    }
    char a_buf[SCRY_MAX_PATH];
    char b_buf[SCRY_MAX_PATH];
    json_object_set_new(args, "a", json_string(resolve_caller_path(argv[1], true, a_buf, sizeof(a_buf))));
    json_object_set_new(args, "b", json_string(resolve_caller_path(argv[2], true, b_buf, sizeof(b_buf))));
    return 0;
}

static int parse_matrix(int argc, char **argv, json_t *args, char *err, size_t err_size) {
    const char *axes = NULL;
    const char *presets = NULL;
    for (int i = 1; i < argc; i++) {
        const char *inl = NULL;
        const char *val = NULL;
        if (match_flag(argv[i], "--axes", &inl)) {
            if (take_val(argc, argv, &i, inl, "--axes", &val, err, err_size) != 0) {
                return -1;
            }
            axes = val;
        } else if (match_flag(argv[i], "--presets", &inl)) {
            if (take_val(argc, argv, &i, inl, "--presets", &val, err, err_size) != 0) {
                return -1;
            }
            presets = val;
        } else {
            set_err(err, err_size, "unknown argument '%s' for matrix", argv[i]);
            return -1;
        }
    }
    if (!axes || axes[0] == '\0') {
        set_err(err, err_size, "matrix requires --axes a,b,c");
        return -1;
    }
    json_t *axes_arr = split_csv(axes);
    if (json_array_size(axes_arr) == 0) {
        json_decref(axes_arr);
        set_err(err, err_size, "matrix --axes must list at least one axis");
        return -1;
    }
    json_object_set_new(args, "axes", axes_arr);
    json_object_set_new(args, "presets", split_csv(presets ? presets : ""));
    return 0;
}

static int parse_measure(int argc, char **argv, json_t *args, char *err, size_t err_size) {
    if (argc < 2 || argc > 3) {
        set_err(err, err_size, "measure requires @REF [@REF2]");
        return -1;
    }
    json_object_set_new(args, "ref", json_string(argv[1]));
    if (argc == 3) {
        json_object_set_new(args, "ref2", json_string(argv[2]));
    }
    return 0;
}

static int parse_why(int argc, char **argv, json_t *args, char *err, size_t err_size) {
    if (argc > 2) {
        set_err(err, err_size, "usage: why [ACTION_ID|last]");
        return -1;
    }
    return parse_action_selector(argc == 2 ? argv[1] : NULL, args, err, err_size);
}

static int parse_trace(int argc, char **argv, json_t *args, char *err, size_t err_size) {
    const char *action = NULL;
    const char *filter = NULL;
    for (int i = 1; i < argc; i++) {
        const char *inl = NULL;
        const char *val = NULL;
        if (match_flag(argv[i], "--filter", &inl)) {
            if (take_val(argc, argv, &i, inl, "--filter", &val, err, err_size) != 0) {
                return -1;
            }
            filter = val;
        } else if (argv[i][0] == '-') {
            set_err(err, err_size, "unknown option '%s' for trace", argv[i]);
            return -1;
        } else if (!action) {
            action = argv[i];
        } else {
            set_err(err, err_size, "unexpected argument '%s' for trace", argv[i]);
            return -1;
        }
    }
    if (parse_action_selector(action, args, err, err_size) != 0) {
        return -1;
    }
    json_object_set_new(args, "filter", json_string(filter ? filter : ""));
    return 0;
}

static int parse_click(int argc, char **argv, json_t *args, char *err, size_t err_size) {
    const char *ref = NULL;
    bool has_at = false;
    double at_x = 0.0;
    double at_y = 0.0;
    bool has_rev = false;
    int64_t rev = 0;
    bool has_scale = false;
    double scale = 0.0;
    const char *modifiers = NULL;
    bool film = false;
    for (int i = 1; i < argc; i++) {
        const char *inl = NULL;
        const char *val = NULL;
        if (match_flag(argv[i], "--at", &inl)) {
            if (take_val(argc, argv, &i, inl, "--at", &val, err, err_size) != 0) {
                return -1;
            }
            if (parse_pair_f64(val, &at_x, &at_y) != 0) {
                set_err(err, err_size, "invalid --at '%s' (expected X,Y)", val);
                return -1;
            }
            has_at = true;
        } else if (match_flag(argv[i], "--rev", &inl)) {
            if (take_val(argc, argv, &i, inl, "--rev", &val, err, err_size) != 0) {
                return -1;
            }
            if (parse_i64(val, &rev) != 0 || rev < 0) {
                set_err(err, err_size, "invalid --rev '%s'", val);
                return -1;
            }
            has_rev = true;
        } else if (match_flag(argv[i], "--scale", &inl)) {
            if (take_val(argc, argv, &i, inl, "--scale", &val, err, err_size) != 0) {
                return -1;
            }
            if (parse_f64(val, &scale) != 0 || scale <= 0.0) {
                set_err(err, err_size, "invalid --scale '%s'", val);
                return -1;
            }
            has_scale = true;
        } else if (match_flag(argv[i], "--modifiers", &inl)) {
            if (take_val(argc, argv, &i, inl, "--modifiers", &val, err, err_size) != 0) {
                return -1;
            }
            modifiers = val;
        } else if (strcmp(argv[i], "--film") == 0) {
            film = true;
        } else if (argv[i][0] == '-') {
            set_err(err, err_size, "unknown option '%s' for click", argv[i]);
            return -1;
        } else if (!ref) {
            ref = argv[i];
        } else {
            set_err(err, err_size, "unexpected argument '%s' for click", argv[i]);
            return -1;
        }
    }
    if (!ref && !has_at) {
        set_err(err, err_size, "click requires @REF or --at X,Y");
        return -1;
    }
    json_object_set_new(args, "ref", ref ? json_string(ref) : json_null());
    if (has_at) {
        json_t *at_obj = json_object();
        json_object_set_new(at_obj, "x", json_real(at_x));
        json_object_set_new(at_obj, "y", json_real(at_y));
        json_object_set_new(args, "at", at_obj);
    } else {
        json_object_set_new(args, "at", json_null());
    }
    if (has_rev) {
        json_object_set_new(args, "rev", json_integer(rev));
    }
    if (has_scale) {
        json_object_set_new(args, "scale", json_real(scale));
    }
    json_object_set_new(args, "modifiers", split_csv(modifiers ? modifiers : ""));
    json_object_set_new(args, "film", json_boolean(film));
    return 0;
}

static int parse_down(int argc, char **argv, json_t *args, char *err, size_t err_size) {
    const char *ref = NULL;
    bool has_at = false;
    double at_x = 0.0;
    double at_y = 0.0;
    for (int i = 1; i < argc; i++) {
        const char *inl = NULL;
        const char *val = NULL;
        if (match_flag(argv[i], "--at", &inl)) {
            if (take_val(argc, argv, &i, inl, "--at", &val, err, err_size) != 0) {
                return -1;
            }
            if (parse_pair_f64(val, &at_x, &at_y) != 0) {
                set_err(err, err_size, "invalid --at '%s' (expected X,Y)", val);
                return -1;
            }
            has_at = true;
        } else if (argv[i][0] == '-') {
            set_err(err, err_size, "unknown option '%s' for down", argv[i]);
            return -1;
        } else if (!ref) {
            ref = argv[i];
        } else {
            set_err(err, err_size, "unexpected argument '%s' for down", argv[i]);
            return -1;
        }
    }
    if (!ref && !has_at) {
        set_err(err, err_size, "down requires @REF or --at X,Y");
        return -1;
    }
    json_object_set_new(args, "ref", ref ? json_string(ref) : json_null());
    if (has_at) {
        json_t *at_obj = json_object();
        json_object_set_new(at_obj, "x", json_real(at_x));
        json_object_set_new(at_obj, "y", json_real(at_y));
        json_object_set_new(args, "at", at_obj);
    } else {
        json_object_set_new(args, "at", json_null());
    }
    return 0;
}

static int parse_up(int argc, char **argv, json_t *args, char *err, size_t err_size) {
    const char *ref = NULL;
    bool same_position = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--same-position") == 0) {
            same_position = true;
        } else if (argv[i][0] == '-') {
            set_err(err, err_size, "unknown option '%s' for up", argv[i]);
            return -1;
        } else if (!ref) {
            ref = argv[i];
        } else {
            set_err(err, err_size, "unexpected argument '%s' for up", argv[i]);
            return -1;
        }
    }
    json_object_set_new(args, "ref", ref ? json_string(ref) : json_null());
    json_object_set_new(args, "same_position", json_boolean(same_position));
    return 0;
}

static int parse_hover(int argc, char **argv, json_t *args, char *err, size_t err_size) {
    const char *ref = NULL;
    const char *until = NULL;
    int64_t hold_ms = 0;
    for (int i = 1; i < argc; i++) {
        const char *inl = NULL;
        const char *val = NULL;
        if (match_flag(argv[i], "--until", &inl)) {
            if (take_val(argc, argv, &i, inl, "--until", &val, err, err_size) != 0) {
                return -1;
            }
            until = val;
        } else if (match_flag(argv[i], "--hold", &inl)) {
            if (take_val(argc, argv, &i, inl, "--hold", &val, err, err_size) != 0) {
                return -1;
            }
            if (parse_i64(val, &hold_ms) != 0 || hold_ms < 0) {
                set_err(err, err_size, "invalid --hold '%s'", val);
                return -1;
            }
        } else if (argv[i][0] == '-') {
            set_err(err, err_size, "unknown option '%s' for hover", argv[i]);
            return -1;
        } else if (!ref) {
            ref = argv[i];
        } else {
            set_err(err, err_size, "unexpected argument '%s' for hover", argv[i]);
            return -1;
        }
    }
    if (!ref) {
        set_err(err, err_size, "hover requires @REF");
        return -1;
    }
    json_object_set_new(args, "ref", json_string(ref));
    if (until) {
        json_object_set_new(args, "until", json_string(until));
    }
    json_object_set_new(args, "hold_ms", json_integer(hold_ms));
    return 0;
}

static int parse_press(int argc, char **argv, json_t *args, char *err, size_t err_size) {
    const char *pos[2] = {NULL, NULL};
    int npos = 0;
    const char *modifiers = NULL;
    for (int i = 1; i < argc; i++) {
        const char *inl = NULL;
        const char *val = NULL;
        if (match_flag(argv[i], "--modifiers", &inl)) {
            if (take_val(argc, argv, &i, inl, "--modifiers", &val, err, err_size) != 0) {
                return -1;
            }
            modifiers = val;
        } else if (argv[i][0] == '-' && argv[i][1] != '\0') {
            set_err(err, err_size, "unknown option '%s' for press", argv[i]);
            return -1;
        } else if (npos < 2) {
            pos[npos++] = argv[i];
        } else {
            set_err(err, err_size, "unexpected argument '%s' for press", argv[i]);
            return -1;
        }
    }
    if (npos == 0) {
        set_err(err, err_size, "press requires [@REF] KEY");
        return -1;
    }
    const char *ref = (npos == 2) ? pos[0] : NULL;
    const char *key = (npos == 2) ? pos[1] : pos[0];
    json_object_set_new(args, "ref", ref ? json_string(ref) : json_null());
    json_object_set_new(args, "key", json_string(key));
    if (modifiers) {
        json_object_set_new(args, "modifiers", split_csv(modifiers));
    }
    return 0;
}

static int parse_type(int argc, char **argv, json_t *args, char *err, size_t err_size) {
    const char *pos[2] = {NULL, NULL};
    int npos = 0;
    bool ime = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--ime") == 0) {
            ime = true;
        } else if (argv[i][0] == '-' && npos == 0 && strcmp(argv[i], "-") != 0) {
            set_err(err, err_size, "unknown option '%s' for type", argv[i]);
            return -1;
        } else if (npos < 2) {
            pos[npos++] = argv[i];
        } else {
            set_err(err, err_size, "unexpected argument '%s' for type", argv[i]);
            return -1;
        }
    }
    if (npos == 0) {
        set_err(err, err_size, "type requires [@REF] TEXT");
        return -1;
    }
    const char *ref = (npos == 2) ? pos[0] : NULL;
    const char *text = (npos == 2) ? pos[1] : pos[0];
    json_object_set_new(args, "ref", ref ? json_string(ref) : json_null());
    json_object_set_new(args, "text", json_string(text));
    json_object_set_new(args, "ime", json_boolean(ime));
    return 0;
}

static int parse_drag(int argc, char **argv, json_t *args, char *err, size_t err_size) {
    const char *ref = NULL;
    const char *to_ref = NULL;
    bool has_by = false;
    double dx = 0.0;
    double dy = 0.0;
    bool cancel = false;
    for (int i = 1; i < argc; i++) {
        const char *inl = NULL;
        const char *val = NULL;
        if (match_flag(argv[i], "--to", &inl)) {
            if (take_val(argc, argv, &i, inl, "--to", &val, err, err_size) != 0) {
                return -1;
            }
            to_ref = val;
        } else if (match_flag(argv[i], "--by", &inl)) {
            if (take_val(argc, argv, &i, inl, "--by", &val, err, err_size) != 0) {
                return -1;
            }
            if (parse_pair_f64(val, &dx, &dy) != 0) {
                set_err(err, err_size, "invalid --by '%s' (expected DX,DY)", val);
                return -1;
            }
            has_by = true;
        } else if (strcmp(argv[i], "--cancel") == 0) {
            cancel = true;
        } else if (argv[i][0] == '-') {
            set_err(err, err_size, "unknown option '%s' for drag", argv[i]);
            return -1;
        } else if (!ref) {
            ref = argv[i];
        } else {
            set_err(err, err_size, "unexpected argument '%s' for drag", argv[i]);
            return -1;
        }
    }
    if (!ref) {
        set_err(err, err_size, "drag requires @REF");
        return -1;
    }
    if ((to_ref != NULL) == has_by) {
        set_err(err, err_size, "drag requires exactly one of --to @REF or --by DX,DY");
        return -1;
    }
    json_object_set_new(args, "ref", json_string(ref));
    if (to_ref) {
        json_object_set_new(args, "to_ref", json_string(to_ref));
    }
    if (has_by) {
        json_t *by_obj = json_object();
        json_object_set_new(by_obj, "dx", json_real(dx));
        json_object_set_new(by_obj, "dy", json_real(dy));
        json_object_set_new(args, "by", by_obj);
    }
    json_object_set_new(args, "cancel", json_boolean(cancel));
    return 0;
}

static int parse_scroll(int argc, char **argv, json_t *args, char *err, size_t err_size) {
    const char *ref = NULL;
    bool has_dy = false;
    double dy = 0.0;
    double dx = 0.0;
    bool momentum = false;
    for (int i = 1; i < argc; i++) {
        const char *inl = NULL;
        const char *val = NULL;
        if (match_flag(argv[i], "--dy", &inl)) {
            if (take_val(argc, argv, &i, inl, "--dy", &val, err, err_size) != 0) {
                return -1;
            }
            if (parse_f64(val, &dy) != 0) {
                set_err(err, err_size, "invalid --dy '%s'", val);
                return -1;
            }
            has_dy = true;
        } else if (match_flag(argv[i], "--dx", &inl)) {
            if (take_val(argc, argv, &i, inl, "--dx", &val, err, err_size) != 0) {
                return -1;
            }
            if (parse_f64(val, &dx) != 0) {
                set_err(err, err_size, "invalid --dx '%s'", val);
                return -1;
            }
        } else if (strcmp(argv[i], "--momentum") == 0) {
            momentum = true;
        } else if (argv[i][0] == '-') {
            set_err(err, err_size, "unknown option '%s' for scroll", argv[i]);
            return -1;
        } else if (!ref) {
            ref = argv[i];
        } else {
            set_err(err, err_size, "unexpected argument '%s' for scroll", argv[i]);
            return -1;
        }
    }
    if (!ref || !has_dy) {
        set_err(err, err_size, "scroll requires @REF and --dy N");
        return -1;
    }
    json_object_set_new(args, "ref", json_string(ref));
    json_object_set_new(args, "dy", json_real(dy));
    json_object_set_new(args, "dx", json_real(dx));
    json_object_set_new(args, "momentum", json_boolean(momentum));
    return 0;
}

static int parse_resize(int argc, char **argv, json_t *args, char *err, size_t err_size) {
    bool has_w = false;
    bool has_h = false;
    double w = 0.0;
    double h = 0.0;
    bool sweep = false;
    for (int i = 1; i < argc; i++) {
        const char *inl = NULL;
        const char *val = NULL;
        if (match_flag(argv[i], "--width", &inl)) {
            if (take_val(argc, argv, &i, inl, "--width", &val, err, err_size) != 0) {
                return -1;
            }
            if (parse_f64(val, &w) != 0 || w <= 0.0) {
                set_err(err, err_size, "invalid --width '%s'", val);
                return -1;
            }
            has_w = true;
        } else if (match_flag(argv[i], "--height", &inl)) {
            if (take_val(argc, argv, &i, inl, "--height", &val, err, err_size) != 0) {
                return -1;
            }
            if (parse_f64(val, &h) != 0 || h <= 0.0) {
                set_err(err, err_size, "invalid --height '%s'", val);
                return -1;
            }
            has_h = true;
        } else if (strcmp(argv[i], "--sweep") == 0) {
            sweep = true;
        } else {
            set_err(err, err_size, "unknown argument '%s' for resize", argv[i]);
            return -1;
        }
    }
    if (!has_w || !has_h) {
        set_err(err, err_size, "resize requires --width W --height H");
        return -1;
    }
    json_object_set_new(args, "width", json_real(w));
    json_object_set_new(args, "height", json_real(h));
    json_object_set_new(args, "sweep", json_boolean(sweep));
    return 0;
}

static int parse_modal(int argc, char **argv, json_t *args, char *err, size_t err_size) {
    if (argc < 2 || argc > 3) {
        set_err(err, err_size, "modal requires accept|dismiss|click [@mN]");
        return -1;
    }
    const char *act = argv[1];
    if (strcmp(act, "accept") != 0 && strcmp(act, "dismiss") != 0 && strcmp(act, "click") != 0) {
        set_err(err, err_size, "invalid modal action '%s' (expected accept|dismiss|click)", act);
        return -1;
    }
    if (strcmp(act, "click") == 0 && argc < 3) {
        set_err(err, err_size, "modal click requires @mN");
        return -1;
    }
    json_object_set_new(args, "action", json_string(act));
    if (argc == 3) {
        json_object_set_new(args, "ref", json_string(argv[2]));
    }
    return 0;
}

static void free_tokens(char **toks, int count) {
    if (!toks) {
        return;
    }
    for (int i = 0; i < count; i++) {
        free(toks[i]);
    }
    free(toks);
}

static int append_char(char **buf, size_t *len, size_t *cap, char ch) {
    if (*len + 2 > *cap) {
        size_t next = (*cap == 0) ? 64 : (*cap * 2);
        char *nb = (char *)realloc(*buf, next);
        if (!nb) {
            return -1;
        }
        *buf = nb;
        *cap = next;
    }
    (*buf)[(*len)++] = ch;
    (*buf)[*len] = '\0';
    return 0;
}

static int push_token(char ***toks, int *count, int *cap, char *tok) {
    if (*count + 1 > *cap) {
        int next = (*cap == 0) ? 16 : (*cap * 2);
        char **nt = (char **)realloc(*toks, (size_t)next * sizeof(char *));
        if (!nt) {
            return -1;
        }
        *toks = nt;
        *cap = next;
    }
    (*toks)[(*count)++] = tok;
    return 0;
}

static int tokenize_script_line(
    const char *line,
    char ***out_toks,
    int *out_count,
    char *err,
    size_t err_size) {
    *out_toks = NULL;
    *out_count = 0;
    char **toks = NULL;
    int count = 0;
    int cap = 0;
    const char *p = line;
    while (*p != '\0') {
        while (*p != '\0' && isspace((unsigned char)*p)) {
            p++;
        }
        if (*p == '\0' || *p == '#') {
            break;
        }
        char *buf = (char *)malloc(64);
        if (!buf) {
            free_tokens(toks, count);
            set_err(err, err_size, "out of memory");
            return -1;
        }
        size_t blen = 0;
        size_t bcap = 64;
        buf[0] = '\0';
        while (*p != '\0' && !isspace((unsigned char)*p)) {
            if (*p == '\'') {
                p++;
                while (*p != '\0' && *p != '\'') {
                    if (append_char(&buf, &blen, &bcap, *p++) != 0) {
                        free(buf);
                        free_tokens(toks, count);
                        set_err(err, err_size, "out of memory");
                        return -1;
                    }
                }
                if (*p != '\'') {
                    free(buf);
                    free_tokens(toks, count);
                    set_err(err, err_size, "unterminated single quote");
                    return -1;
                }
                p++;
            } else if (*p == '"') {
                p++;
                while (*p != '\0' && *p != '"') {
                    char ch = *p++;
                    if (ch == '\\' && *p != '\0') {
                        char esc = *p++;
                        if (esc == 'n') {
                            ch = '\n';
                        } else if (esc == 't') {
                            ch = '\t';
                        } else if (esc == 'r') {
                            ch = '\r';
                        } else {
                            ch = esc;
                        }
                    }
                    if (append_char(&buf, &blen, &bcap, ch) != 0) {
                        free(buf);
                        free_tokens(toks, count);
                        set_err(err, err_size, "out of memory");
                        return -1;
                    }
                }
                if (*p != '"') {
                    free(buf);
                    free_tokens(toks, count);
                    set_err(err, err_size, "unterminated double quote");
                    return -1;
                }
                p++;
            } else if (*p == '\\' && p[1] != '\0') {
                p++;
                if (append_char(&buf, &blen, &bcap, *p++) != 0) {
                    free(buf);
                    free_tokens(toks, count);
                    set_err(err, err_size, "out of memory");
                    return -1;
                }
            } else {
                if (append_char(&buf, &blen, &bcap, *p++) != 0) {
                    free(buf);
                    free_tokens(toks, count);
                    set_err(err, err_size, "out of memory");
                    return -1;
                }
            }
        }
        if (push_token(&toks, &count, &cap, buf) != 0) {
            free(buf);
            free_tokens(toks, count);
            set_err(err, err_size, "out of memory");
            return -1;
        }
    }
    *out_toks = toks;
    *out_count = count;
    return 0;
}

static int parse_do(int argc, char **argv, json_t *args, char *err, size_t err_size) {
    const char *src = NULL;
    bool continue_on_error = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--continue-on-error") == 0) {
            continue_on_error = true;
        } else if (argv[i][0] == '-' && argv[i][1] != '\0') {
            set_err(err, err_size, "unknown option '%s' for do", argv[i]);
            return -1;
        } else if (!src) {
            src = argv[i];
        } else {
            set_err(err, err_size, "unexpected argument '%s' for do", argv[i]);
            return -1;
        }
    }
    if (!src) {
        set_err(err, err_size, "do requires '-' (stdin) or <file>");
        return -1;
    }
    FILE *fp = NULL;
    bool close_fp = false;
    if (strcmp(src, "-") == 0) {
        fp = stdin;
    } else {
        fp = fopen(src, "r");
        if (!fp) {
            set_err(err, err_size, "cannot open '%s': %s", src, strerror(errno));
            return -1;
        }
        close_fp = true;
    }
    json_t *commands = json_array();
    if (!commands) {
        if (close_fp) {
            fclose(fp);
        }
        set_err(err, err_size, "out of memory");
        return -1;
    }
    char *line = NULL;
    size_t line_cap = 0;
    ssize_t nread = 0;
    size_t line_no = 0;
    while ((nread = getline(&line, &line_cap, fp)) >= 0) {
        line_no++;
        (void)nread;
        char **toks = NULL;
        int tok_count = 0;
        char tok_err[256];
        tok_err[0] = '\0';
        if (tokenize_script_line(line, &toks, &tok_count, tok_err, sizeof(tok_err)) != 0) {
            set_err(err, err_size, "do line %zu: %s", line_no, tok_err);
            free(line);
            json_decref(commands);
            if (close_fp) {
                fclose(fp);
            }
            return -1;
        }
        if (tok_count == 0) {
            free_tokens(toks, tok_count);
            continue;
        }
        int start = 0;
        if (tok_count > 1 && strcmp(toks[0], "scry") == 0) {
            start = 1;
        }
        if (strcmp(toks[start], "do") == 0 || strcmp(toks[start], "doctor") == 0) {
            set_err(err, err_size, "do line %zu: '%s' is not allowed inside batch script", line_no, toks[start]);
            free_tokens(toks, tok_count);
            free(line);
            json_decref(commands);
            if (close_fp) {
                fclose(fp);
            }
            return -1;
        }
        char sub_cmd[64];
        json_t *sub_args = NULL;
        char sub_err[256];
        sub_err[0] = '\0';
        if (scry_cli_parse_subcommand(
                tok_count - start,
                toks + start,
                sub_cmd,
                sizeof(sub_cmd),
                &sub_args,
                sub_err,
                sizeof(sub_err)) != 0) {
            set_err(err, err_size, "do line %zu: %s", line_no, sub_err);
            free_tokens(toks, tok_count);
            free(line);
            json_decref(commands);
            if (close_fp) {
                fclose(fp);
            }
            return -1;
        }
        json_t *entry = json_object();
        json_object_set_new(entry, "cmd", json_string(sub_cmd));
        json_object_set_new(entry, "args", sub_args);
        json_array_append_new(commands, entry);
        free_tokens(toks, tok_count);
    }
    free(line);
    if (close_fp) {
        fclose(fp);
    }
    json_object_set_new(args, "commands", commands);
    json_object_set_new(args, "continue_on_error", json_boolean(continue_on_error));
    return 0;
}

static int parse_world(
    int argc,
    char **argv,
    char *out_cmd,
    size_t cmd_size,
    json_t *args,
    char *err,
    size_t err_size) {
    if (argc < 2) {
        set_err(err, err_size, "world requires subcommand (preset|show|reset|set|patch|rule|hold|release|record)");
        return -1;
    }
    const char *sub = argv[1];
    if (strcmp(sub, "preset") == 0) {
        if (argc != 3) {
            set_err(err, err_size, "world preset requires <name>");
            return -1;
        }
        const char *preset_arg = argv[2];
        bool is_builtin = strcmp(preset_arg, "default") == 0 ||
                          strcmp(preset_arg, "empty") == 0 ||
                          strcmp(preset_arg, "degraded") == 0 ||
                          strcmp(preset_arg, "offline") == 0 ||
                          strcmp(preset_arg, "slow") == 0;
        char p_buf[SCRY_MAX_PATH];
        snprintf(out_cmd, cmd_size, "world.preset");
        json_object_set_new(
            args,
            "name",
            json_string(
                is_builtin ? preset_arg : resolve_caller_path(preset_arg, true, p_buf, sizeof(p_buf))));
        return 0;
    }
    if (strcmp(sub, "show") == 0) {
        if (argc != 2) {
            set_err(err, err_size, "world show takes no arguments");
            return -1;
        }
        snprintf(out_cmd, cmd_size, "world.show");
        return 0;
    }
    if (strcmp(sub, "reset") == 0) {
        if (argc != 2) {
            set_err(err, err_size, "world reset takes no arguments");
            return -1;
        }
        snprintf(out_cmd, cmd_size, "world.reset");
        return 0;
    }
    if (strcmp(sub, "set") == 0) {
        if (argc != 3) {
            set_err(err, err_size, "world set requires <path>=<val>");
            return -1;
        }
        const char *eq = strchr(argv[2], '=');
        if (!eq || eq == argv[2]) {
            set_err(err, err_size, "world set argument must be <path>=<val>");
            return -1;
        }
        snprintf(out_cmd, cmd_size, "world.set");
        json_object_set_new(args, "expr", json_string(argv[2]));
        json_object_set_new(args, "path", json_stringn(argv[2], (size_t)(eq - argv[2])));
        json_object_set_new(args, "value", json_string(eq + 1));
        return 0;
    }
    if (strcmp(sub, "patch") == 0) {
        if (argc != 4) {
            set_err(err, err_size, "world patch requires <endpoint> '<json>'");
            return -1;
        }
        json_error_t jerr;
        json_t *parsed = json_loads(argv[3], JSON_DECODE_ANY, &jerr);
        if (!parsed) {
            set_err(err, err_size, "world patch invalid JSON: %s", jerr.text);
            return -1;
        }
        snprintf(out_cmd, cmd_size, "world.patch");
        json_object_set_new(args, "endpoint", json_string(argv[2]));
        json_object_set_new(args, "json", json_string(argv[3]));
        json_object_set_new(args, "patch", parsed);
        return 0;
    }
    if (strcmp(sub, "rule") == 0) {
        const char *target = NULL;
        int64_t delay_ms = 0;
        const char *error_raw = NULL;
        bool drop = false;
        bool once = false;
        for (int i = 2; i < argc; i++) {
            const char *inl = NULL;
            const char *val = NULL;
            if (match_flag(argv[i], "--delay", &inl)) {
                if (take_val(argc, argv, &i, inl, "--delay", &val, err, err_size) != 0) {
                    return -1;
                }
                if (parse_i64(val, &delay_ms) != 0 || delay_ms < 0) {
                    set_err(err, err_size, "invalid --delay '%s'", val);
                    return -1;
                }
            } else if (match_flag(argv[i], "--error", &inl)) {
                if (take_val(argc, argv, &i, inl, "--error", &val, err, err_size) != 0) {
                    return -1;
                }
                error_raw = val;
            } else if (strcmp(argv[i], "--drop") == 0) {
                drop = true;
            } else if (strcmp(argv[i], "--once") == 0) {
                once = true;
            } else if (argv[i][0] == '-') {
                set_err(err, err_size, "unknown option '%s' for world rule", argv[i]);
                return -1;
            } else if (!target) {
                target = argv[i];
            } else {
                set_err(err, err_size, "unexpected argument '%s' for world rule", argv[i]);
                return -1;
            }
        }
        if (!target) {
            set_err(err, err_size, "world rule requires <target>");
            return -1;
        }
        json_t *err_val = json_null();
        if (error_raw) {
            json_error_t jerr;
            json_t *parsed = json_loads(error_raw, JSON_DECODE_ANY, &jerr);
            if (!parsed) {
                json_decref(err_val);
                set_err(err, err_size, "world rule invalid --error JSON: %s", jerr.text);
                return -1;
            }
            json_decref(err_val);
            err_val = parsed;
        }
        snprintf(out_cmd, cmd_size, "world.rule");
        json_object_set_new(args, "target", json_string(target));
        json_object_set_new(args, "delay_ms", json_integer(delay_ms));
        json_object_set_new(args, "error", err_val);
        if (error_raw) {
            json_object_set_new(args, "error_json", json_string(error_raw));
        }
        json_object_set_new(args, "drop", json_boolean(drop));
        json_object_set_new(args, "once", json_boolean(once));
        return 0;
    }
    if (strcmp(sub, "hold") == 0) {
        const char *target = NULL;
        const char *hold_id = NULL;
        for (int i = 2; i < argc; i++) {
            const char *inl = NULL;
            const char *val = NULL;
            if (match_flag(argv[i], "--as", &inl)) {
                if (take_val(argc, argv, &i, inl, "--as", &val, err, err_size) != 0) {
                    return -1;
                }
                hold_id = val;
            } else if (argv[i][0] == '-') {
                set_err(err, err_size, "unknown option '%s' for world hold", argv[i]);
                return -1;
            } else if (!target) {
                target = argv[i];
            } else {
                set_err(err, err_size, "unexpected argument '%s' for world hold", argv[i]);
                return -1;
            }
        }
        if (!target || target[0] == '\0') {
            set_err(err, err_size, "world hold requires <target> [--as ID]");
            return -1;
        }
        if (!hold_id || hold_id[0] == '\0') {
            hold_id = target;
        }
        snprintf(out_cmd, cmd_size, "world.hold");
        json_object_set_new(args, "target", json_string(target));
        json_object_set_new(args, "id", json_string(hold_id));
        json_object_set_new(args, "as", json_string(hold_id));
        return 0;
    }
    if (strcmp(sub, "release") == 0) {
        if (argc != 3) {
            set_err(err, err_size, "world release requires <ID>");
            return -1;
        }
        snprintf(out_cmd, cmd_size, "world.release");
        json_object_set_new(args, "id", json_string(argv[2]));
        return 0;
    }
    if (strcmp(sub, "record") == 0) {
        const char *sock = NULL;
        const char *out_path = NULL;
        bool read_only = false;
        int64_t timeout_ms = 2000;
        for (int i = 2; i < argc; i++) {
            const char *inl = NULL;
            const char *val = NULL;
            if (strcmp(argv[i], "--read-only") == 0) {
                read_only = true;
            } else if (match_flag(argv[i], "--out", &inl)) {
                if (take_val(argc, argv, &i, inl, "--out", &val, err, err_size) != 0) {
                    return -1;
                }
                out_path = val;
            } else if (match_flag(argv[i], "--timeout-ms", &inl)) {
                if (take_val(argc, argv, &i, inl, "--timeout-ms", &val, err, err_size) != 0) {
                    return -1;
                }
                if (parse_i64(val, &timeout_ms) != 0 || timeout_ms <= 0) {
                    set_err(err, err_size, "invalid --timeout-ms '%s'", val);
                    return -1;
                }
            } else if (argv[i][0] == '-') {
                set_err(err, err_size, "unknown option '%s' for world record", argv[i]);
                return -1;
            } else if (!sock) {
                sock = argv[i];
            } else {
                set_err(err, err_size, "unexpected argument '%s' for world record", argv[i]);
                return -1;
            }
        }
        if (!sock || !out_path) {
            set_err(err, err_size, "world record requires <socket> --out <preset.json>");
            return -1;
        }
        char sock_buf[SCRY_MAX_PATH];
        char out_buf[SCRY_MAX_PATH];
        snprintf(out_cmd, cmd_size, "world.record");
        json_object_set_new(
            args,
            "socket",
            json_string(resolve_caller_path(sock, true, sock_buf, sizeof(sock_buf))));
        json_object_set_new(args, "read_only", json_boolean(read_only));
        json_object_set_new(
            args,
            "out",
            json_string(resolve_caller_path(out_path, true, out_buf, sizeof(out_buf))));
        json_object_set_new(args, "timeout_ms", json_integer(timeout_ms));
        return 0;
    }
    set_err(err, err_size, "unknown world subcommand '%s'", sub);
    return -1;
}

static int parse_clock(
    int argc,
    char **argv,
    char *out_cmd,
    size_t cmd_size,
    json_t *args,
    char *err,
    size_t err_size) {
    if (argc < 2) {
        set_err(err, err_size, "clock requires freeze|resume|step|fire-next-timer");
        return -1;
    }
    const char *sub = argv[1];
    if (strcmp(sub, "freeze") == 0) {
        if (argc != 2) {
            set_err(err, err_size, "clock freeze takes no arguments");
            return -1;
        }
        snprintf(out_cmd, cmd_size, "clock.freeze");
        return 0;
    }
    if (strcmp(sub, "resume") == 0) {
        if (argc != 2) {
            set_err(err, err_size, "clock resume takes no arguments");
            return -1;
        }
        snprintf(out_cmd, cmd_size, "clock.resume");
        return 0;
    }
    if (strcmp(sub, "step") == 0) {
        if (argc != 3) {
            set_err(err, err_size, "clock step requires +DURATION (e.g. +50ms, +1s)");
            return -1;
        }
        uint64_t ns = 0;
        if (parse_duration_ns(argv[2], &ns) != 0) {
            set_err(err, err_size, "invalid duration '%s' (expected e.g. +50ms, +1s)", argv[2]);
            return -1;
        }
        snprintf(out_cmd, cmd_size, "clock.step");
        json_object_set_new(args, "duration", json_string(argv[2]));
        json_object_set_new(args, "delta_ns", json_integer((json_int_t)ns));
        return 0;
    }
    if (strcmp(sub, "fire-next-timer") == 0) {
        if (argc != 2) {
            set_err(err, err_size, "clock fire-next-timer takes no arguments");
            return -1;
        }
        snprintf(out_cmd, cmd_size, "clock.fire_next_timer");
        return 0;
    }
    set_err(err, err_size, "unknown clock subcommand '%s'", sub);
    return -1;
}

static int parse_sweep(int argc, char **argv, json_t *args, char *err, size_t err_size) {
    const char *axes = NULL;
    const char *budget = "30s";
    for (int i = 1; i < argc; i++) {
        const char *inl = NULL;
        const char *val = NULL;
        if (match_flag(argv[i], "--axes", &inl)) {
            if (take_val(argc, argv, &i, inl, "--axes", &val, err, err_size) != 0) {
                return -1;
            }
            axes = val;
        } else if (match_flag(argv[i], "--budget", &inl)) {
            if (take_val(argc, argv, &i, inl, "--budget", &val, err, err_size) != 0) {
                return -1;
            }
            budget = val;
        } else {
            set_err(err, err_size, "unknown argument '%s' for sweep", argv[i]);
            return -1;
        }
    }
    uint64_t budget_ns = 0;
    if (parse_duration_ns(budget, &budget_ns) != 0) {
        set_err(err, err_size, "invalid --budget '%s' (expected duration e.g. 30s)", budget);
        return -1;
    }
    json_object_set_new(args, "axes", split_csv(axes ? axes : ""));
    json_object_set_new(args, "budget", json_string(budget));
    json_object_set_new(args, "budget_ms", json_integer((json_int_t)(budget_ns / 1000000ULL)));
    return 0;
}

static int parse_hunt(int argc, char **argv, json_t *args, char *err, size_t err_size) {
    const char *finding_id = NULL;
    const char *vary = NULL;
    for (int i = 1; i < argc; i++) {
        const char *inl = NULL;
        const char *val = NULL;
        if (match_flag(argv[i], "--vary", &inl)) {
            if (take_val(argc, argv, &i, inl, "--vary", &val, err, err_size) != 0) {
                return -1;
            }
            vary = val;
        } else if (strcmp(argv[i], "--no-shrink") == 0) {
            json_object_set_new(args, "no_shrink", json_true());
        } else if (argv[i][0] == '-') {
            set_err(err, err_size, "unknown option '%s' for hunt", argv[i]);
            return -1;
        } else if (!finding_id) {
            finding_id = argv[i];
        } else {
            set_err(err, err_size, "unexpected argument '%s' for hunt", argv[i]);
            return -1;
        }
    }
    if (!finding_id || !vary || vary[0] == '\0') {
        set_err(err, err_size, "hunt requires <finding-id> --vary <axes>");
        return -1;
    }
    json_object_set_new(args, "finding_id", json_string(finding_id));
    json_object_set_new(args, "vary", split_csv(vary));
    return 0;
}

static int parse_repro(int argc, char **argv, json_t *args, char *err, size_t err_size) {
    const char *finding_id = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--no-shrink") == 0) {
            json_object_set_new(args, "no_shrink", json_true());
        } else if (argv[i][0] == '-' && strcmp(argv[i], "-") != 0) {
            set_err(err, err_size, "unknown option '%s' for repro", argv[i]);
            return -1;
        } else if (!finding_id) {
            finding_id = argv[i];
        } else {
            set_err(err, err_size, "unexpected argument '%s' for repro", argv[i]);
            return -1;
        }
    }
    if (!finding_id) {
        set_err(err, err_size, "repro requires <finding-id>");
        return -1;
    }
    json_object_set_new(args, "finding_id", json_string(finding_id));
    return 0;
}

static int parse_keep(int argc, char **argv, json_t *args, char *err, size_t err_size) {
    const char *name = NULL;
    const char *out_path = NULL;
    for (int i = 1; i < argc; i++) {
        const char *inl = NULL;
        const char *val = NULL;
        if (match_flag(argv[i], "--out", &inl)) {
            if (take_val(argc, argv, &i, inl, "--out", &val, err, err_size) != 0) {
                return -1;
            }
            out_path = val;
        } else if (argv[i][0] == '-') {
            set_err(err, err_size, "unknown option '%s' for keep", argv[i]);
            return -1;
        } else if (!name) {
            name = argv[i];
        } else {
            set_err(err, err_size, "unexpected argument '%s' for keep", argv[i]);
            return -1;
        }
    }
    if (!name || name[0] == '\0') {
        set_err(err, err_size, "keep/promote requires <name>");
        return -1;
    }
    json_object_set_new(args, "name", json_string(name));
    char out_buf[SCRY_MAX_PATH];
    if (out_path) {
        json_object_set_new(
            args,
            "out",
            json_string(resolve_caller_path(out_path, true, out_buf, sizeof(out_buf))));
    } else {
        char def_rel[SCRY_MAX_PATH];
        snprintf(def_rel, sizeof(def_rel), "tests/%s.scry", name);
        json_object_set_new(
            args,
            "out",
            json_string(resolve_caller_path(def_rel, true, out_buf, sizeof(out_buf))));
    }
    return 0;
}

static int parse_verify(int argc, char **argv, json_t *args, char *err, size_t err_size) {
    const char *stage = NULL;
    json_t *paths = json_array();
    if (!paths) {
        set_err(err, err_size, "out of memory");
        return -1;
    }
    for (int i = 1; i < argc; i++) {
        const char *inl = NULL;
        const char *val = NULL;
        if (match_flag(argv[i], "--stage", &inl)) {
            if (take_val(argc, argv, &i, inl, "--stage", &val, err, err_size) != 0) {
                json_decref(paths);
                return -1;
            }
            if (!valid_stage(val)) {
                json_decref(paths);
                set_err(err, err_size, "invalid --stage '%s' (expected layout|glass)", val);
                return -1;
            }
            stage = val;
        } else if (argv[i][0] == '-') {
            json_decref(paths);
            set_err(err, err_size, "unknown option '%s' for verify", argv[i]);
            return -1;
        } else {
            char p_buf[SCRY_MAX_PATH];
            json_array_append_new(
                paths,
                json_string(resolve_caller_path(argv[i], true, p_buf, sizeof(p_buf))));
        }
    }
    if (json_array_size(paths) == 0) {
        json_decref(paths);
        set_err(err, err_size, "verify requires at least one <path.scry>");
        return -1;
    }
    json_object_set_new(args, "paths", paths);
    if (stage) {
        json_object_set_new(args, "stage", json_string(stage));
    }
    return 0;
}

static bool valid_attach(const char *s) {
    return s && (strcmp(s, "greybox") == 0 || strcmp(s, "blackbox") == 0);
}

static bool valid_grant_sandbox(const char *s) {
    return s && (strcmp(s, "deny-default") == 0 || strcmp(s, "observe") == 0 || strcmp(s, "none") == 0);
}

static int parse_ms_flag(const char *val, const char *flag, int64_t lo, int64_t hi, int64_t *out, char *err, size_t err_size) {
    if (parse_i64(val, out) != 0 || *out < lo || *out > hi) {
        set_err(err, err_size, "invalid %s '%s'", flag, val);
        return -1;
    }
    return 0;
}

static int parse_host(int argc, char **argv, char *out_cmd, size_t cmd_size, json_t *args, char *err, size_t err_size) {
    if (argc < 2) {
        set_err(err, err_size, "host requires status|start|authorize|grants|revoke");
        return -1;
    }
    const char *sub = argv[1];
    if (strcmp(sub, "status") != 0 && strcmp(sub, "start") != 0 && strcmp(sub, "authorize") != 0 &&
        strcmp(sub, "grants") != 0 && strcmp(sub, "revoke") != 0) {
        set_err(err, err_size, "unknown host subcommand '%s' (expected status|start|authorize|grants|revoke)", sub);
        return -1;
    }
    snprintf(out_cmd, cmd_size, "host.%s", sub);
    const char *target = NULL;
    const char *attach = "greybox";
    const char *sandbox = NULL;
    const char *grant = NULL;
    bool all = false;
    bool print_token = false;
    int64_t token_fd = -1;
    int64_t ttl = (int64_t)SCRY_GLASS_HOST_DEFAULT_TTL_MS;
    int64_t wait = -1;
    for (int i = 2; i < argc; i++) {
        const char *arg = argv[i];
        const char *inl = NULL;
        const char *val = NULL;
        bool authorize = strcmp(sub, "authorize") == 0;
        if (strcmp(sub, "start") == 0 && match_flag(arg, "--app", &inl)) {
            if (take_val(argc, argv, &i, inl, "--app", &val, err, err_size) != 0) {
                return -1;
            }
            char app_buf[SCRY_MAX_PATH];
            json_object_set_new(args, "app", json_string(resolve_caller_path(val, true, app_buf, sizeof(app_buf))));
        } else if ((strcmp(sub, "start") == 0 || authorize) && match_flag(arg, "--wait-ms", &inl)) {
            if (take_val(argc, argv, &i, inl, "--wait-ms", &val, err, err_size) != 0 ||
                parse_ms_flag(val, "--wait-ms", 0, (int64_t)SCRY_GLASS_HOST_MAX_TTL_MS, &wait, err, err_size) != 0) {
                return -1;
            }
        } else if (authorize && match_flag(arg, "--target", &inl)) {
            if (take_val(argc, argv, &i, inl, "--target", &val, err, err_size) != 0) {
                return -1;
            }
            target = val;
        } else if (authorize && match_flag(arg, "--attach", &inl)) {
            if (take_val(argc, argv, &i, inl, "--attach", &val, err, err_size) != 0) {
                return -1;
            }
            if (!valid_attach(val)) {
                set_err(err, err_size, "invalid --attach '%s' (expected greybox|blackbox)", val);
                return -1;
            }
            attach = val;
        } else if (authorize && match_flag(arg, "--sandbox", &inl)) {
            if (take_val(argc, argv, &i, inl, "--sandbox", &val, err, err_size) != 0) {
                return -1;
            }
            if (!valid_grant_sandbox(val)) {
                set_err(err, err_size, "invalid --sandbox '%s' (expected deny-default|observe|none)", val);
                return -1;
            }
            sandbox = val;
        } else if (authorize && match_flag(arg, "--ttl-ms", &inl)) {
            if (take_val(argc, argv, &i, inl, "--ttl-ms", &val, err, err_size) != 0 ||
                parse_ms_flag(val, "--ttl-ms", 1, (int64_t)SCRY_GLASS_HOST_MAX_TTL_MS, &ttl, err, err_size) != 0) {
                return -1;
            }
        } else if (authorize && strcmp(arg, "--print-token") == 0) {
            print_token = true;
        } else if (authorize && match_flag(arg, "--token-out-fd", &inl)) {
            if (take_val(argc, argv, &i, inl, "--token-out-fd", &val, err, err_size) != 0 ||
                parse_ms_flag(val, "--token-out-fd", 0, INT_MAX, &token_fd, err, err_size) != 0) {
                return -1;
            }
        } else if (strcmp(sub, "revoke") == 0 && strcmp(arg, "--all") == 0) {
            all = true;
        } else if (strcmp(sub, "revoke") == 0 && arg[0] != '-' && !grant) {
            grant = arg;
        } else {
            set_err(err, err_size, "unexpected argument '%s' for host %s", arg, sub);
            return -1;
        }
    }
    if (strcmp(sub, "authorize") == 0) {
        if (!target || !target[0]) {
            set_err(err, err_size, "host authorize requires --target <binary>");
            return -1;
        }
        if (!print_token && token_fd < 0) {
            set_err(err, err_size, "host authorize requires --print-token or --token-out-fd N so the only copy of the token is not discarded");
            return -1;
        }
        if (!sandbox) {
            sandbox = strcmp(attach, "blackbox") == 0 ? "none" : "deny-default";
        }
        if (strcmp(attach, "blackbox") == 0 && strcmp(sandbox, "none") != 0) {
            set_err(err, err_size, "blackbox grants have no probe sandbox; use --sandbox none");
            return -1;
        }
        char target_buf[SCRY_MAX_PATH];
        json_object_set_new(args, "target", json_string(resolve_caller_path(target, false, target_buf, sizeof(target_buf))));
        json_object_set_new(args, "attach_mode", json_string(attach));
        json_object_set_new(args, "sandbox_mode", json_string(sandbox));
        json_object_set_new(args, "ttl_ms", json_integer(ttl));
        json_object_set_new(args, "wait_ms", json_integer(wait >= 0 ? wait : (int64_t)SCRY_GLASS_HOST_AUTH_WAIT_MS));
        json_object_set_new(args, "print_token", json_boolean(print_token));
        if (token_fd >= 0) {
            json_object_set_new(args, "token_out_fd", json_integer(token_fd));
        }
    } else if (strcmp(sub, "start") == 0 && wait >= 0) {
        json_object_set_new(args, "wait_ms", json_integer(wait));
    } else if (strcmp(sub, "revoke") == 0) {
        if ((grant && all) || (!grant && !all)) {
            set_err(err, err_size, "host revoke requires exactly one of <grant-id> or --all");
            return -1;
        }
        if (grant) {
            json_object_set_new(args, "grant_id", json_string(grant));
        }
        json_object_set_new(args, "all", json_boolean(all));
    }
    return 0;
}

int scry_cli_parse_subcommand(
    int argc,
    char **argv,
    char *out_cmd,
    size_t cmd_size,
    json_t **out_args,
    char *err_buf,
    size_t err_size) {
    if (argc < 1 || !argv || !argv[0] || !out_cmd || cmd_size == 0 || !out_args) {
        set_err(err_buf, err_size, "missing command");
        return -1;
    }
    *out_args = NULL;
    out_cmd[0] = '\0';
    json_t *args = json_object();
    if (!args) {
        set_err(err_buf, err_size, "out of memory");
        return -1;
    }
    const char *verb = argv[0];
    int rc = -1;
    if (strcmp(verb, "open") == 0) {
        snprintf(out_cmd, cmd_size, "open");
        rc = parse_open(argc, argv, args, err_buf, err_size);
    } else if (strcmp(verb, "reload") == 0) {
        snprintf(out_cmd, cmd_size, "reload");
        rc = parse_reload(argc, argv, args, err_buf, err_size);
    } else if (strcmp(verb, "redo") == 0) {
        snprintf(out_cmd, cmd_size, "redo");
        rc = parse_no_args("redo", argc, argv, err_buf, err_size);
    } else if (strcmp(verb, "stage") == 0) {
        snprintf(out_cmd, cmd_size, "stage");
        rc = parse_stage(argc, argv, args, err_buf, err_size);
    } else if (strcmp(verb, "status") == 0) {
        snprintf(out_cmd, cmd_size, "status");
        rc = parse_no_args("status", argc, argv, err_buf, err_size);
    } else if (strcmp(verb, "close") == 0) {
        snprintf(out_cmd, cmd_size, "close");
        rc = parse_close(argc, argv, args, err_buf, err_size);
    } else if (strcmp(verb, "ping") == 0) {
        snprintf(out_cmd, cmd_size, "ping");
        rc = parse_no_args("ping", argc, argv, err_buf, err_size);
    } else if (strcmp(verb, "shutdown") == 0 || strcmp(verb, "daemon-stop") == 0) {
        snprintf(out_cmd, cmd_size, "shutdown");
        rc = parse_no_args(verb, argc, argv, err_buf, err_size);
    } else if (strcmp(verb, "see") == 0) {
        snprintf(out_cmd, cmd_size, "see");
        rc = parse_see(argc, argv, args, err_buf, err_size);
    } else if (strcmp(verb, "look") == 0) {
        snprintf(out_cmd, cmd_size, "look");
        rc = parse_look(argc, argv, args, err_buf, err_size);
    } else if (strcmp(verb, "film") == 0) {
        snprintf(out_cmd, cmd_size, "film");
        rc = parse_film(argc, argv, args, err_buf, err_size);
    } else if (strcmp(verb, "zoom") == 0) {
        snprintf(out_cmd, cmd_size, "zoom");
        rc = parse_zoom(argc, argv, args, err_buf, err_size);
    } else if (strcmp(verb, "diff") == 0) {
        snprintf(out_cmd, cmd_size, "diff");
        rc = parse_diff(argc, argv, args, err_buf, err_size);
    } else if (strcmp(verb, "matrix") == 0) {
        snprintf(out_cmd, cmd_size, "matrix");
        rc = parse_matrix(argc, argv, args, err_buf, err_size);
    } else if (strcmp(verb, "measure") == 0) {
        snprintf(out_cmd, cmd_size, "measure");
        rc = parse_measure(argc, argv, args, err_buf, err_size);
    } else if (strcmp(verb, "why") == 0) {
        snprintf(out_cmd, cmd_size, "why");
        rc = parse_why(argc, argv, args, err_buf, err_size);
    } else if (strcmp(verb, "trace") == 0) {
        snprintf(out_cmd, cmd_size, "trace");
        rc = parse_trace(argc, argv, args, err_buf, err_size);
    } else if (strcmp(verb, "click") == 0) {
        snprintf(out_cmd, cmd_size, "click");
        rc = parse_click(argc, argv, args, err_buf, err_size);
    } else if (strcmp(verb, "down") == 0) {
        snprintf(out_cmd, cmd_size, "down");
        rc = parse_down(argc, argv, args, err_buf, err_size);
    } else if (strcmp(verb, "up") == 0) {
        snprintf(out_cmd, cmd_size, "up");
        rc = parse_up(argc, argv, args, err_buf, err_size);
    } else if (strcmp(verb, "hover") == 0) {
        snprintf(out_cmd, cmd_size, "hover");
        rc = parse_hover(argc, argv, args, err_buf, err_size);
    } else if (strcmp(verb, "press") == 0) {
        snprintf(out_cmd, cmd_size, "press");
        rc = parse_press(argc, argv, args, err_buf, err_size);
    } else if (strcmp(verb, "type") == 0) {
        snprintf(out_cmd, cmd_size, "type");
        rc = parse_type(argc, argv, args, err_buf, err_size);
    } else if (strcmp(verb, "drag") == 0) {
        snprintf(out_cmd, cmd_size, "drag");
        rc = parse_drag(argc, argv, args, err_buf, err_size);
    } else if (strcmp(verb, "scroll") == 0) {
        snprintf(out_cmd, cmd_size, "scroll");
        rc = parse_scroll(argc, argv, args, err_buf, err_size);
    } else if (strcmp(verb, "resize") == 0) {
        snprintf(out_cmd, cmd_size, "resize");
        rc = parse_resize(argc, argv, args, err_buf, err_size);
    } else if (strcmp(verb, "modal") == 0) {
        snprintf(out_cmd, cmd_size, "modal");
        rc = parse_modal(argc, argv, args, err_buf, err_size);
    } else if (strcmp(verb, "do") == 0) {
        snprintf(out_cmd, cmd_size, "do");
        rc = parse_do(argc, argv, args, err_buf, err_size);
    } else if (strcmp(verb, "world") == 0) {
        rc = parse_world(argc, argv, out_cmd, cmd_size, args, err_buf, err_size);
    } else if (strcmp(verb, "clock") == 0) {
        rc = parse_clock(argc, argv, out_cmd, cmd_size, args, err_buf, err_size);
    } else if (strcmp(verb, "sweep") == 0) {
        snprintf(out_cmd, cmd_size, "sweep");
        rc = parse_sweep(argc, argv, args, err_buf, err_size);
    } else if (strcmp(verb, "hunt") == 0) {
        snprintf(out_cmd, cmd_size, "hunt");
        rc = parse_hunt(argc, argv, args, err_buf, err_size);
    } else if (strcmp(verb, "repro") == 0) {
        snprintf(out_cmd, cmd_size, "repro");
        rc = parse_repro(argc, argv, args, err_buf, err_size);
    } else if (strcmp(verb, "keep") == 0 || strcmp(verb, "promote") == 0) {
        snprintf(out_cmd, cmd_size, "keep");
        rc = parse_keep(argc, argv, args, err_buf, err_size);
    } else if (strcmp(verb, "verify") == 0) {
        snprintf(out_cmd, cmd_size, "verify");
        rc = parse_verify(argc, argv, args, err_buf, err_size);
    } else if (strcmp(verb, "verdict") == 0) {
        snprintf(out_cmd, cmd_size, "verdict");
        rc = parse_no_args("verdict", argc, argv, err_buf, err_size);
    } else {
        set_err(err_buf, err_size, "unknown command '%s' (use --help for usage)", verb);
        rc = -1;
    }
    if (rc != 0) {
        json_decref(args);
        return -1;
    }
    *out_args = args;
    return 0;
}

int scry_cli_parse_argv(
    int argc,
    char **argv,
    ScryCliCommand *out,
    char *err_buf,
    size_t err_size) {
    if (!out) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    const char *env_session = getenv(SCRY_ENV_SESSION);
    bool env_ok = env_session && env_session[0] && strlen(env_session) < sizeof(out->session);
    snprintf(out->session, sizeof(out->session), "%s", env_ok ? env_session : SCRY_DEFAULT_SESSION_NAME);

    if (argc <= 1) {
        set_err(err_buf, err_size, "missing command (use --help for usage)");
        return -1;
    }

    char **sub_argv = (char **)calloc((size_t)argc, sizeof(char *));
    if (!sub_argv) {
        set_err(err_buf, err_size, "out of memory");
        return -1;
    }
    int sub_argc = 0;
    bool after_dd = false;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (after_dd) {
            sub_argv[sub_argc++] = argv[i];
            continue;
        }
        if (strcmp(arg, "--") == 0) {
            after_dd = true;
            sub_argv[sub_argc++] = argv[i];
            continue;
        }
        const char *inl = NULL;
        const char *val = NULL;
        if (strcmp(arg, "--json") == 0) {
            out->json_output = true;
        } else if (strcmp(arg, "--verbose") == 0) {
            out->verbose = true;
        } else if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            out->show_help = true;
        } else if (strcmp(arg, "--version") == 0) {
            out->show_version = true;
        } else if (match_flag(arg, "--session", &inl)) {
            if (take_val(argc, argv, &i, inl, "--session", &val, err_buf, err_size) != 0) {
                free(sub_argv);
                return -1;
            }
            if (val[0] == '\0' || strlen(val) >= sizeof(out->session)) {
                set_err(err_buf, err_size, "invalid --session name");
                free(sub_argv);
                return -1;
            }
            snprintf(out->session, sizeof(out->session), "%s", val);
        } else if (match_flag(arg, "--state-dir", &inl)) {
            if (take_val(argc, argv, &i, inl, "--state-dir", &val, err_buf, err_size) != 0) {
                free(sub_argv);
                return -1;
            }
            if (val[0] == '\0' || strlen(val) >= sizeof(out->state_dir)) {
                set_err(err_buf, err_size, "invalid --state-dir path");
                free(sub_argv);
                return -1;
            }
            snprintf(out->state_dir, sizeof(out->state_dir), "%s", val);
        } else if (match_flag(arg, "--socket", &inl)) {
            if (take_val(argc, argv, &i, inl, "--socket", &val, err_buf, err_size) != 0) {
                free(sub_argv);
                return -1;
            }
            if (val[0] == '\0' || strlen(val) >= sizeof(out->socket_path)) {
                set_err(err_buf, err_size, "invalid --socket path");
                free(sub_argv);
                return -1;
            }
            snprintf(out->socket_path, sizeof(out->socket_path), "%s", val);
            out->has_explicit_socket = true;
        } else {
            sub_argv[sub_argc++] = argv[i];
        }
    }

    if (out->show_help || (out->show_version && sub_argc == 0)) {
        free(sub_argv);
        return 0;
    }
    if (out->show_version) {
        set_err(err_buf, err_size, "--version takes no command");
        free(sub_argv);
        return -1;
    }
    if (sub_argc == 0) {
        set_err(err_buf, err_size, "missing command (use --help for usage)");
        free(sub_argv);
        return -1;
    }
    if (strcmp(sub_argv[0], "doctor") == 0) {
        if (sub_argc > 1) {
            set_err(err_buf, err_size, "unexpected argument '%s' for doctor", sub_argv[1]);
            free(sub_argv);
            return -1;
        }
        out->is_local_doctor = true;
        snprintf(out->cmd, sizeof(out->cmd), "doctor");
        out->args = json_object();
        free(sub_argv);
        return 0;
    }

    if (strcmp(sub_argv[0], "host") == 0) {
        out->is_local_host = true;
        out->args = json_object();
        int host_rc = out->args ? parse_host(sub_argc, sub_argv, out->cmd, sizeof(out->cmd), out->args, err_buf, err_size) : -1;
        free(sub_argv);
        return host_rc;
    }

    int rc = scry_cli_parse_subcommand(
        sub_argc,
        sub_argv,
        out->cmd,
        sizeof(out->cmd),
        &out->args,
        err_buf,
        err_size);
    free(sub_argv);
    return rc;
}

void scry_cli_command_free(ScryCliCommand *cmd) {
    if (!cmd) {
        return;
    }
    if (cmd->args) {
        json_decref(cmd->args);
        cmd->args = NULL;
    }
}

void scry_cli_print_usage(void) {
    static const char k_usage[] =
        "usage: scry [GLOBAL_FLAGS] <command> [args...]\n"
        "\n"
        "Global flags (accepted before or after subcommand):\n"
        "  --json                 Emit single JSON response object on stdout\n"
        "  --session NAME         Target session name (default: $SCRY_SESSION, else default)\n"
        "  --state-dir PATH       Override scry state directory\n"
        "  --socket PATH          Override scryd Unix socket path\n"
        "  --verbose              Show full untruncated diagnostic lines\n"
        "  --version              Print the scry version and exit\n"
        "  -h, --help             Show this help text\n"
        "\n"
        "Session & Lifecycle:\n"
        "  open <binary> [--stage layout|glass] [--host vm|local] [--world PATH]\n"
        "       [--probe-dylib PATH|none] [--env NAME=VALUE]... [--ttl-ms N]\n"
        "       [--sandbox deny-default|observe] [--handshake-timeout-ms N]\n"
        "       [--auth-token-fd N] [--non-interactive] [--auth-wait-ms MS] [-- <target_args...>]\n"
        "  reload [--build \"<cmd>\"] [--replay]\n"
        "  redo | status | close [--all] | doctor | ping | shutdown | daemon-stop\n"
        "  stage layout|glass [--host vm|local] [--auth-token-fd N] [--non-interactive] [--auth-wait-ms MS]\n"
        "\n"
        "Scry.app Glass host (local Glass sessions; tokens come from --auth-token-fd or $SCRY_GLASS_AUTH_TOKEN):\n"
        "  host status | host start [--app PATH] [--wait-ms MS]\n"
        "  host authorize --target <binary> [--attach greybox|blackbox] [--sandbox deny-default|observe|none]\n"
        "       [--ttl-ms MS] [--wait-ms MS] (--print-token | --token-out-fd N)\n"
        "  host grants | host revoke (<grant-id> | --all)\n"
        "\n"
        "Perceive & Evidence:\n"
        "  see [@REF] [-i] [--diff] | look [@REF] [--annotate] [--raw] [--out PATH]\n"
        "  film [ACTION_ID|last] [--stage layout|glass] [--world \"...\"] | film --live [--duration-ms MS]\n"
        "  zoom @REF [--scale 4|8] [--grid] | diff <imgA> <imgB>\n"
        "  matrix --axes a,b,c [--presets p1,p2] | measure @REF [@REF2]\n"
        "  why [ACTION_ID|last] | trace [ACTION_ID|last] [--filter ipc,layout,ca,stalls,world]\n"
        "\n"
        "Act:\n"
        "  click [@REF] [--at X,Y] [--rev N] [--scale S] [--modifiers opt,cmd,shift] [--film]\n"
        "  down [@REF] [--at X,Y] | up [@REF] [--same-position]\n"
        "  hover @REF [--until tooltip] [--hold MS] | press [@REF] KEY\n"
        "  type [@REF] TEXT [--ime] | drag @REF (--to @REF | --by DX,DY) [--cancel]\n"
        "  scroll @REF --dy N [--dx N] [--momentum] | resize --width W --height H [--sweep]\n"
        "  modal accept|dismiss|click [@mN] | do (- | <file>) [--continue-on-error]\n"
        "\n"
        "World, Clock, Hunting & Regression:\n"
        "  world preset <name> | show | reset | set <path>=<val> | patch <ep> '<json>'\n"
        "  world rule <target> [--delay MS] [--error '<json>'] [--drop] [--once]\n"
        "  world hold <target> [--as ID] | release <ID> | record <sock> [--read-only] --out <file>\n"
        "  clock freeze | resume | step +DURATION | fire-next-timer\n"
        "  sweep [--axes ...] [--budget 30s] | hunt <id> --vary <axes> [--no-shrink]\n"
        "  repro <id> [--no-shrink]\n"
        "  keep|promote <name> [--out tests/<name>.scry] | verify <a.scry...> [--stage layout|glass]\n"
        "  verdict\n";
    fputs(k_usage, stdout);
}
