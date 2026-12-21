#include "probe_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <mach/mach_time.h>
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
#include <time.h>
#include <unistd.h>

static bool g_verbose = false;
static const char *g_test = "";
static int g_tests = 0;
static int g_checks = 0;
static int g_failures = 0;
static int g_test_failures = 0;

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
        fprintf(stderr, "FAIL [%s] %s:%d: %s == %s (\"%s\" != \"%s\")\n", g_test, file, line, ea, eb, a != NULL ? a : "(null)", b != NULL ? b : "(null)");
    }
    return ok;
}

#define CHECK(cond) check_impl((cond), #cond, __FILE__, __LINE__)
#define CHECK_U64(a, b) check_u64_impl((uint64_t)(a), (uint64_t)(b), #a, #b, __FILE__, __LINE__)
#define CHECK_I64(a, b) check_i64_impl((int64_t)(a), (int64_t)(b), #a, #b, __FILE__, __LINE__)
#define CHECK_STR(a, b) check_str_impl((a), (b), #a, #b, __FILE__, __LINE__)

static void sleep_ms(unsigned ms)
{
    struct timespec ts = {(time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

static const char *json_str(json_t *obj, const char *key)
{
    return json_string_value(json_object_get(obj, key));
}

static json_int_t json_int(json_t *obj, const char *key)
{
    return json_integer_value(json_object_get(obj, key));
}

static void test_utf8_copy(void)
{
    char buf[16];
    scry_utf8_copy(buf, sizeof(buf), "hello");
    CHECK_STR(buf, "hello");
    scry_utf8_copy(buf, 4, "hello");
    CHECK_STR(buf, "hel");
    scry_utf8_copy(buf, 3, "h\xC3\xA9llo");
    CHECK_STR(buf, "h");
    scry_utf8_copy(buf, 4, "h\xC3\xA9llo");
    CHECK_STR(buf, "h\xC3\xA9");
    scry_utf8_copy(buf, 5, "\xE6\x97\xA5\xE6\x9C\xAC");
    CHECK_STR(buf, "\xE6\x97\xA5");
    scry_utf8_copy(buf, 7, "\xE6\x97\xA5\xE6\x9C\xAC");
    CHECK_STR(buf, "\xE6\x97\xA5\xE6\x9C\xAC");
    scry_utf8_copy(buf, 4, "\xF0\x9F\x98\x80");
    CHECK_STR(buf, "");
    scry_utf8_copy(buf, 5, "\xF0\x9F\x98\x80");
    CHECK_STR(buf, "\xF0\x9F\x98\x80");
    scry_utf8_copy(buf, sizeof(buf), "\xFF");
    CHECK_STR(buf, "\xEF\xBF\xBD");
    scry_utf8_copy(buf, sizeof(buf), "a\xE6\x97");
    CHECK_STR(buf, "a\xEF\xBF\xBD\xEF\xBF\xBD");
    scry_utf8_copy(buf, sizeof(buf), "\xC0\xAF");
    CHECK_STR(buf, "\xEF\xBF\xBD\xEF\xBF\xBD");
    scry_utf8_copy(buf, sizeof(buf), "\xED\xA0\x80");
    CHECK(strcmp(buf, "\xED\xA0\x80") != 0);
    json_t *s = json_string(buf);
    CHECK(s != NULL);
    json_decref(s);
    scry_utf8_copy(buf, sizeof(buf), NULL);
    CHECK_STR(buf, "");
    buf[0] = 'x';
    scry_utf8_copy(buf, 0, "abc");
    CHECK(buf[0] == 'x');
    scry_utf8_copy(buf, 1, "abc");
    CHECK_STR(buf, "");
    char tight[6];
    memset(tight, 'Z', sizeof(tight));
    scry_utf8_copy(tight, sizeof(tight), "abcdefghij");
    CHECK_STR(tight, "abcde");
}

static void test_clock_monotonic(void)
{
    uint64_t a = scry_clock_monotonic_ns();
    sleep_ms(2);
    uint64_t b = scry_clock_monotonic_ns();
    CHECK(b > a);
    CHECK(b - a >= 1000000u);
    uint64_t prev = scry_clock_monotonic_ns();
    bool monotone = true;
    for (int i = 0; i < 10000; i++) {
        uint64_t now = scry_clock_monotonic_ns();
        if (now < prev) {
            monotone = false;
        }
        prev = now;
    }
    CHECK(monotone);
    CHECK_U64(scry_clock_mach_ticks_to_ns(0), 0);
    mach_timebase_info_data_t tb;
    CHECK(mach_timebase_info(&tb) == KERN_SUCCESS);
    __uint128_t wide = (__uint128_t)UINT64_MAX * tb.numer / tb.denom;
    uint64_t expect_max = wide > UINT64_MAX ? UINT64_MAX : (uint64_t)wide;
    CHECK_U64(scry_clock_mach_ticks_to_ns(UINT64_MAX), expect_max);
    uint64_t big = (uint64_t)1 << 60;
    __uint128_t wide_big = (__uint128_t)big * tb.numer / tb.denom;
    uint64_t expect_big = wide_big > UINT64_MAX ? UINT64_MAX : (uint64_t)wide_big;
    CHECK_U64(scry_clock_mach_ticks_to_ns(big), expect_big);
    CHECK_U64(scry_clock_mach_ticks_to_ns(24000000), (uint64_t)((__uint128_t)24000000 * tb.numer / tb.denom));
}

static void test_clock_virtual(void)
{
    scry_clock_init(0, false);
    CHECK(!scry_clock_is_virtual_active());
    CHECK(!scry_clock_is_frozen());
    uint64_t v = scry_clock_virtual_ns();
    uint64_t m = scry_clock_monotonic_ns();
    CHECK((m > v ? m - v : v - m) < 50000000u);

    scry_clock_init(1000, true);
    CHECK(scry_clock_is_frozen());
    CHECK(scry_clock_is_virtual_active());
    CHECK_U64(scry_clock_virtual_ns(), 1000);
    sleep_ms(2);
    CHECK_U64(scry_clock_virtual_ns(), 1000);
    CHECK_I64(scry_clock_step_ns(500), 0);
    CHECK_U64(scry_clock_virtual_ns(), 1500);
    CHECK_I64(scry_clock_step_ns(-1), -EINVAL);
    CHECK_U64(scry_clock_virtual_ns(), 1500);
    CHECK_I64(scry_clock_step_ns(0), 0);
    CHECK_U64(scry_clock_virtual_ns(), 1500);

    scry_clock_freeze(5000, true);
    CHECK_U64(scry_clock_virtual_ns(), 5000);
    scry_clock_freeze(0, false);
    CHECK_U64(scry_clock_virtual_ns(), 5000);

    scry_clock_resume();
    CHECK(!scry_clock_is_frozen());
    CHECK(scry_clock_is_virtual_active());
    sleep_ms(5);
    uint64_t running = scry_clock_virtual_ns();
    CHECK(running >= 5000u + 4000000u);
    CHECK(running < 5000u + 2000000000u);
    CHECK_I64(scry_clock_step_ns(1000000000), 0);
    CHECK(scry_clock_virtual_ns() >= running + 1000000000u);

    scry_clock_freeze(0, false);
    uint64_t f1 = scry_clock_virtual_ns();
    sleep_ms(2);
    CHECK_U64(scry_clock_virtual_ns(), f1);

    scry_clock_freeze(UINT64_MAX - 10, true);
    CHECK_I64(scry_clock_step_ns(100), -EOVERFLOW);
    CHECK_U64(scry_clock_virtual_ns(), UINT64_MAX - 10);

    scry_clock_init(0, true);
    CHECK(scry_clock_is_frozen());
    CHECK(scry_clock_is_virtual_active());
    uint64_t frozen_now = scry_clock_virtual_ns();
    m = scry_clock_monotonic_ns();
    CHECK(frozen_now > 0 && frozen_now <= m);

    scry_clock_init(0, false);
    CHECK(!scry_clock_is_virtual_active());
    uint64_t wall_before = scry_clock_wall_ns();
    CHECK(wall_before > 1700000000000000000ull);
    CHECK_I64(scry_clock_step_ns(1000000000), 0);
    CHECK(scry_clock_is_virtual_active());
    uint64_t wall_stepped = scry_clock_wall_ns();
    CHECK(wall_stepped >= wall_before + 1000000000ull);
    scry_clock_freeze(0, false);
    uint64_t wall_frozen = scry_clock_wall_ns();
    CHECK(wall_frozen >= wall_stepped);
    sleep_ms(2);
    CHECK_U64(scry_clock_wall_ns(), wall_frozen);
    scry_clock_freeze(1700000000000000000ull, true);
    CHECK_U64(scry_clock_wall_ns(), 1700000000000000000ull);
    CHECK_I64(scry_clock_step_ns(500000000), 0);
    CHECK_U64(scry_clock_wall_ns(), 1700000000500000000ull);

    scry_clock_reset();
    CHECK(!scry_clock_is_virtual_active());
    CHECK(!scry_clock_is_frozen());
}

static void count_fn(void *ctx)
{
    (*(int *)ctx)++;
}

static void other_fn(void *ctx)
{
    (*(int *)ctx) += 100;
}

static void test_clock_timers(void)
{
    scry_clock_init(1000, true);
    int hits = 0;
    int other = 0;
    CHECK_U64(scry_clock_timer_add(10, 0, false, NULL, &hits), 0);
    CHECK_U64(scry_clock_timer_add(10, 0, true, count_fn, &hits), 0);
    uint64_t next = 0;
    CHECK(!scry_clock_next_fire_ns(&next));
    CHECK(!scry_clock_timer_pop_next(NULL, NULL, NULL, NULL));

    uint64_t id_a = scry_clock_timer_add(100, 0, false, count_fn, &hits);
    uint64_t id_b = scry_clock_timer_add(50, 0, false, other_fn, &other);
    uint64_t id_c = scry_clock_timer_add(100, 0, false, count_fn, &hits);
    CHECK(id_a != 0 && id_b != 0 && id_c != 0);
    CHECK(id_a != id_b && id_b != id_c && id_a != id_c);
    CHECK_U64(scry_clock_timer_count(), 3);
    CHECK(scry_clock_next_fire_ns(&next));
    CHECK_U64(next, 1050);

    uint64_t tid = 0;
    uint64_t fire = 0;
    ScryProbeTimerFn fn = NULL;
    void *ctx = NULL;
    CHECK(scry_clock_timer_pop_next(&tid, &fire, &fn, &ctx));
    CHECK_U64(tid, id_b);
    CHECK_U64(fire, 1050);
    CHECK(fn == other_fn);
    CHECK(ctx == &other);
    CHECK_U64(scry_clock_virtual_ns(), 1050);
    CHECK(other == 0);
    fn(ctx);
    CHECK(other == 100);

    CHECK(scry_clock_timer_pop_next(&tid, &fire, &fn, &ctx));
    CHECK_U64(tid, id_a);
    CHECK_U64(fire, 1100);
    fn(ctx);
    CHECK(scry_clock_timer_pop_next(&tid, &fire, &fn, &ctx));
    CHECK_U64(tid, id_c);
    CHECK_U64(fire, 1100);
    fn(ctx);
    CHECK(hits == 2);
    CHECK_U64(scry_clock_virtual_ns(), 1100);
    CHECK_U64(scry_clock_timer_count(), 0);
    CHECK(!scry_clock_timer_pop_next(&tid, &fire, &fn, &ctx));

    uint64_t rep = scry_clock_timer_add(10, 25, true, count_fn, &hits);
    CHECK(rep != 0);
    uint64_t expect[3] = {1110, 1135, 1160};
    for (int i = 0; i < 3; i++) {
        CHECK(scry_clock_timer_pop_next(&tid, &fire, &fn, &ctx));
        CHECK_U64(tid, rep);
        CHECK_U64(fire, expect[i]);
        CHECK_U64(scry_clock_virtual_ns(), expect[i]);
        CHECK_U64(scry_clock_timer_count(), 1);
    }
    CHECK(scry_clock_timer_cancel(rep));
    CHECK_U64(scry_clock_timer_count(), 0);
    CHECK(!scry_clock_timer_cancel(rep));
    CHECK(!scry_clock_timer_cancel(0));
    CHECK(!scry_clock_timer_cancel(987654321));

    uint64_t x = scry_clock_timer_add(5, 0, false, other_fn, &other);
    uint64_t y = scry_clock_timer_add(10, 0, false, count_fn, &hits);
    CHECK(scry_clock_timer_cancel(x));
    CHECK(scry_clock_timer_pop_next(&tid, &fire, &fn, &ctx));
    CHECK_U64(tid, y);
    CHECK_U64(fire, 1170);
    CHECK(!scry_clock_timer_pop_next(&tid, &fire, &fn, &ctx));

    scry_clock_step_ns(1000);
    uint64_t late = scry_clock_timer_add(0, 0, false, count_fn, &hits);
    scry_clock_freeze(5000, true);
    CHECK(scry_clock_timer_pop_next(&tid, &fire, &fn, &ctx));
    CHECK_U64(tid, late);
    CHECK_U64(fire, 2170);
    CHECK_U64(scry_clock_virtual_ns(), 5000);
    uint64_t due = scry_clock_timer_add(10, 10, true, count_fn, &hits);
    CHECK(!scry_clock_timer_pop_due(5000, &tid, &fn, &ctx));
    CHECK_U64(scry_clock_virtual_ns(), 5000);
    CHECK_I64(scry_clock_step_ns(20), 0);
    CHECK(scry_clock_timer_pop_due(5020, &tid, &fn, &ctx));
    CHECK_U64(tid, due);
    CHECK(scry_clock_timer_pop_due(5020, &tid, &fn, &ctx));
    CHECK(!scry_clock_timer_pop_due(5020, &tid, &fn, &ctx));
    CHECK_U64(scry_clock_virtual_ns(), 5020);
    CHECK(scry_clock_timer_cancel(due));

    scry_clock_resume();
    uint64_t before = scry_clock_virtual_ns();
    uint64_t r2 = scry_clock_timer_add(1000000000, 0, false, count_fn, &hits);
    CHECK(scry_clock_timer_pop_next(&tid, &fire, &fn, &ctx));
    CHECK_U64(tid, r2);
    CHECK(fire >= before + 1000000000u);
    CHECK(scry_clock_virtual_ns() >= fire);

    scry_clock_timer_add(10, 0, false, count_fn, &hits);
    scry_clock_timer_add(20, 0, false, count_fn, &hits);
    scry_clock_reset();
    CHECK_U64(scry_clock_timer_count(), 0);
    uint64_t after_reset = scry_clock_timer_add(1, 0, false, count_fn, &hits);
    CHECK(after_reset > r2);
    scry_clock_reset();
}

static void test_sandbox_world_map(void)
{
    CHECK_I64(SCRY_SANDBOX_DENY, 0);
    ScrySandboxPolicy p;
    CHECK_I64(scry_sandbox_policy_init(&p, SCRY_SANDBOX_DENY, 0, NULL, NULL, " /tmp/a.sock = /tmp/proxy/a.sock ; /var/run//b.sock/=/tmp/proxy/b.sock,, ;"), 0);
    CHECK_U64(p.entry_count, 2);
    if (p.entry_count == 2) {
        CHECK_STR(p.entries[0].original_path, "/tmp/a.sock");
        CHECK_STR(p.entries[0].proxy_path, "/tmp/proxy/a.sock");
        CHECK_STR(p.entries[1].original_path, "/var/run/b.sock");
        CHECK_STR(p.entries[1].proxy_path, "/tmp/proxy/b.sock");
    }
    scry_sandbox_policy_destroy(&p);
    CHECK(p.entries == NULL);
    CHECK_U64(p.entry_count, 0);

    CHECK_I64(scry_sandbox_policy_init(&p, SCRY_SANDBOX_DENY, 0, NULL, NULL, ""), 0);
    CHECK_U64(p.entry_count, 0);
    scry_sandbox_policy_destroy(&p);
    CHECK_I64(scry_sandbox_policy_init(&p, SCRY_SANDBOX_DENY, 0, NULL, NULL, " , ; "), 0);
    CHECK_U64(p.entry_count, 0);
    scry_sandbox_policy_destroy(&p);

    CHECK_I64(scry_sandbox_policy_init(&p, SCRY_SANDBOX_DENY, 0, NULL, NULL, "/tmp/noequals"), -EINVAL);
    CHECK(p.entries == NULL);
    CHECK_I64(scry_sandbox_policy_init(&p, SCRY_SANDBOX_DENY, 0, NULL, NULL, "/tmp/a=/tmp/b,/tmp/c"), -EINVAL);
    CHECK_I64(scry_sandbox_policy_init(&p, SCRY_SANDBOX_DENY, 0, NULL, NULL, " = /tmp/b"), -EINVAL);
    CHECK_I64(scry_sandbox_policy_init(&p, SCRY_SANDBOX_DENY, 0, NULL, NULL, "/tmp/a =  "), -EINVAL);
    CHECK_I64(scry_sandbox_policy_init(&p, SCRY_SANDBOX_DENY, 0, NULL, NULL, "/tmp/a=/tmp/b=/tmp/c"), -EINVAL);
    CHECK_I64(scry_sandbox_policy_init(&p, SCRY_SANDBOX_DENY, 0, NULL, NULL, "/tmp/a=/tmp/b;/tmp/a=/tmp/c"), -EINVAL);
    CHECK_I64(scry_sandbox_policy_init(&p, SCRY_SANDBOX_DENY, 0, NULL, NULL, "/tmp/a=/tmp/b;/tmp//a=/tmp/b/"), 0);
    CHECK_U64(p.entry_count, 1);
    scry_sandbox_policy_destroy(&p);
    CHECK_I64(scry_sandbox_policy_init(&p, (ScrySandboxMode)7, 0, NULL, NULL, NULL), -EINVAL);

    char long_path[160];
    long_path[0] = '/';
    memset(long_path + 1, 'p', 103);
    long_path[104] = '\0';
    CHECK_U64(strlen(long_path), 104);
    char map[400];
    snprintf(map, sizeof(map), "/tmp/a.sock=%s", long_path);
    CHECK_I64(scry_sandbox_policy_init(&p, SCRY_SANDBOX_DENY, 0, NULL, NULL, map), -ENAMETOOLONG);
    snprintf(map, sizeof(map), "%s=/tmp/a.sock", long_path);
    CHECK_I64(scry_sandbox_policy_init(&p, SCRY_SANDBOX_DENY, 0, NULL, NULL, map), -ENAMETOOLONG);
    long_path[103] = '\0';
    snprintf(map, sizeof(map), "/tmp/a.sock=%s", long_path);
    CHECK_I64(scry_sandbox_policy_init(&p, SCRY_SANDBOX_DENY, 0, NULL, NULL, map), 0);
    scry_sandbox_policy_destroy(&p);
    long_path[103] = 'p';
    CHECK_I64(scry_sandbox_policy_init(&p, SCRY_SANDBOX_DENY, 0, long_path, NULL, NULL), -ENAMETOOLONG);
}

static void test_sandbox_json_map(void)
{
    ScrySandboxPolicy p;
    const char *map = " \n{\"/tmp//a,;=x\":\"/tmp/b\",\"web\":\"http://127.0.0.1:49152/base\","
                      "\"local\":\"http://[::1]:65535\"} ";
    CHECK_I64(scry_sandbox_policy_init(&p, SCRY_SANDBOX_DENY, 0, NULL, NULL, map), 0);
    ScryPolicyDecision d = scry_sandbox_eval_unix_connect(&p, "/private/tmp/a,;=x");
    CHECK_I64(d.action, SCRY_POLICY_REDIRECT);
    CHECK_STR(d.redirect_path, "/tmp/b");
    CHECK_I64(scry_sandbox_eval_inet_connect(&p, "127.0.0.1:49152").action, SCRY_POLICY_ALLOW);
    CHECK_I64(scry_sandbox_eval_inet_connect(&p, "[::1]:65535").action, SCRY_POLICY_ALLOW);
    CHECK_I64(scry_sandbox_eval_inet_connect(&p, "[::1]:49152").action, SCRY_POLICY_ALLOW);
    CHECK_I64(scry_sandbox_eval_inet_connect(&p, "127.0.0.1:49153").action, SCRY_POLICY_DENY);
    CHECK_I64(scry_sandbox_eval_inet_connect(&p, "192.0.2.1:49152").action, SCRY_POLICY_DENY);
    CHECK_I64(scry_sandbox_eval_inet_connect(&p, "[::2]:65535").action, SCRY_POLICY_DENY);
    scry_sandbox_policy_destroy(&p);
    const char *invalid[] = {"{", "{\"/a\":1}", "{\"/a\":\"/b\",\"/a\":\"/c\"}",
        "{\"a\":\"http://127.0.0.1:0\"}", "{\"a\":\"http://127.0.0.1:65536\"}",
        "{\"a\":\"http://[::1]:88@example.org\"}", "{\"/a\":\"relative\"}"};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
        CHECK_I64(scry_sandbox_policy_init(&p, SCRY_SANDBOX_DENY, 0, NULL, NULL, invalid[i]), -EINVAL);
        scry_sandbox_policy_destroy(&p);
    }
}

static void test_sandbox_unix(void)
{
    const char *map = "/tmp/a.sock=/tmp/proxy/a.sock;/Users/x/Library/app.sock = /tmp/proxy/app.sock";
    ScrySandboxPolicy p;
    CHECK_I64(scry_sandbox_policy_init(&p, SCRY_SANDBOX_DENY, 0, "/tmp/scry/ctl.sock", NULL, map), 0);
    ScryPolicyDecision d;

    d = scry_sandbox_eval_unix_connect(&p, "/tmp/scry/ctl.sock");
    CHECK_I64(d.action, SCRY_POLICY_ALLOW);
    d = scry_sandbox_eval_unix_connect(&p, "/tmp//scry/ctl.sock/");
    CHECK_I64(d.action, SCRY_POLICY_ALLOW);
    d = scry_sandbox_eval_unix_connect(&p, "/private/tmp/scry/ctl.sock");
    CHECK_I64(d.action, SCRY_POLICY_ALLOW);

    d = scry_sandbox_eval_unix_connect(&p, "/tmp/a.sock");
    CHECK_I64(d.action, SCRY_POLICY_REDIRECT);
    CHECK_STR(d.redirect_path, "/tmp/proxy/a.sock");
    d = scry_sandbox_eval_unix_connect(&p, "/tmp//a.sock");
    CHECK_I64(d.action, SCRY_POLICY_REDIRECT);
    CHECK_STR(d.redirect_path, "/tmp/proxy/a.sock");
    d = scry_sandbox_eval_unix_connect(&p, "/private/tmp/a.sock");
    CHECK_I64(d.action, SCRY_POLICY_REDIRECT);
    d = scry_sandbox_eval_unix_connect(&p, "/Users/x/Library/app.sock");
    CHECK_I64(d.action, SCRY_POLICY_REDIRECT);
    CHECK_STR(d.redirect_path, "/tmp/proxy/app.sock");

    d = scry_sandbox_eval_unix_connect(&p, "/tmp/proxy/a.sock");
    CHECK_I64(d.action, SCRY_POLICY_ALLOW);
    CHECK_STR(d.redirect_path, "");

    const char *sys_ok[] = {
        "/var/run/syslog",
        "/private/var/run/syslog",
        "/var/run/asl_input",
        "/private/var/run/asl_input",
        "/var/run/com.apple.system.notification_center"
    };
    for (size_t i = 0; i < sizeof(sys_ok) / sizeof(sys_ok[0]); i++) {
        d = scry_sandbox_eval_unix_connect(&p, sys_ok[i]);
        if (!CHECK_I64(d.action, SCRY_POLICY_ALLOW)) {
            fprintf(stderr, "  system socket %s\n", sys_ok[i]);
        }
    }
    const char *sys_deny[] = {
        "/var/run/mDNSResponder",
        "/var/run/usbmuxd",
        "/private/var/run/cupsd",
        "/tmp/other.sock",
        "/Users/x/.docker/run/docker.sock",
        "/var/run/syslog2",
        "relative.sock"
    };
    for (size_t i = 0; i < sizeof(sys_deny) / sizeof(sys_deny[0]); i++) {
        d = scry_sandbox_eval_unix_connect(&p, sys_deny[i]);
        if (!CHECK_I64(d.action, SCRY_POLICY_DENY)) {
            fprintf(stderr, "  socket %s\n", sys_deny[i]);
        }
    }
    d = scry_sandbox_eval_unix_connect(&p, "/tmp/other.sock");
    CHECK(strstr(d.reason, "unmapped unix socket") != NULL);
    CHECK(strstr(d.reason, "/tmp/other.sock") != NULL);
    d = scry_sandbox_eval_unix_connect(&p, "");
    CHECK_I64(d.action, SCRY_POLICY_DENY);
    d = scry_sandbox_eval_unix_connect(&p, NULL);
    CHECK_I64(d.action, SCRY_POLICY_DENY);
    d = scry_sandbox_eval_unix_connect(NULL, "/tmp/a.sock");
    CHECK_I64(d.action, SCRY_POLICY_DENY);
    scry_sandbox_policy_destroy(&p);

    CHECK_I64(scry_sandbox_policy_init(&p, SCRY_SANDBOX_RECORD, 0, "/tmp/scry/ctl.sock", NULL, map), 0);
    d = scry_sandbox_eval_unix_connect(&p, "/tmp/other.sock");
    CHECK_I64(d.action, SCRY_POLICY_RECORD);
    d = scry_sandbox_eval_unix_connect(&p, "/tmp/a.sock");
    CHECK_I64(d.action, SCRY_POLICY_REDIRECT);
    d = scry_sandbox_eval_unix_connect(&p, "/tmp/scry/ctl.sock");
    CHECK_I64(d.action, SCRY_POLICY_ALLOW);
    scry_sandbox_policy_destroy(&p);

    CHECK_I64(scry_sandbox_policy_init(&p, SCRY_SANDBOX_OFF, 0, NULL, NULL, map), 0);
    d = scry_sandbox_eval_unix_connect(&p, "/tmp/other.sock");
    CHECK_I64(d.action, SCRY_POLICY_ALLOW);
    d = scry_sandbox_eval_unix_connect(&p, "/tmp/a.sock");
    CHECK_I64(d.action, SCRY_POLICY_ALLOW);
    scry_sandbox_policy_destroy(&p);
}

static void test_sandbox_inet_effect(void)
{
    ScrySandboxPolicy p;
    ScryPolicyDecision d;
    ScrySandboxMode modes[3] = {SCRY_SANDBOX_DENY, SCRY_SANDBOX_RECORD, SCRY_SANDBOX_OFF};
    ScryPolicyAction expect[3] = {SCRY_POLICY_DENY, SCRY_POLICY_RECORD, SCRY_POLICY_ALLOW};
    for (int i = 0; i < 3; i++) {
        CHECK_I64(scry_sandbox_policy_init(&p, modes[i], 0, NULL, NULL, NULL), 0);
        d = scry_sandbox_eval_inet_connect(&p, "93.184.216.34:443");
        CHECK_I64(d.action, expect[i]);
        CHECK(strstr(d.reason, "93.184.216.34:443") != NULL);
        d = scry_sandbox_eval_effect(&p, "nsworkspace_open", "https://example.com");
        CHECK_I64(d.action, expect[i]);
        CHECK(strstr(d.reason, "nsworkspace_open") != NULL);
        CHECK(strstr(d.reason, "https://example.com") != NULL);
        d = scry_sandbox_eval_effect(&p, NULL, NULL);
        CHECK_I64(d.action, expect[i]);
        scry_sandbox_policy_destroy(&p);
    }
    d = scry_sandbox_eval_inet_connect(NULL, "1.2.3.4:80");
    CHECK_I64(d.action, SCRY_POLICY_DENY);
    d = scry_sandbox_eval_effect(NULL, "nstask", "/bin/sh");
    CHECK_I64(d.action, SCRY_POLICY_DENY);
}

static void test_sandbox_global(void)
{
    scry_sandbox_global_reset();
    CHECK_I64(scry_sandbox_global_mode(), SCRY_SANDBOX_DENY);
    ScryPolicyDecision d = scry_sandbox_global_eval_unix_connect("/tmp/x.sock");
    CHECK_I64(d.action, SCRY_POLICY_DENY);
    CHECK(strstr(d.reason, "not configured") != NULL);
    CHECK_I64(scry_sandbox_global_eval_inet_connect("1.1.1.1:53").action, SCRY_POLICY_DENY);
    CHECK_I64(scry_sandbox_global_eval_effect("pasteboard", "write").action, SCRY_POLICY_DENY);

    CHECK_I64(scry_sandbox_global_configure(SCRY_SANDBOX_RECORD, SCRY_SANDBOX_FLAG_ALLOW_OBJC_ONLY, "/tmp/ctl.sock", NULL, "/tmp/a.sock=/tmp/p.sock"), 0);
    CHECK_I64(scry_sandbox_global_mode(), SCRY_SANDBOX_RECORD);
    CHECK_U64(scry_sandbox_global_flags(), SCRY_SANDBOX_FLAG_ALLOW_OBJC_ONLY);
    d = scry_sandbox_global_eval_unix_connect("/tmp/a.sock");
    CHECK_I64(d.action, SCRY_POLICY_REDIRECT);
    CHECK_STR(d.redirect_path, "/tmp/p.sock");
    CHECK_I64(scry_sandbox_global_eval_unix_connect("/tmp/ctl.sock").action, SCRY_POLICY_ALLOW);
    CHECK_I64(scry_sandbox_global_eval_unix_connect("/tmp/zz.sock").action, SCRY_POLICY_RECORD);
    CHECK_I64(scry_sandbox_global_eval_inet_connect("1.1.1.1:53").action, SCRY_POLICY_RECORD);

    CHECK_I64(scry_sandbox_global_configure(SCRY_SANDBOX_OFF, 0, NULL, NULL, "broken"), -EINVAL);
    CHECK_I64(scry_sandbox_global_mode(), SCRY_SANDBOX_RECORD);
    CHECK_I64(scry_sandbox_global_eval_unix_connect("/tmp/a.sock").action, SCRY_POLICY_REDIRECT);

    scry_sandbox_global_reset();
    CHECK_I64(scry_sandbox_global_mode(), SCRY_SANDBOX_DENY);
    CHECK_U64(scry_sandbox_global_flags(), 0);
    CHECK_I64(scry_sandbox_global_eval_unix_connect("/tmp/a.sock").action, SCRY_POLICY_DENY);
}

static void test_sandbox_out_path(void)
{
    char evdir[64];
    snprintf(evdir, sizeof(evdir), "/tmp/scry-e-XXXXXX");
    if (!CHECK(mkdtemp(evdir) != NULL)) {
        return;
    }
    char canon[PATH_MAX];
    CHECK(realpath(evdir, canon) != NULL);
    char path[PATH_MAX];
    char resolved[SCRY_MAX_PATH];
    char err[SCRY_MAX_TEXT];
    char expect[PATH_MAX];

    ScrySandboxPolicy none;
    CHECK_I64(scry_sandbox_policy_init(&none, SCRY_SANDBOX_DENY, 0, NULL, NULL, NULL), 0);
    snprintf(path, sizeof(path), "%s/a.png", evdir);
    CHECK(!scry_sandbox_validate_out_path(&none, path, resolved, sizeof(resolved), err, sizeof(err)));
    CHECK_STR(err, "out_path requires SCRY_PROBE_EVIDENCE_DIR; omit out_path for inline png_base64");
    CHECK_STR(resolved, "");
    scry_sandbox_policy_destroy(&none);

    ScrySandboxPolicy p;
    CHECK_I64(scry_sandbox_policy_init(&p, SCRY_SANDBOX_DENY, 0, NULL, evdir, NULL), 0);

    CHECK(!scry_sandbox_validate_out_path(&p, NULL, resolved, sizeof(resolved), err, sizeof(err)));
    CHECK(!scry_sandbox_validate_out_path(&p, "", resolved, sizeof(resolved), err, sizeof(err)));
    CHECK(!scry_sandbox_validate_out_path(&p, "rel/a.png", resolved, sizeof(resolved), err, sizeof(err)));
    CHECK(strstr(err, "absolute") != NULL);

    const char *dotdot_err = "out_path must not contain '..' components";
    snprintf(path, sizeof(path), "%s/../escape.png", evdir);
    CHECK(!scry_sandbox_validate_out_path(&p, path, resolved, sizeof(resolved), err, sizeof(err)));
    CHECK_STR(err, dotdot_err);
    snprintf(path, sizeof(path), "%s/sub/..", evdir);
    CHECK(!scry_sandbox_validate_out_path(&p, path, resolved, sizeof(resolved), err, sizeof(err)));
    CHECK_STR(err, dotdot_err);
    snprintf(path, sizeof(path), "%s/sub/../a.png", evdir);
    CHECK(!scry_sandbox_validate_out_path(&p, path, resolved, sizeof(resolved), err, sizeof(err)));
    CHECK_STR(err, dotdot_err);
    snprintf(path, sizeof(path), "%s/..a.png", evdir);
    CHECK(scry_sandbox_validate_out_path(&p, path, resolved, sizeof(resolved), err, sizeof(err)));

    CHECK(!scry_sandbox_validate_out_path(&p, "/tmp/scry-outside.png", resolved, sizeof(resolved), err, sizeof(err)));
    CHECK(strstr(err, "escapes") != NULL);
    CHECK(!scry_sandbox_validate_out_path(&p, evdir, resolved, sizeof(resolved), err, sizeof(err)));

    snprintf(path, sizeof(path), "%s/a.png", evdir);
    CHECK(scry_sandbox_validate_out_path(&p, path, resolved, sizeof(resolved), err, sizeof(err)));
    snprintf(expect, sizeof(expect), "%s/a.png", canon);
    CHECK_STR(resolved, expect);
    CHECK(strncmp(resolved, "/private/tmp/", 13) == 0);
    CHECK_STR(err, "");

    char sub[PATH_MAX];
    snprintf(sub, sizeof(sub), "%s/sub", evdir);
    CHECK(mkdir(sub, 0700) == 0);
    snprintf(path, sizeof(path), "%s//sub//b.png", evdir);
    CHECK(scry_sandbox_validate_out_path(&p, path, resolved, sizeof(resolved), err, sizeof(err)));
    snprintf(expect, sizeof(expect), "%s/sub/b.png", canon);
    CHECK_STR(resolved, expect);
    CHECK(!scry_sandbox_validate_out_path(&p, sub, resolved, sizeof(resolved), err, sizeof(err)));
    CHECK(strstr(err, "regular file") != NULL);

    snprintf(path, sizeof(path), "%s/missing/c.png", evdir);
    CHECK(!scry_sandbox_validate_out_path(&p, path, resolved, sizeof(resolved), err, sizeof(err)));

    char link_dir[PATH_MAX];
    snprintf(link_dir, sizeof(link_dir), "%s/link", evdir);
    CHECK(symlink("/tmp", link_dir) == 0);
    snprintf(path, sizeof(path), "%s/link/d.png", evdir);
    CHECK(!scry_sandbox_validate_out_path(&p, path, resolved, sizeof(resolved), err, sizeof(err)));
    CHECK(strstr(err, "escapes") != NULL);

    char link_file[PATH_MAX];
    snprintf(link_file, sizeof(link_file), "%s/f.png", evdir);
    CHECK(symlink("/tmp/scry-nonexistent-target.png", link_file) == 0);
    CHECK(!scry_sandbox_validate_out_path(&p, link_file, resolved, sizeof(resolved), err, sizeof(err)));
    CHECK(strstr(err, "symlink") != NULL);

    char small[8];
    snprintf(path, sizeof(path), "%s/a.png", evdir);
    CHECK(!scry_sandbox_validate_out_path(&p, path, small, sizeof(small), err, sizeof(err)));

    CHECK_I64(scry_sandbox_global_configure(SCRY_SANDBOX_DENY, 0, NULL, evdir, NULL), 0);
    CHECK(scry_sandbox_global_validate_out_path(path, resolved, sizeof(resolved), err, sizeof(err)));
    snprintf(expect, sizeof(expect), "%s/a.png", canon);
    CHECK_STR(resolved, expect);
    scry_sandbox_global_reset();
    CHECK(!scry_sandbox_global_validate_out_path(path, resolved, sizeof(resolved), err, sizeof(err)));

    scry_sandbox_policy_destroy(&p);
    unlink(link_file);
    unlink(link_dir);
    rmdir(sub);
    CHECK(rmdir(evdir) == 0);
}

static void push_n_events(int n, uint64_t action_id)
{
    for (int i = 0; i < n; i++) {
        char detail[32];
        snprintf(detail, sizeof(detail), "d%d", i);
        scry_ring_push_event(action_id, 0, "test.kind", "@e1", detail, "test.c:1");
    }
}

static ScryFinding make_finding(ScryDefectCode code, uint64_t action_id, uint64_t start, uint64_t end)
{
    ScryFinding f;
    memset(&f, 0, sizeof(f));
    f.code = code;
    f.severity = SCRY_SEVERITY_FAIL;
    f.action_id = action_id;
    f.start_seq = start;
    f.end_seq = end;
    f.region_pt = (ScryRect){1.5, 2.5, 30.0, 40.0};
    f.measured_value = 2.1;
    f.threshold_value = 4.5;
    snprintf(f.target_id, sizeof(f.target_id), "@e3");
    snprintf(f.ivar_name, sizeof(f.ivar_name), "_label");
    snprintf(f.source_loc, sizeof(f.source_loc), "View.swift:42");
    snprintf(f.summary, sizeof(f.summary), "contrast 2.1 < 4.5");
    snprintf(f.evidence_path, sizeof(f.evidence_path), "/tmp/ev/a.png");
    return f;
}

static void test_ring_events(void)
{
    scry_ring_init(4, 2);
    CHECK_U64(scry_ring_current_seq(), 0);
    CHECK_U64(scry_ring_generation(), 1);
    CHECK_U64(scry_ring_next_action_id(), 1);
    CHECK_U64(scry_ring_next_action_id(), 2);
    CHECK_U64(scry_ring_total_events(), 0);

    CHECK_U64(scry_ring_push_event(1, 0, "a", "t", "d", "s"), 1);
    push_n_events(2, 1);
    push_n_events(3, 2);
    CHECK_U64(scry_ring_current_seq(), 6);
    CHECK_U64(scry_ring_total_events(), 6);
    CHECK_U64(scry_ring_dropped_events(), 2);

    json_t *all = scry_ring_events_json_range(0, 0, 0);
    CHECK_U64(json_array_size(all), 4);
    for (size_t i = 0; i < json_array_size(all); i++) {
        CHECK_I64(json_int(json_array_get(all, i), "seq"), (json_int_t)(3 + i));
    }
    json_decref(all);
    json_t *mid = scry_ring_events_json_range(4, 5, 0);
    CHECK_U64(json_array_size(mid), 2);
    json_decref(mid);
    json_t *act2 = scry_ring_events_json_range(0, 0, 2);
    CHECK_U64(json_array_size(act2), 3);
    json_decref(act2);
    json_t *act1 = scry_ring_events_json_range(0, 0, 1);
    CHECK_U64(json_array_size(act1), 1);
    CHECK_I64(json_int(json_array_get(act1, 0), "seq"), 3);
    json_decref(act1);
    json_t *act2r = scry_ring_events_json_range(5, 6, 2);
    CHECK_U64(json_array_size(act2r), 2);
    json_decref(act2r);
    json_t *none = scry_ring_events_json_range(100, 200, 0);
    CHECK_U64(json_array_size(none), 0);
    json_decref(none);

    CHECK_U64(scry_ring_bump_generation(), 2);
    CHECK_U64(scry_ring_generation(), 2);
    uint64_t seq = scry_ring_push_event(9, 6, "click", "@e7", "line1\nline2 \"q\" \xFF", "A.m:10");
    CHECK_U64(seq, 7);
    json_t *one = scry_ring_events_json_range(seq, seq, 0);
    CHECK_U64(json_array_size(one), 1);
    json_t *ev = json_array_get(one, 0);
    CHECK_I64(json_int(ev, "seq"), 7);
    CHECK_I64(json_int(ev, "parent_seq"), 6);
    CHECK(json_int(ev, "monotonic_ns") > 0);
    CHECK(json_is_integer(json_object_get(ev, "virtual_ns")));
    CHECK_STR(json_str(ev, "kind"), "click");
    CHECK_STR(json_str(ev, "target_id"), "@e7");
    CHECK_STR(json_str(ev, "detail"), "line1\nline2 \"q\" \xEF\xBF\xBD");
    CHECK_STR(json_str(ev, "source_loc"), "A.m:10");
    size_t len = 0;
    char *line = scry_ipc_encode_line(ev, &len);
    CHECK(line != NULL);
    if (line != NULL) {
        CHECK_U64(len, strlen(line));
        CHECK(line[len - 1] == '\n');
        CHECK(memchr(line, '\n', len - 1) == NULL);
        CHECK(strstr(line, "{\"seq\":7,") == line);
        json_t *back = json_loads(line, 0, NULL);
        CHECK(back != NULL && json_equal(back, ev));
        json_decref(back);
        free(line);
    }
    json_decref(one);

    ScryEvent big;
    memset(&big, 0, sizeof(big));
    big.seq = UINT64_MAX;
    big.monotonic_ns = (uint64_t)INT64_MAX + 5;
    memset(big.kind, 'k', sizeof(big.kind));
    json_t *bj = scry_json_from_event(&big);
    CHECK(bj != NULL);
    CHECK_I64(json_int(bj, "seq"), INT64_MAX);
    CHECK_I64(json_int(bj, "monotonic_ns"), INT64_MAX);
    CHECK_U64(strlen(json_str(bj, "kind")), sizeof(big.kind));
    json_decref(bj);
    CHECK(scry_json_from_event(NULL) == NULL);
    CHECK(scry_ipc_encode_line(NULL, &len) == NULL);
    CHECK_U64(len, 0);

    scry_ring_destroy();
    CHECK_U64(scry_ring_current_seq(), 0);
    CHECK_U64(scry_ring_total_events(), 0);
    CHECK_U64(scry_ring_push_event(0, 0, "lazy", "", "", ""), 1);
    scry_ring_destroy();
}

static void test_ring_findings(void)
{
    scry_ring_init(0, 2);
    ScryFinding f1 = make_finding(SCRY_DEFECT_LOW_CONTRAST, 1, 1, 3);
    ScryFinding f2 = make_finding(SCRY_DEFECT_LOW_CONTRAST, 2, 4, 6);
    ScryFinding f3 = make_finding(SCRY_DEFECT_DENIED_EFFECT, 3, 7, 9);
    f3.measured_value = NAN;
    f3.region_pt.w = INFINITY;
    CHECK_I64(scry_ring_push_finding(&f1), 0);
    CHECK_I64(scry_ring_push_finding(&f2), 0);
    CHECK_I64(scry_ring_push_finding(&f3), 0);
    CHECK_I64(scry_ring_push_finding(NULL), -EINVAL);
    CHECK_U64(scry_ring_total_findings(), 3);
    CHECK_U64(scry_ring_dropped_findings(), 1);
    CHECK_U64(scry_ring_defect_count(SCRY_DEFECT_LOW_CONTRAST), 2);
    CHECK_U64(scry_ring_defect_count(SCRY_DEFECT_DENIED_EFFECT), 1);
    CHECK_U64(scry_ring_defect_count(SCRY_DEFECT_NO_EFFECT), 0);
    CHECK_U64(scry_ring_defect_count((ScryDefectCode)99), 0);

    json_t *all = scry_ring_findings_json_range(0, 0, 0);
    CHECK_U64(json_array_size(all), 2);
    json_decref(all);
    json_t *by_action = scry_ring_findings_json_range(0, 0, 3);
    CHECK_U64(json_array_size(by_action), 1);
    json_decref(by_action);
    json_t *by_range = scry_ring_findings_json_range(5, 5, 0);
    CHECK_U64(json_array_size(by_range), 1);
    json_t *fj = json_array_get(by_range, 0);
    CHECK_STR(json_str(fj, "code"), "LOW_CONTRAST");
    CHECK_STR(json_str(fj, "severity"), "fail");
    CHECK_I64(json_int(fj, "start_seq"), 4);
    CHECK_I64(json_int(fj, "end_seq"), 6);
    json_t *region = json_object_get(fj, "region_pt");
    CHECK(json_real_value(json_object_get(region, "x")) == 1.5);
    CHECK(json_real_value(json_object_get(region, "h")) == 40.0);
    CHECK(json_real_value(json_object_get(fj, "measured_value")) == 2.1);
    CHECK(json_real_value(json_object_get(fj, "threshold_value")) == 4.5);
    CHECK_STR(json_str(fj, "target_id"), "@e3");
    CHECK_STR(json_str(fj, "ivar_name"), "_label");
    CHECK_STR(json_str(fj, "source_loc"), "View.swift:42");
    CHECK_STR(json_str(fj, "summary"), "contrast 2.1 < 4.5");
    CHECK_STR(json_str(fj, "evidence_path"), "/tmp/ev/a.png");
    json_decref(by_range);

    json_t *nan_j = scry_json_from_finding(&f3);
    CHECK(nan_j != NULL);
    CHECK(json_is_null(json_object_get(nan_j, "measured_value")));
    CHECK(json_is_null(json_object_get(json_object_get(nan_j, "region_pt"), "w")));
    CHECK_STR(json_str(nan_j, "code"), "DENIED_EFFECT");
    char *nan_line = scry_ipc_encode_line(nan_j, NULL);
    CHECK(nan_line != NULL);
    free(nan_line);
    json_decref(nan_j);

    ScryFinding raw;
    memset(&raw, 'A', sizeof(raw));
    raw.code = SCRY_DEFECT_NO_EFFECT;
    raw.severity = SCRY_SEVERITY_WARN;
    CHECK_I64(scry_ring_push_finding(&raw), 0);
    json_t *raw_arr = scry_ring_findings_json_range(0, 0, raw.action_id);
    CHECK_U64(json_array_size(raw_arr), 1);
    CHECK_U64(strlen(json_str(json_array_get(raw_arr, 0), "summary")), SCRY_MAX_TEXT - 1);
    json_decref(raw_arr);
    scry_ring_destroy();
}

static void test_fidelity_json(void)
{
    ScryFidelityLedger l;
    memset(&l, 0, sizeof(l));
    l.stage = SCRY_STAGE_GLASS_VM;
    l.input_path = SCRY_INPUT_HID;
    l.capture_path = SCRY_CAPTURE_DISPLAY_120;
    l.time_source = SCRY_TIME_VIRTUAL;
    l.verified_mask = SCRY_CAP_GEOMETRY | SCRY_CAP_SEMANTICS | SCRY_CAP_PROMOTION_120HZ;
    l.unverified_mask = SCRY_CAP_LIVE_BACKDROP | (1u << 20);
    l.backing_scale = 2.0;
    l.nominal_hz = 120;
    json_t *j = scry_json_from_fidelity(&l);
    CHECK(j != NULL);
    CHECK_I64(json_int(j, "stage"), SCRY_STAGE_GLASS_VM);
    CHECK_STR(json_str(j, "stage_name"), "glass");
    CHECK_STR(json_str(j, "host"), "vm");
    CHECK_I64(json_int(j, "input_path"), SCRY_INPUT_HID);
    CHECK_STR(json_str(j, "input_name"), "hid");
    CHECK_I64(json_int(j, "capture_path"), SCRY_CAPTURE_DISPLAY_120);
    CHECK_STR(json_str(j, "capture_name"), "display@120");
    CHECK_I64(json_int(j, "time_source"), SCRY_TIME_VIRTUAL);
    CHECK_STR(json_str(j, "time_name"), "virtual");
    CHECK_I64(json_int(j, "verified_mask"), l.verified_mask);
    CHECK_I64(json_int(j, "unverified_mask"), l.unverified_mask);
    json_t *ver = json_object_get(j, "verified");
    CHECK_U64(json_array_size(ver), 3);
    CHECK_STR(json_string_value(json_array_get(ver, 0)), "geometry");
    CHECK_STR(json_string_value(json_array_get(ver, 1)), "semantics");
    CHECK_STR(json_string_value(json_array_get(ver, 2)), "promotion_120hz");
    json_t *unv = json_object_get(j, "unverified");
    CHECK_U64(json_array_size(unv), 2);
    CHECK_STR(json_string_value(json_array_get(unv, 0)), "live_backdrop");
    CHECK_STR(json_string_value(json_array_get(unv, 1)), "unknown_bit_20");
    CHECK(json_real_value(json_object_get(j, "backing_scale")) == 2.0);
    CHECK_I64(json_int(j, "nominal_hz"), 120);
    json_decref(j);

    memset(&l, 0, sizeof(l));
    l.backing_scale = NAN;
    j = scry_json_from_fidelity(&l);
    CHECK_STR(json_str(j, "stage_name"), "layout");
    CHECK_STR(json_str(j, "host"), "local");
    CHECK_STR(json_str(j, "input_name"), "in-process");
    CHECK_STR(json_str(j, "capture_name"), "layer");
    CHECK_U64(json_array_size(json_object_get(j, "verified")), 0);
    CHECK(json_is_null(json_object_get(j, "backing_scale")));
    json_decref(j);
    CHECK(scry_json_from_fidelity(NULL) == NULL);
}

static void test_ipc_encode_responses(void)
{
    json_t *res = json_pack("{s:i}", "n", 5);
    size_t len = 0;
    char *ok = scry_ipc_encode_reply(12, 42, NULL, NULL, res, &len);
    CHECK(ok != NULL);
    CHECK_STR(ok, "{\"v\":1,\"type\":\"reply\",\"id\":12,\"action_id\":42,\"ok\":true,\"error\":null,\"data\":{\"n\":5}}\n");
    CHECK_U64(len, strlen(ok));
    CHECK_U64(res->refcount, 1);
    free(ok);
    ok = scry_ipc_encode_reply(-3, 0, NULL, NULL, NULL, &len);
    CHECK_STR(ok, "{\"v\":1,\"type\":\"reply\",\"id\":-3,\"action_id\":0,\"ok\":true,\"error\":null,\"data\":{}}\n");
    free(ok);
    char *err = scry_ipc_encode_reply(4, 34, "NO_TARGET", "bad \"thing\"\n", res, &len);
    CHECK_STR(err, "{\"v\":1,\"type\":\"reply\",\"id\":4,\"action_id\":34,\"ok\":false,\"error\":{\"code\":\"NO_TARGET\",\"message\":\"bad \\\"thing\\\"\\n\"},\"data\":{\"n\":5}}\n");
    CHECK_U64(len, strlen(err));
    json_decref(res);
    free(err);
    err = scry_ipc_encode_reply(0, 0, "PROBE_ERROR", NULL, NULL, &len);
    CHECK_STR(err, "{\"v\":1,\"type\":\"reply\",\"id\":0,\"action_id\":0,\"ok\":false,\"error\":{\"code\":\"PROBE_ERROR\",\"message\":\"error\"},\"data\":{}}\n");
    free(err);
}

static int parse(const char *s, int64_t *id, char *op, size_t op_cap, json_t **params, char *err, size_t err_cap)
{
    return scry_ipc_parse_request(s, strlen(s), id, NULL, op, op_cap, params, err, err_cap);
}

static void test_ipc_parse_request(void)
{
    int64_t id = -1;
    char op[64];
    json_t *params = NULL;
    char err[SCRY_MAX_TEXT];

    uint64_t action_id = 0;
    const char *request = "{\"v\":1,\"id\":1,\"action_id\":9223372036854775807,\"op\":\"see\"}";
    CHECK_I64(scry_ipc_parse_request(request, strlen(request), &id, &action_id, op, sizeof(op), NULL, err, sizeof(err)), 0);
    CHECK_U64(action_id, INT64_MAX);
    CHECK_I64(parse("{\"v\":1,\"id\":1,\"action_id\":-1,\"op\":\"see\"}", &id, op, sizeof(op), &params, err, sizeof(err)), -EINVAL);
    CHECK_I64(parse("{\"v\":1,\"id\":1,\"action_id\":\"1\",\"op\":\"see\"}", &id, op, sizeof(op), &params, err, sizeof(err)), -EINVAL);

    CHECK_I64(parse("{\"v\":1,\"id\":42,\"op\":\"click\",\"params\":{\"ref\":\"@e1\"}}\n", &id, op, sizeof(op), &params, err, sizeof(err)), 0);
    CHECK_I64(id, 42);
    CHECK_STR(op, "click");
    CHECK(json_is_object(params));
    CHECK_STR(json_str(params, "ref"), "@e1");
    CHECK_U64(params->refcount, 1);
    json_decref(params);

    params = NULL;
    CHECK_I64(parse("{\"v\":1,\"id\":7,\"op\":\"see\"}\r\n", &id, op, sizeof(op), &params, err, sizeof(err)), 0);
    CHECK_I64(id, 7);
    CHECK_STR(op, "see");
    CHECK(json_is_object(params) && json_object_size(params) == 0);
    json_decref(params);

    params = NULL;
    CHECK_I64(parse("{\"v\":1,\"id\":8,\"op\":\"see\",\"params\":null}", &id, op, sizeof(op), &params, err, sizeof(err)), 0);
    CHECK(json_is_object(params) && json_object_size(params) == 0);
    json_decref(params);

    params = NULL;
    CHECK_I64(parse("not json", &id, op, sizeof(op), &params, err, sizeof(err)), -EINVAL);
    CHECK_I64(id, 0);
    CHECK(params == NULL);
    CHECK(strstr(err, "invalid json") != NULL);

    CHECK_I64(parse("[1,2]", &id, op, sizeof(op), &params, err, sizeof(err)), -EINVAL);
    CHECK_I64(id, 0);
    CHECK_I64(parse("{\"v\":2,\"id\":5,\"op\":\"x\"}", &id, op, sizeof(op), &params, err, sizeof(err)), -EINVAL);
    CHECK_I64(id, 5);
    CHECK(strstr(err, "version") != NULL);
    CHECK_I64(parse("{\"id\":6,\"op\":\"x\"}", &id, op, sizeof(op), &params, err, sizeof(err)), -EINVAL);
    CHECK_I64(id, 6);
    CHECK_I64(parse("{\"v\":1,\"id\":\"9\",\"op\":\"x\"}", &id, op, sizeof(op), &params, err, sizeof(err)), -EINVAL);
    CHECK_I64(id, 0);
    CHECK_I64(parse("{\"v\":1,\"id\":1.0,\"op\":\"x\"}", &id, op, sizeof(op), &params, err, sizeof(err)), -EINVAL);
    CHECK_I64(parse("{\"v\":1,\"id\":10,\"op\":\"\"}", &id, op, sizeof(op), &params, err, sizeof(err)), -EINVAL);
    CHECK_I64(id, 10);
    CHECK_I64(parse("{\"v\":1,\"id\":11}", &id, op, sizeof(op), &params, err, sizeof(err)), -EINVAL);
    CHECK_I64(parse("{\"v\":1,\"id\":12,\"op\":3}", &id, op, sizeof(op), &params, err, sizeof(err)), -EINVAL);
    CHECK_I64(parse("{\"v\":1,\"id\":13,\"op\":\"x\",\"params\":[1]}", &id, op, sizeof(op), &params, err, sizeof(err)), -EINVAL);
    CHECK(params == NULL);
    CHECK_I64(parse("{\"v\":1,\"id\":14,\"op\":\"x\",\"id\":15}", &id, op, sizeof(op), &params, err, sizeof(err)), -EINVAL);
    CHECK_I64(parse("{\"v\":1,\"id\":16,\"op\":\"abcdefgh\"}", &id, op, 4, &params, err, sizeof(err)), -ENAMETOOLONG);
    CHECK_I64(parse("{\"v\":1,\"id\":17,\"op\":\"a\\u0000b\"}", &id, op, sizeof(op), &params, err, sizeof(err)), -EINVAL);
    CHECK_I64(parse("{\"v\":1,\"id\":18,\"op\":\"x\"} trailing", &id, op, sizeof(op), &params, err, sizeof(err)), -EINVAL);
    CHECK_I64(scry_ipc_parse_request(NULL, 0, &id, NULL, op, sizeof(op), &params, err, sizeof(err)), -EINVAL);

    size_t big_len = (size_t)SCRY_PROBE_MAX_FRAME_BYTES + 1;
    char *big = malloc(big_len);
    if (CHECK(big != NULL)) {
        memset(big, ' ', big_len);
        memcpy(big, "{\"v\":1,\"id\":1,\"op\":\"x\"}", 23);
        CHECK_I64(scry_ipc_parse_request(big, big_len, &id, NULL, op, sizeof(op), &params, err, sizeof(err)), -E2BIG);
        CHECK(strstr(err, "exceeds") != NULL);
        CHECK_I64(scry_ipc_parse_request(big, big_len - 1, &id, NULL, op, sizeof(op), &params, err, sizeof(err)), 0);
        CHECK_STR(op, "x");
        json_decref(params);
        free(big);
    }
}

typedef struct {
    pthread_mutex_t lock;
    char **lines;
    size_t count;
    size_t cap;
    bool nest;
    bool read_ring;
    bool order_ok;
    int64_t last_seq;
} EmitCapture;

static void capture_emit(const char *line, size_t len, void *ctx)
{
    EmitCapture *cap = ctx;
    if (cap->read_ring) {
        json_t *arr = scry_ring_events_json_range(0, 0, 0);
        json_decref(arr);
        (void)scry_ring_total_events();
    }
    bool nest = false;
    pthread_mutex_lock(&cap->lock);
    if (cap->count == cap->cap) {
        size_t next = cap->cap == 0 ? 16 : cap->cap * 2;
        char **grown = realloc(cap->lines, next * sizeof(char *));
        if (grown != NULL) {
            cap->lines = grown;
            cap->cap = next;
        }
    }
    if (cap->count < cap->cap) {
        char *copy = malloc(len + 1);
        if (copy != NULL) {
            memcpy(copy, line, len);
            copy[len] = '\0';
            cap->lines[cap->count++] = copy;
        }
    }
    json_t *obj = json_loadb(line, len, 0, NULL);
    if (json_is_integer(json_object_get(json_object_get(obj, "event"), "seq"))) {
        int64_t seq = (int64_t)json_integer_value(json_object_get(json_object_get(obj, "event"), "seq"));
        if (seq <= cap->last_seq) {
            cap->order_ok = false;
        }
        cap->last_seq = seq;
    }
    json_decref(obj);
    if (cap->nest) {
        cap->nest = false;
        nest = true;
    }
    pthread_mutex_unlock(&cap->lock);
    if (nest) {
        scry_ring_push_event(0, 0, "nested", "", "", "");
    }
}

static void capture_free(EmitCapture *cap)
{
    for (size_t i = 0; i < cap->count; i++) {
        free(cap->lines[i]);
    }
    free(cap->lines);
    cap->lines = NULL;
    cap->count = 0;
    cap->cap = 0;
}

static void *emit_worker(void *arg)
{
    (void)arg;
    for (int i = 0; i < 500; i++) {
        scry_ring_push_event(1, 0, "worker", "", "", "");
    }
    return NULL;
}

static void test_ring_emitter(void)
{
    scry_ring_init(64, 8);
    EmitCapture cap;
    memset(&cap, 0, sizeof(cap));
    pthread_mutex_init(&cap.lock, NULL);
    cap.order_ok = true;
    scry_ring_set_emitter(capture_emit, &cap);
    CHECK_U64(scry_ring_bump_generation(), 2);
    uint64_t seq = scry_ring_push_event(1, 0, "k", "t", "d", "s");
    ScryFinding f = make_finding(SCRY_DEFECT_FOCUS_LOSS, 1, seq, seq);
    CHECK_I64(scry_ring_push_finding(&f), 0);
    CHECK_U64(cap.count, 2);
    if (cap.count >= 2) {
        size_t l0 = strlen(cap.lines[0]);
        CHECK(l0 > 0 && cap.lines[0][l0 - 1] == '\n');
        json_t *e = json_loads(cap.lines[0], 0, NULL);
        CHECK_STR(json_str(e, "type"), "event");
        CHECK_I64(json_int(e, "v"), 1);
        CHECK_I64(json_int(e, "generation"), 2);
        CHECK_I64(json_int(e, "action_id"), 1);
        CHECK_I64(json_int(json_object_get(e, "event"), "seq"), (json_int_t)seq);
        CHECK(json_object_get(e, "seq") == NULL);
        json_decref(e);
        json_t *fj = json_loads(cap.lines[1], 0, NULL);
        CHECK_STR(json_str(fj, "type"), "finding");
        CHECK_I64(json_int(fj, "v"), 1);
        CHECK_I64(json_int(fj, "generation"), 2);
        CHECK_I64(json_int(fj, "action_id"), 1);
        CHECK_STR(json_str(json_object_get(fj, "finding"), "code"), "FOCUS_LOSS");
        CHECK_STR(json_str(json_object_get(fj, "finding"), "severity"), "fail");
        json_decref(fj);
    }

    cap.read_ring = true;
    cap.nest = true;
    uint64_t before = scry_ring_total_events();
    scry_ring_push_event(1, 0, "outer", "", "", "");
    CHECK_U64(scry_ring_total_events(), before + 2);
    CHECK_U64(cap.count, 4);

    cap.read_ring = false;
    cap.last_seq = 0;
    capture_free(&cap);
    pthread_t threads[4];
    for (int i = 0; i < 4; i++) {
        pthread_create(&threads[i], NULL, emit_worker, NULL);
    }
    for (int i = 0; i < 4; i++) {
        pthread_join(threads[i], NULL);
    }
    CHECK_U64(cap.count, 2000);
    CHECK(cap.order_ok);
    CHECK_U64(cap.last_seq, scry_ring_current_seq());
    CHECK_U64(scry_ring_dropped_events(), scry_ring_total_events() - 64);

    scry_ring_set_emitter(NULL, NULL);
    size_t count = cap.count;
    scry_ring_push_event(1, 0, "silent", "", "", "");
    CHECK_U64(cap.count, count);
    capture_free(&cap);
    pthread_mutex_destroy(&cap.lock);
    scry_ring_destroy();
}

typedef struct {
    int fd;
    char buf[1 << 16];
    size_t len;
} LineReader;

static int read_line(LineReader *r, char *out, size_t cap, int timeout_ms)
{
    uint64_t deadline = scry_clock_monotonic_ns() + (uint64_t)timeout_ms * 1000000u;
    for (;;) {
        char *nl = memchr(r->buf, '\n', r->len);
        if (nl != NULL) {
            size_t n = (size_t)(nl - r->buf);
            size_t copy = n < cap - 1 ? n : cap - 1;
            memcpy(out, r->buf, copy);
            out[copy] = '\0';
            memmove(r->buf, nl + 1, r->len - n - 1);
            r->len -= n + 1;
            return (int)copy;
        }
        uint64_t now = scry_clock_monotonic_ns();
        if (now >= deadline || r->len == sizeof(r->buf)) {
            return -1;
        }
        struct pollfd pfd = {r->fd, POLLIN, 0};
        int pr = poll(&pfd, 1, (int)((deadline - now) / 1000000u) + 1);
        if (pr <= 0) {
            continue;
        }
        ssize_t got = read(r->fd, r->buf + r->len, sizeof(r->buf) - r->len);
        if (got == 0) {
            return -2;
        }
        if (got < 0) {
            if (errno == EINTR || errno == EAGAIN) {
                continue;
            }
            return -2;
        }
        r->len += (size_t)got;
    }
}

static json_t *read_json(LineReader *r, int timeout_ms)
{
    static char line[1 << 16];
    int n = read_line(r, line, sizeof(line), timeout_ms);
    if (n < 0) {
        return NULL;
    }
    return json_loads(line, 0, NULL);
}

static bool write_all(int fd, const char *s, size_t len)
{
    while (len > 0) {
        ssize_t n = write(fd, s, len);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        s += n;
        len -= (size_t)n;
    }
    return true;
}

static bool write_str(int fd, const char *s)
{
    return write_all(fd, s, strlen(s));
}

static bool wait_disconnected(int timeout_ms)
{
    for (int i = 0; i < timeout_ms; i++) {
        if (!scry_ipc_is_connected()) {
            return true;
        }
        sleep_ms(1);
    }
    return !scry_ipc_is_connected();
}

typedef struct {
    pthread_mutex_t lock;
    int calls;
    int64_t last_id;
    char last_op[64];
} ReqRecord;

static void on_request(int64_t req_id, uint64_t action_id, const char *op, json_t *params, void *ctx)
{
    ReqRecord *rec = ctx;
    pthread_mutex_lock(&rec->lock);
    rec->calls++;
    rec->last_id = req_id;
    snprintf(rec->last_op, sizeof(rec->last_op), "%s", op);
    pthread_mutex_unlock(&rec->lock);
    if (strcmp(op, "ping") == 0) {
        scry_ipc_send_ok(req_id, action_id, json_pack("{s:s,s:O}", "pong", "yes", "echo", params));
    } else if (strcmp(op, "count") == 0) {
        scry_ipc_send_ok(req_id, action_id, json_pack("{s:I}", "n", (json_int_t)json_object_size(params)));
    } else {
        scry_ipc_send_error(req_id, action_id, "unknown op");
    }
    json_decref(params);
}

static void ipc_emit(const char *line, size_t len, void *ctx)
{
    (void)ctx;
    scry_ipc_send_line(line, len);
}

static int make_server(const char *path)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 4) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int accept_conn(int lfd)
{
    struct pollfd pfd = {lfd, POLLIN, 0};
    if (poll(&pfd, 1, 5000) <= 0) {
        return -1;
    }
    int one = 1;
    int c = accept(lfd, NULL, NULL);
    if (c >= 0) {
        setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    }
    return c;
}

static void test_ipc_live(void)
{
    signal(SIGPIPE, SIG_DFL);
    scry_ipc_stop();
    scry_ipc_stop();
    CHECK(!scry_ipc_is_connected());
    CHECK_I64(scry_ipc_send_line("x\n", 2), -ENOTCONN);
    CHECK_I64(scry_ipc_send_error(1, 0, "x"), -ENOTCONN);
    CHECK_I64(scry_ipc_send_ok(1, 0, json_object()), -ENOTCONN);

    char long_path[128];
    memset(long_path, 'a', sizeof(long_path));
    long_path[0] = '/';
    long_path[104] = '\0';
    CHECK_I64(scry_ipc_start(long_path, NULL, NULL, NULL, NULL), -ENAMETOOLONG);
    CHECK_I64(scry_ipc_start(NULL, NULL, NULL, NULL, NULL), -EINVAL);
    CHECK_I64(scry_ipc_start("", NULL, NULL, NULL, NULL), -EINVAL);

    char dir[64];
    snprintf(dir, sizeof(dir), "/tmp/scry-u-XXXXXX");
    if (!CHECK(mkdtemp(dir) != NULL)) {
        return;
    }
    char path[128];
    snprintf(path, sizeof(path), "%s/s.sock", dir);
    CHECK(strlen(path) < SCRY_PROBE_MAX_SUN_PATH);
    CHECK_I64(scry_ipc_start(path, NULL, NULL, NULL, NULL), -ENOENT);
    CHECK(!scry_ipc_is_connected());

    int lfd = make_server(path);
    if (!CHECK(lfd >= 0)) {
        rmdir(dir);
        return;
    }
    ReqRecord rec;
    memset(&rec, 0, sizeof(rec));
    pthread_mutex_init(&rec.lock, NULL);
    json_t *payload = json_pack("{s:I,s:s}", "pid", (json_int_t)123, "bundle_id", "com.example.app");
    CHECK_I64(scry_ipc_start(path, "tok123", payload, on_request, &rec), 0);
    CHECK(json_object_get(payload, "auth_token") == NULL);
    CHECK(json_object_get(payload, "type") == NULL);
    json_decref(payload);
    CHECK(scry_ipc_is_connected());
    CHECK_I64(scry_ipc_start(path, NULL, NULL, on_request, &rec), -EALREADY);

    LineReader *r = calloc(1, sizeof(LineReader));
    r->fd = accept_conn(lfd);
    if (CHECK(r->fd >= 0)) {
        json_t *hello = read_json(r, 3000);
        CHECK(hello != NULL);
        CHECK_I64(json_int(hello, "v"), 1);
        CHECK_STR(json_str(hello, "type"), "hello");
        CHECK_STR(json_str(hello, "protocol"), "scry-probe");
        CHECK_STR(json_str(hello, "auth_token"), "tok123");
        CHECK_I64(json_int(hello, "pid"), 123);
        CHECK_STR(json_str(hello, "bundle_id"), "com.example.app");
        json_decref(hello);

        CHECK(write_str(r->fd, "{\"v\":1,\"id\":7,\"action_id\":4294967300,\"op\":\"ping\",\"params\":{\"x\":1}}\n"));
        json_t *resp = read_json(r, 3000);
        CHECK(resp != NULL);
        CHECK_I64(json_int(resp, "id"), 7);
        CHECK_STR(json_str(resp, "type"), "reply");
        CHECK_I64(json_int(resp, "action_id"), 4294967300);
        CHECK(json_is_null(json_object_get(resp, "error")));
        CHECK(json_is_true(json_object_get(resp, "ok")));
        json_t *result = json_object_get(resp, "data");
        CHECK_STR(json_str(result, "pong"), "yes");
        CHECK_I64(json_int(json_object_get(result, "echo"), "x"), 1);
        json_decref(resp);
        pthread_mutex_lock(&rec.lock);
        CHECK_I64(rec.calls, 1);
        CHECK_I64(rec.last_id, 7);
        CHECK_STR(rec.last_op, "ping");
        pthread_mutex_unlock(&rec.lock);

        CHECK(write_str(r->fd, "not json\n"));
        resp = read_json(r, 3000);
        CHECK_I64(json_int(resp, "id"), 0);
        CHECK(json_is_false(json_object_get(resp, "ok")));
        CHECK(strstr(json_str(json_object_get(resp, "error"), "message") != NULL ? json_str(json_object_get(resp, "error"), "message") : "", "invalid json") != NULL);
        json_decref(resp);

        CHECK(write_str(r->fd, "{\"v\":2,\"id\":9,\"op\":\"ping\"}\n\n\r\n{\"v\":1,\"id\":10,\"op\":\"count\"}\n{\"v\":1,\"id\":11,\"op\":\"nope\"}\n"));
        resp = read_json(r, 3000);
        CHECK_I64(json_int(resp, "id"), 9);
        CHECK(json_is_false(json_object_get(resp, "ok")));
        json_decref(resp);
        resp = read_json(r, 3000);
        CHECK_I64(json_int(resp, "id"), 10);
        CHECK(json_is_true(json_object_get(resp, "ok")));
        CHECK_I64(json_int(json_object_get(resp, "data"), "n"), 0);
        json_decref(resp);
        resp = read_json(r, 3000);
        CHECK_I64(json_int(resp, "id"), 11);
        CHECK_I64(json_int(resp, "action_id"), 0);
        CHECK_STR(json_str(json_object_get(resp, "error"), "code"), "PROBE_ERROR");
        CHECK_STR(json_str(json_object_get(resp, "error"), "message"), "unknown op");
        json_decref(resp);

        const char *split = "{\"v\":1,\"id\":12,\"op\":\"ping\",\"params\":{\"y\":2}}\n";
        CHECK(write_all(r->fd, split, 10));
        sleep_ms(20);
        CHECK(write_str(r->fd, split + 10));
        resp = read_json(r, 3000);
        CHECK_I64(json_int(resp, "id"), 12);
        CHECK_I64(json_int(json_object_get(json_object_get(resp, "data"), "echo"), "y"), 2);
        json_decref(resp);

        const char *async_line = "{\"v\":1,\"type\":\"event\",\"action_id\":0,\"generation\":1,\"event\":{\"seq\":99}}";
        CHECK_I64(scry_ipc_send_line(async_line, strlen(async_line)), 0);
        resp = read_json(r, 3000);
        CHECK_STR(json_str(resp, "type"), "event");
        CHECK_I64(json_int(json_object_get(resp, "event"), "seq"), 99);
        json_decref(resp);

        scry_ring_init(16, 4);
        scry_ring_set_emitter(ipc_emit, NULL);
        uint64_t seq = scry_ring_push_event(3, 0, "ca.commit", "@e2", "streamed", "probe.c:1");
        resp = read_json(r, 3000);
        CHECK_STR(json_str(resp, "type"), "event");
        CHECK_I64(json_int(json_object_get(resp, "event"), "seq"), (json_int_t)seq);
        CHECK_STR(json_str(json_object_get(resp, "event"), "kind"), "ca.commit");
        json_decref(resp);
        scry_ring_set_emitter(NULL, NULL);
        scry_ring_destroy();

        size_t chunk_len = 1024u * 1024u;
        char *chunk = malloc(chunk_len);
        uint64_t dropped_before = scry_ipc_dropped_frames();
        int nobufs = 0;
        if (CHECK(chunk != NULL)) {
            memset(chunk, 'z', chunk_len);
            chunk[chunk_len - 1] = '\n';
            uint64_t t0 = scry_clock_monotonic_ns();
            for (int i = 0; i < 48; i++) {
                if (scry_ipc_send_line(chunk, chunk_len) == -ENOBUFS) {
                    nobufs++;
                }
            }
            uint64_t elapsed = scry_clock_monotonic_ns() - t0;
            CHECK(elapsed < 2000000000u);
            free(chunk);
        }
        CHECK(nobufs > 0);
        CHECK_U64(scry_ipc_dropped_frames(), dropped_before + (uint64_t)nobufs);
        CHECK_I64(scry_ipc_send_error(77, 0, "response still queued past soft cap"), 0);
        CHECK_I64(scry_ipc_send_response_line("{\"v\":1,\"id\":78,\"ok\":false}\n", 27), 0);
        CHECK(scry_ipc_is_connected());

        close(r->fd);
        r->fd = -1;
        for (int i = 0; i < 200 && scry_ipc_is_connected(); i++) {
            scry_ipc_send_line("{\"v\":1,\"type\":\"event\"}\n", 24);
            sleep_ms(1);
        }
        CHECK(wait_disconnected(3000));
        CHECK_I64(scry_ipc_send_line("x\n", 2), -ENOTCONN);
    }
    scry_ipc_stop();
    CHECK(!scry_ipc_is_connected());
    scry_ipc_stop();

    CHECK_I64(scry_ipc_start(path, NULL, NULL, on_request, &rec), 0);
    memset(r, 0, sizeof(*r));
    r->fd = accept_conn(lfd);
    if (CHECK(r->fd >= 0)) {
        json_t *hello = read_json(r, 3000);
        CHECK_STR(json_str(hello, "type"), "hello");
        CHECK_STR(json_str(hello, "protocol"), "scry-probe");
        CHECK(json_object_get(hello, "auth_token") == NULL);
        json_decref(hello);
        CHECK(write_str(r->fd, "{\"v\":1,\"id\":5,\"op\":\"ping\"}\n"));
        json_t *resp = read_json(r, 3000);
        CHECK_I64(json_int(resp, "id"), 5);
        json_decref(resp);
        scry_ipc_stop();
        CHECK(!scry_ipc_is_connected());
        char tmp[64];
        CHECK_I64(read_line(r, tmp, sizeof(tmp), 3000), -2);
        close(r->fd);
    } else {
        scry_ipc_stop();
    }

    CHECK_I64(scry_ipc_start(path, NULL, NULL, on_request, &rec), 0);
    memset(r, 0, sizeof(*r));
    r->fd = accept_conn(lfd);
    if (CHECK(r->fd >= 0)) {
        json_t *hello = read_json(r, 3000);
        CHECK_STR(json_str(hello, "type"), "hello");
        CHECK_STR(json_str(hello, "protocol"), "scry-probe");
        json_decref(hello);
        size_t big_len = (size_t)SCRY_PROBE_MAX_FRAME_BYTES + 1;
        char *big = malloc(big_len);
        if (CHECK(big != NULL)) {
            memset(big, 'a', big_len);
            CHECK(write_all(r->fd, big, big_len));
            free(big);
        }
        json_t *resp = read_json(r, 5000);
        CHECK(resp != NULL);
        CHECK_I64(json_int(resp, "id"), 0);
        CHECK(json_is_false(json_object_get(resp, "ok")));
        CHECK(strstr(json_str(json_object_get(resp, "error"), "message") != NULL ? json_str(json_object_get(resp, "error"), "message") : "", "exceeds") != NULL);
        json_decref(resp);
        char tmp[64];
        CHECK_I64(read_line(r, tmp, sizeof(tmp), 3000), -2);
        CHECK(wait_disconnected(3000));
        close(r->fd);
    }
    scry_ipc_stop();
    CHECK(!scry_ipc_is_connected());

    free(r);
    pthread_mutex_destroy(&rec.lock);
    close(lfd);
    unlink(path);
    CHECK(rmdir(dir) == 0);
}

static int find_probe_fd(const char *server_path)
{
    for (int fd = 3; fd < 4096; fd++) {
        struct sockaddr_un peer;
        socklen_t len = sizeof(peer);
        memset(&peer, 0, sizeof(peer));
        if (getpeername(fd, (struct sockaddr *)&peer, &len) == 0 && peer.sun_family == AF_UNIX
            && strcmp(peer.sun_path, server_path) == 0) {
            return fd;
        }
    }
    return -1;
}

static void test_ipc_abrupt_close(void)
{
    signal(SIGPIPE, SIG_DFL);
    char dir[64];
    snprintf(dir, sizeof(dir), "/tmp/scry-u-XXXXXX");
    if (!CHECK(mkdtemp(dir) != NULL)) {
        return;
    }
    char path[128];
    snprintf(path, sizeof(path), "%s/s.sock", dir);
    int lfd = make_server(path);
    if (!CHECK(lfd >= 0)) {
        rmdir(dir);
        return;
    }
    size_t chunk_len = 256u * 1024u;
    char *chunk = malloc(chunk_len);
    if (!CHECK(chunk != NULL)) {
        close(lfd);
        unlink(path);
        rmdir(dir);
        return;
    }
    memset(chunk, 'q', chunk_len);
    chunk[chunk_len - 1] = '\n';
    LineReader *r = calloc(1, sizeof(LineReader));
    for (int round = 0; round < 8; round++) {
        if (!CHECK_I64(scry_ipc_start(path, NULL, NULL, NULL, NULL), 0)) {
            break;
        }
        memset(r, 0, sizeof(*r));
        r->fd = accept_conn(lfd);
        if (!CHECK(r->fd >= 0)) {
            scry_ipc_stop();
            break;
        }
        if (round == 0) {
            int pfd = find_probe_fd(path);
            if (CHECK(pfd >= 0)) {
                int v = 0;
                socklen_t vl = sizeof(v);
                CHECK(getsockopt(pfd, SOL_SOCKET, SO_NOSIGPIPE, &v, &vl) == 0 && v != 0);
                CHECK((fcntl(pfd, F_GETFL) & O_NONBLOCK) != 0);
                CHECK((fcntl(pfd, F_GETFD) & FD_CLOEXEC) != 0);
            }
            CHECK(write_str(r->fd, "{\"v\":1,\"id\":3,\"op\":\"x\"}\n"));
            json_t *hello = read_json(r, 3000);
            CHECK_STR(json_str(hello, "type"), "hello");
        CHECK_STR(json_str(hello, "protocol"), "scry-probe");
            json_decref(hello);
            json_t *resp = read_json(r, 3000);
            CHECK_I64(json_int(resp, "id"), 3);
            CHECK_STR(json_str(json_object_get(resp, "error"), "message"), "probe has no request handler");
            json_decref(resp);
        }
        for (int i = 0; i < 16; i++) {
            scry_ipc_send_line(chunk, chunk_len);
        }
        sleep_ms(5);
        close(r->fd);
        for (int i = 0; i < 16; i++) {
            scry_ipc_send_line(chunk, chunk_len);
        }
        CHECK(wait_disconnected(3000));
        scry_ipc_stop();
    }
    free(r);
    free(chunk);
    close(lfd);
    unlink(path);
    CHECK(rmdir(dir) == 0);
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
    const TestCase cases[] = {
        {"utf8_copy", test_utf8_copy},
        {"clock_monotonic", test_clock_monotonic},
        {"clock_virtual", test_clock_virtual},
        {"clock_timers", test_clock_timers},
        {"sandbox_world_map", test_sandbox_world_map},
        {"sandbox_json_map", test_sandbox_json_map},
        {"sandbox_unix", test_sandbox_unix},
        {"sandbox_inet_effect", test_sandbox_inet_effect},
        {"sandbox_global", test_sandbox_global},
        {"sandbox_out_path", test_sandbox_out_path},
        {"ring_events", test_ring_events},
        {"ring_findings", test_ring_findings},
        {"ring_emitter", test_ring_emitter},
        {"fidelity_json", test_fidelity_json},
        {"ipc_encode_responses", test_ipc_encode_responses},
        {"ipc_parse_request", test_ipc_parse_request},
        {"ipc_live", test_ipc_live},
        {"ipc_abrupt_close", test_ipc_abrupt_close}
    };
    size_t n = sizeof(cases) / sizeof(cases[0]);
    for (size_t i = 0; i < n; i++) {
        g_test = cases[i].name;
        g_test_failures = 0;
        int checks_before = g_checks;
        uint64_t t0 = scry_clock_monotonic_ns();
        cases[i].fn();
        uint64_t us = (scry_clock_monotonic_ns() - t0) / 1000u;
        g_tests++;
        if (g_verbose || g_test_failures > 0) {
            printf("%s %-22s %4d checks %8" PRIu64 " us\n", g_test_failures == 0 ? "ok  " : "FAIL", cases[i].name, g_checks - checks_before, us);
        }
    }
    printf("probe unit: %d tests, %d checks, %d failures\n", g_tests, g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
