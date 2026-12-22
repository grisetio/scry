#include "glass_internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static bool g_verbose = false;
static const char *g_test = "";
static int g_tests = 0;
static int g_checks = 0;
static int g_failures = 0;
static int g_test_failures = 0;
static char g_tmp[SCRY_MAX_PATH];

static bool check_impl(bool ok, const char *expr, const char *file, int line)
{
    g_checks++;
    if (!ok) {
        g_failures++;
        g_test_failures++;
        fprintf(stderr, "FAIL [%s] %s:%d: %s\n", g_test, file, line, expr);
    }
    return ok;
}

static bool check_u64_impl(uint64_t a, uint64_t b, const char *ea, const char *eb, const char *file, int line)
{
    g_checks++;
    if (a != b) {
        g_failures++;
        g_test_failures++;
        fprintf(stderr, "FAIL [%s] %s:%d: %s == %s (%" PRIu64 " != %" PRIu64 ")\n", g_test, file, line, ea, eb, a, b);
        return false;
    }
    return true;
}

static bool check_i64_impl(int64_t a, int64_t b, const char *ea, const char *eb, const char *file, int line)
{
    g_checks++;
    if (a != b) {
        g_failures++;
        g_test_failures++;
        fprintf(stderr, "FAIL [%s] %s:%d: %s == %s (%" PRId64 " != %" PRId64 ")\n", g_test, file, line, ea, eb, a, b);
        return false;
    }
    return true;
}

static bool check_str_impl(const char *a, const char *b, const char *ea, const char *eb, const char *file, int line)
{
    g_checks++;
    bool ok = a != NULL && b != NULL && strcmp(a, b) == 0;
    if (!ok) {
        g_failures++;
        g_test_failures++;
        fprintf(stderr, "FAIL [%s] %s:%d: %s == %s (\"%s\" != \"%s\")\n", g_test, file, line, ea, eb, a ? a : "(null)", b ? b : "(null)");
    }
    return ok;
}

static bool check_has_impl(const char *hay, const char *needle, const char *eh, const char *file, int line)
{
    g_checks++;
    bool ok = hay != NULL && needle != NULL && strstr(hay, needle) != NULL;
    if (!ok) {
        g_failures++;
        g_test_failures++;
        fprintf(stderr, "FAIL [%s] %s:%d: %s contains \"%s\" (got \"%s\")\n", g_test, file, line, eh, needle ? needle : "(null)", hay ? hay : "(null)");
    }
    return ok;
}

static bool check_dbl_impl(double a, double b, double eps, const char *ea, const char *eb, const char *file, int line)
{
    g_checks++;
    if (!(fabs(a - b) <= eps)) {
        g_failures++;
        g_test_failures++;
        fprintf(stderr, "FAIL [%s] %s:%d: %s ~= %s (%.9f != %.9f)\n", g_test, file, line, ea, eb, a, b);
        return false;
    }
    return true;
}

#define CHECK(cond) check_impl((cond), #cond, __FILE__, __LINE__)
#define CHECK_U64(a, b) check_u64_impl((uint64_t)(a), (uint64_t)(b), #a, #b, __FILE__, __LINE__)
#define CHECK_I64(a, b) check_i64_impl((int64_t)(a), (int64_t)(b), #a, #b, __FILE__, __LINE__)
#define CHECK_STR(a, b) check_str_impl((a), (b), #a, #b, __FILE__, __LINE__)
#define CHECK_HAS(h, n) check_has_impl((h), (n), #h, __FILE__, __LINE__)
#define CHECK_DBL(a, b, eps) check_dbl_impl((a), (b), (eps), #a, #b, __FILE__, __LINE__)

#define NS_MS 1000000ULL

static const char *jstr(json_t *o, const char *k)
{
    return json_string_value(json_object_get(o, k));
}

static json_int_t jint(json_t *o, const char *k)
{
    return json_integer_value(json_object_get(o, k));
}

static void tmp_path(char *out, size_t cap, const char *name)
{
    snprintf(out, cap, "%s/%s", g_tmp, name);
}

static int rm_tree(const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0) return errno == ENOENT ? 0 : -1;
    if (!S_ISDIR(st.st_mode)) return unlink(path);
    DIR *d = opendir(path);
    if (!d) return -1;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char child[SCRY_MAX_PATH];
        snprintf(child, sizeof(child), "%s/%s", path, e->d_name);
        rm_tree(child);
    }
    closedir(d);
    return rmdir(path);
}

static char *read_file(const char *path, size_t *len_out)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return NULL;
    }
    char *buf = malloc((size_t)st.st_size + 1);
    ssize_t n = buf ? read(fd, buf, (size_t)st.st_size) : -1;
    close(fd);
    if (n < 0) {
        free(buf);
        return NULL;
    }
    buf[n] = '\0';
    if (len_out) *len_out = (size_t)n;
    return buf;
}

static bool one_line(const char *s)
{
    if (!s) return false;
    size_t n = strlen(s);
    return n > 1 && s[n - 1] == '\n' && memchr(s, '\n', n - 1) == NULL;
}

typedef struct {
    int rc;
    int64_t id;
    uint64_t action;
    char op[64];
    char *params;
    char code[64];
    char msg[256];
} ParseOut;

static void parse_req(const char *line, size_t len, ParseOut *o)
{
    free(o->params);
    memset(o, 0, sizeof(*o));
    o->rc = scry_glass_parse_request_line(line, len, &o->id, &o->action, o->op, sizeof(o->op), &o->params, o->code, sizeof(o->code), o->msg, sizeof(o->msg));
}

static void parse_str(const char *line, ParseOut *o)
{
    parse_req(line, strlen(line), o);
}

static void test_parse_request(void)
{
    ParseOut o = {0};
    parse_str("{\"v\":1,\"id\":7,\"op\":\"see\",\"action_id\":42,\"params\":{\"a\":1}}\n", &o);
    CHECK_I64(o.rc, 0);
    CHECK_I64(o.id, 7);
    CHECK_U64(o.action, 42);
    CHECK_STR(o.op, "see");
    CHECK_STR(o.params, "{\"a\":1}");
    CHECK_STR(o.code, "");
    parse_str("{\"v\":1,\"id\":8,\"op\":\"ping\"}\r\n", &o);
    CHECK_I64(o.rc, 0);
    CHECK_U64(o.action, 0);
    CHECK_STR(o.params, "{}");
    parse_str("{\"v\":1,\"id\":9,\"op\":\"ping\",\"params\":null,\"action_id\":null}", &o);
    CHECK_I64(o.rc, 0);
    CHECK_STR(o.params, "{}");
    CHECK_U64(o.action, 0);
    parse_str("{\"id\":7,\"op\":\"ping\"}", &o);
    CHECK_I64(o.rc, -1);
    CHECK_STR(o.code, SCRY_GLASS_ERR_INVALID_REQUEST);
    CHECK_I64(o.id, 7);
    CHECK_HAS(o.msg, "v=1");
    CHECK(o.params == NULL);
    parse_str("{\"v\":2,\"id\":7,\"op\":\"ping\"}", &o);
    CHECK_I64(o.rc, -1);
    CHECK_STR(o.code, SCRY_GLASS_ERR_INVALID_REQUEST);
    CHECK_HAS(o.msg, "v=1");
    parse_str("{\"v\":\"1\",\"id\":7,\"op\":\"ping\"}", &o);
    CHECK_I64(o.rc, -1);
    parse_str("{\"v\":1,\"op\":\"ping\"}", &o);
    CHECK_I64(o.rc, -1);
    CHECK_I64(o.id, -1);
    CHECK_HAS(o.msg, "id must be an integer");
    parse_str("{\"v\":1,\"id\":\"7\",\"op\":\"ping\"}", &o);
    CHECK_I64(o.rc, -1);
    CHECK_I64(o.id, -1);
    parse_str("{\"v\":1,\"id\":3}", &o);
    CHECK_I64(o.rc, -1);
    CHECK_HAS(o.msg, "op must be");
    CHECK_STR(o.op, "");
    parse_str("{\"v\":1,\"id\":3,\"op\":\"\"}", &o);
    CHECK_I64(o.rc, -1);
    parse_str("{\"v\":1,\"id\":3,\"op\":5}", &o);
    CHECK_I64(o.rc, -1);
    char longop[200];
    memset(longop, 'x', 100);
    longop[100] = '\0';
    char buf[512];
    snprintf(buf, sizeof(buf), "{\"v\":1,\"id\":3,\"op\":\"%s\"}", longop);
    parse_str(buf, &o);
    CHECK_I64(o.rc, -1);
    CHECK_HAS(o.msg, "op must be");
    const char *bad_params[] = {"[1]", "\"x\"", "3", "true"};
    for (size_t i = 0; i < 4; i++) {
        snprintf(buf, sizeof(buf), "{\"v\":1,\"id\":3,\"op\":\"see\",\"params\":%s}", bad_params[i]);
        parse_str(buf, &o);
        CHECK_I64(o.rc, -1);
        CHECK_HAS(o.msg, "params must be an object");
        CHECK(o.params == NULL);
    }
    parse_str("{\"v\":1,\"id\":3,\"op\":\"see\",\"action_id\":-4}", &o);
    CHECK_I64(o.rc, -1);
    CHECK_HAS(o.msg, "action_id");
    parse_str("{\"v\":1,\"id\":3,\"op\":\"see\",\"action_id\":\"4\"}", &o);
    CHECK_I64(o.rc, -1);
    parse_str("", &o);
    CHECK_I64(o.rc, -1);
    CHECK_STR(o.code, SCRY_GLASS_ERR_INVALID_REQUEST);
    parse_str("\n", &o);
    CHECK_I64(o.rc, -1);
    parse_str("{\"v\":1,", &o);
    CHECK_I64(o.rc, -1);
    CHECK_HAS(o.msg, "JSON object");
    parse_str("[1,2]", &o);
    CHECK_I64(o.rc, -1);
    parse_str("{\"v\":1,\"v\":1,\"id\":1,\"op\":\"ping\"}", &o);
    CHECK_I64(o.rc, -1);
    const char nul_tail[] = "{\"v\":1,\"id\":1,\"op\":\"ping\"}\0{\"x\":1}";
    parse_req(nul_tail, sizeof(nul_tail) - 1, &o);
    CHECK_I64(o.rc, -1);
    parse_str("{\"v\":1,\"id\":1,\"op\":\"pi\\u0000ng\"}", &o);
    CHECK_I64(o.rc, -1);
    CHECK_STR(o.op, "");
    parse_req(NULL, 5, &o);
    CHECK_I64(o.rc, -1);
    const char *prefix = "{\"v\":1,\"id\":11,\"op\":\"ping\",\"params\":{\"pad\":\"";
    const char *suffix = "\"}}";
    size_t total = SCRY_MAX_LINE_BYTES;
    size_t pad = total - strlen(prefix) - strlen(suffix);
    char *big = malloc(total + 3);
    CHECK(big != NULL);
    if (big) {
        memcpy(big, prefix, strlen(prefix));
        memset(big + strlen(prefix), 'p', pad);
        memcpy(big + strlen(prefix) + pad, suffix, strlen(suffix));
        big[total] = '\n';
        big[total + 1] = '\0';
        parse_req(big, total + 1, &o);
        CHECK_I64(o.rc, 0);
        CHECK_I64(o.id, 11);
        CHECK_U64(o.params ? strlen(o.params) : 0, pad + strlen("{\"pad\":\"\"}"));
        memmove(big + strlen(prefix) + 1, big + strlen(prefix), pad + strlen(suffix));
        big[total + 1] = '\0';
        parse_req(big, total + 1, &o);
        CHECK_I64(o.rc, -1);
        CHECK_HAS(o.msg, "request must be 1..");
        free(big);
    }
    free(o.params);
}

static void test_encode_reply(void)
{
    char *r = scry_glass_encode_reply_ok(7, 42, "{\"x\":1,\"s\":\"a\\nb\"}");
    CHECK(one_line(r));
    json_t *j = r ? json_loads(r, 0, NULL) : NULL;
    CHECK(json_is_object(j));
    CHECK_U64(json_object_size(j), 7);
    CHECK_I64(jint(j, "v"), 1);
    CHECK_STR(jstr(j, "type"), "reply");
    CHECK_I64(jint(j, "id"), 7);
    CHECK_I64(jint(j, "action_id"), 42);
    CHECK(json_is_true(json_object_get(j, "ok")));
    CHECK(json_is_null(json_object_get(j, "error")));
    CHECK(json_object_get(j, "error") != NULL);
    json_t *data = json_object_get(j, "data");
    CHECK(json_is_object(data));
    CHECK_I64(jint(data, "x"), 1);
    CHECK_STR(jstr(data, "s"), "a\nb");
    json_decref(j);
    free(r);
    r = scry_glass_encode_reply_ok(INT64_MAX, UINT32_MAX, NULL);
    j = r ? json_loads(r, 0, NULL) : NULL;
    CHECK_I64(jint(j, "id"), INT64_MAX);
    CHECK_I64(jint(j, "action_id"), UINT32_MAX);
    CHECK(json_is_object(json_object_get(j, "data")));
    CHECK_U64(json_object_size(json_object_get(j, "data")), 0);
    json_decref(j);
    free(r);
    r = scry_glass_encode_reply_ok(1, 0, "");
    j = r ? json_loads(r, 0, NULL) : NULL;
    CHECK_U64(json_object_size(json_object_get(j, "data")), 0);
    json_decref(j);
    free(r);
    CHECK(scry_glass_encode_reply_ok(1, 0, "[1]") == NULL);
    CHECK(scry_glass_encode_reply_ok(1, 0, "garbage") == NULL);
    CHECK(scry_glass_encode_reply_ok(1, 0, "\"str\"") == NULL);
    r = scry_glass_encode_reply_err(5, 9, SCRY_GLASS_ERR_TCC_DENIED, "missing \"x\"\nnext");
    CHECK(one_line(r));
    j = r ? json_loads(r, 0, NULL) : NULL;
    CHECK_U64(json_object_size(j), 6);
    CHECK_I64(jint(j, "v"), 1);
    CHECK_STR(jstr(j, "type"), "reply");
    CHECK_I64(jint(j, "id"), 5);
    CHECK_I64(jint(j, "action_id"), 9);
    CHECK(json_is_false(json_object_get(j, "ok")));
    CHECK(json_object_get(j, "data") == NULL);
    json_t *err = json_object_get(j, "error");
    CHECK_U64(json_object_size(err), 2);
    CHECK_STR(jstr(err, "code"), SCRY_GLASS_ERR_TCC_DENIED);
    CHECK_STR(jstr(err, "message"), "missing \"x\"\nnext");
    json_decref(j);
    free(r);
    r = scry_glass_encode_reply_err(-1, 0, NULL, NULL);
    j = r ? json_loads(r, 0, NULL) : NULL;
    CHECK_I64(jint(j, "id"), -1);
    CHECK_STR(jstr(json_object_get(j, "error"), "code"), "ERROR");
    CHECK_STR(jstr(json_object_get(j, "error"), "message"), "");
    json_decref(j);
    free(r);
    r = scry_glass_encode_reply_err(2, 0, "", "m");
    j = r ? json_loads(r, 0, NULL) : NULL;
    CHECK_STR(jstr(json_object_get(j, "error"), "code"), "ERROR");
    json_decref(j);
    free(r);
}

static json_t *norm(const char *line, uint64_t active, uint32_t gen)
{
    char *out = scry_glass_normalize_probe_frame(line, strlen(line), active, gen);
    if (!out) return NULL;
    CHECK(one_line(out));
    json_t *j = json_loads(out, 0, NULL);
    CHECK(json_is_object(j));
    free(out);
    return j;
}

static void test_normalize_probe(void)
{
    json_t *j = norm("{\"v\":1,\"type\":\"event\",\"kind\":\"ca_commit\",\"seq\":5,\"action_id\":0,\"detail\":\"d\",\"monotonic_ns\":100,\"duration_us\":7}\n", 77, 3);
    CHECK(j != NULL);
    CHECK_I64(jint(j, "v"), 1);
    CHECK_STR(jstr(j, "type"), "event");
    CHECK_I64(jint(j, "action_id"), 77);
    CHECK_I64(jint(j, "generation"), 3);
    json_t *ev = json_object_get(j, "event");
    CHECK_STR(jstr(ev, "kind"), "ca.commit");
    CHECK_STR(jstr(ev, "probe_kind"), "ca_commit");
    CHECK_I64(jint(ev, "seq"), 5);
    CHECK_STR(jstr(ev, "detail"), "d");
    CHECK_I64(jint(ev, "monotonic_ns"), 100);
    CHECK_I64(jint(ev, "duration_us"), 7);
    CHECK(json_object_get(ev, "action_id") == NULL);
    json_decref(j);
    j = norm("{\"v\":1,\"type\":\"event\",\"kind\":\"layout\",\"action_id\":9,\"generation\":4}", 77, 3);
    CHECK_I64(jint(j, "action_id"), 9);
    CHECK_I64(jint(j, "generation"), 4);
    CHECK_STR(jstr(json_object_get(j, "event"), "kind"), "layout");
    CHECK(json_object_get(json_object_get(j, "event"), "probe_kind") == NULL);
    json_decref(j);
    j = norm("{\"v\":1,\"type\":\"event\",\"action_id\":0,\"event\":{\"kind\":\"ca.commit\",\"seq\":2,\"target_id\":\"t\"}}", 12, 1);
    CHECK_I64(jint(j, "action_id"), 12);
    CHECK_STR(jstr(json_object_get(j, "event"), "kind"), "ca.commit");
    CHECK_STR(jstr(json_object_get(j, "event"), "target_id"), "t");
    json_decref(j);
    CHECK(norm("{\"v\":1,\"type\":\"event\",\"seq\":1}", 1, 1) == NULL);
    CHECK(norm("{\"v\":1,\"type\":\"event\",\"kind\":\"\"}", 1, 1) == NULL);
    const char *sev_names[] = {"info", "warn", "fail"};
    for (int s = 0; s < 3; s++) {
        char line[256];
        snprintf(line, sizeof(line), "{\"v\":1,\"type\":\"finding\",\"code_name\":\"NO_EFFECT\",\"code\":1,\"severity\":%d,\"summary\":\"s\",\"action_id\":0,\"measured_value\":1.5}", s);
        j = norm(line, 21, 2);
        CHECK(j != NULL);
        CHECK_STR(jstr(j, "type"), "finding");
        CHECK_I64(jint(j, "action_id"), 21);
        json_t *f = json_object_get(j, "finding");
        CHECK_STR(jstr(f, "severity"), sev_names[s]);
        CHECK_STR(jstr(f, "code"), "NO_EFFECT");
        CHECK_I64(jint(f, "code_value"), 1);
        CHECK_STR(jstr(f, "summary"), "s");
        CHECK_DBL(json_real_value(json_object_get(f, "measured_value")), 1.5, 1e-12);
        json_decref(j);
    }
    CHECK(norm("{\"v\":1,\"type\":\"finding\",\"code_name\":\"NO_EFFECT\",\"severity\":3}", 1, 1) == NULL);
    CHECK(norm("{\"v\":1,\"type\":\"finding\",\"code_name\":\"NO_EFFECT\",\"severity\":\"bad\"}", 1, 1) == NULL);
    CHECK(norm("{\"v\":1,\"type\":\"finding\",\"severity\":1}", 1, 1) == NULL);
    j = norm("{\"v\":1,\"type\":\"finding\",\"finding\":{\"code\":\"STALE_TARGET\",\"severity_name\":\"warn\",\"severity\":2}}", 4, 0);
    CHECK_STR(jstr(json_object_get(j, "finding"), "severity"), "warn");
    CHECK_STR(jstr(json_object_get(j, "finding"), "code"), "STALE_TARGET");
    json_decref(j);
    j = norm("{\"v\":1,\"id\":5,\"ok\":true,\"result\":{\"x\":1}}", 8, 0);
    CHECK_STR(jstr(j, "type"), "reply");
    CHECK_I64(jint(j, "id"), 5);
    CHECK_I64(jint(j, "action_id"), 8);
    CHECK(json_is_true(json_object_get(j, "ok")));
    CHECK(json_is_null(json_object_get(j, "error")));
    CHECK_I64(jint(json_object_get(j, "data"), "x"), 1);
    CHECK(json_object_get(j, "result") == NULL);
    json_decref(j);
    j = norm("{\"v\":1,\"type\":\"reply\",\"id\":6,\"ok\":true,\"data\":{\"y\":2},\"result\":{\"x\":1}}", 8, 0);
    CHECK_I64(jint(json_object_get(j, "data"), "y"), 2);
    json_decref(j);
    j = norm("{\"v\":1,\"id\":5,\"ok\":true,\"result\":42}", 8, 0);
    CHECK_I64(jint(json_object_get(j, "data"), "value"), 42);
    json_decref(j);
    j = norm("{\"v\":1,\"id\":5,\"ok\":true}", 8, 0);
    CHECK(json_is_object(json_object_get(j, "data")));
    json_decref(j);
    j = norm("{\"v\":1,\"id\":5,\"ok\":false,\"error\":\"boom\"}", 8, 0);
    CHECK(json_is_false(json_object_get(j, "ok")));
    CHECK_STR(jstr(json_object_get(j, "error"), "code"), "PROBE_ERROR");
    CHECK_STR(jstr(json_object_get(j, "error"), "message"), "boom");
    json_decref(j);
    j = norm("{\"v\":1,\"id\":5,\"ok\":false,\"error\":{\"code\":\"STALE_TARGET\",\"message\":\"gone\"}}", 8, 0);
    CHECK_STR(jstr(json_object_get(j, "error"), "code"), "STALE_TARGET");
    CHECK_STR(jstr(json_object_get(j, "error"), "message"), "gone");
    json_decref(j);
    j = norm("{\"v\":1,\"id\":5,\"ok\":false}", 8, 0);
    CHECK_STR(jstr(json_object_get(j, "error"), "code"), "PROBE_ERROR");
    json_decref(j);
    CHECK(norm("{\"v\":1,\"id\":\"5\",\"ok\":true}", 8, 0) == NULL);
    CHECK(norm("{\"v\":1,\"id\":5,\"ok\":1}", 8, 0) == NULL);
    j = norm("{\"v\":1,\"type\":\"observation\",\"key\":\"backdrop.luma\",\"value\":{\"a\":[1,2]},\"action_id\":0}", 31, 6);
    CHECK_STR(jstr(j, "type"), "observation");
    CHECK_I64(jint(j, "action_id"), 31);
    CHECK_I64(jint(j, "generation"), 6);
    CHECK_STR(jstr(j, "key"), "backdrop.luma");
    CHECK_I64(json_integer_value(json_array_get(json_object_get(json_object_get(j, "value"), "a"), 1)), 2);
    json_decref(j);
    j = norm("{\"v\":1,\"type\":\"observation\",\"key\":\"k\",\"value\":null}", 3, 0);
    CHECK(j != NULL && json_is_null(json_object_get(j, "value")));
    json_decref(j);
    CHECK(norm("{\"v\":1,\"type\":\"observation\",\"key\":\"\",\"value\":1}", 1, 1) == NULL);
    CHECK(norm("{\"v\":1,\"type\":\"observation\",\"value\":1}", 1, 1) == NULL);
    j = norm("{\"v\":1,\"type\":\"hello\",\"pid\":12,\"protocol\":\"scry-probe\"}", 1, 1);
    CHECK_I64(jint(j, "pid"), 12);
    json_decref(j);
    CHECK(norm("{\"v\":2,\"type\":\"event\",\"kind\":\"x\"}", 1, 1) == NULL);
    CHECK(norm("{\"type\":\"event\",\"kind\":\"x\"}", 1, 1) == NULL);
    CHECK(norm("{\"v\":1,\"type\":\"mystery\"}", 1, 1) == NULL);
    CHECK(norm("not json", 1, 1) == NULL);
    CHECK(norm("", 1, 1) == NULL);
    CHECK(norm("[1]", 1, 1) == NULL);
    CHECK(scry_glass_normalize_probe_frame(NULL, 4, 1, 1) == NULL);
}

static void test_translations(void)
{
    char out[64];
    const char *in[] = {"deny-default", "deny", "observe", "record", "off"};
    const char *exp[] = {"deny", "deny", "record", "record", "off"};
    for (size_t i = 0; i < 5; i++) {
        CHECK_I64(scry_glass_translate_sandbox_mode(in[i], out, sizeof(out)), 0);
        CHECK_STR(out, exp[i]);
    }
    strcpy(out, "stale");
    CHECK_I64(scry_glass_translate_sandbox_mode("allow-all", out, sizeof(out)), -1);
    CHECK_STR(out, "");
    CHECK_I64(scry_glass_translate_sandbox_mode("observe", out, 3), -1);
    CHECK_I64(scry_glass_translate_sandbox_mode(NULL, out, sizeof(out)), -1);
    char map[512];
    char err[256];
    size_t http = 99;
    CHECK_I64(scry_glass_translate_world_map_json("{\"/tmp/a.sock\":\"/tmp/b.sock\",\"http://example.com/api\":\"/tmp/h\",\"/tmp/c.sock\":\"/tmp/d.sock\",\"https://x.test\":\"/tmp/y\"}", map, sizeof(map), &http, err, sizeof(err)), 0);
    CHECK_HAS(map, "/tmp/a.sock=/tmp/b.sock");
    CHECK_HAS(map, "/tmp/c.sock=/tmp/d.sock");
    CHECK(strstr(map, "http") == NULL);
    CHECK_U64(strlen(map), strlen("/tmp/a.sock=/tmp/b.sock,/tmp/c.sock=/tmp/d.sock"));
    CHECK(strchr(map, ',') != NULL && strchr(strchr(map, ',') + 1, ',') == NULL);
    CHECK_U64(http, 2);
    CHECK_STR(err, "");
    http = 99;
    CHECK_I64(scry_glass_translate_world_map_json("{\"http://a\":\"/x\"}", map, sizeof(map), &http, err, sizeof(err)), 0);
    CHECK_STR(map, "");
    CHECK_U64(http, 1);
    CHECK_I64(scry_glass_translate_world_map_json("{\"http://a\":5}", map, sizeof(map), &http, err, sizeof(err)), -1);
    CHECK_HAS(err, "must map to a string");
    CHECK_U64(http, 0);
    CHECK_I64(scry_glass_translate_world_map_json("{\"rel.sock\":\"/x\"}", map, sizeof(map), &http, err, sizeof(err)), -1);
    CHECK_HAS(err, "unsupported world map entry");
    CHECK_STR(map, "");
    CHECK_I64(scry_glass_translate_world_map_json("{\"/a,b\":\"/x\"}", map, sizeof(map), &http, err, sizeof(err)), -1);
    CHECK_I64(scry_glass_translate_world_map_json("{\"/a\":\"/x=y\"}", map, sizeof(map), &http, err, sizeof(err)), -1);
    CHECK_I64(scry_glass_translate_world_map_json("{\"/a\":7}", map, sizeof(map), &http, err, sizeof(err)), -1);
    CHECK_I64(scry_glass_translate_world_map_json("[1]", map, sizeof(map), &http, err, sizeof(err)), -1);
    CHECK_HAS(err, "JSON object");
    CHECK_I64(scry_glass_translate_world_map_json("{bad", map, sizeof(map), &http, err, sizeof(err)), -1);
    CHECK_I64(scry_glass_translate_world_map_json("{\"/a\":\"/b\",\"/a\":\"/c\"}", map, sizeof(map), &http, err, sizeof(err)), -1);
    CHECK_I64(scry_glass_translate_world_map_json("{\"/tmp/aaaaaaaa\":\"/tmp/bbbbbbbbb\"}", map, 10, &http, err, sizeof(err)), -1);
    CHECK_HAS(err, "exceeds");
    CHECK_STR(map, "");
    strcpy(map, "stale");
    CHECK_I64(scry_glass_translate_world_map_json(NULL, map, sizeof(map), &http, err, sizeof(err)), 0);
    CHECK_STR(map, "");
    CHECK_I64(scry_glass_translate_world_map_json("", map, sizeof(map), NULL, NULL, 0), 0);
    CHECK_I64(scry_glass_translate_world_map_json("{}", NULL, 0, &http, err, sizeof(err)), -1);
    CHECK_I64(scry_glass_translate_clock_action("fire_next_timer", out, sizeof(out)), 0);
    CHECK_STR(out, "fire-next-timer");
    CHECK_I64(scry_glass_translate_clock_action("fire-next-timer", out, sizeof(out)), 0);
    CHECK_STR(out, "fire-next-timer");
    const char *pass[] = {"freeze", "resume", "step", "status"};
    for (size_t i = 0; i < 4; i++) {
        CHECK_I64(scry_glass_translate_clock_action(pass[i], out, sizeof(out)), 0);
        CHECK_STR(out, pass[i]);
    }
    CHECK_I64(scry_glass_translate_clock_action("explode", out, sizeof(out)), -1);
    CHECK_STR(out, "");
    CHECK_I64(scry_glass_translate_clock_action("fire_next_timer", out, 8), -1);
    CHECK_I64(scry_glass_translate_clock_action(NULL, out, sizeof(out)), -1);
}

static void test_tcc(void)
{
    const uint32_t all = SCRY_TCC_ACCESSIBILITY | SCRY_TCC_POST_EVENT | SCRY_TCC_SCREEN_RECORDING | SCRY_TCC_LISTEN_EVENT;
    ScryGlassTccState none = {0};
    ScryGlassTccState full = {.screen_recording = true, .post_event = true, .listen_event = true, .accessibility = true, .probed = true};
    CHECK_U64(scry_glass_tcc_missing(NULL, all), all);
    CHECK_U64(scry_glass_tcc_missing(&none, all), all);
    CHECK_U64(scry_glass_tcc_missing(&full, all), 0);
    CHECK_U64(scry_glass_tcc_missing(&none, 0), 0);
    ScryGlassTccState part = {.post_event = true, .accessibility = true};
    CHECK_U64(scry_glass_tcc_missing(&part, all), SCRY_TCC_SCREEN_RECORDING | SCRY_TCC_LISTEN_EVENT);
    CHECK_U64(scry_glass_tcc_missing(&part, SCRY_TCC_POST_EVENT), 0);
    CHECK_U64(scry_glass_tcc_missing(&full, 1u << 7), 1u << 7);
    char buf[512];
    strcpy(buf, "stale");
    CHECK_I64(scry_glass_format_tcc_error(0, buf, sizeof(buf)), 0);
    CHECK_STR(buf, "");
    int n = scry_glass_format_tcc_error(SCRY_TCC_ACCESSIBILITY, buf, sizeof(buf));
    CHECK_STR(buf, "TCC_PREFLIGHT_DENIED: missing Accessibility (AXIsProcessTrusted)");
    CHECK_I64(n, (int64_t)strlen(buf));
    scry_glass_format_tcc_error(all, buf, sizeof(buf));
    CHECK_STR(buf, "TCC_PREFLIGHT_DENIED: missing Accessibility (AXIsProcessTrusted), PostEvent (CGPreflightPostEventAccess), Screen Recording (CGPreflightScreenCaptureAccess), Input Monitoring (CGPreflightListenEventAccess)");
    scry_glass_format_tcc_error(SCRY_TCC_LISTEN_EVENT | (1u << 4), buf, sizeof(buf));
    CHECK_STR(buf, "TCC_PREFLIGHT_DENIED: missing Input Monitoring (CGPreflightListenEventAccess), unknown(0x10)");
    scry_glass_format_tcc_error(1u << 9, buf, sizeof(buf));
    CHECK_STR(buf, "TCC_PREFLIGHT_DENIED: missing unknown(0x200)");
    CHECK_I64(scry_glass_format_tcc_error(all, buf, 24), -1);
    CHECK_I64(scry_glass_format_tcc_error(all, NULL, 10), -1);
    CHECK_I64(scry_glass_format_tcc_error(all, buf, 0), -1);
    const char *act[] = {"click", "down", "up", "hover", "press", "type", "drag", "scroll", "resize", "modal"};
    for (size_t i = 0; i < sizeof(act) / sizeof(act[0]); i++) {
        uint32_t ax = (!strcmp(act[i], "resize") || !strcmp(act[i], "modal")) ? SCRY_TCC_ACCESSIBILITY : 0;
        for (int a = 0; a < 2; a++) {
            ScryGlassAttachMode am = a ? SCRY_GLASS_ATTACH_GREYBOX : SCRY_GLASS_ATTACH_BLACKBOX;
            CHECK_U64(scry_glass_required_tcc_for_op(SCRY_GLASS_MODE_HOST_LEASE, am, act[i]), SCRY_TCC_POST_EVENT | SCRY_TCC_LISTEN_EVENT | ax);
            CHECK_U64(scry_glass_required_tcc_for_op(SCRY_GLASS_MODE_VM_GUEST, am, act[i]), SCRY_TCC_POST_EVENT | ax);
        }
    }
    for (int m = 0; m < 2; m++) {
        ScryGlassMode mode = m ? SCRY_GLASS_MODE_HOST_LEASE : SCRY_GLASS_MODE_VM_GUEST;
        CHECK_U64(scry_glass_required_tcc_for_op(mode, SCRY_GLASS_ATTACH_GREYBOX, "see"), SCRY_TCC_NONE);
        CHECK_U64(scry_glass_required_tcc_for_op(mode, SCRY_GLASS_ATTACH_BLACKBOX, "see"), SCRY_TCC_ACCESSIBILITY);
        for (int a = 0; a < 2; a++) {
            ScryGlassAttachMode am = a ? SCRY_GLASS_ATTACH_GREYBOX : SCRY_GLASS_ATTACH_BLACKBOX;
            CHECK_U64(scry_glass_required_tcc_for_op(mode, am, "look"), SCRY_TCC_SCREEN_RECORDING);
            CHECK_U64(scry_glass_required_tcc_for_op(mode, am, "film"), SCRY_TCC_SCREEN_RECORDING);
            const char *free_ops[] = {"ping", "doctor", "lease.status", "lease.release", "clock", "metrics", "attach", "quit"};
            for (size_t i = 0; i < sizeof(free_ops) / sizeof(free_ops[0]); i++) {
                CHECK_U64(scry_glass_required_tcc_for_op(mode, am, free_ops[i]), SCRY_TCC_NONE);
            }
            CHECK_U64(scry_glass_required_tcc_for_op(mode, am, NULL), SCRY_TCC_NONE);
        }
    }
    CHECK_U64(scry_glass_required_tcc_for_op(SCRY_GLASS_MODE_HOST_LEASE, SCRY_GLASS_ATTACH_BLACKBOX, "clicks"), SCRY_TCC_NONE);
}

static ScryGlassFidelityInput full_input(void)
{
    ScryGlassFidelityInput in;
    memset(&in, 0, sizeof(in));
    in.mode = SCRY_GLASS_MODE_VM_GUEST;
    in.attach_mode = SCRY_GLASS_ATTACH_GREYBOX;
    in.tcc = (ScryGlassTccState){.screen_recording = true, .post_event = true, .listen_event = true, .accessibility = true, .probed = true};
    in.time_source = SCRY_TIME_WALL;
    in.ax_geometry_observed = true;
    in.ax_semantics_observed = true;
    in.hid_routing_observed = true;
    in.layer_pixels_observed = true;
    in.composited_glass_observed = true;
    in.live_backdrop_observed = true;
    in.real_popover_observed = true;
    in.statusbar_observed = true;
    in.modals_observed = true;
    in.promotion_120hz_measured = true;
    in.probe_connected = true;
    in.probe_ca_commits_observed = true;
    in.probe_schedule_observed = true;
    in.backing_scale = 2.0;
    in.nominal_hz = 120;
    return in;
}

static void test_fidelity_ledger(void)
{
    const uint32_t pixel_caps = SCRY_CAP_LAYER_PIXELS | SCRY_CAP_COMPOSITED_GLASS | SCRY_CAP_LIVE_BACKDROP | SCRY_CAP_REAL_POPOVER |
                                SCRY_CAP_STATUSBAR | SCRY_CAP_PROMOTION_120HZ;
    CHECK_U64(SCRY_GLASS_CAP_ALL, 0xFFFu);
    CHECK_U64(SCRY_GLASS_CAP_BLACKBOX_CEILING_120 & (SCRY_CAP_CA_COMMITS | SCRY_CAP_SCHEDULE), 0);
    ScryGlassFidelityInput in = full_input();
    ScryFidelityLedger l = scry_glass_compute_fidelity(&in);
    CHECK_U64(l.stage, SCRY_STAGE_GLASS_VM);
    CHECK_U64(l.input_path, SCRY_INPUT_HID);
    CHECK_U64(l.capture_path, SCRY_CAPTURE_DISPLAY_120);
    CHECK_U64(l.time_source, SCRY_TIME_WALL);
    CHECK_U64(l.verified_mask, SCRY_GLASS_CAP_ALL);
    CHECK_U64(l.unverified_mask, 0);
    CHECK_DBL(l.backing_scale, 2.0, 0);
    CHECK_U64(l.nominal_hz, 120);
    in.mode = SCRY_GLASS_MODE_HOST_LEASE;
    ScryFidelityLedger h = scry_glass_compute_fidelity(&in);
    CHECK_U64(h.stage, SCRY_STAGE_GLASS_HOST);
    CHECK_U64(h.verified_mask, l.verified_mask);
    for (int m = 0; m < 2; m++) {
        in = full_input();
        in.mode = m ? SCRY_GLASS_MODE_HOST_LEASE : SCRY_GLASS_MODE_VM_GUEST;
        in.attach_mode = SCRY_GLASS_ATTACH_BLACKBOX;
        l = scry_glass_compute_fidelity(&in);
        CHECK_U64(l.verified_mask & (SCRY_CAP_CA_COMMITS | SCRY_CAP_SCHEDULE), 0);
        CHECK_U64(l.unverified_mask & (SCRY_CAP_CA_COMMITS | SCRY_CAP_SCHEDULE), SCRY_CAP_CA_COMMITS | SCRY_CAP_SCHEDULE);
        CHECK_U64(l.verified_mask, SCRY_GLASS_CAP_BLACKBOX_CEILING_120);
        in.nominal_hz = 60;
        l = scry_glass_compute_fidelity(&in);
        CHECK_U64(l.verified_mask, SCRY_GLASS_CAP_BLACKBOX_CEILING_60);
        CHECK_U64(l.capture_path, SCRY_CAPTURE_DISPLAY_60);
    }
    in = full_input();
    in.probe_connected = false;
    l = scry_glass_compute_fidelity(&in);
    CHECK_U64(l.verified_mask & (SCRY_CAP_CA_COMMITS | SCRY_CAP_SCHEDULE), 0);
    in = full_input();
    in.probe_ca_commits_observed = false;
    l = scry_glass_compute_fidelity(&in);
    CHECK_U64(l.verified_mask & SCRY_CAP_CA_COMMITS, 0);
    CHECK_U64(l.verified_mask & SCRY_CAP_SCHEDULE, SCRY_CAP_SCHEDULE);
    in = full_input();
    in.nominal_hz = 60;
    l = scry_glass_compute_fidelity(&in);
    CHECK_U64(l.verified_mask & SCRY_CAP_PROMOTION_120HZ, 0);
    CHECK_U64(l.capture_path, SCRY_CAPTURE_DISPLAY_60);
    CHECK_U64(l.verified_mask, SCRY_GLASS_CAP_ALL & ~(uint32_t)SCRY_CAP_PROMOTION_120HZ);
    in.nominal_hz = 119;
    l = scry_glass_compute_fidelity(&in);
    CHECK_U64(l.verified_mask & SCRY_CAP_PROMOTION_120HZ, 0);
    in = full_input();
    in.promotion_120hz_measured = false;
    l = scry_glass_compute_fidelity(&in);
    CHECK_U64(l.verified_mask & SCRY_CAP_PROMOTION_120HZ, 0);
    CHECK_U64(l.capture_path, SCRY_CAPTURE_DISPLAY_120);
    in = full_input();
    in.time_source = SCRY_TIME_VIRTUAL;
    l = scry_glass_compute_fidelity(&in);
    CHECK_U64(l.time_source, SCRY_TIME_VIRTUAL);
    CHECK_U64(l.verified_mask & (SCRY_CAP_COMPOSITED_GLASS | SCRY_CAP_LIVE_BACKDROP | SCRY_CAP_PROMOTION_120HZ), 0);
    CHECK_U64(l.verified_mask & (SCRY_CAP_LAYER_PIXELS | SCRY_CAP_GEOMETRY), SCRY_CAP_LAYER_PIXELS | SCRY_CAP_GEOMETRY);
    in = full_input();
    in.tcc.screen_recording = false;
    l = scry_glass_compute_fidelity(&in);
    CHECK_U64(l.verified_mask & pixel_caps, 0);
    CHECK_U64(l.verified_mask & SCRY_CAP_GEOMETRY, SCRY_CAP_GEOMETRY);
    in = full_input();
    in.tcc.post_event = false;
    l = scry_glass_compute_fidelity(&in);
    CHECK_U64(l.verified_mask & SCRY_CAP_HID_ROUTING, 0);
    in = full_input();
    in.ax_geometry_observed = in.ax_semantics_observed = in.hid_routing_observed = in.layer_pixels_observed = false;
    in.composited_glass_observed = in.live_backdrop_observed = in.real_popover_observed = in.statusbar_observed = false;
    in.modals_observed = in.promotion_120hz_measured = in.probe_ca_commits_observed = in.probe_schedule_observed = false;
    l = scry_glass_compute_fidelity(&in);
    CHECK_U64(l.verified_mask, 0);
    CHECK_U64(l.unverified_mask, SCRY_GLASS_CAP_ALL);
    l = scry_glass_compute_fidelity(NULL);
    CHECK_U64(l.stage, SCRY_STAGE_GLASS_VM);
    CHECK_U64(l.verified_mask, 0);
    CHECK_U64(l.unverified_mask, SCRY_GLASS_CAP_ALL);
    CHECK_U64(l.nominal_hz, 60);
    CHECK_DBL(l.backing_scale, 1.0, 0);
    CHECK_U64(l.time_source, SCRY_TIME_WALL);
    CHECK_U64(l.capture_path, SCRY_CAPTURE_DISPLAY_60);
    const double bad_scales[] = {NAN, INFINITY, 0.0, -2.0};
    for (size_t i = 0; i < 4; i++) {
        in = full_input();
        in.backing_scale = bad_scales[i];
        l = scry_glass_compute_fidelity(&in);
        CHECK_DBL(l.backing_scale, 1.0, 0);
    }
    in = full_input();
    in.nominal_hz = 0;
    in.time_source = (ScryTimeSource)9;
    l = scry_glass_compute_fidelity(&in);
    CHECK_U64(l.nominal_hz, 60);
    CHECK_U64(l.time_source, SCRY_TIME_WALL);
    CHECK_U64(l.verified_mask & SCRY_CAP_PROMOTION_120HZ, 0);
    ScryGlassTccState none = {0};
    ScryGlassTccState ax = {.accessibility = true};
    ScryGlassTccState post = {.post_event = true};
    ScryGlassTccState post_listen = {.post_event = true, .listen_event = true};
    ScryGlassTccState screen = {.screen_recording = true};
    const uint32_t ax_caps = SCRY_CAP_GEOMETRY | SCRY_CAP_SEMANTICS | SCRY_CAP_MODALS;
    CHECK_U64(scry_glass_advertised_caps(SCRY_GLASS_MODE_VM_GUEST, SCRY_GLASS_ATTACH_BLACKBOX, &none, 120), 0);
    CHECK_U64(scry_glass_advertised_caps(SCRY_GLASS_MODE_VM_GUEST, SCRY_GLASS_ATTACH_BLACKBOX, NULL, 120), 0);
    CHECK_U64(scry_glass_advertised_caps(SCRY_GLASS_MODE_VM_GUEST, SCRY_GLASS_ATTACH_BLACKBOX, &ax, 60), ax_caps);
    CHECK_U64(scry_glass_advertised_caps(SCRY_GLASS_MODE_VM_GUEST, SCRY_GLASS_ATTACH_GREYBOX, &none, 60), ax_caps | SCRY_CAP_CA_COMMITS | SCRY_CAP_SCHEDULE);
    CHECK_U64(scry_glass_advertised_caps(SCRY_GLASS_MODE_HOST_LEASE, SCRY_GLASS_ATTACH_BLACKBOX, &post, 60), 0);
    CHECK_U64(scry_glass_advertised_caps(SCRY_GLASS_MODE_HOST_LEASE, SCRY_GLASS_ATTACH_BLACKBOX, &post_listen, 60), SCRY_CAP_HID_ROUTING);
    CHECK_U64(scry_glass_advertised_caps(SCRY_GLASS_MODE_VM_GUEST, SCRY_GLASS_ATTACH_BLACKBOX, &post, 60), SCRY_CAP_HID_ROUTING);
    CHECK_U64(scry_glass_advertised_caps(SCRY_GLASS_MODE_VM_GUEST, SCRY_GLASS_ATTACH_BLACKBOX, &screen, 60), pixel_caps & ~(uint32_t)SCRY_CAP_PROMOTION_120HZ);
    CHECK_U64(scry_glass_advertised_caps(SCRY_GLASS_MODE_VM_GUEST, SCRY_GLASS_ATTACH_BLACKBOX, &screen, 120), pixel_caps);
    for (uint32_t bits = 0; bits < 16; bits++) {
        ScryGlassTccState t = {.accessibility = (bits & 1) != 0, .post_event = (bits & 2) != 0, .screen_recording = (bits & 4) != 0, .listen_event = (bits & 8) != 0};
        for (int m = 0; m < 2; m++) {
            ScryGlassMode mode = m ? SCRY_GLASS_MODE_HOST_LEASE : SCRY_GLASS_MODE_VM_GUEST;
            CHECK_U64(scry_glass_advertised_caps(mode, SCRY_GLASS_ATTACH_BLACKBOX, &t, 120) & ~(uint32_t)SCRY_GLASS_CAP_BLACKBOX_CEILING_120, 0);
            CHECK_U64(scry_glass_advertised_caps(mode, SCRY_GLASS_ATTACH_BLACKBOX, &t, 60) & ~(uint32_t)SCRY_GLASS_CAP_BLACKBOX_CEILING_60, 0);
        }
    }
}

static void test_promotion_measure(void)
{
    double med = -1.0;
    CHECK(!scry_glass_measure_promotion_120hz(NULL, 4, 120, &med));
    CHECK_DBL(med, 0.0, 0);
    uint64_t one[1] = {1000000};
    med = -1.0;
    CHECK(!scry_glass_measure_promotion_120hz(one, 1, 120, &med));
    CHECK_DBL(med, 0.0, 0);
    uint64_t two[2] = {1000000, 1000000 + 8333333};
    CHECK(scry_glass_measure_promotion_120hz(two, 2, 120, &med));
    CHECK_DBL(med, 8.333333, 1e-6);
    CHECK(scry_glass_measure_promotion_120hz(two, 2, 120, NULL));
    CHECK(!scry_glass_measure_promotion_120hz(two, 2, 60, &med));
    CHECK(!scry_glass_measure_promotion_120hz(two, 2, 119, &med));
    uint64_t slow[4] = {1000000, 17666667, 34333334, 51000001};
    CHECK(!scry_glass_measure_promotion_120hz(slow, 4, 120, &med));
    CHECK_DBL(med, 16.666667, 1e-5);
    uint64_t edge[2] = {1000000, 11500000};
    CHECK(scry_glass_measure_promotion_120hz(edge, 2, 120, &med));
    CHECK_DBL(med, 10.5, 1e-12);
    uint64_t over[2] = {1000000, 11600000};
    CHECK(!scry_glass_measure_promotion_120hz(over, 2, 120, &med));
    uint64_t equal[3] = {1000000, 9333333, 9333333};
    CHECK(!scry_glass_measure_promotion_120hz(equal, 3, 120, &med));
    uint64_t backwards[3] = {9000000, 17000000, 12000000};
    CHECK(!scry_glass_measure_promotion_120hz(backwards, 3, 120, &med));
    uint64_t zero[3] = {0, 8333333, 16666666};
    CHECK(!scry_glass_measure_promotion_120hz(zero, 3, 120, &med));
    uint64_t outlier[5] = {1000000, 9333333, 17666666, 25999999, 75999999};
    CHECK(scry_glass_measure_promotion_120hz(outlier, 5, 120, &med));
    CHECK_DBL(med, 8.333333, 1e-5);
    uint64_t mostly_slow[4] = {1000000, 9000000, 25000000, 41000000};
    CHECK(!scry_glass_measure_promotion_120hz(mostly_slow, 4, 120, &med));
    CHECK_DBL(med, 16.0, 1e-9);
    uint64_t burst[240];
    for (size_t i = 0; i < 240; i++) burst[i] = 5000000000ULL + i * 8333333ULL;
    CHECK(scry_glass_measure_promotion_120hz(burst, 240, 120, &med));
    CHECK(scry_glass_measure_promotion_120hz(burst, 240, 144, &med));
}

static void lease_path(char *out, size_t cap, const char *name)
{
    tmp_path(out, cap, name);
    unlink(out);
}

typedef struct {
    char code[64];
    char msg[256];
} Err;

static int acquire(ScryGlassLease *l, const char *owner, bool opt_in, uint64_t now, uint64_t ttl_ms, Err *e)
{
    return scry_glass_lease_acquire(l, owner, opt_in, now, ttl_ms, e->code, sizeof(e->code), e->msg, sizeof(e->msg));
}

static int actuate(ScryGlassLease *l, const char *owner, uint64_t now, Err *e)
{
    return scry_glass_lease_check_actuation(l, owner, now, e->code, sizeof(e->code), e->msg, sizeof(e->msg));
}

static int resume(ScryGlassLease *l, const char *owner, uint64_t now, uint64_t ext, Err *e)
{
    return scry_glass_lease_resume(l, owner, now, ext, e->code, sizeof(e->code), e->msg, sizeof(e->msg));
}

static int release(ScryGlassLease *l, const char *owner, Err *e)
{
    return scry_glass_lease_release(l, owner, e->code, sizeof(e->code), e->msg, sizeof(e->msg));
}

static void test_lease_optin_args(void)
{
    char path[SCRY_MAX_PATH];
    lease_path(path, sizeof(path), "optin.lock");
    ScryGlassLease l;
    Err e;
    scry_glass_lease_init(&l, path);
    CHECK_U64(l.state, SCRY_LEASE_RELEASED);
    CHECK_I64(l.lock_fd, -1);
    CHECK_STR(l.lock_path, path);
    ScryGlassLease d;
    scry_glass_lease_init(&d, NULL);
    char expect[128];
    snprintf(expect, sizeof(expect), "/tmp/scry-host-lease-%u.lock", (unsigned)geteuid());
    CHECK_STR(d.lock_path, expect);
    CHECK_I64(acquire(&l, "alice", false, 1000, 1000, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_LEASE_REQUIRED);
    CHECK_HAS(e.msg, "opt-in");
    CHECK_U64(l.state, SCRY_LEASE_RELEASED);
    struct stat st;
    CHECK(lstat(path, &st) != 0 && errno == ENOENT);
    CHECK_I64(acquire(&l, "", true, 1000, 1000, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_INVALID_ARG);
    CHECK_I64(acquire(&l, NULL, true, 1000, 1000, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_INVALID_ARG);
    char longowner[SCRY_MAX_ID + 1];
    memset(longowner, 'o', SCRY_MAX_ID);
    longowner[SCRY_MAX_ID] = '\0';
    CHECK_I64(acquire(&l, longowner, true, 1000, 1000, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_INVALID_ARG);
    CHECK_I64(acquire(&l, "alice", true, 1000, 0, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_INVALID_ARG);
    CHECK_I64(acquire(&l, "alice", true, 1000, UINT64_MAX, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_INVALID_ARG);
    CHECK_I64(acquire(&l, "alice", true, UINT64_MAX - 10, 1, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_INVALID_ARG);
    CHECK(lstat(path, &st) != 0 && errno == ENOENT);
    CHECK_I64(acquire(&l, "alice", true, 1000000000ULL, 1000, &e), 0);
    CHECK_STR(e.code, "");
    CHECK_STR(e.msg, "");
    CHECK_U64(l.state, SCRY_LEASE_ACTIVE);
    CHECK(l.lock_fd >= 0);
    CHECK_STR(l.owner_id, "alice");
    CHECK_U64(l.acquired_ns, 1000000000ULL);
    CHECK_U64(l.ttl_ns, 1000 * NS_MS);
    CHECK_U64(l.expires_ns, 1000000000ULL + 1000 * NS_MS);
    CHECK(l.explicit_opt_in);
    CHECK(lstat(path, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0777) == 0600);
    char *body = read_file(path, NULL);
    char want[128];
    snprintf(want, sizeof(want), "owner=alice\npid=%d\n", (int)getpid());
    CHECK_HAS(body, want);
    CHECK_HAS(body, "ttl_ms=1000\n");
    free(body);
    CHECK_I64(acquire(&l, "alice", true, 1000000000ULL, 1000, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_LEASE_BUSY);
    CHECK_HAS(e.msg, "already held");
    scry_glass_lease_force_release(&l);
    CHECK_U64(l.state, SCRY_LEASE_RELEASED);
    CHECK_I64(l.lock_fd, -1);
    CHECK(!scry_glass_validate_guest_context(false, true));
    CHECK(!scry_glass_validate_guest_context(false, false));
    CHECK(scry_glass_validate_guest_context(true, false));
    CHECK(scry_glass_validate_guest_context(true, true));
    CHECK_STR(scry_glass_mode_name(SCRY_GLASS_MODE_VM_GUEST), "vm-guest");
    CHECK_STR(scry_glass_mode_name(SCRY_GLASS_MODE_HOST_LEASE), "host-lease");
    CHECK_STR(scry_glass_attach_mode_name(SCRY_GLASS_ATTACH_BLACKBOX), "blackbox");
    CHECK_STR(scry_glass_attach_mode_name(SCRY_GLASS_ATTACH_GREYBOX), "greybox");
    CHECK_STR(scry_glass_lease_state_name(SCRY_LEASE_PAUSED_HUMAN_INPUT), "paused-human-input");
    CHECK_STR(scry_glass_lease_state_name(SCRY_LEASE_EXPIRED), "expired");
    CHECK_STR(scry_glass_pause_reason_name(SCRY_LEASE_PAUSE_HUMAN_HID), "human-hid");
    CHECK_STR(scry_glass_pause_reason_name(SCRY_LEASE_PAUSE_TAP_DISABLED), "tap-disabled");
    CHECK_STR(scry_glass_pause_reason_name(SCRY_LEASE_PAUSE_TAP_COVERAGE_LOST), "tap-coverage-lost");
    CHECK_STR(scry_glass_mode_name((ScryGlassMode)9), "unknown");
}

static void test_lease_contention(void)
{
    char path[SCRY_MAX_PATH];
    lease_path(path, sizeof(path), "contend.lock");
    ScryGlassLease a, b;
    Err e;
    scry_glass_lease_init(&a, path);
    scry_glass_lease_init(&b, path);
    CHECK_I64(acquire(&a, "alice", true, 1000, 60000, &e), 0);
    CHECK_I64(acquire(&b, "bob", true, 1000, 60000, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_LEASE_BUSY);
    CHECK_HAS(e.msg, "another scry-glassd holds the host lease");
    CHECK_U64(b.state, SCRY_LEASE_RELEASED);
    CHECK_I64(b.lock_fd, -1);
    fflush(NULL);
    pid_t child = fork();
    if (child == 0) {
        ScryGlassLease c;
        Err ce;
        scry_glass_lease_init(&c, path);
        int rc = acquire(&c, "carol", true, 1000, 60000, &ce);
        _exit(rc == -1 && !strcmp(ce.code, SCRY_GLASS_ERR_HOST_LEASE_BUSY) ? 0 : 1);
    }
    int status = -1;
    CHECK(child > 0 && waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK_I64(release(&a, "alice", &e), 0);
    CHECK_I64(acquire(&b, "bob", true, 1000, 60000, &e), 0);
    CHECK_I64(release(&b, "bob", &e), 0);
    int ready[2], go[2];
    CHECK(pipe(ready) == 0 && pipe(go) == 0);
    fflush(NULL);
    child = fork();
    if (child == 0) {
        close(ready[0]);
        close(go[1]);
        ScryGlassLease c;
        Err ce;
        scry_glass_lease_init(&c, path);
        char r = acquire(&c, "carol", true, 1000, 60000, &ce) == 0 ? 'y' : 'n';
        if (write(ready[1], &r, 1) != 1) _exit(2);
        char x;
        ssize_t n = read(go[0], &x, 1);
        (void)n;
        _exit(0);
    }
    close(ready[1]);
    close(go[0]);
    char r = 0;
    CHECK(read(ready[0], &r, 1) == 1 && r == 'y');
    CHECK_I64(acquire(&a, "alice", true, 1000, 60000, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_LEASE_BUSY);
    CHECK(write(go[1], "g", 1) == 1);
    status = -1;
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK_I64(acquire(&a, "alice", true, 1000, 60000, &e), 0);
    CHECK_STR(e.code, "");
    scry_glass_lease_force_release(&a);
    close(ready[0]);
    close(go[1]);
}

static void test_lease_lockfile_safety(void)
{
    char real[SCRY_MAX_PATH], link_path[SCRY_MAX_PATH], dangling[SCRY_MAX_PATH], target[SCRY_MAX_PATH], loose[SCRY_MAX_PATH], dir[SCRY_MAX_PATH];
    lease_path(real, sizeof(real), "real.lock");
    lease_path(link_path, sizeof(link_path), "link.lock");
    lease_path(dangling, sizeof(dangling), "dangling.lock");
    lease_path(target, sizeof(target), "dangling-target.lock");
    lease_path(loose, sizeof(loose), "loose.lock");
    tmp_path(dir, sizeof(dir), "dir.lock");
    int fd = open(real, O_CREAT | O_WRONLY | O_EXCL, 0600);
    CHECK(fd >= 0);
    if (fd >= 0) close(fd);
    CHECK(symlink(real, link_path) == 0);
    CHECK(symlink(target, dangling) == 0);
    fd = open(loose, O_CREAT | O_WRONLY | O_EXCL, 0600);
    CHECK(fd >= 0 && fchmod(fd, 0644) == 0);
    if (fd >= 0) close(fd);
    CHECK(mkdir(dir, 0700) == 0);
    ScryGlassLease l;
    Err e;
    scry_glass_lease_init(&l, link_path);
    CHECK_I64(acquire(&l, "alice", true, 1000, 1000, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_LEASE_BUSY);
    CHECK_HAS(e.msg, "cannot open lease lock");
    CHECK_U64(l.state, SCRY_LEASE_RELEASED);
    struct stat st;
    CHECK(stat(real, &st) == 0 && st.st_size == 0);
    scry_glass_lease_init(&l, dangling);
    CHECK_I64(acquire(&l, "alice", true, 1000, 1000, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_LEASE_BUSY);
    CHECK(lstat(target, &st) != 0 && errno == ENOENT);
    scry_glass_lease_init(&l, loose);
    CHECK_I64(acquire(&l, "alice", true, 1000, 1000, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_LEASE_BUSY);
    CHECK_HAS(e.msg, "not a private regular file");
    scry_glass_lease_init(&l, dir);
    CHECK_I64(acquire(&l, "alice", true, 1000, 1000, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_LEASE_BUSY);
    CHECK_I64(l.lock_fd, -1);
}

static void test_lease_owner(void)
{
    char path[SCRY_MAX_PATH];
    lease_path(path, sizeof(path), "owner.lock");
    ScryGlassLease l;
    Err e;
    scry_glass_lease_init(&l, path);
    CHECK_I64(acquire(&l, "alice", true, 1000, 60000, &e), 0);
    scry_glass_lease_set_tap_status(&l, true, true, 2000);
    CHECK_I64(actuate(&l, "alice", 3000, &e), 0);
    CHECK_I64(actuate(&l, "mallory", 3000, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_LEASE_OWNER);
    CHECK_I64(actuate(&l, NULL, 3000, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_LEASE_OWNER);
    CHECK_I64(actuate(&l, "", 3000, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_LEASE_OWNER);
    CHECK_I64(release(&l, "mallory", &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_LEASE_OWNER);
    CHECK_U64(l.state, SCRY_LEASE_ACTIVE);
    CHECK(l.lock_fd >= 0);
    scry_glass_lease_on_hid_event(&l, 0, 0, getpid(), 4000);
    CHECK_I64(resume(&l, "mallory", 5000, 0, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_LEASE_OWNER);
    CHECK_U64(l.state, SCRY_LEASE_PAUSED_HUMAN_INPUT);
    CHECK_I64(release(&l, "alice", &e), 0);
}

static void test_lease_hid(void)
{
    pid_t self = getpid();
    CHECK(scry_glass_is_synthetic_event(SCRY_GLASS_EVENT_SOURCE_MAGIC, 0, self));
    CHECK(scry_glass_is_synthetic_event(SCRY_GLASS_EVENT_SOURCE_MAGIC, self, self));
    CHECK(!scry_glass_is_synthetic_event(SCRY_GLASS_EVENT_SOURCE_MAGIC, self + 1, self));
    CHECK(!scry_glass_is_synthetic_event(0, 0, self));
    CHECK(!scry_glass_is_synthetic_event(0, self, self));
    CHECK(!scry_glass_is_synthetic_event(SCRY_GLASS_EVENT_SOURCE_MAGIC + 1, 0, self));
    char path[SCRY_MAX_PATH];
    lease_path(path, sizeof(path), "hid.lock");
    ScryGlassLease l;
    Err e;
    const uint64_t t = 10 * 1000 * NS_MS;
    scry_glass_lease_init(&l, path);
    CHECK_I64(acquire(&l, "alice", true, t, 60000, &e), 0);
    scry_glass_lease_set_tap_status(&l, true, true, t);
    CHECK_U64(l.state, SCRY_LEASE_ACTIVE);
    CHECK(!scry_glass_lease_on_hid_event(&l, SCRY_GLASS_EVENT_SOURCE_MAGIC, 0, self, t + 1));
    CHECK(!scry_glass_lease_on_hid_event(&l, SCRY_GLASS_EVENT_SOURCE_MAGIC, self, self, t + 2));
    CHECK_U64(l.synthetic_event_count, 2);
    CHECK_U64(l.human_event_count, 0);
    CHECK_U64(l.state, SCRY_LEASE_ACTIVE);
    CHECK_I64(actuate(&l, "alice", t + 3, &e), 0);
    CHECK(scry_glass_lease_on_hid_event(&l, SCRY_GLASS_EVENT_SOURCE_MAGIC, self + 1, self, t + 10));
    CHECK_U64(l.state, SCRY_LEASE_PAUSED_HUMAN_INPUT);
    CHECK_U64(l.pause_reason, SCRY_LEASE_PAUSE_HUMAN_HID);
    CHECK_U64(l.human_event_count, 1);
    CHECK_U64(l.last_human_input_ns, t + 10);
    CHECK_U64(l.paused_ns, t + 10);
    CHECK_I64(actuate(&l, "alice", t + 11, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_LEASE_PAUSED);
    CHECK_HAS(e.msg, "human-hid");
    CHECK(!scry_glass_lease_on_hid_event(&l, 0, 0, self, t + 12));
    CHECK_U64(l.human_event_count, 2);
    CHECK_U64(l.last_human_input_ns, t + 12);
    CHECK_U64(l.paused_ns, t + 10);
    CHECK(!scry_glass_lease_on_hid_event(&l, SCRY_GLASS_EVENT_SOURCE_MAGIC, 0, self, t + 13));
    CHECK_U64(l.synthetic_event_count, 3);
    CHECK_U64(l.state, SCRY_LEASE_PAUSED_HUMAN_INPUT);
    uint64_t expires = l.expires_ns;
    CHECK_I64(resume(&l, "alice", t + 20, 0, &e), 0);
    CHECK_U64(l.state, SCRY_LEASE_ACTIVE);
    CHECK_U64(l.pause_reason, SCRY_LEASE_PAUSE_NONE);
    CHECK_U64(l.expires_ns, expires);
    CHECK_I64(actuate(&l, "alice", t + 21, &e), 0);
    CHECK(scry_glass_lease_on_hid_event(&l, 0, 0, self, t + 22));
    CHECK_U64(l.state, SCRY_LEASE_PAUSED_HUMAN_INPUT);
    CHECK_I64(actuate(&l, "alice", t + 23, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_LEASE_PAUSED);
    CHECK(!scry_glass_lease_on_hid_event(NULL, 0, 0, self, t));
    scry_glass_lease_force_release(&l);
}

static void test_lease_tap(void)
{
    char path[SCRY_MAX_PATH];
    lease_path(path, sizeof(path), "tap.lock");
    ScryGlassLease l;
    Err e;
    scry_glass_lease_init(&l, path);
    CHECK_I64(acquire(&l, "alice", true, 1000, 60000, &e), 0);
    scry_glass_lease_set_tap_status(&l, true, true, 2000);
    CHECK_U64(l.state, SCRY_LEASE_ACTIVE);
    scry_glass_lease_set_tap_status(&l, true, false, 3000);
    CHECK_U64(l.state, SCRY_LEASE_PAUSED_HUMAN_INPUT);
    CHECK_U64(l.pause_reason, SCRY_LEASE_PAUSE_TAP_COVERAGE_LOST);
    CHECK(!l.tap_keyboard_covered);
    CHECK_I64(resume(&l, "alice", 4000, 0, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_LEASE_PAUSED);
    CHECK_HAS(e.msg, "missing keyboard coverage");
    CHECK_U64(l.state, SCRY_LEASE_PAUSED_HUMAN_INPUT);
    scry_glass_lease_set_tap_status(&l, true, true, 5000);
    CHECK_U64(l.state, SCRY_LEASE_PAUSED_HUMAN_INPUT);
    CHECK_I64(actuate(&l, "alice", 5001, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_LEASE_PAUSED);
    CHECK_I64(resume(&l, "alice", 6000, 0, &e), 0);
    CHECK_U64(l.state, SCRY_LEASE_ACTIVE);
    scry_glass_lease_on_tap_disabled(&l, 7000);
    CHECK_U64(l.state, SCRY_LEASE_PAUSED_HUMAN_INPUT);
    CHECK_U64(l.pause_reason, SCRY_LEASE_PAUSE_TAP_DISABLED);
    CHECK(!l.tap_active);
    CHECK_I64(resume(&l, "alice", 8000, 0, &e), -1);
    CHECK_HAS(e.msg, "not active");
    scry_glass_lease_set_tap_status(&l, false, true, 9000);
    CHECK(!l.tap_keyboard_covered);
    CHECK_U64(l.state, SCRY_LEASE_PAUSED_HUMAN_INPUT);
    scry_glass_lease_set_tap_status(&l, true, true, 9500);
    CHECK_I64(resume(&l, "alice", 9600, 0, &e), 0);
    scry_glass_lease_set_tap_status(&l, false, false, 9700);
    CHECK_U64(l.pause_reason, SCRY_LEASE_PAUSE_TAP_DISABLED);
    scry_glass_lease_force_release(&l);
    scry_glass_lease_init(&l, path);
    CHECK_I64(acquire(&l, "alice", true, 1000, 60000, &e), 0);
    CHECK(!l.tap_active);
    CHECK_I64(actuate(&l, "alice", 2000, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_LEASE_PAUSED);
    CHECK_HAS(e.msg, "not active");
    CHECK_U64(l.state, SCRY_LEASE_PAUSED_HUMAN_INPUT);
    CHECK_U64(l.pause_reason, SCRY_LEASE_PAUSE_TAP_DISABLED);
    scry_glass_lease_set_tap_status(&l, true, false, 2500);
    CHECK_I64(resume(&l, "alice", 2600, 0, &e), -1);
    scry_glass_lease_set_tap_status(&l, true, true, 2700);
    CHECK_I64(resume(&l, "alice", 2800, 0, &e), 0);
    CHECK_I64(actuate(&l, "alice", 2900, &e), 0);
    scry_glass_lease_force_release(&l);
}

static void test_lease_ttl(void)
{
    char path[SCRY_MAX_PATH];
    lease_path(path, sizeof(path), "ttl.lock");
    ScryGlassLease l;
    Err e;
    const uint64_t t = 50 * 1000 * NS_MS;
    const uint64_t ttl = 100 * NS_MS;
    scry_glass_lease_init(&l, path);
    CHECK_I64(acquire(&l, "alice", true, t, 100, &e), 0);
    scry_glass_lease_set_tap_status(&l, true, true, t);
    CHECK_I64(actuate(&l, "alice", t + ttl - 1, &e), 0);
    CHECK_I64(actuate(&l, "alice", t + ttl, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_LEASE_EXPIRED);
    CHECK_U64(l.state, SCRY_LEASE_EXPIRED);
    CHECK_I64(resume(&l, "alice", t + ttl + 1, 1000, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_LEASE_EXPIRED);
    CHECK_I64(actuate(&l, "alice", t + ttl + 2, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_LEASE_EXPIRED);
    uint64_t humans = l.human_event_count;
    CHECK(!scry_glass_lease_on_hid_event(&l, 0, 0, getpid(), t + ttl + 3));
    CHECK_U64(l.human_event_count, humans);
    CHECK_U64(l.state, SCRY_LEASE_EXPIRED);
    CHECK_I64(release(&l, "alice", &e), 0);
    CHECK_U64(l.state, SCRY_LEASE_RELEASED);
    CHECK_I64(l.lock_fd, -1);
    CHECK_I64(acquire(&l, "alice", true, t, 100, &e), 0);
    scry_glass_lease_set_tap_status(&l, true, true, t);
    CHECK(scry_glass_lease_on_hid_event(&l, 0, 0, getpid(), t + 10));
    CHECK_U64(l.state, SCRY_LEASE_PAUSED_HUMAN_INPUT);
    CHECK_I64(actuate(&l, "alice", t + ttl - 1, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_LEASE_PAUSED);
    CHECK_I64(actuate(&l, "alice", t + ttl, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_LEASE_EXPIRED);
    CHECK_U64(l.state, SCRY_LEASE_EXPIRED);
    CHECK_I64(resume(&l, "alice", t + ttl + 5, 0, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_LEASE_EXPIRED);
    CHECK_I64(l.lock_fd, -1);
    CHECK_I64(acquire(&l, "alice", true, t + ttl + 6, 100, &e), 0);
    CHECK_U64(l.state, SCRY_LEASE_ACTIVE);
    CHECK_U64(l.expires_ns, t + ttl + 6 + ttl);
    scry_glass_lease_set_tap_status(&l, true, true, t + ttl + 7);
    scry_glass_lease_on_tap_disabled(&l, t + ttl + 8);
    CHECK_U64(l.state, SCRY_LEASE_PAUSED_HUMAN_INPUT);
    scry_glass_lease_set_tap_status(&l, true, true, t + 3 * ttl);
    CHECK_U64(l.state, SCRY_LEASE_EXPIRED);
    scry_glass_lease_force_release(&l);
    CHECK_I64(acquire(&l, "alice", true, t, 100, &e), 0);
    scry_glass_lease_set_tap_status(&l, true, true, t);
    CHECK(!scry_glass_lease_on_hid_event(&l, 0, 0, getpid(), t + ttl));
    CHECK_U64(l.state, SCRY_LEASE_EXPIRED);
    scry_glass_lease_force_release(&l);
    CHECK_I64(acquire(&l, "alice", true, t, 100, &e), 0);
    scry_glass_lease_set_tap_status(&l, true, true, t);
    scry_glass_lease_on_hid_event(&l, 0, 0, getpid(), t + 10);
    CHECK_I64(resume(&l, "alice", t + 50 * NS_MS, 1000, &e), 0);
    CHECK_U64(l.expires_ns, t + 50 * NS_MS + 1000 * NS_MS);
    CHECK_U64(l.ttl_ns, 1000 * NS_MS);
    CHECK_I64(actuate(&l, "alice", t + 500 * NS_MS, &e), 0);
    scry_glass_lease_on_hid_event(&l, 0, 0, getpid(), t + 600 * NS_MS);
    uint64_t before = l.expires_ns;
    CHECK_I64(resume(&l, "alice", t + 700 * NS_MS, 1, &e), 0);
    CHECK_U64(l.expires_ns, before);
    scry_glass_lease_on_hid_event(&l, 0, 0, getpid(), t + 800 * NS_MS);
    CHECK_I64(resume(&l, "alice", t + 900 * NS_MS, UINT64_MAX, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_INVALID_ARG);
    CHECK_U64(l.state, SCRY_LEASE_PAUSED_HUMAN_INPUT);
    scry_glass_lease_force_release(&l);
}

static void test_lease_release(void)
{
    char path[SCRY_MAX_PATH];
    lease_path(path, sizeof(path), "release.lock");
    ScryGlassLease l, other;
    Err e;
    scry_glass_lease_init(&l, path);
    scry_glass_lease_init(&other, path);
    CHECK_I64(release(&l, "anyone", &e), 0);
    CHECK_I64(acquire(&l, "alice", true, 1000, 60000, &e), 0);
    scry_glass_lease_note_synthetic_state(&l, 3, 5);
    CHECK_U64(l.held_buttons_mask, 3);
    CHECK_U64(l.held_modifiers_mask, 5);
    CHECK_I64(release(&l, "alice", &e), 0);
    CHECK_U64(l.state, SCRY_LEASE_RELEASED);
    CHECK_I64(l.lock_fd, -1);
    CHECK_STR(l.owner_id, "");
    CHECK_U64(l.held_buttons_mask, 0);
    CHECK_U64(l.held_modifiers_mask, 0);
    CHECK(!l.explicit_opt_in);
    struct stat st;
    CHECK(lstat(path, &st) == 0 && S_ISREG(st.st_mode));
    CHECK_I64(st.st_size, 0);
    CHECK_I64(release(&l, "alice", &e), 0);
    CHECK_I64(actuate(&l, "alice", 2000, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_LEASE_REQUIRED);
    CHECK_I64(resume(&l, "alice", 2000, 0, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_LEASE_REQUIRED);
    CHECK_I64(acquire(&other, "bob", true, 3000, 60000, &e), 0);
    CHECK_I64(release(&other, "bob", &e), 0);
    CHECK(lstat(path, &st) == 0);
    CHECK_I64(actuate(NULL, "alice", 1, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_LEASE_REQUIRED);
    CHECK_I64(release(NULL, "alice", &e), -1);
}

static void test_manifest(void)
{
    ScryGlassFrameRecord frames[3];
    memset(frames, 0, sizeof(frames));
    for (uint32_t i = 0; i < 3; i++) {
        frames[i].frame_index = i;
        frames[i].width = 3024;
        frames[i].height = 1964;
        frames[i].stride_bytes = 3024 * 4;
        frames[i].backing_scale = 2.0;
        frames[i].nominal_hz = 120;
        frames[i].capture_ns = 9000000000000000000ULL + i * 8333333ULL;
        frames[i].display_time_ns = 123456789012345678ULL + i * 8333333ULL;
        frames[i].image_rev = 100 + i;
        snprintf(frames[i].path, sizeof(frames[i].path), "/evidence/frame-%u.png", i);
    }
    ScryGlassFilmManifest m = {
        .action_id = 77,
        .nominal_hz = 120,
        .backing_scale = 2.0,
        .frame_count = 3,
        .dropped_frames = 1,
        .continuous = true,
        .promotion_120hz_measured = true,
        .median_interval_ms = 8.333333,
        .frames = frames,
    };
    char *text = NULL;
    CHECK_I64(scry_glass_manifest_to_json_string(&m, &text), 0);
    json_t *j = text ? json_loads(text, JSON_REJECT_DUPLICATES, NULL) : NULL;
    CHECK(json_is_object(j));
    CHECK_I64(jint(j, "v"), 1);
    CHECK_I64(jint(j, "action_id"), 77);
    CHECK_I64(jint(j, "nominal_hz"), 120);
    CHECK_DBL(json_real_value(json_object_get(j, "backing_scale")), 2.0, 0);
    CHECK_I64(jint(j, "frame_count"), 3);
    CHECK_I64(jint(j, "dropped_frames"), 1);
    CHECK(json_is_true(json_object_get(j, "continuous")));
    CHECK(json_is_true(json_object_get(j, "promotion_120hz_measured")));
    CHECK_DBL(json_real_value(json_object_get(j, "median_interval_ms")), 8.333333, 1e-12);
    json_t *arr = json_object_get(j, "frames");
    CHECK_U64(json_array_size(arr), 3);
    for (uint32_t i = 0; i < 3; i++) {
        json_t *f = json_array_get(arr, i);
        CHECK_I64(jint(f, "frame_index"), i);
        CHECK_STR(jstr(f, "path"), frames[i].path);
        CHECK_STR(jstr(f, "format"), "png");
        CHECK_I64(jint(f, "width"), 3024);
        CHECK_I64(jint(f, "height"), 1964);
        CHECK_I64(jint(f, "stride_bytes"), 3024 * 4);
        CHECK_DBL(json_real_value(json_object_get(f, "backing_scale")), 2.0, 0);
        CHECK_I64(jint(f, "nominal_hz"), 120);
        CHECK_U64((uint64_t)jint(f, "capture_ns"), frames[i].capture_ns);
        CHECK_U64((uint64_t)jint(f, "display_time_ns"), frames[i].display_time_ns);
        CHECK_I64(jint(f, "image_rev"), 100 + i);
    }
    json_decref(j);
    m.continuous = false;
    m.promotion_120hz_measured = false;
    m.backing_scale = NAN;
    m.median_interval_ms = INFINITY;
    char *text2 = NULL;
    CHECK_I64(scry_glass_manifest_to_json_string(&m, &text2), 0);
    j = text2 ? json_loads(text2, 0, NULL) : NULL;
    CHECK(json_is_false(json_object_get(j, "continuous")));
    CHECK(json_is_false(json_object_get(j, "promotion_120hz_measured")));
    CHECK(json_is_null(json_object_get(j, "backing_scale")));
    CHECK(json_is_null(json_object_get(j, "median_interval_ms")));
    json_decref(j);
    free(text2);
    ScryGlassFilmManifest empty = {.nominal_hz = 60, .backing_scale = 1.0};
    char *text3 = NULL;
    CHECK_I64(scry_glass_manifest_to_json_string(&empty, &text3), 0);
    j = text3 ? json_loads(text3, 0, NULL) : NULL;
    CHECK_U64(json_array_size(json_object_get(j, "frames")), 0);
    json_decref(j);
    free(text3);
    ScryGlassFilmManifest broken = {.frame_count = 2, .frames = NULL};
    char *none = (char *)"sentinel";
    CHECK_I64(scry_glass_manifest_to_json_string(&broken, &none), -1);
    CHECK(none == NULL);
    CHECK_I64(scry_glass_manifest_to_json_string(NULL, &none), -1);
    CHECK_I64(scry_glass_manifest_to_json_string(&m, NULL), -1);
    m.continuous = true;
    m.promotion_120hz_measured = true;
    m.backing_scale = 2.0;
    m.median_interval_ms = 8.333333;
    char dir[SCRY_MAX_PATH], path[SCRY_MAX_PATH];
    tmp_path(dir, sizeof(dir), "film");
    CHECK(mkdir(dir, 0700) == 0);
    snprintf(path, sizeof(path), "%s/manifest.json", dir);
    int fd = open(path, O_CREAT | O_WRONLY, 0644);
    CHECK(fd >= 0 && write(fd, "old", 3) == 3);
    if (fd >= 0) close(fd);
    CHECK_I64(scry_glass_manifest_write_file(&m, path), 0);
    size_t len = 0;
    char *body = read_file(path, &len);
    CHECK(body != NULL && text != NULL);
    if (body && text) {
        CHECK_U64(len, strlen(text) + 1);
        CHECK(strncmp(body, text, strlen(text)) == 0);
        CHECK(body[len - 1] == '\n');
    }
    free(body);
    struct stat st;
    CHECK(stat(path, &st) == 0 && (st.st_mode & 0777) == 0600);
    DIR *dh = opendir(dir);
    int entries = 0;
    struct dirent *de;
    while (dh && (de = readdir(dh)) != NULL) {
        if (de->d_name[0] == '.') continue;
        entries++;
        CHECK_STR(de->d_name, "manifest.json");
    }
    if (dh) closedir(dh);
    CHECK_I64(entries, 1);
    char missing[SCRY_MAX_PATH];
    snprintf(missing, sizeof(missing), "%s/nope/manifest.json", dir);
    CHECK_I64(scry_glass_manifest_write_file(&m, missing), -1);
    CHECK(lstat(missing, &st) != 0);
    CHECK_I64(scry_glass_manifest_write_file(&m, ""), -1);
    CHECK_I64(scry_glass_manifest_write_file(&broken, path), -1);
    free(text);
}

static void test_linebuf(void)
{
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    fcntl(sv[1], F_SETFL, fcntl(sv[1], F_GETFL) | O_NONBLOCK);
    ScryGlassLineBuf lb = {0};
    char *line = NULL;
    size_t len = 0;
    CHECK_I64(scry_glass_read_line(sv[1], &lb, 64, 0, &line, &len), 0);
    CHECK(write(sv[0], "ab", 2) == 2);
    CHECK_I64(scry_glass_read_line(sv[1], &lb, 64, 30, &line, &len), -ETIMEDOUT);
    CHECK(write(sv[0], "c\nde\n", 5) == 5);
    CHECK_I64(scry_glass_read_line(sv[1], &lb, 64, 500, &line, &len), 1);
    CHECK_STR(line, "abc");
    CHECK_U64(len, 3);
    free(line);
    CHECK_I64(scry_glass_read_line(sv[1], &lb, 64, 500, &line, &len), 1);
    CHECK_STR(line, "de");
    free(line);
    char big[100];
    memset(big, 'z', sizeof(big));
    CHECK(write(sv[0], big, sizeof(big)) == (ssize_t)sizeof(big));
    CHECK_I64(scry_glass_read_line(sv[1], &lb, 16, 500, &line, &len), -E2BIG);
    scry_glass_linebuf_free(&lb);
    CHECK(lb.buf == NULL && lb.len == 0);
    CHECK_I64(scry_glass_write_all(sv[0], "tail", 4, 500), 0);
    close(sv[0]);
    CHECK_I64(scry_glass_read_line(sv[1], &lb, 64, 500, &line, &len), -EPIPE);
    scry_glass_linebuf_free(&lb);
    pid_t peer = -1;
    int pv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pv) == 0);
    CHECK_I64(scry_glass_peer_check(pv[0], &peer), 0);
    CHECK_I64(peer, getpid());
    close(pv[0]);
    close(pv[1]);
    close(sv[1]);
}

typedef enum {
    MOCK_MAIN = 0,
    MOCK_HELLO_ONLY = 1,
    MOCK_SILENT = 2,
    MOCK_DROP = 3
} MockScript;

typedef struct {
    char path[SCRY_MAX_PATH];
    MockScript script;
    pid_t hello_pid;
    const char *protocol;
    const char *raw_hello;
    int go_fd;
    int listen_fd;
    json_t *req[4];
    int requests;
    bool ok;
} Mock;

static int mock_connect(const char *path)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    return fd;
}

static bool mock_send(int fd, const char *s)
{
    size_t n = strlen(s);
    if (write(fd, s, n) != (ssize_t)n) return false;
    return write(fd, "\n", 1) == 1;
}

static json_t *mock_read(int fd)
{
    char buf[8192];
    size_t n = 0;
    while (n + 1 < sizeof(buf)) {
        struct pollfd p = {fd, POLLIN, 0};
        if (poll(&p, 1, 5000) <= 0) return NULL;
        ssize_t r = read(fd, buf + n, 1);
        if (r <= 0) return NULL;
        if (buf[n] == '\n') break;
        n++;
    }
    buf[n] = '\0';
    return json_loads(buf, 0, NULL);
}

static void mock_wait_go(int go_fd)
{
    struct pollfd p = {go_fd, POLLIN, 0};
    if (poll(&p, 1, 10000) > 0) {
        char c;
        ssize_t r = read(go_fd, &c, 1);
        (void)r;
    }
}

static void mock_wait_close(int fd)
{
    char c;
    struct pollfd p = {fd, POLLIN, 0};
    while (poll(&p, 1, 5000) > 0 && read(fd, &c, 1) > 0) {
    }
}

static void *mock_thread(void *arg)
{
    Mock *m = arg;
    int fd = -1;
    if (m->listen_fd >= 0) {
        struct pollfd p = {m->listen_fd, POLLIN, 0};
        if (poll(&p, 1, 5000) > 0) fd = accept(m->listen_fd, NULL, NULL);
    } else {
        fd = mock_connect(m->path);
    }
    if (fd < 0) return NULL;
    char hello[256];
    if (m->raw_hello) snprintf(hello, sizeof(hello), "%s", m->raw_hello);
    else snprintf(hello, sizeof(hello), "{\"v\":1,\"type\":\"hello\",\"protocol\":\"%s\",\"pid\":%d,\"capabilities\":4095,\"offscreen\":false}", m->protocol ? m->protocol : SCRY_PROBE_PROTOCOL_NAME, (int)m->hello_pid);
    bool ok = mock_send(fd, hello);
    if (m->script == MOCK_MAIN) {
        char line[512];
        m->req[0] = mock_read(fd);
        m->requests = m->req[0] ? 1 : 0;
        ok = ok && mock_send(fd, "{\"v\":1,\"type\":\"event\",\"kind\":\"ca_commit\",\"action_id\":0,\"seq\":1}");
        ok = ok && mock_send(fd, "{\"v\":1,\"id\":999,\"ok\":true,\"result\":{}}");
        snprintf(line, sizeof(line), "{\"v\":1,\"id\":%lld,\"ok\":true,\"result\":{\"generation\":5,\"elements\":[]}}", (long long)jint(m->req[0], "id"));
        ok = ok && mock_send(fd, line);
        m->req[1] = mock_read(fd);
        m->requests += m->req[1] ? 1 : 0;
        snprintf(line, sizeof(line), "{\"v\":1,\"id\":%lld,\"ok\":false,\"error\":{\"code\":\"CLOCK_DENIED\",\"message\":\"nope\"}}", (long long)jint(m->req[1], "id"));
        ok = ok && mock_send(fd, line);
        m->req[2] = mock_read(fd);
        m->requests += m->req[2] ? 1 : 0;
        snprintf(line, sizeof(line), "{\"v\":1,\"type\":\"reply\",\"id\":%lld,\"ok\":true,\"result\":42}", (long long)jint(m->req[2], "id"));
        ok = ok && mock_send(fd, line);
        ok = ok && mock_send(fd, "{\"v\":1,\"type\":\"finding\",\"code_name\":\"NO_EFFECT\",\"severity\":2,\"summary\":\"no effect\"}");
        ok = ok && mock_send(fd, "{\"v\":1,\"type\":\"event\",\"kind\":\"timer.fire\",\"seq\":2}");
        ok = ok && mock_send(fd, "{\"v\":1,\"type\":\"event\",\"event\":{\"kind\":\"modal.sheet\",\"seq\":3}}");
        ok = ok && mock_send(fd, "this is not json");
        ok = ok && mock_send(fd, "{\"v\":1,\"id\":3,\"ok\":true,\"result\":{}}");
        ok = ok && mock_send(fd, "{\"v\":1,\"type\":\"observation\",\"key\":\"k\",\"value\":[1]}");
        mock_wait_go(m->go_fd);
    } else if (m->script == MOCK_HELLO_ONLY) {
        mock_wait_close(fd);
    } else if (m->script == MOCK_SILENT) {
        m->req[0] = mock_read(fd);
        m->requests = m->req[0] ? 1 : 0;
        mock_wait_go(m->go_fd);
    } else if (m->script == MOCK_DROP) {
        m->req[0] = mock_read(fd);
        m->requests = m->req[0] ? 1 : 0;
    }
    m->ok = ok;
    close(fd);
    return NULL;
}

typedef struct {
    char *lines[32];
    int count;
} Sink;

static void sink_fn(void *ctx, const char *line, size_t len)
{
    Sink *s = ctx;
    if (s->count < 32) s->lines[s->count++] = strndup(line, len);
}

static void sink_free(Sink *s)
{
    for (int i = 0; i < s->count; i++) free(s->lines[i]);
    s->count = 0;
}

static void mock_free(Mock *m)
{
    for (int i = 0; i < 4; i++) json_decref(m->req[i]);
    memset(m->req, 0, sizeof(m->req));
}

static void mock_init(Mock *m, const char *path, MockScript script, int go_fd)
{
    memset(m, 0, sizeof(*m));
    snprintf(m->path, sizeof(m->path), "%s", path);
    m->script = script;
    m->hello_pid = getpid();
    m->go_fd = go_fd;
    m->listen_fd = -1;
}

static uint64_t now_ms(void)
{
    return scry_glass_now_monotonic_ns() / NS_MS;
}

static void test_bridge_live(void)
{
    char path[SCRY_MAX_PATH], err[256] = "", code[64], msg[256];
    tmp_path(path, sizeof(path), "probe.sock");
    ScryGlassProbeBridge b;
    scry_glass_bridge_init(&b);
    CHECK(!scry_glass_bridge_connected(&b));
    json_t *none = scry_glass_bridge_call(&b, "see", NULL, 1, 100, -1, code, sizeof(code), msg, sizeof(msg));
    CHECK(none == NULL);
    CHECK_STR(code, SCRY_GLASS_ERR_PROBE_BRIDGE);
    CHECK_HAS(msg, "not attached");
    CHECK_I64(scry_glass_bridge_drain(&b), 0);
    CHECK_I64(scry_glass_bridge_listen(&b, path, err, sizeof(err)), 0);
    struct stat st;
    CHECK(lstat(path, &st) == 0 && S_ISSOCK(st.st_mode) && (st.st_mode & 0777) == 0600);
    CHECK_I64(scry_glass_bridge_service(&b, 0, 20, -1, err, sizeof(err)), 0);
    int go[2];
    CHECK(pipe(go) == 0);
    Mock m;
    mock_init(&m, path, MOCK_MAIN, go[0]);
    pthread_t th;
    CHECK(pthread_create(&th, NULL, mock_thread, &m) == 0);
    CHECK_I64(scry_glass_bridge_service(&b, 0, 3000, -1, err, sizeof(err)), 1);
    CHECK(scry_glass_bridge_connected(&b));
    CHECK_I64(b.peer_pid, getpid());
    CHECK_I64(jint(b.hello, "pid"), getpid());
    Sink sink = {0};
    b.sink = sink_fn;
    b.sink_ctx = &sink;
    json_t *data = scry_glass_bridge_call(&b, "see", NULL, 11, 3000, -1, code, sizeof(code), msg, sizeof(msg));
    CHECK(json_is_object(data));
    CHECK_I64(jint(data, "generation"), 5);
    CHECK(json_is_array(json_object_get(data, "elements")));
    json_decref(data);
    CHECK_U64(b.generation, 5);
    CHECK(b.ca_commits_observed);
    CHECK_U64(b.stale_replies, 1);
    CHECK_I64(sink.count, 1);
    json_t *ev = sink.count > 0 ? json_loads(sink.lines[0], 0, NULL) : NULL;
    CHECK_STR(jstr(ev, "type"), "event");
    CHECK_I64(jint(ev, "action_id"), 11);
    CHECK_STR(jstr(json_object_get(ev, "event"), "kind"), "ca.commit");
    json_decref(ev);
    json_t *params = json_pack("{s:s}", "action", "fire-next-timer");
    data = scry_glass_bridge_call(&b, "clock", params, 12, 3000, -1, code, sizeof(code), msg, sizeof(msg));
    CHECK(data == NULL);
    CHECK_STR(code, "CLOCK_DENIED");
    CHECK_STR(msg, "nope");
    data = scry_glass_bridge_call(&b, "clock", params, 13, 3000, -1, code, sizeof(code), msg, sizeof(msg));
    CHECK_I64(jint(data, "value"), 42);
    json_decref(data);
    json_decref(params);
    uint64_t deadline = now_ms() + 3000;
    while (now_ms() < deadline && (b.frames_forwarded < 5 || b.frames_rejected < 1 || b.stale_replies < 2)) {
        CHECK(scry_glass_bridge_drain(&b) >= 0);
        usleep(2000);
    }
    CHECK_U64(b.frames_forwarded, 5);
    CHECK_U64(b.frames_rejected, 1);
    CHECK_U64(b.stale_replies, 2);
    CHECK(b.schedule_observed);
    CHECK(b.modals_observed);
    CHECK_I64(sink.count, 5);
    const char *types[] = {"event", "finding", "event", "event", "observation"};
    for (int i = 1; i < sink.count && i < 5; i++) {
        json_t *f = json_loads(sink.lines[i], 0, NULL);
        CHECK_STR(jstr(f, "type"), types[i]);
        CHECK_I64(jint(f, "action_id"), 13);
        CHECK_I64(jint(f, "generation"), 5);
        if (i == 1) {
            CHECK_STR(jstr(json_object_get(f, "finding"), "severity"), "fail");
            CHECK_STR(jstr(json_object_get(f, "finding"), "code"), "NO_EFFECT");
        }
        if (i == 2) CHECK_STR(jstr(json_object_get(f, "event"), "kind"), "timer.fire");
        if (i == 3) CHECK_STR(jstr(json_object_get(f, "event"), "kind"), "modal.sheet");
        if (i == 4) CHECK_STR(jstr(f, "key"), "k");
        json_decref(f);
    }
    json_t *status = scry_glass_bridge_status_json(&b);
    CHECK(json_is_true(json_object_get(status, "connected")));
    CHECK_STR(jstr(status, "mode"), "listen");
    CHECK_I64(jint(status, "frames_forwarded"), 5);
    CHECK_I64(jint(status, "peer_pid"), getpid());
    json_decref(status);
    CHECK(write(go[1], "g", 1) == 1);
    deadline = now_ms() + 3000;
    int drc = 0;
    while (now_ms() < deadline && (drc = scry_glass_bridge_drain(&b)) >= 0) usleep(2000);
    CHECK_I64(drc, -1);
    CHECK(!scry_glass_bridge_connected(&b));
    pthread_join(th, NULL);
    CHECK(m.ok);
    CHECK_I64(m.requests, 3);
    for (int i = 0; i < 3; i++) {
        CHECK_I64(jint(m.req[i], "v"), 1);
        CHECK_I64(jint(m.req[i], "id"), i + 1);
        CHECK_I64(jint(m.req[i], "action_id"), 11 + i);
        CHECK(json_is_object(json_object_get(m.req[i], "params")));
    }
    CHECK_STR(jstr(m.req[0], "op"), "see");
    CHECK_U64(json_object_size(json_object_get(m.req[0], "params")), 0);
    CHECK_STR(jstr(m.req[1], "op"), "clock");
    CHECK_STR(jstr(json_object_get(m.req[1], "params"), "action"), "fire-next-timer");
    mock_free(&m);
    sink_free(&sink);
    b.sink = NULL;
    struct {
        pid_t pid;
        const char *protocol;
        const char *raw;
        pid_t expect;
    } rejects[] = {
        {getpid() + 1, NULL, NULL, 0},
        {getpid(), "nope", NULL, 0},
        {getpid(), NULL, NULL, 1},
        {getpid(), NULL, "hello there", 0},
        {getpid(), NULL, "{\"v\":1,\"type\":\"hello\"}", 0},
        {getpid(), NULL, "{\"v\":2,\"type\":\"hello\",\"pid\":1}", 0},
    };
    for (size_t i = 0; i < sizeof(rejects) / sizeof(rejects[0]); i++) {
        mock_init(&m, path, MOCK_HELLO_ONLY, -1);
        m.hello_pid = rejects[i].pid;
        m.protocol = rejects[i].protocol;
        m.raw_hello = rejects[i].raw;
        CHECK(pthread_create(&th, NULL, mock_thread, &m) == 0);
        err[0] = '\0';
        CHECK_I64(scry_glass_bridge_service(&b, rejects[i].expect, 3000, -1, err, sizeof(err)), -EPROTO);
        CHECK_HAS(err, "invalid libscry_probe hello");
        CHECK(!scry_glass_bridge_connected(&b));
        CHECK_I64(b.fd, -1);
        pthread_join(th, NULL);
        mock_free(&m);
    }
    mock_init(&m, path, MOCK_SILENT, go[0]);
    CHECK(pthread_create(&th, NULL, mock_thread, &m) == 0);
    CHECK_I64(scry_glass_bridge_service(&b, getpid(), 3000, -1, err, sizeof(err)), 1);
    uint64_t t0 = now_ms();
    data = scry_glass_bridge_call(&b, "see", NULL, 5, 150, -1, code, sizeof(code), msg, sizeof(msg));
    CHECK(data == NULL);
    CHECK_STR(code, SCRY_GLASS_ERR_PROBE_BRIDGE);
    CHECK_HAS(msg, "timed out");
    CHECK(now_ms() - t0 < 2000);
    CHECK(write(go[1], "g", 1) == 1);
    pthread_join(th, NULL);
    CHECK_I64(m.requests, 1);
    mock_free(&m);
    scry_glass_bridge_disconnect(&b);
    mock_init(&m, path, MOCK_DROP, -1);
    CHECK(pthread_create(&th, NULL, mock_thread, &m) == 0);
    CHECK_I64(scry_glass_bridge_service(&b, 0, 3000, -1, err, sizeof(err)), 1);
    data = scry_glass_bridge_call(&b, "see", NULL, 6, 3000, -1, code, sizeof(code), msg, sizeof(msg));
    CHECK(data == NULL);
    CHECK_STR(code, SCRY_GLASS_ERR_PROBE_BRIDGE);
    CHECK_HAS(msg, "disconnected");
    CHECK(!scry_glass_bridge_connected(&b));
    pthread_join(th, NULL);
    mock_free(&m);
    scry_glass_bridge_close(&b);
    CHECK(lstat(path, &st) != 0 && errno == ENOENT);
    CHECK_I64(b.listen_fd, -1);
    close(go[0]);
    close(go[1]);
}

static void test_bridge_connect_mode(void)
{
    char path[SCRY_MAX_PATH], err[256] = "";
    tmp_path(path, sizeof(path), "listen.sock");
    int lfd = scry_glass_listen_unix(path, err, sizeof(err));
    CHECK(lfd >= 0);
    Mock m;
    mock_init(&m, path, MOCK_HELLO_ONLY, -1);
    m.listen_fd = lfd;
    pthread_t th;
    CHECK(pthread_create(&th, NULL, mock_thread, &m) == 0);
    ScryGlassProbeBridge b;
    scry_glass_bridge_init(&b);
    CHECK_I64(scry_glass_bridge_connect(&b, path, getpid(), 3000, err, sizeof(err)), 0);
    CHECK(scry_glass_bridge_connected(&b));
    CHECK(!b.listen_mode);
    CHECK_I64(b.peer_pid, getpid());
    scry_glass_bridge_close(&b);
    pthread_join(th, NULL);
    mock_init(&m, path, MOCK_HELLO_ONLY, -1);
    m.listen_fd = lfd;
    CHECK(pthread_create(&th, NULL, mock_thread, &m) == 0);
    CHECK(scry_glass_bridge_connect(&b, path, getpid() + 1, 3000, err, sizeof(err)) < 0);
    CHECK(!scry_glass_bridge_connected(&b));
    CHECK_HAS(err, "expected");
    scry_glass_bridge_close(&b);
    pthread_join(th, NULL);
    char off_hello[256];
    snprintf(off_hello, sizeof(off_hello), "{\"v\":1,\"type\":\"hello\",\"protocol\":\"scry-probe\",\"pid\":%d,\"offscreen\":true}", (int)getpid());
    mock_init(&m, path, MOCK_HELLO_ONLY, -1);
    m.listen_fd = lfd;
    m.raw_hello = off_hello;
    CHECK(pthread_create(&th, NULL, mock_thread, &m) == 0);
    CHECK_I64(scry_glass_bridge_connect(&b, path, getpid(), 3000, err, sizeof(err)), -EPROTO);
    CHECK(!scry_glass_bridge_connected(&b));
    CHECK_HAS(err, "SCRY_PROBE_DISABLE_OFFSCREEN");
    scry_glass_bridge_close(&b);
    pthread_join(th, NULL);
    struct stat st;
    CHECK(lstat(path, &st) == 0 && S_ISSOCK(st.st_mode));
    close(lfd);
    unlink(path);
    CHECK(scry_glass_bridge_connect(&b, path, 0, 200, err, sizeof(err)) < 0);
    CHECK_HAS(err, "connect");
    char reg[SCRY_MAX_PATH];
    tmp_path(reg, sizeof(reg), "regular.sock");
    int fd = open(reg, O_CREAT | O_WRONLY, 0600);
    CHECK(fd >= 0 && write(fd, "keep", 4) == 4);
    if (fd >= 0) close(fd);
    CHECK_I64(scry_glass_listen_unix(reg, err, sizeof(err)), -EEXIST);
    CHECK_HAS(err, "refusing to replace");
    CHECK(lstat(reg, &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 4);
    char longp[300];
    memset(longp, 'a', sizeof(longp) - 1);
    longp[0] = '/';
    longp[sizeof(longp) - 1] = '\0';
    CHECK_I64(scry_glass_listen_unix(longp, err, sizeof(err)), -ENAMETOOLONG);
    CHECK_I64(scry_glass_bridge_listen(&b, reg, err, sizeof(err)), -EEXIST);
    scry_glass_bridge_close(&b);
    CHECK(lstat(reg, &st) == 0 && S_ISREG(st.st_mode));
}

static void test_lease_expiry_lock(void)
{
    char path[SCRY_MAX_PATH];
    lease_path(path, sizeof(path), "expiry.lock");
    ScryGlassLease a, b;
    Err e;
    const uint64_t t = 7 * 1000 * NS_MS;
    scry_glass_lease_init(&a, path);
    scry_glass_lease_init(&b, path);
    CHECK_I64(acquire(&a, "alice", true, t, 100, &e), 0);
    CHECK(a.lock_fd >= 0);
    CHECK_I64(acquire(&b, "bob", true, t, 100, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_LEASE_BUSY);
    CHECK(!scry_glass_lease_expire_if_due(&a, t + 100 * NS_MS - 1));
    CHECK_U64(a.state, SCRY_LEASE_ACTIVE);
    CHECK(a.lock_fd >= 0);
    CHECK(scry_glass_lease_expire_if_due(&a, t + 100 * NS_MS));
    CHECK_U64(a.state, SCRY_LEASE_EXPIRED);
    CHECK_I64(a.lock_fd, -1);
    CHECK(!scry_glass_lease_expire_if_due(&a, t + 200 * NS_MS));
    CHECK_I64(acquire(&b, "bob", true, t + 101 * NS_MS, 100, &e), 0);
    CHECK_U64(b.state, SCRY_LEASE_ACTIVE);
    scry_glass_lease_force_release(&b);
    CHECK_I64(acquire(&a, "alice", true, t, 1000, &e), 0);
    scry_glass_lease_clamp_expiry(&a, t + 2000 * NS_MS);
    CHECK_U64(a.expires_ns, t + 1000 * NS_MS);
    scry_glass_lease_clamp_expiry(&a, 0);
    CHECK_U64(a.expires_ns, t + 1000 * NS_MS);
    scry_glass_lease_clamp_expiry(&a, t + 250 * NS_MS);
    CHECK_U64(a.expires_ns, t + 250 * NS_MS);
    CHECK_U64(a.ttl_ns, 250 * NS_MS);
    CHECK(scry_glass_lease_expire_if_due(&a, t + 250 * NS_MS));
    CHECK_I64(a.lock_fd, -1);
    scry_glass_lease_set_tap_status(&a, true, true, t);
    CHECK_I64(actuate(&a, "alice", t + 260 * NS_MS, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_LEASE_EXPIRED);
    scry_glass_lease_force_release(&a);
    CHECK_I64(acquire(&a, "alice", true, t, 100, &e), 0);
    scry_glass_lease_set_tap_status(&a, true, true, t);
    CHECK(!scry_glass_lease_on_hid_event(&a, 0, 0, getpid(), t + 100 * NS_MS));
    CHECK_U64(a.state, SCRY_LEASE_EXPIRED);
    CHECK_I64(a.lock_fd, -1);
    CHECK_I64(acquire(&b, "bob", true, t + 100 * NS_MS, 100, &e), 0);
    scry_glass_lease_force_release(&b);
    scry_glass_lease_force_release(&a);
}

static void test_target_forbidden(void)
{
    const pid_t self = 4242;
    const char *self_path = "/Applications/Scry.app/Contents/MacOS/ScryApp";
    const char *app = "/Applications/Demo.app/Contents/MacOS/Demo";
    CHECK(scry_glass_target_forbidden_reason(500, self, app, self_path, "com.example.demo", "io.griset.scry") == NULL);
    CHECK(!scry_glass_target_is_forbidden(500, self, app, self_path, "com.example.demo", "io.griset.scry"));
    CHECK_HAS(scry_glass_target_forbidden_reason(1, self, app, self_path, NULL, NULL), "greater than 1");
    CHECK_HAS(scry_glass_target_forbidden_reason(0, self, app, self_path, NULL, NULL), "greater than 1");
    CHECK_HAS(scry_glass_target_forbidden_reason(-5, self, app, self_path, NULL, NULL), "greater than 1");
    CHECK_HAS(scry_glass_target_forbidden_reason(self, self, app, self_path, NULL, NULL), "host process itself");
    CHECK_HAS(scry_glass_target_forbidden_reason(500, self, self_path, self_path, NULL, NULL), "host executable itself");
    CHECK_HAS(scry_glass_target_forbidden_reason(500, self, NULL, self_path, NULL, NULL), "not canonical");
    CHECK_HAS(scry_glass_target_forbidden_reason(500, self, "relative/Demo", self_path, NULL, NULL), "not canonical");
    CHECK_HAS(scry_glass_target_forbidden_reason(500, self, app, self_path, "io.griset.scry", "io.griset.scry"), "bundle identifier");
    CHECK_HAS(scry_glass_target_forbidden_reason(500, self, app, self_path, "io.griset.scry.helper", "io.griset.scry"), "host component");
    CHECK(scry_glass_target_forbidden_reason(500, self, app, self_path, "io.griset.scryx", "io.griset.scry") == NULL);
    const char *bundles[] = {"com.apple.loginwindow", "com.apple.SecurityAgent", "com.apple.UserNotificationCenter",
                             "com.apple.systempreferences", "com.apple.controlcenter", "com.apple.dock", "com.apple.WindowServer"};
    for (size_t i = 0; i < sizeof(bundles) / sizeof(bundles[0]); i++) {
        CHECK_HAS(scry_glass_target_forbidden_reason(500, self, app, self_path, bundles[i], NULL), "protected system UI bundle");
        CHECK(scry_glass_target_is_forbidden(500, self, app, self_path, bundles[i], "io.griset.scry"));
    }
    const char *paths[] = {"/System/Library/CoreServices/loginwindow.app/Contents/MacOS/loginwindow",
                           "/System/Library/CoreServices/Dock.app/Contents/MacOS/Dock",
                           "/System/Library/CoreServices/ControlCenter.app/Contents/MacOS/ControlCenter",
                           "/System/Applications/System Settings.app/Contents/MacOS/System Settings",
                           "/System/Library/Frameworks/Security.framework/Versions/A/MachServices/SecurityAgent.bundle/Contents/MacOS/SecurityAgent",
                           "/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/WindowServer"};
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        CHECK_HAS(scry_glass_target_path_forbidden_reason(paths[i], self_path), "protected system UI process");
    }
    CHECK(scry_glass_target_path_forbidden_reason("/Applications/Dock", self_path) == NULL);
    CHECK(scry_glass_target_path_forbidden_reason("/System/Applications/TextEdit.app/Contents/MacOS/TextEdit", self_path) == NULL);
    CHECK(scry_glass_target_path_forbidden_reason(app, NULL) == NULL);
    CHECK(scry_glass_target_path_forbidden_reason(app, "") == NULL);
}

static void test_embedded_allowlist(void)
{
    const char *allowed[] = {"ping", "see", "look", "film", "click", "down", "up", "hover", "press", "type",
                             "drag", "scroll", "resize", "modal", "clock", "metrics", "lease.status", "lease.resume", "lease.release", "quit"};
    for (size_t i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i++) CHECK(scry_glass_embedded_op_allowed(allowed[i]));
    const char *denied[] = {"attach", "doctor", "lease.acquire", "lease.unknown", "session.begin_reload", "shell", "", "PING", "see ", "lease"};
    for (size_t i = 0; i < sizeof(denied) / sizeof(denied[0]); i++) CHECK(!scry_glass_embedded_op_allowed(denied[i]));
    CHECK(!scry_glass_embedded_op_allowed(NULL));
}

static void test_sandbox_match(void)
{
    char err[256];
    const char *none[] = {NULL, "", "none", "off"};
    for (size_t i = 0; i < sizeof(none) / sizeof(none[0]); i++) {
        CHECK(!scry_glass_sandbox_mode_requires_probe(none[i]));
        CHECK(scry_glass_sandbox_hello_matches(none[i], NULL, false, err, sizeof(err)));
        CHECK(scry_glass_sandbox_hello_matches(none[i], "deny", true, err, sizeof(err)));
    }
    CHECK(scry_glass_sandbox_mode_requires_probe("deny-default"));
    CHECK(scry_glass_sandbox_mode_requires_probe("deny"));
    CHECK(scry_glass_sandbox_mode_requires_probe("observe"));
    CHECK(scry_glass_sandbox_mode_requires_probe("record"));
    CHECK(!scry_glass_sandbox_mode_requires_probe("bogus"));
    CHECK(scry_glass_sandbox_hello_matches("deny-default", "deny", true, err, sizeof(err)));
    CHECK(scry_glass_sandbox_hello_matches("deny", "deny", true, err, sizeof(err)));
    CHECK(scry_glass_sandbox_hello_matches("observe", "record", true, err, sizeof(err)));
    CHECK(!scry_glass_sandbox_hello_matches("deny-default", "deny", false, err, sizeof(err)));
    CHECK_HAS(err, "posix_interpose");
    CHECK(!scry_glass_sandbox_hello_matches("deny-default", "record", true, err, sizeof(err)));
    CHECK_HAS(err, "sandbox=record");
    CHECK(!scry_glass_sandbox_hello_matches("deny-default", "off", true, err, sizeof(err)));
    CHECK(!scry_glass_sandbox_hello_matches("observe", NULL, true, err, sizeof(err)));
    CHECK_HAS(err, "(missing)");
    CHECK(!scry_glass_sandbox_hello_matches("observe", "deny", true, err, sizeof(err)));
    CHECK(!scry_glass_sandbox_hello_matches("bogus", "deny", true, err, sizeof(err)));
    CHECK_HAS(err, "unknown requested sandbox mode");
}

static ScryGlassHostReadiness ready_host(void)
{
    ScryGlassHostReadiness r;
    memset(&r, 0, sizeof(r));
    r.accessibility = r.screen_recording = r.post_event = r.listen_event = r.probed = true;
    r.display_online = r.display_active = true;
    r.display_id = 1;
    r.gui_available = r.on_console = r.login_done = r.uid_matches = true;
    r.screen_locked = 0;
    return r;
}

static void test_readiness_classify(void)
{
    ScryGlassReadinessVerdict v;
    ScryGlassHostReadiness r = ready_host();
    scry_glass_readiness_classify(&r, &v);
    CHECK(v.ready && v.permissions_ready && v.availability_ready && v.lock_state_verified);
    CHECK_U64(v.blocker_mask, 0);
    CHECK_U64(v.blocker_count, 0);
    CHECK_U64(v.gap_count, 0);
    CHECK_STR(v.screen_locked, "unlocked");
    CHECK(v.permissions_code == NULL && v.availability_code == NULL);
    r.screen_locked = -1;
    scry_glass_readiness_classify(&r, &v);
    CHECK(v.ready);
    CHECK(!v.lock_state_verified);
    CHECK_STR(v.screen_locked, "unknown");
    CHECK_U64(v.gap_count, 1);
    CHECK_HAS(v.gaps[0], "CGSSessionScreenIsLocked");
    r = ready_host();
    r.screen_locked = 1;
    scry_glass_readiness_classify(&r, &v);
    CHECK(!v.ready && v.permissions_ready && !v.availability_ready);
    CHECK_U64(v.blocker_mask, SCRY_READINESS_SCREEN_LOCKED);
    CHECK_STR(v.availability_code, SCRY_GLASS_ERR_HOST_SESSION_LOCKED);
    CHECK_STR(v.screen_locked, "locked");
    r = ready_host();
    r.accessibility = false;
    r.listen_event = false;
    scry_glass_readiness_classify(&r, &v);
    CHECK(!v.ready && !v.permissions_ready && v.availability_ready);
    CHECK_U64(v.blocker_mask, SCRY_READINESS_ACCESSIBILITY | SCRY_READINESS_LISTEN_EVENT);
    CHECK_U64(v.blocker_count, 2);
    CHECK_STR(v.permissions_code, "TCC_PREFLIGHT_DENIED");
    CHECK_STR(v.blockers[0].dimension, "permissions");
    CHECK(v.availability_code == NULL);
    r = ready_host();
    r.display_online = false;
    r.display_asleep = true;
    scry_glass_readiness_classify(&r, &v);
    CHECK(!v.availability_ready && v.permissions_ready);
    CHECK_U64(v.blocker_mask, SCRY_READINESS_DISPLAY_OFFLINE | SCRY_READINESS_DISPLAY_ASLEEP);
    CHECK_STR(v.availability_code, SCRY_GLASS_ERR_HOST_DISPLAY_UNAVAILABLE);
    r = ready_host();
    r.display_active = false;
    scry_glass_readiness_classify(&r, &v);
    CHECK_U64(v.blocker_mask, SCRY_READINESS_DISPLAY_INACTIVE);
    r = ready_host();
    r.on_console = false;
    r.login_done = false;
    r.uid_matches = false;
    scry_glass_readiness_classify(&r, &v);
    CHECK_U64(v.blocker_mask, SCRY_READINESS_OFF_CONSOLE | SCRY_READINESS_LOGIN_INCOMPLETE | SCRY_READINESS_UID_MISMATCH);
    CHECK_STR(v.availability_code, SCRY_GLASS_ERR_HOST_SESSION_LOCKED);
    CHECK_STR(v.blockers[0].dimension, "availability");
    r = ready_host();
    r.gui_available = false;
    r.on_console = false;
    scry_glass_readiness_classify(&r, &v);
    CHECK_U64(v.blocker_mask, SCRY_READINESS_NO_GUI_SESSION);
    scry_glass_readiness_classify(NULL, &v);
    CHECK(!v.ready && !v.permissions_ready && !v.availability_ready);
    CHECK(v.blocker_mask & SCRY_READINESS_TCC_NOT_PROBED);
    CHECK(v.blocker_mask & SCRY_READINESS_NO_GUI_SESSION);
    CHECK(v.blocker_mask & SCRY_READINESS_DISPLAY_OFFLINE);
    CHECK(!(v.blocker_mask & SCRY_READINESS_SCREEN_LOCKED));
    CHECK(!v.lock_state_verified);
    CHECK(v.blocker_count <= SCRY_READINESS_MAX_BLOCKERS);
    CHECK_STR(v.permissions_code, "TCC_PREFLIGHT_DENIED");
}

static void test_host_dirs(void)
{
    char out[SCRY_MAX_PATH], err[256] = "";
    CHECK_I64(scry_glass_host_select_dir("/Users/k", "/var/folders/xy/T", out, sizeof(out)), 0);
    CHECK_STR(out, "/Users/k/Library/Application Support/Scry");
    CHECK_I64(scry_glass_host_select_dir("/Users/k/", "/var/folders/xy/T", out, sizeof(out)), 0);
    CHECK_STR(out, "/Users/k/Library/Application Support/Scry");
    char home[128];
    memset(home, 'h', sizeof(home) - 1);
    home[0] = '/';
    home[sizeof(home) - 1] = '\0';
    CHECK_I64(scry_glass_host_select_dir(home, "/var/folders/xy/T/", out, sizeof(out)), 1);
    CHECK_STR(out, "/var/folders/xy/T/scry-host");
    size_t limit = SCRY_GLASS_HOST_SUN_PATH_CAP - SCRY_GLASS_HOST_PROBE_SUFFIX_BYTES - 1 - strlen("/" SCRY_GLASS_HOST_APP_SUPPORT_SUBDIR);
    char edge[128];
    memset(edge, 'e', limit);
    edge[0] = '/';
    edge[limit] = '\0';
    CHECK_I64(scry_glass_host_select_dir(edge, "/tmp", out, sizeof(out)), 0);
    CHECK_U64(strlen(out) + SCRY_GLASS_HOST_PROBE_SUFFIX_BYTES, SCRY_GLASS_HOST_SUN_PATH_CAP - 1);
    edge[limit] = 'e';
    edge[limit + 1] = '\0';
    CHECK_I64(scry_glass_host_select_dir(edge, "/tmp", out, sizeof(out)), 1);
    CHECK_I64(scry_glass_host_select_dir(NULL, "/tmp", out, sizeof(out)), 1);
    CHECK_I64(scry_glass_host_select_dir("relative", "/tmp", out, sizeof(out)), 1);
    CHECK_I64(scry_glass_host_select_dir(home, home, out, sizeof(out)), -ENAMETOOLONG);
    CHECK_I64(scry_glass_host_select_dir(home, NULL, out, sizeof(out)), -ENAMETOOLONG);
    CHECK_I64(scry_glass_host_select_dir("/Users/k", "/tmp", out, 8), -ENAMETOOLONG);
    CHECK_I64(scry_glass_host_select_dir("/Users/k", "/tmp", NULL, 0), -EINVAL);
    char runtime[SCRY_MAX_PATH], dir[SCRY_MAX_PATH], sock[SCRY_MAX_PATH], dir2[SCRY_MAX_PATH], sock2[SCRY_MAX_PATH];
    tmp_path(runtime, sizeof(runtime), "rt/nested");
    CHECK_I64(scry_glass_host_create_probe_dir(runtime, dir, sizeof(dir), sock, sizeof(sock), err, sizeof(err)), 0);
    struct stat st;
    CHECK(lstat(runtime, &st) == 0 && S_ISDIR(st.st_mode) && (st.st_mode & 0777) == 0700 && st.st_uid == geteuid());
    CHECK(lstat(dir, &st) == 0 && S_ISDIR(st.st_mode) && (st.st_mode & 0777) == 0700);
    CHECK(strlen(sock) < SCRY_GLASS_HOST_SUN_PATH_CAP);
    CHECK_U64(strlen(sock), strlen(runtime) + 1 + strlen(SCRY_GLASS_HOST_PROBE_PARENT) + 1 + SCRY_GLASS_HOST_PROBE_TOKEN_HEX + 1 + strlen(SCRY_GLASS_HOST_PROBE_SOCKET_NAME));
    CHECK(strncmp(sock, dir, strlen(dir)) == 0);
    CHECK_I64(scry_glass_host_create_probe_dir(runtime, dir2, sizeof(dir2), sock2, sizeof(sock2), err, sizeof(err)), 0);
    CHECK(strcmp(dir, dir2) != 0);
    int lfd = scry_glass_listen_unix(sock, err, sizeof(err));
    CHECK(lfd >= 0);
    if (lfd >= 0) close(lfd);
    CHECK_I64(scry_glass_host_cleanup_probe_dir(dir, sock), 0);
    CHECK(lstat(sock, &st) != 0 && errno == ENOENT);
    CHECK(lstat(dir, &st) != 0 && errno == ENOENT);
    CHECK_I64(scry_glass_host_cleanup_probe_dir(dir, sock), 0);
    char regular[SCRY_MAX_PATH];
    snprintf(regular, sizeof(regular), "%s/%s", dir2, SCRY_GLASS_HOST_PROBE_SOCKET_NAME);
    int fd = open(regular, O_CREAT | O_WRONLY, 0600);
    CHECK(fd >= 0);
    if (fd >= 0) close(fd);
    CHECK_I64(scry_glass_host_cleanup_probe_dir(dir2, regular), -EPERM);
    CHECK(lstat(regular, &st) == 0 && S_ISREG(st.st_mode));
    unlink(regular);
    CHECK_I64(scry_glass_host_cleanup_probe_dir(dir2, NULL), 0);
    char link_rt[SCRY_MAX_PATH];
    tmp_path(link_rt, sizeof(link_rt), "rt-link");
    CHECK(symlink(runtime, link_rt) == 0);
    CHECK(scry_glass_host_ensure_private_dir(link_rt, err, sizeof(err)) < 0);
    CHECK(scry_glass_host_create_probe_dir(link_rt, dir, sizeof(dir), sock, sizeof(sock), err, sizeof(err)) < 0);
    unlink(link_rt);
    CHECK(chmod(runtime, 0755) == 0);
    CHECK_I64(scry_glass_host_ensure_private_dir(runtime, err, sizeof(err)), 0);
    CHECK(lstat(runtime, &st) == 0 && (st.st_mode & 0777) == 0700);
    CHECK_I64(scry_glass_host_create_probe_dir(runtime, dir, 4, sock, sizeof(sock), err, sizeof(err)), -ENAMETOOLONG);
    char longrt[SCRY_MAX_PATH];
    tmp_path(longrt, sizeof(longrt), "rt-long-xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx");
    CHECK_I64(scry_glass_host_create_probe_dir(longrt, dir, sizeof(dir), sock, sizeof(sock), err, sizeof(err)), -ENAMETOOLONG);
    CHECK_HAS(err, "sockaddr_un");
    rmdir(longrt);
}

static void test_atomic_at(void)
{
    char root[SCRY_MAX_PATH], err[256] = "";
    tmp_path(root, sizeof(root), "evidence");
    CHECK_I64(scry_glass_open_evidence_dir(root, err, sizeof(err)), -ENOENT);
    CHECK_HAS(err, "open evidence dir");
    CHECK_I64(scry_glass_open_evidence_dir("relative", err, sizeof(err)), -EINVAL);
    CHECK(mkdir(root, 0700) == 0);
    char link[SCRY_MAX_PATH];
    tmp_path(link, sizeof(link), "evidence-link");
    CHECK(symlink(root, link) == 0);
    CHECK(scry_glass_open_evidence_dir(link, err, sizeof(err)) < 0);
    int dfd = scry_glass_open_evidence_dir(root, err, sizeof(err));
    CHECK(dfd >= 0);
    CHECK_I64(scry_glass_write_file_atomic_at(dfd, "a.txt", "hello", 5), 0);
    char path[SCRY_MAX_PATH];
    snprintf(path, sizeof(path), "%s/a.txt", root);
    size_t len = 0;
    char *body = read_file(path, &len);
    CHECK_STR(body, "hello");
    free(body);
    struct stat st;
    CHECK(lstat(path, &st) == 0 && (st.st_mode & 0777) == 0600);
    CHECK_I64(scry_glass_write_file_atomic_at(dfd, "a.txt", "bye", 3), 0);
    body = read_file(path, &len);
    CHECK_STR(body, "bye");
    free(body);
    CHECK_I64(scry_glass_write_file_atomic_at(dfd, "../escape", "x", 1), -EINVAL);
    CHECK_I64(scry_glass_write_file_atomic_at(dfd, "a/b", "x", 1), -EINVAL);
    CHECK_I64(scry_glass_write_file_atomic_at(dfd, "", "x", 1), -EINVAL);
    CHECK_I64(scry_glass_write_file_atomic_at(-1, "a.txt", "x", 1), -EINVAL);
    int sub = scry_glass_open_private_dir_at(dfd, "film-1", true);
    CHECK(sub >= 0);
    char subpath[SCRY_MAX_PATH];
    snprintf(subpath, sizeof(subpath), "%s/film-1", root);
    CHECK(lstat(subpath, &st) == 0 && S_ISDIR(st.st_mode));
    CHECK_I64(scry_glass_open_private_dir_at(dfd, "missing", false), -ENOENT);
    CHECK_I64(scry_glass_open_private_dir_at(dfd, "..", true), -EINVAL);
    char target[SCRY_MAX_PATH], lnk[SCRY_MAX_PATH];
    tmp_path(target, sizeof(target), "outside");
    CHECK(mkdir(target, 0700) == 0);
    snprintf(lnk, sizeof(lnk), "%s/linked", root);
    CHECK(symlink(target, lnk) == 0);
    CHECK(scry_glass_open_private_dir_at(dfd, "linked", false) < 0);
    CHECK(scry_glass_write_file_atomic_at(dfd, "linked", "x", 1) == 0);
    CHECK(lstat(lnk, &st) == 0 && S_ISREG(st.st_mode));
    ScryGlassFrameRecord fr;
    memset(&fr, 0, sizeof(fr));
    fr.width = 10;
    fr.height = 10;
    fr.backing_scale = 2.0;
    snprintf(fr.path, sizeof(fr.path), "frame-0.png");
    ScryGlassFilmManifest m = {.action_id = 9, .nominal_hz = 60, .backing_scale = 2.0, .frame_count = 1, .frames = &fr};
    if (sub >= 0) {
        CHECK_I64(scry_glass_manifest_write_at(&m, sub, "manifest.json"), 0);
        char mp[SCRY_MAX_PATH];
        snprintf(mp, sizeof(mp), "%s/manifest.json", subpath);
        body = read_file(mp, &len);
        json_t *j = body ? json_loads(body, 0, NULL) : NULL;
        CHECK_I64(jint(j, "action_id"), 9);
        CHECK_I64(jint(j, "frame_count"), 1);
        json_decref(j);
        free(body);
        close(sub);
    }
    DIR *dir = opendir(root);
    struct dirent *ent;
    int temps = 0;
    while (dir && (ent = readdir(dir)) != NULL) {
        if (strstr(ent->d_name, ".tmp-")) temps++;
    }
    if (dir) closedir(dir);
    CHECK_I64(temps, 0);
    if (dfd >= 0) close(dfd);
    unlink(link);
}

static void test_peek_line(void)
{
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    int fl = fcntl(sv[0], F_GETFL);
    CHECK(fcntl(sv[0], F_SETFL, fl | O_NONBLOCK) == 0);
    char *line = NULL;
    size_t len = 0;
    CHECK_I64(scry_glass_peek_line(sv[0], 1024, &line, &len), -EAGAIN);
    CHECK(write(sv[1], "{\"op\":\"see\"", 11) == 11);
    CHECK_I64(scry_glass_peek_line(sv[0], 1024, &line, &len), -EAGAIN);
    CHECK(write(sv[1], "}\n{\"op\":\"session.begin_reload\"}\n", 32) == 32);
    CHECK_I64(scry_glass_peek_line(sv[0], 1024, &line, &len), 1);
    CHECK_U64(len, 12);
    CHECK_STR(line, "{\"op\":\"see\"}");
    free(line);
    CHECK_I64(scry_glass_peek_line(sv[0], 1024, &line, &len), 1);
    CHECK_STR(line, "{\"op\":\"see\"}");
    free(line);
    CHECK_I64(scry_glass_consume_bytes(sv[0], len + 1), 0);
    CHECK_I64(scry_glass_peek_line(sv[0], 1024, &line, &len), 1);
    CHECK_STR(line, "{\"op\":\"session.begin_reload\"}");
    free(line);
    char rest[64] = "";
    ssize_t n = read(sv[0], rest, sizeof(rest) - 1);
    CHECK_I64(n, 30);
    char big[300];
    memset(big, 'x', sizeof(big));
    CHECK(write(sv[1], big, sizeof(big)) == (ssize_t)sizeof(big));
    CHECK_I64(scry_glass_peek_line(sv[0], 128, &line, &len), -E2BIG);
    CHECK_I64(scry_glass_peek_line(sv[0], 4096, &line, &len), -EAGAIN);
    CHECK_I64(scry_glass_consume_bytes(sv[0], sizeof(big)), 0);
    close(sv[1]);
    CHECK_I64(scry_glass_peek_line(sv[0], 1024, &line, &len), 0);
    close(sv[0]);
}

static void test_bridge_strict(void)
{
    char path[SCRY_MAX_PATH], err[256] = "", code[64], msg[256];
    tmp_path(path, sizeof(path), "strict.sock");
    ScryGlassProbeBridge b;
    scry_glass_bridge_init(&b);
    CHECK_I64(scry_glass_bridge_listen(&b, path, err, sizeof(err)), 0);
    char hello[256];
    Mock m;
    pthread_t th;
    snprintf(hello, sizeof(hello), "{\"v\":1,\"type\":\"hello\",\"pid\":%d}", (int)getpid());
    mock_init(&m, path, MOCK_HELLO_ONLY, -1);
    m.raw_hello = hello;
    CHECK(pthread_create(&th, NULL, mock_thread, &m) == 0);
    CHECK_I64(scry_glass_bridge_service(&b, getpid(), 3000, -1, err, sizeof(err)), -EPROTO);
    CHECK_HAS(err, "explicit offscreen=false");
    CHECK(!scry_glass_bridge_connected(&b));
    pthread_join(th, NULL);
    mock_free(&m);
    snprintf(hello, sizeof(hello), "{\"v\":1,\"type\":\"hello\",\"pid\":%d,\"offscreen\":0}", (int)getpid());
    mock_init(&m, path, MOCK_HELLO_ONLY, -1);
    m.raw_hello = hello;
    CHECK(pthread_create(&th, NULL, mock_thread, &m) == 0);
    CHECK_I64(scry_glass_bridge_service(&b, getpid(), 3000, -1, err, sizeof(err)), -EPROTO);
    CHECK_HAS(err, "explicit offscreen=false");
    pthread_join(th, NULL);
    mock_free(&m);
    struct {
        const char *expect;
        const char *sandbox;
        const char *interpose;
        int rc;
        const char *needle;
    } cases[] = {
        {"deny-default", "deny", "true", 1, NULL},
        {"deny-default", "deny", "false", -EPROTO, "posix_interpose"},
        {"deny-default", "record", "true", -EPROTO, "sandbox mismatch"},
        {"deny-default", NULL, "true", -EPROTO, "(missing)"},
        {"observe", "record", "true", 1, NULL},
        {"observe", "off", "true", -EPROTO, "sandbox mismatch"},
        {"none", "off", "false", 1, NULL},
        {"", "deny", "false", 1, NULL},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        if (cases[i].sandbox) {
            snprintf(hello, sizeof(hello), "{\"v\":1,\"type\":\"hello\",\"pid\":%d,\"offscreen\":false,\"sandbox\":\"%s\",\"posix_interpose\":%s}",
                     (int)getpid(), cases[i].sandbox, cases[i].interpose);
        } else {
            snprintf(hello, sizeof(hello), "{\"v\":1,\"type\":\"hello\",\"pid\":%d,\"offscreen\":false,\"posix_interpose\":%s}", (int)getpid(),
                     cases[i].interpose);
        }
        scry_glass_bridge_expect_sandbox(&b, cases[i].expect);
        mock_init(&m, path, MOCK_HELLO_ONLY, -1);
        m.raw_hello = hello;
        CHECK(pthread_create(&th, NULL, mock_thread, &m) == 0);
        err[0] = '\0';
        CHECK_I64(scry_glass_bridge_service(&b, getpid(), 3000, -1, err, sizeof(err)), cases[i].rc);
        if (cases[i].needle) CHECK_HAS(err, cases[i].needle);
        CHECK(scry_glass_bridge_connected(&b) == (cases[i].rc == 1));
        if (cases[i].rc == 1) {
            json_t *st = scry_glass_bridge_status_json(&b);
            bool enforced = scry_glass_sandbox_mode_requires_probe(cases[i].expect);
            CHECK(json_is_true(json_object_get(st, "sandbox_enforced")) == enforced);
            CHECK(b.sandbox_enforced == enforced);
            CHECK(b.posix_interpose == !strcmp(cases[i].interpose, "true"));
            CHECK_STR(jstr(st, "sandbox"), cases[i].sandbox);
            json_decref(st);
            scry_glass_bridge_disconnect(&b);
        }
        pthread_join(th, NULL);
        mock_free(&m);
    }
    scry_glass_bridge_expect_sandbox(&b, "");
    int cancel[2];
    CHECK(pipe(cancel) == 0);
    CHECK(write(cancel[1], "c", 1) == 1);
    uint64_t t0 = now_ms();
    CHECK_I64(scry_glass_bridge_service(&b, getpid(), 5000, cancel[0], err, sizeof(err)), -ECANCELED);
    CHECK(now_ms() - t0 < 1000);
    char c;
    CHECK(read(cancel[0], &c, 1) == 1);
    int go[2];
    CHECK(pipe(go) == 0);
    mock_init(&m, path, MOCK_SILENT, go[0]);
    CHECK(pthread_create(&th, NULL, mock_thread, &m) == 0);
    CHECK_I64(scry_glass_bridge_service(&b, getpid(), 3000, cancel[0], err, sizeof(err)), 1);
    CHECK(write(cancel[1], "c", 1) == 1);
    t0 = now_ms();
    json_t *data = scry_glass_bridge_call(&b, "see", NULL, 3, 5000, cancel[0], code, sizeof(code), msg, sizeof(msg));
    CHECK(data == NULL);
    CHECK_STR(code, SCRY_GLASS_ERR_CANCELLED);
    CHECK(now_ms() - t0 < 1000);
    json_decref(data);
    CHECK(write(go[1], "g", 1) == 1);
    pthread_join(th, NULL);
    mock_free(&m);
    scry_glass_bridge_close(&b);
    close(cancel[0]);
    close(cancel[1]);
    close(go[0]);
    close(go[1]);
}

typedef struct {
    const char *name;
    void (*fn)(void);
} TestCase;

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--verbose") == 0 || strcmp(argv[i], "-v") == 0) {
            g_verbose = true;
        } else {
            fprintf(stderr, "usage: %s [--verbose]\n", argv[0]);
            return 2;
        }
    }
    signal(SIGPIPE, SIG_IGN);
    alarm(120);
    snprintf(g_tmp, sizeof(g_tmp), "/tmp/scry-glass-unit-XXXXXX");
    if (!mkdtemp(g_tmp)) {
        fprintf(stderr, "mkdtemp: %s\n", strerror(errno));
        return 1;
    }
    const TestCase cases[] = {
        {"parse_request", test_parse_request},
        {"encode_reply", test_encode_reply},
        {"normalize_probe", test_normalize_probe},
        {"translations", test_translations},
        {"tcc", test_tcc},
        {"fidelity_ledger", test_fidelity_ledger},
        {"promotion_measure", test_promotion_measure},
        {"lease_optin_args", test_lease_optin_args},
        {"lease_contention", test_lease_contention},
        {"lease_lockfile_safety", test_lease_lockfile_safety},
        {"lease_owner", test_lease_owner},
        {"lease_hid", test_lease_hid},
        {"lease_tap", test_lease_tap},
        {"lease_ttl", test_lease_ttl},
        {"lease_release", test_lease_release},
        {"manifest", test_manifest},
        {"linebuf", test_linebuf},
        {"bridge_live", test_bridge_live},
        {"bridge_connect_mode", test_bridge_connect_mode},
        {"lease_expiry_lock", test_lease_expiry_lock},
        {"target_forbidden", test_target_forbidden},
        {"embedded_allowlist", test_embedded_allowlist},
        {"sandbox_match", test_sandbox_match},
        {"readiness_classify", test_readiness_classify},
        {"host_dirs", test_host_dirs},
        {"atomic_at", test_atomic_at},
        {"peek_line", test_peek_line},
        {"bridge_strict", test_bridge_strict},
    };
    size_t n = sizeof(cases) / sizeof(cases[0]);
    for (size_t i = 0; i < n; i++) {
        g_test = cases[i].name;
        g_test_failures = 0;
        int checks_before = g_checks;
        uint64_t t0 = scry_glass_now_monotonic_ns();
        cases[i].fn();
        uint64_t us = (scry_glass_now_monotonic_ns() - t0) / 1000u;
        g_tests++;
        if (g_verbose || g_test_failures > 0) {
            printf("%s %-22s %5d checks %8" PRIu64 " us\n", g_test_failures == 0 ? "ok  " : "FAIL", cases[i].name, g_checks - checks_before, us);
        }
    }
    rm_tree(g_tmp);
    printf("glass unit: %d tests, %d checks, %d failures\n", g_tests, g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
