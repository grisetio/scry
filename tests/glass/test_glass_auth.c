#include "scry/glass_host.h"

#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static bool g_verbose = false;
static const char *g_test = "";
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

static bool check_has_impl(const char *hay, const char *needle, const char *eh, const char *file, int line)
{
    g_checks++;
    bool ok = hay && needle && strstr(hay, needle);
    if (!ok) {
        g_failures++;
        g_test_failures++;
        fprintf(stderr, "FAIL [%s] %s:%d: %s contains \"%s\" (got \"%s\")\n", g_test, file, line, eh, needle ? needle : "(null)", hay ? hay : "(null)");
    }
    return ok;
}

#define CHECK(c) check_impl((c), #c, __FILE__, __LINE__)
#define CHECK_I64(a, b) check_i64_impl((int64_t)(a), (int64_t)(b), #a, #b, __FILE__, __LINE__)
#define CHECK_STR(a, b) check_str_impl((a), (b), #a, #b, __FILE__, __LINE__)
#define CHECK_HAS(h, n) check_has_impl((h), (n), #h, __FILE__, __LINE__)

static void note(const char *key, const char *value, const char *flag, int b)
{
    if (g_verbose) printf("     [%s] %s=%s %s=%d\n", g_test, key, value, flag, b);
}

static ScryPeerIdentity g_self;

static void test_self_identity(void)
{
    CHECK_I64(scry_peer_inspect_self(&g_self), 0);
    CHECK_I64(g_self.pid, getpid());
    CHECK_I64(g_self.euid, geteuid());
    CHECK(g_self.path[0] == '/');
    CHECK(g_self.start_tvsec > 0);
    char path[SCRY_MAX_PATH];
    uint64_t sec = 0, usec = 0;
    CHECK_I64(scry_proc_identity(getpid(), path, sizeof(path), &sec, &usec), 0);
    CHECK_STR(path, g_self.path);
    CHECK_I64(sec, g_self.start_tvsec);
    CHECK_I64(usec, g_self.start_tvusec);
    CHECK_I64(scry_proc_identity(0, path, sizeof(path), &sec, &usec), -EINVAL);
    CHECK_I64(scry_proc_identity(-1, path, sizeof(path), &sec, &usec), -EINVAL);
    CHECK(scry_proc_identity(getpid(), path, 4, &sec, &usec) < 0);
    note("signing_id", g_self.signing_id[0] ? g_self.signing_id : "(none)", "signature_valid", g_self.signature_valid);
    note("team_id", g_self.team_id[0] ? g_self.team_id : "(none)", "is_adhoc", g_self.is_adhoc);
    if (g_self.signature_valid && !g_self.team_id[0]) CHECK(g_self.is_adhoc);
    CHECK(!g_self.anchor_apple_generic || g_self.team_id[0]);
}

static void test_socketpair_peer(void)
{
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    ScryPeerIdentity peer;
    CHECK_I64(scry_peer_inspect_fd(sv[0], &peer), 0);
    CHECK(peer.has_audit_token);
    CHECK_I64(peer.pid, getpid());
    CHECK_I64(peer.euid, geteuid());
    CHECK_I64(peer.asid, g_self.asid);
    CHECK_STR(peer.path, g_self.path);
    CHECK_I64(peer.start_tvsec, g_self.start_tvsec);
    CHECK_I64(peer.start_tvusec, g_self.start_tvusec);
    CHECK_STR(peer.signing_id, g_self.signing_id);
    CHECK_STR(peer.team_id, g_self.team_id);
    CHECK(peer.signature_valid == g_self.signature_valid);
    CHECK(peer.is_adhoc == g_self.is_adhoc);
    char reason[512];
    CHECK(!scry_peer_fd_satisfies_requirement(sv[0], "", reason, sizeof(reason)));
    CHECK_HAS(reason, "empty code requirement");
    if (!g_self.team_id[0]) {
        CHECK(!scry_peer_fd_satisfies_requirement(sv[0], "anchor apple generic", reason, sizeof(reason)));
        CHECK_HAS(reason, "does not satisfy");
    }
    if (g_self.signature_valid && g_self.signing_id[0]) {
        char req[SCRY_MAX_ID + 32];
        snprintf(req, sizeof(req), "identifier \"%s\"", g_self.signing_id);
        CHECK(scry_peer_fd_satisfies_requirement(sv[0], req, reason, sizeof(reason)));
        CHECK(!scry_peer_fd_satisfies_requirement(sv[0], "identifier \"io.griset.not-this-binary\"", reason, sizeof(reason)));
    }
    close(sv[0]);
    close(sv[1]);
    int p[2];
    CHECK(pipe(p) == 0);
    CHECK(scry_peer_inspect_fd(p[0], &peer) < 0);
    CHECK(!peer.has_audit_token);
    close(p[0]);
    close(p[1]);
    CHECK(scry_peer_inspect_fd(-1, &peer) < 0);
    CHECK_I64(scry_peer_inspect_fd(0, NULL), -EINVAL);
}

static int listen_at(const char *path)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 1) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int connect_to(const char *path)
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
    return fd;
}

static void test_child_peer(void)
{
    char dir[] = "/tmp/scry-auth-XXXXXX";
    CHECK(mkdtemp(dir) != NULL);
    char path[SCRY_MAX_PATH];
    snprintf(path, sizeof(path), "%s/p.sock", dir);
    int lfd = listen_at(path);
    CHECK(lfd >= 0);
    int pre[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pre) == 0);
    int go[2];
    CHECK(pipe(go) == 0);
    pid_t child = fork();
    if (child == 0) {
        close(go[1]);
        close(lfd);
        close(pre[0]);
        int fd = connect_to(path);
        char c;
        ssize_t n = read(go[0], &c, 1);
        _exit(fd >= 0 && n == 1 ? 0 : 3);
    }
    CHECK(child > 0);
    close(go[0]);
    close(pre[1]);
    ScryPeerIdentity peer;
    CHECK_I64(scry_peer_inspect_fd(pre[0], &peer), 0);
    CHECK_I64(peer.pid, getpid());
    close(pre[0]);
    int cfd = accept(lfd, NULL, NULL);
    CHECK(cfd >= 0);
    CHECK_I64(scry_peer_inspect_fd(cfd, &peer), 0);
    CHECK_I64(peer.pid, child);
    CHECK_I64(peer.euid, geteuid());
    CHECK_STR(peer.path, g_self.path);
    char exe[SCRY_MAX_PATH];
    uint64_t sec = 0, usec = 0;
    CHECK_I64(scry_proc_identity(child, exe, sizeof(exe), &sec, &usec), 0);
    CHECK_I64(sec, peer.start_tvsec);
    CHECK_I64(usec, peer.start_tvusec);
    CHECK(sec > g_self.start_tvsec || (sec == g_self.start_tvsec && usec >= g_self.start_tvusec));
    CHECK(write(go[1], "g", 1) == 1);
    int status = 0;
    CHECK_I64(waitpid(child, &status, 0), child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(scry_proc_identity(child, exe, sizeof(exe), &sec, &usec) < 0);
    CHECK(scry_peer_inspect_fd(cfd, &peer) < 0);
    if (cfd >= 0) close(cfd);
    if (lfd >= 0) close(lfd);
    close(go[1]);
    unlink(path);
    rmdir(dir);
}

static void test_signed_matching(void)
{
    char reason[512];
    CHECK(!scry_peer_matches_signed(NULL, "x", NULL, reason, sizeof(reason)));
    CHECK_HAS(reason, "no peer identity");
    ScryPeerIdentity fake;
    memset(&fake, 0, sizeof(fake));
    snprintf(fake.path, sizeof(fake.path), "/Applications/Scry.app/Contents/MacOS/ScryApp");
    CHECK(!scry_peer_matches_signed(&fake, SCRY_DEFAULT_BUNDLE_ID, NULL, reason, sizeof(reason)));
    CHECK_HAS(reason, "no valid code signature");
    fake.signature_valid = true;
    snprintf(fake.signing_id, sizeof(fake.signing_id), "%s", SCRY_DEFAULT_BUNDLE_ID);
    fake.is_adhoc = true;
    CHECK(scry_peer_matches_signed(&fake, SCRY_DEFAULT_BUNDLE_ID, NULL, reason, sizeof(reason)));
    CHECK(scry_peer_matches_signed(&fake, SCRY_DEFAULT_BUNDLE_ID, "", reason, sizeof(reason)));
    CHECK(!scry_peer_matches_signed(&fake, "io.griset.other", NULL, reason, sizeof(reason)));
    CHECK_HAS(reason, "does not match expected");
    CHECK(!scry_peer_matches_signed(&fake, NULL, NULL, reason, sizeof(reason)));
    CHECK(!scry_peer_matches_signed(&fake, SCRY_DEFAULT_BUNDLE_ID, "ABCDE12345", reason, sizeof(reason)));
    CHECK_HAS(reason, "ad-hoc");
    fake.is_adhoc = false;
    snprintf(fake.team_id, sizeof(fake.team_id), "ZZZZZ99999");
    CHECK(!scry_peer_matches_signed(&fake, SCRY_DEFAULT_BUNDLE_ID, "ABCDE12345", reason, sizeof(reason)));
    CHECK_HAS(reason, "Team ID ZZZZZ99999 does not match");
    snprintf(fake.team_id, sizeof(fake.team_id), "ABCDE12345");
    CHECK(!scry_peer_matches_signed(&fake, SCRY_DEFAULT_BUNDLE_ID, "ABCDE12345", reason, sizeof(reason)));
    CHECK_HAS(reason, "anchor apple generic");
    fake.anchor_apple_generic = true;
    CHECK(scry_peer_matches_signed(&fake, SCRY_DEFAULT_BUNDLE_ID, "ABCDE12345", reason, sizeof(reason)));
    if (g_self.signing_id[0]) {
        CHECK(scry_peer_matches_signed(&g_self, g_self.signing_id, NULL, reason, sizeof(reason)) == g_self.signature_valid);
        if (!g_self.team_id[0]) CHECK(!scry_peer_matches_signed(&g_self, g_self.signing_id, "ABCDE12345", reason, sizeof(reason)));
    }
}

static void test_path_and_bundle(void)
{
    ScryPeerIdentity id;
    char reason[512];
    CHECK_I64(scry_peer_inspect_path(g_self.path, &id), 0);
    CHECK_STR(id.path, g_self.path);
    CHECK_STR(id.signing_id, g_self.signing_id);
    CHECK(id.is_adhoc == g_self.is_adhoc);
    CHECK(scry_peer_inspect_path("/nonexistent/scry/binary", &id) < 0);
    CHECK_I64(scry_peer_inspect_path(NULL, &id), -EINVAL);
    CHECK(!scry_peer_verify_app_bundle("/nonexistent/Scry.app", SCRY_DEFAULT_BUNDLE_ID, NULL, &id, reason, sizeof(reason)));
    CHECK_HAS(reason, "not an installed app bundle");
    CHECK(!scry_peer_verify_app_bundle(g_self.path, SCRY_DEFAULT_BUNDLE_ID, NULL, &id, reason, sizeof(reason)));
    CHECK_HAS(reason, "not an installed app bundle");
    char dir[] = "/tmp/scry-auth-XXXXXX";
    CHECK(mkdtemp(dir) != NULL);
    char app[SCRY_MAX_PATH];
    snprintf(app, sizeof(app), "%s/Fake.app", dir);
    CHECK(mkdir(app, 0700) == 0);
    CHECK(!scry_peer_verify_app_bundle(app, SCRY_DEFAULT_BUNDLE_ID, NULL, NULL, reason, sizeof(reason)));
    CHECK(reason[0] != '\0');
    rmdir(app);
    rmdir(dir);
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
    const TestCase cases[] = {
        {"self_identity", test_self_identity},
        {"socketpair_peer", test_socketpair_peer},
        {"child_peer", test_child_peer},
        {"signed_matching", test_signed_matching},
        {"path_and_bundle", test_path_and_bundle},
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
    printf("glass auth: %d tests, %d checks, %d failures\n", tests, g_checks, g_failures);
    return g_failures ? 1 : 0;
}
