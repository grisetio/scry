#include "scry/glass_engine.h"

#include <errno.h>
#include <inttypes.h>
#include <jansson.h>
#include <libproc.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static bool g_verbose = false;
static const char *g_test = "";
static int g_checks = 0;
static int g_failures = 0;
static int g_test_failures = 0;
static char g_tmp[PATH_MAX];
static char g_lock[PATH_MAX];
static char g_evidence[PATH_MAX];
static char g_self[PATH_MAX];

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
    bool ok = a && b && !strcmp(a, b);
    if (!ok) {
        g_failures++;
        g_test_failures++;
        fprintf(stderr, "FAIL [%s] %s:%d: %s == %s (\"%s\" != \"%s\")\n", g_test, file, line, ea, eb, a ? a : "(null)", b ? b : "(null)");
    }
    return ok;
}

#define CHECK(c) check_impl((c), #c, __FILE__, __LINE__)
#define CHECK_I64(a, b) check_i64_impl((int64_t)(a), (int64_t)(b), #a, #b, __FILE__, __LINE__)
#define CHECK_STR(a, b) check_str_impl((a), (b), #a, #b, __FILE__, __LINE__)

typedef struct {
    char code[64];
    char msg[512];
} Err;

static ScryGlassEngine *make_engine(void)
{
    ScryGlassEngineConfig cfg = {
        .embedded_host = true,
        .mode = SCRY_GLASS_MODE_HOST_LEASE,
        .opt_in_host_lease = true,
        .default_ttl_ms = 60000,
        .lease_lock_path = g_lock,
    };
    char err[256] = "";
    ScryGlassEngine *eng = scry_glass_engine_create(&cfg, err, sizeof(err));
    if (!eng) fprintf(stderr, "engine create: %s\n", err);
    return eng;
}

static int begin(ScryGlassEngine *eng, const char *owner, const char *target, const char *attach, const char *sandbox, uint64_t grant, Err *e)
{
    memset(e, 0, sizeof(*e));
    return scry_glass_engine_begin_session(eng, owner, target, attach, sandbox, NULL, g_evidence, 30000, grant, e->code, sizeof(e->code), e->msg,
                                           sizeof(e->msg));
}

static uint64_t grant_in(uint64_t ms)
{
    return scry_glass_engine_now_ns() + ms * 1000000ULL;
}

static void test_create(void)
{
    ScryGlassEngineConfig cfg = {.embedded_host = true, .mode = SCRY_GLASS_MODE_VM_GUEST};
    char err[256] = "";
    CHECK(scry_glass_engine_create(&cfg, err, sizeof(err)) == NULL);
    CHECK(strstr(err, "host-lease") != NULL);
    CHECK(scry_glass_engine_create(NULL, err, sizeof(err)) == NULL);
    scry_glass_engine_destroy(NULL);
    ScryGlassEngine *eng = make_engine();
    CHECK(eng != NULL);
    if (!eng) return;
    CHECK(!scry_glass_engine_session_active(eng));
    char sock[128];
    CHECK_I64(scry_glass_engine_probe_socket_copy(eng, sock, sizeof(sock)), -ENOENT);
    CHECK(scry_glass_engine_hello_json_alloc(eng) == NULL);
    Err e;
    CHECK_I64(scry_glass_engine_attach_target(eng, getpid(), NULL, 10, -1, e.code, sizeof(e.code), e.msg, sizeof(e.msg)), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_INVALID_ARG);
    CHECK_I64(scry_glass_engine_begin_reload(eng, NULL, grant_in(1000), e.code, sizeof(e.code), e.msg, sizeof(e.msg)), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_INVALID_ARG);
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    bool reload = true;
    CHECK_I64(scry_glass_engine_serve_session_fd(eng, sv[0], -1, NULL, NULL, &reload), SCRY_GLASS_SERVE_IO_ERROR);
    CHECK(!reload);
    close(sv[0]);
    close(sv[1]);
    char *lease = scry_glass_engine_lease_json_alloc(eng);
    json_t *lj = lease ? json_loads(lease, 0, NULL) : NULL;
    CHECK(json_is_object(lj));
    CHECK(json_is_true(json_object_get(lj, "applicable")));
    CHECK(json_is_false(json_object_get(lj, "lock_held")));
    json_decref(lj);
    free(lease);
    scry_glass_engine_end_session(eng);
    scry_glass_engine_end_session(eng);
    scry_glass_engine_destroy(eng);
}

static void test_readiness(void)
{
    uint64_t a = scry_glass_engine_now_ns();
    uint64_t b = scry_glass_engine_now_ns();
    CHECK(a > 0 && b >= a);
    ScryGlassHostReadiness r;
    memset(&r, 0xff, sizeof(r));
    scry_glass_engine_query_readiness(&r);
    CHECK(r.probed);
    CHECK(r.screen_locked >= -1 && r.screen_locked <= 1);
    char *text = scry_glass_engine_readiness_json_alloc();
    json_t *j = text ? json_loads(text, 0, NULL) : NULL;
    CHECK(json_is_object(j));
    const char *keys[] = {"tcc", "display", "gui_session", "permissions_ready", "availability_ready", "ready", "blockers", "unverified_gaps"};
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) CHECK(json_object_get(j, keys[i]) != NULL);
    json_t *gui = json_object_get(j, "gui_session");
    const char *lock = json_string_value(json_object_get(gui, "screen_locked"));
    CHECK(lock && (!strcmp(lock, "locked") || !strcmp(lock, "unlocked") || !strcmp(lock, "unknown")));
    CHECK(json_is_true(json_object_get(gui, "lock_state_verified")) == (lock && strcmp(lock, "unknown") != 0));
    if (g_verbose) printf("     [%s] ready=%d screen_locked=%s blockers=%zu\n", g_test, json_is_true(json_object_get(j, "ready")), lock ? lock : "?",
                          json_array_size(json_object_get(j, "blockers")));
    json_decref(j);
    free(text);
}

static void test_begin_refusals(void)
{
    ScryGlassEngine *eng = make_engine();
    CHECK(eng != NULL);
    if (!eng) return;
    Err e;
    const char *target = "/usr/bin/true";
    CHECK_I64(begin(eng, "s1", target, "blackbox", "none", 0, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_AUTH_EXPIRED);
    CHECK_I64(begin(eng, "s1", target, "blackbox", "none", scry_glass_engine_now_ns() - 1, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_AUTH_EXPIRED);
    CHECK_I64(begin(eng, "", target, "blackbox", "none", grant_in(5000), &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_INVALID_ARG);
    CHECK_I64(begin(eng, NULL, target, "blackbox", "none", grant_in(5000), &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_INVALID_ARG);
    CHECK_I64(begin(eng, "s1", target, "whitebox", "none", grant_in(5000), &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_INVALID_ARG);
    CHECK_I64(begin(eng, "s1", target, "blackbox", "bogus", grant_in(5000), &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_INVALID_ARG);
    CHECK_I64(begin(eng, "s1", target, "blackbox", "deny-default", grant_in(5000), &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_INVALID_ARG);
    CHECK(strstr(e.msg, "grey-box") != NULL);
    CHECK_I64(begin(eng, "s1", "/nonexistent/scry-target", "blackbox", "none", grant_in(5000), &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_INVALID_ARG);
    CHECK_I64(begin(eng, "s1", g_tmp, "blackbox", "none", grant_in(5000), &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_INVALID_ARG);
    CHECK_I64(begin(eng, "s1", g_self, "blackbox", "none", grant_in(5000), &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_TARGET_FORBIDDEN);
    const char *dock = "/System/Library/CoreServices/Dock.app/Contents/MacOS/Dock";
    struct stat st;
    if (stat(dock, &st) == 0) {
        CHECK_I64(begin(eng, "s1", dock, "blackbox", "none", grant_in(5000), &e), -1);
        CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_TARGET_FORBIDDEN);
    }
    CHECK(!scry_glass_engine_session_active(eng));
    ScryGlassEngine *other = make_engine();
    CHECK(other != NULL);
    int rc = begin(eng, "s1", target, "blackbox", "none", grant_in(5000), &e);
    if (g_verbose) printf("     [%s] full begin_session on this host: rc=%d code=%s msg=%s\n", g_test, rc, e.code, e.msg);
    if (rc == 0) {
        CHECK(scry_glass_engine_session_active(eng));
        Err o;
        if (other) {
            CHECK_I64(begin(other, "s2", target, "blackbox", "none", grant_in(5000), &o), -1);
            CHECK_STR(o.code, SCRY_GLASS_ERR_HOST_LEASE_BUSY);
        }
        CHECK_I64(begin(eng, "s1", target, "blackbox", "none", grant_in(5000), &o), -1);
        CHECK_STR(o.code, SCRY_GLASS_ERR_HOST_LEASE_BUSY);
        scry_glass_engine_end_session(eng);
    } else {
        CHECK(!strcmp(e.code, SCRY_GLASS_ERR_TCC_DENIED) || !strcmp(e.code, SCRY_GLASS_ERR_HOST_DISPLAY_UNAVAILABLE) ||
              !strcmp(e.code, SCRY_GLASS_ERR_HOST_SESSION_LOCKED) || !strcmp(e.code, SCRY_GLASS_ERR_HOST_LEASE_PAUSED));
        if (other) {
            Err o;
            CHECK_I64(begin(other, "s2", target, "blackbox", "none", grant_in(5000), &o), -1);
            CHECK_STR(o.code, e.code);
        }
    }
    CHECK(!scry_glass_engine_session_active(eng));
    char *lease = scry_glass_engine_lease_json_alloc(eng);
    json_t *lj = lease ? json_loads(lease, 0, NULL) : NULL;
    CHECK(json_is_false(json_object_get(lj, "lock_held")));
    json_decref(lj);
    free(lease);
    scry_glass_engine_destroy(other);
    scry_glass_engine_destroy(eng);
}

static void test_cancel(void)
{
    ScryGlassEngine *eng = make_engine();
    CHECK(eng != NULL);
    if (!eng) return;
    char code[64], msg[256];
    CHECK(!scry_glass_engine_termination_copy(eng, code, sizeof(code), msg, sizeof(msg)));
    CHECK_STR(code, "");
    scry_glass_engine_cancel(eng, SCRY_GLASS_ERR_HOST_AUTH_REVOKED, "revoked by user");
    scry_glass_engine_cancel(eng, SCRY_GLASS_ERR_HOST_DISCONNECTED, "second");
    CHECK(scry_glass_engine_termination_copy(eng, code, sizeof(code), msg, sizeof(msg)));
    CHECK_STR(code, SCRY_GLASS_ERR_HOST_AUTH_REVOKED);
    CHECK_STR(msg, "revoked by user");
    scry_glass_engine_end_session(eng);
    CHECK(!scry_glass_engine_termination_copy(eng, code, sizeof(code), msg, sizeof(msg)));
    scry_glass_engine_cancel(eng, NULL, NULL);
    CHECK(scry_glass_engine_termination_copy(eng, code, sizeof(code), msg, sizeof(msg)));
    CHECK_STR(code, SCRY_GLASS_ERR_CANCELLED);
    Err e;
    CHECK_I64(begin(eng, "s1", "/usr/bin/true", "blackbox", "none", 0, &e), -1);
    CHECK_STR(e.code, SCRY_GLASS_ERR_HOST_AUTH_EXPIRED);
    CHECK(!scry_glass_engine_termination_copy(eng, code, sizeof(code), msg, sizeof(msg)));
    scry_glass_engine_cancel(NULL, NULL, NULL);
    scry_glass_engine_destroy(eng);
}

typedef struct {
    const char *name;
    void (*fn)(void);
} TestCase;

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--verbose") || !strcmp(argv[i], "-v")) {
            g_verbose = true;
        } else {
            fprintf(stderr, "usage: %s [--verbose]\n", argv[0]);
            return 2;
        }
    }
    signal(SIGPIPE, SIG_IGN);
    alarm(60);
    snprintf(g_tmp, sizeof(g_tmp), "/tmp/scry-glass-engine-XXXXXX");
    if (!mkdtemp(g_tmp)) {
        fprintf(stderr, "mkdtemp: %s\n", strerror(errno));
        return 1;
    }
    snprintf(g_lock, sizeof(g_lock), "%s/lease.lock", g_tmp);
    snprintf(g_evidence, sizeof(g_evidence), "%s/evidence", g_tmp);
    mkdir(g_evidence, 0700);
    char raw[PROC_PIDPATHINFO_MAXSIZE];
    if (proc_pidpath(getpid(), raw, sizeof(raw)) <= 0 || !realpath(raw, g_self)) {
        fprintf(stderr, "cannot resolve own executable\n");
        return 1;
    }
    const TestCase cases[] = {
        {"create", test_create},
        {"readiness", test_readiness},
        {"begin_refusals", test_begin_refusals},
        {"cancel", test_cancel},
    };
    int tests = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        g_test = cases[i].name;
        g_test_failures = 0;
        int before = g_checks;
        cases[i].fn();
        tests++;
        if (g_verbose || g_test_failures) printf("%s %-22s %5d checks\n", g_test_failures ? "FAIL" : "ok  ", cases[i].name, g_checks - before);
    }
    unlink(g_lock);
    rmdir(g_evidence);
    rmdir(g_tmp);
    printf("glass engine: %d tests, %d checks, %d failures\n", tests, g_checks, g_failures);
    return g_failures ? 1 : 0;
}
