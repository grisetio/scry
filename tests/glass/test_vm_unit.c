#include "vm_internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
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

#define CHECK(cond) check_impl((cond), #cond, __FILE__, __LINE__)
#define CHECK_U64(a, b) check_u64_impl((uint64_t)(a), (uint64_t)(b), #a, #b, __FILE__, __LINE__)
#define CHECK_I64(a, b) check_i64_impl((int64_t)(a), (int64_t)(b), #a, #b, __FILE__, __LINE__)
#define CHECK_STR(a, b) check_str_impl((a), (b), #a, #b, __FILE__, __LINE__)
#define CHECK_HAS(h, n) check_has_impl((h), (n), #h, __FILE__, __LINE__)

#define GIB (1024ULL * 1024ULL * 1024ULL)
#define MIB (1024ULL * 1024ULL)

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

static bool write_bytes(const char *path, const void *data, size_t len)
{
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    bool ok = write(fd, data, len) == (ssize_t)len;
    close(fd);
    return ok;
}

static uint8_t *read_bytes(const char *path, size_t *len_out)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return NULL;
    }
    uint8_t *buf = malloc((size_t)st.st_size + 1);
    size_t got = 0;
    while (buf && got < (size_t)st.st_size) {
        ssize_t n = read(fd, buf + got, (size_t)st.st_size - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    close(fd);
    if (buf) buf[got] = 0;
    *len_out = got;
    return buf;
}

static bool file_equals(const char *path, const void *data, size_t len)
{
    size_t got = 0;
    uint8_t *buf = read_bytes(path, &got);
    bool ok = buf != NULL && got == len && memcmp(buf, data, len) == 0;
    free(buf);
    return ok;
}

static int count_entries(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d) return -1;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) n++;
    }
    closedir(d);
    return n;
}

static bool exists(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0;
}

static ScryVmConfig base_cfg(void)
{
    ScryVmConfig c;
    memset(&c, 0, sizeof(c));
    snprintf(c.session_id, sizeof(c.session_id), "s1");
    snprintf(c.golden_dir, sizeof(c.golden_dir), "/golden");
    snprintf(c.session_dir, sizeof(c.session_dir), "/sessions");
    c.cpu_count = 4;
    c.memory_bytes = 8 * GIB;
    c.display_width_px = 1440;
    c.display_height_px = 900;
    c.display_ppi = 144;
    c.vsock_port = SCRY_VM_DEFAULT_VSOCK_PORT;
    return c;
}

static int validate(const ScryVmConfig *c, char *err, size_t cap)
{
    return scry_vm_validate_config(c, 1, 8, 0, 32 * GIB, err, cap);
}

static void expect_invalid(ScryVmConfig c, const char *needle)
{
    char err[256] = "";
    CHECK_I64(validate(&c, err, sizeof(err)), -1);
    CHECK_HAS(err, needle);
}

static void test_validate_config(void)
{
    char err[256] = "stale";
    ScryVmConfig c = base_cfg();
    CHECK_I64(validate(&c, err, sizeof(err)), 0);
    CHECK_STR(err, "");
    c.cpu_count = 2;
    c.memory_bytes = 4 * GIB;
    c.display_width_px = 640;
    c.display_height_px = 480;
    c.display_ppi = 72;
    c.vsock_port = 1;
    CHECK_I64(validate(&c, err, sizeof(err)), 0);
    c.cpu_count = 8;
    c.memory_bytes = 32 * GIB;
    c.display_width_px = 7680;
    c.display_height_px = 4320;
    c.display_ppi = 600;
    CHECK_I64(validate(&c, err, sizeof(err)), 0);
    c = base_cfg();
    c.memory_bytes = 4 * GIB + MIB;
    CHECK_I64(validate(&c, err, sizeof(err)), 0);
    c = base_cfg();
    c.cpu_count = 1;
    expect_invalid(c, "cpu_count=1 out of range");
    c.cpu_count = 0;
    expect_invalid(c, "cpu_count");
    c.cpu_count = 9;
    expect_invalid(c, "cpu_count=9 out of range [2, 8]");
    c = base_cfg();
    CHECK_I64(scry_vm_validate_config(&c, 1, 1, 0, 32 * GIB, err, sizeof(err)), -1);
    CHECK_HAS(err, "host CPU bounds invalid");
    CHECK_I64(scry_vm_validate_config(&c, 6, 8, 0, 32 * GIB, err, sizeof(err)), -1);
    CHECK_HAS(err, "cpu_count=4 out of range [6, 8]");
    CHECK_I64(scry_vm_validate_config(&c, 1, 8, 0, 2 * GIB, err, sizeof(err)), -1);
    CHECK_HAS(err, "host memory bounds invalid");
    c.memory_bytes = 2 * GIB;
    expect_invalid(c, "memory_bytes=2147483648 out of range");
    c.memory_bytes = 64 * GIB;
    expect_invalid(c, "out of range");
    c.memory_bytes = 4 * GIB + 1;
    expect_invalid(c, "1 MiB");
    c.memory_bytes = 4 * GIB + 512 * 1024;
    expect_invalid(c, "aligned");
    c = base_cfg();
    c.display_width_px = 639;
    expect_invalid(c, "display_width_px=639");
    c.display_width_px = 7681;
    expect_invalid(c, "display_width_px=7681");
    c = base_cfg();
    c.display_height_px = 479;
    expect_invalid(c, "display_height_px=479");
    c.display_height_px = 4321;
    expect_invalid(c, "display_height_px=4321");
    c = base_cfg();
    c.display_ppi = 71;
    expect_invalid(c, "display_ppi=71");
    c.display_ppi = 601;
    expect_invalid(c, "display_ppi=601");
    c.display_ppi = 0;
    expect_invalid(c, "display_ppi=0");
    c = base_cfg();
    c.vsock_port = 0;
    expect_invalid(c, "vsock_port");
    const char *bad_ids[] = {"../evil", ".hidden", "", "a/b", "a..b", "..", ".", "sp ace", "semi;colon", "nul\x01"};
    for (size_t i = 0; i < sizeof(bad_ids) / sizeof(bad_ids[0]); i++) {
        c = base_cfg();
        snprintf(c.session_id, sizeof(c.session_id), "%s", bad_ids[i]);
        expect_invalid(c, "invalid session_id");
        CHECK(!scry_vm_is_safe_session_id(bad_ids[i]));
    }
    const char *good_ids[] = {"s1", "a.b", "A-Z_09", "x."};
    for (size_t i = 0; i < sizeof(good_ids) / sizeof(good_ids[0]); i++) {
        CHECK(scry_vm_is_safe_session_id(good_ids[i]));
    }
    char longid[SCRY_MAX_ID + 1];
    memset(longid, 'a', SCRY_MAX_ID);
    longid[SCRY_MAX_ID - 1] = '\0';
    CHECK(scry_vm_is_safe_session_id(longid));
    longid[SCRY_MAX_ID - 1] = 'a';
    longid[SCRY_MAX_ID] = '\0';
    CHECK(!scry_vm_is_safe_session_id(longid));
    CHECK(!scry_vm_is_safe_session_id(NULL));
    c = base_cfg();
    c.golden_dir[0] = '\0';
    expect_invalid(c, "golden_dir");
    c = base_cfg();
    c.session_dir[0] = '\0';
    expect_invalid(c, "session_dir");
    CHECK_I64(scry_vm_validate_config(NULL, 1, 8, 0, 32 * GIB, err, sizeof(err)), -1);
    CHECK_HAS(err, "null");
}

static void test_slots(void)
{
    char state[SCRY_MAX_PATH], err[256];
    tmp_path(state, sizeof(state), "slots-state");
    ScryVmSlotTable t;
    CHECK_I64(scry_vm_slots_init(&t, state), 0);
    CHECK_U64(scry_vm_slots_active_count(&t), 0);
    CHECK_U64(scry_vm_slots_probe_occupied_count(state), 0);
    uint32_t idx = 99;
    CHECK_I64(scry_vm_slots_acquire(&t, "s1", &idx, err, sizeof(err)), 0);
    CHECK_U64(idx, 0);
    CHECK_I64(scry_vm_slots_acquire(&t, "s1", &idx, err, sizeof(err)), -1);
    CHECK_HAS(err, "already holds VM slot 0");
    CHECK_I64(scry_vm_slots_acquire(&t, "s2", &idx, err, sizeof(err)), 0);
    CHECK_U64(idx, 1);
    idx = 99;
    CHECK_I64(scry_vm_slots_acquire(&t, "s3", &idx, err, sizeof(err)), -1);
    CHECK_HAS(err, SCRY_VM_ERR_CONCURRENCY_LIMIT);
    CHECK_U64(idx, 99);
    CHECK_U64(scry_vm_slots_active_count(&t), 2);
    CHECK_U64(scry_vm_slots_probe_occupied_count(state), 2);
    char lockpath[SCRY_MAX_PATH];
    snprintf(lockpath, sizeof(lockpath), "%s/slots/slot-0.lock", state);
    size_t len = 0;
    uint8_t *body = read_bytes(lockpath, &len);
    char want[64];
    snprintf(want, sizeof(want), "pid=%ld\nsession_id=s1\n", (long)getpid());
    CHECK_STR((const char *)body, want);
    free(body);
    ScryVmSlotTable other;
    CHECK_I64(scry_vm_slots_init(&other, state), 0);
    CHECK_I64(scry_vm_slots_acquire(&other, "o1", &idx, err, sizeof(err)), -1);
    CHECK_HAS(err, SCRY_VM_ERR_CONCURRENCY_LIMIT);
    CHECK_I64(scry_vm_slots_release(&t, "s1"), 0);
    CHECK_U64(scry_vm_slots_active_count(&t), 1);
    CHECK_U64(scry_vm_slots_probe_occupied_count(state), 1);
    CHECK_I64(scry_vm_slots_release(&t, "s1"), -1);
    CHECK_I64(errno, ENOENT);
    CHECK_I64(scry_vm_slots_release(&t, "ghost"), -1);
    CHECK_I64(scry_vm_slots_acquire(&t, "s3", &idx, err, sizeof(err)), 0);
    CHECK_U64(idx, 0);
    CHECK_I64(scry_vm_slots_acquire(&t, "../evil", &idx, err, sizeof(err)), -1);
    CHECK_HAS(err, "invalid session_id");
    scry_vm_slots_destroy(&t);
    CHECK_U64(scry_vm_slots_active_count(&t), 0);
    CHECK_U64(scry_vm_slots_probe_occupied_count(state), 0);
    CHECK_I64(scry_vm_slots_acquire(&other, "o1", &idx, err, sizeof(err)), 0);
    CHECK_U64(idx, 0);
    scry_vm_slots_destroy(&other);
    int ready[2], go[2];
    CHECK(pipe(ready) == 0 && pipe(go) == 0);
    fflush(NULL);
    pid_t child = fork();
    if (child == 0) {
        close(ready[0]);
        close(go[1]);
        ScryVmSlotTable ct;
        char cerr[256];
        uint32_t ci = 99;
        char r = (scry_vm_slots_init(&ct, state) == 0 && scry_vm_slots_acquire(&ct, "child", &ci, cerr, sizeof(cerr)) == 0 && ci == 0) ? 'y' : 'n';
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
    CHECK_U64(scry_vm_slots_probe_occupied_count(state), 1);
    ScryVmSlotTable p;
    CHECK_I64(scry_vm_slots_init(&p, state), 0);
    CHECK_I64(scry_vm_slots_acquire(&p, "p1", &idx, err, sizeof(err)), 0);
    CHECK_U64(idx, 1);
    CHECK_I64(scry_vm_slots_acquire(&p, "p2", &idx, err, sizeof(err)), -1);
    CHECK_HAS(err, SCRY_VM_ERR_CONCURRENCY_LIMIT);
    CHECK_U64(scry_vm_slots_probe_occupied_count(state), 2);
    CHECK_U64(scry_vm_slots_active_count(&p), 1);
    CHECK(write(go[1], "g", 1) == 1);
    int status = -1;
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK_U64(scry_vm_slots_probe_occupied_count(state), 1);
    CHECK_I64(scry_vm_slots_acquire(&p, "p2", &idx, err, sizeof(err)), 0);
    CHECK_U64(idx, 0);
    CHECK_U64(scry_vm_slots_probe_occupied_count(state), 2);
    scry_vm_slots_destroy(&p);
    close(ready[0]);
    close(go[1]);
    char real[SCRY_MAX_PATH];
    tmp_path(real, sizeof(real), "slot-target");
    CHECK(write_bytes(real, "x", 1));
    CHECK(unlink(lockpath) == 0);
    CHECK(symlink(real, lockpath) == 0);
    CHECK_I64(scry_vm_slots_init(&p, state), 0);
    CHECK_I64(scry_vm_slots_acquire(&p, "sym", &idx, err, sizeof(err)), -1);
    CHECK_HAS(err, "failed to open slot lock");
    CHECK(file_equals(real, "x", 1));
    CHECK_U64(scry_vm_slots_probe_occupied_count(state), 0);
    scry_vm_slots_destroy(&p);
    CHECK_I64(scry_vm_slots_init(&p, ""), -1);
    CHECK_U64(scry_vm_slots_probe_occupied_count(""), 0);
    CHECK_U64(scry_vm_slots_probe_occupied_count(NULL), 0);
}

static void fill_pattern(uint8_t *buf, size_t len, uint32_t seed)
{
    uint32_t x = seed;
    for (size_t i = 0; i < len; i++) {
        x = x * 1664525u + 1013904223u;
        buf[i] = (uint8_t)(x >> 24);
    }
}

static const char *const COLD[] = {SCRY_VM_FILE_DISK, SCRY_VM_FILE_AUX, SCRY_VM_FILE_HW_MODEL};
static const char *const WARM[] = {SCRY_VM_FILE_MACHINE_ID, SCRY_VM_FILE_WARM_STATE, SCRY_VM_FILE_WARM_META};

static void make_golden(const char *dir, bool warm, uint8_t *bufs[6], size_t sizes[6])
{
    CHECK(scry_vm_mkdir_p(dir, 0700) == 0);
    for (int i = 0; i < (warm ? 6 : 3); i++) {
        char p[SCRY_MAX_PATH];
        snprintf(p, sizeof(p), "%s/%s", dir, i < 3 ? COLD[i] : WARM[i - 3]);
        CHECK(write_bytes(p, bufs[i], sizes[i]));
    }
}

static void test_clone(void)
{
    char golden[SCRY_MAX_PATH], parent[SCRY_MAX_PATH], created[SCRY_MAX_PATH], err[512], p[SCRY_MAX_PATH], q[SCRY_MAX_PATH];
    tmp_path(golden, sizeof(golden), "golden");
    tmp_path(parent, sizeof(parent), "sessions");
    size_t sizes[6] = {1 * MIB + 7, 64 * 1024, 333, 16, 4096, 200};
    uint8_t *bufs[6];
    for (int i = 0; i < 6; i++) {
        bufs[i] = malloc(sizes[i]);
        fill_pattern(bufs[i], sizes[i], (uint32_t)(i + 1) * 7919u);
    }
    make_golden(golden, true, bufs, sizes);
    bool supported = false;
    char detail[256] = "";
    CHECK_I64(scry_vm_probe_apfs_clone(g_tmp, &supported, detail, sizeof(detail)), 0);
    if (!CHECK(supported)) fprintf(stderr, "UNVERIFIED: APFS clonefile unavailable under %s: %s\n", g_tmp, detail);
    CHECK_I64(scry_vm_clone_session_storage(golden, parent, "sess1", false, created, sizeof(created), err, sizeof(err)), 0);
    CHECK_STR(err, "");
    char prefix[SCRY_MAX_PATH];
    snprintf(prefix, sizeof(prefix), "%s/sess1-", parent);
    CHECK(strncmp(created, prefix, strlen(prefix)) == 0);
    struct stat st;
    CHECK(stat(created, &st) == 0 && S_ISDIR(st.st_mode) && (st.st_mode & 0777) == 0700);
    snprintf(p, sizeof(p), "%s/%s", created, SCRY_VM_OWNED_MARKER);
    CHECK(file_equals(p, "sess1\n", 6));
    for (int i = 0; i < 3; i++) {
        snprintf(p, sizeof(p), "%s/%s", created, COLD[i]);
        snprintf(q, sizeof(q), "%s/%s", golden, COLD[i]);
        CHECK(file_equals(p, bufs[i], sizes[i]));
        struct stat a, b;
        CHECK(lstat(p, &a) == 0 && lstat(q, &b) == 0 && S_ISREG(a.st_mode) && a.st_ino != b.st_ino);
    }
    for (int i = 0; i < 3; i++) {
        snprintf(p, sizeof(p), "%s/%s", created, WARM[i]);
        CHECK(!exists(p));
    }
    CHECK_I64(count_entries(created), 4);
    snprintf(p, sizeof(p), "%s/%s", created, SCRY_VM_FILE_DISK);
    int fd = open(p, O_WRONLY);
    CHECK(fd >= 0 && pwrite(fd, "MUTATED!", 8, 0) == 8 && pwrite(fd, "TAIL", 4, (off_t)sizes[0] - 4) == 4);
    if (fd >= 0) close(fd);
    snprintf(q, sizeof(q), "%s/%s", golden, SCRY_VM_FILE_DISK);
    CHECK(file_equals(q, bufs[0], sizes[0]));
    size_t mlen = 0;
    uint8_t *mutated = read_bytes(p, &mlen);
    CHECK(mutated != NULL && mlen == sizes[0] && memcmp(mutated, "MUTATED!", 8) == 0 && memcmp(mutated + 8, bufs[0] + 8, sizes[0] - 12) == 0);
    free(mutated);
    char outside[SCRY_MAX_PATH];
    tmp_path(outside, sizeof(outside), "outside-victim");
    CHECK(write_bytes(outside, "victim", 6));
    snprintf(p, sizeof(p), "%s/escape", created);
    CHECK(symlink(outside, p) == 0);
    CHECK_I64(scry_vm_cleanup_session_storage(created), 0);
    CHECK(!exists(created));
    CHECK(file_equals(outside, "victim", 6));
    CHECK(file_equals(q, bufs[0], sizes[0]));
    char warm_created[SCRY_MAX_PATH];
    CHECK_I64(scry_vm_clone_session_storage(golden, parent, "warm1", true, warm_created, sizeof(warm_created), err, sizeof(err)), 0);
    for (int i = 0; i < 6; i++) {
        snprintf(p, sizeof(p), "%s/%s", warm_created, i < 3 ? COLD[i] : WARM[i - 3]);
        CHECK(file_equals(p, bufs[i], sizes[i]));
    }
    CHECK_I64(count_entries(warm_created), 7);
    CHECK_I64(scry_vm_cleanup_session_storage(warm_created), 0);
    CHECK_I64(count_entries(parent), 0);
    char cold_only[SCRY_MAX_PATH];
    tmp_path(cold_only, sizeof(cold_only), "golden-cold");
    make_golden(cold_only, false, bufs, sizes);
    strcpy(created, "stale");
    CHECK_I64(scry_vm_clone_session_storage(cold_only, parent, "warm2", true, created, sizeof(created), err, sizeof(err)), -1);
    CHECK_HAS(err, SCRY_VM_ERR_CLONE_FAILED);
    CHECK_HAS(err, SCRY_VM_FILE_MACHINE_ID);
    CHECK_STR(created, "");
    CHECK_I64(count_entries(parent), 0);
    char sym_golden[SCRY_MAX_PATH];
    tmp_path(sym_golden, sizeof(sym_golden), "golden-symlink");
    make_golden(sym_golden, false, bufs, sizes);
    snprintf(p, sizeof(p), "%s/%s", sym_golden, SCRY_VM_FILE_AUX);
    CHECK(unlink(p) == 0);
    snprintf(q, sizeof(q), "%s/%s", golden, SCRY_VM_FILE_AUX);
    CHECK(symlink(q, p) == 0);
    CHECK_I64(scry_vm_clone_session_storage(sym_golden, parent, "sym1", false, created, sizeof(created), err, sizeof(err)), -1);
    CHECK_HAS(err, "refusing to clone symlink source");
    CHECK_I64(count_entries(parent), 0);
    char dir_golden[SCRY_MAX_PATH];
    tmp_path(dir_golden, sizeof(dir_golden), "golden-dir");
    make_golden(dir_golden, false, bufs, sizes);
    snprintf(p, sizeof(p), "%s/%s", dir_golden, SCRY_VM_FILE_HW_MODEL);
    CHECK(unlink(p) == 0 && mkdir(p, 0700) == 0);
    CHECK_I64(scry_vm_clone_session_storage(dir_golden, parent, "dir1", false, created, sizeof(created), err, sizeof(err)), -1);
    CHECK_HAS(err, "not a regular file");
    CHECK_I64(count_entries(parent), 0);
    char missing_golden[SCRY_MAX_PATH];
    tmp_path(missing_golden, sizeof(missing_golden), "golden-missing");
    make_golden(missing_golden, false, bufs, sizes);
    snprintf(p, sizeof(p), "%s/%s", missing_golden, SCRY_VM_FILE_AUX);
    CHECK(unlink(p) == 0);
    CHECK_I64(scry_vm_clone_session_storage(missing_golden, parent, "miss1", false, created, sizeof(created), err, sizeof(err)), -1);
    CHECK_HAS(err, "failed to open source");
    CHECK_I64(count_entries(parent), 0);
    CHECK_I64(scry_vm_clone_session_storage(golden, parent, "../evil", false, created, sizeof(created), err, sizeof(err)), -1);
    CHECK_HAS(err, "unsafe session_id");
    CHECK_I64(count_entries(parent), 0);
    char evil[SCRY_MAX_PATH];
    tmp_path(evil, sizeof(evil), "evil");
    CHECK(!exists(evil));
    CHECK_I64(scry_vm_clone_session_storage(golden, parent, ".hidden", false, created, sizeof(created), err, sizeof(err)), -1);
    CHECK_I64(scry_vm_clone_session_storage("", parent, "ok", false, created, sizeof(created), err, sizeof(err)), -1);
    char small[8];
    CHECK_I64(scry_vm_clone_session_storage(golden, parent, "tiny", false, small, sizeof(small), err, sizeof(err)), -1);
    CHECK_HAS(err, "buffer too small");
    CHECK_I64(count_entries(parent), 0);
    char unowned[SCRY_MAX_PATH];
    tmp_path(unowned, sizeof(unowned), "unowned");
    CHECK(mkdir(unowned, 0700) == 0);
    snprintf(p, sizeof(p), "%s/precious", unowned);
    CHECK(write_bytes(p, "keep", 4));
    errno = 0;
    CHECK_I64(scry_vm_cleanup_session_storage(unowned), -1);
    CHECK_I64(errno, EPERM);
    CHECK(file_equals(p, "keep", 4));
    snprintf(q, sizeof(q), "%s/%s", unowned, SCRY_VM_OWNED_MARKER);
    CHECK(symlink(p, q) == 0);
    CHECK_I64(scry_vm_cleanup_session_storage(unowned), -1);
    CHECK(file_equals(p, "keep", 4));
    CHECK(unlink(q) == 0 && mkdir(q, 0700) == 0);
    CHECK_I64(scry_vm_cleanup_session_storage(unowned), -1);
    CHECK(file_equals(p, "keep", 4));
    CHECK(rmdir(q) == 0);
    char owned[SCRY_MAX_PATH], owned_link[SCRY_MAX_PATH];
    CHECK_I64(scry_vm_clone_session_storage(golden, parent, "linked", false, owned, sizeof(owned), err, sizeof(err)), 0);
    tmp_path(owned_link, sizeof(owned_link), "owned-link");
    CHECK(symlink(owned, owned_link) == 0);
    errno = 0;
    CHECK_I64(scry_vm_cleanup_session_storage(owned_link), -1);
    CHECK_I64(errno, ENOTDIR);
    CHECK(exists(owned));
    CHECK_I64(scry_vm_cleanup_session_storage(owned), 0);
    CHECK(!exists(owned));
    CHECK_I64(scry_vm_cleanup_session_storage(owned), -1);
    CHECK_I64(scry_vm_cleanup_session_storage(""), -1);
    for (int i = 0; i < 6; i++) free(bufs[i]);
}

static ScryVmWarmMeta base_meta(void)
{
    ScryVmWarmMeta m;
    memset(&m, 0, sizeof(m));
    snprintf(m.host_uuid, sizeof(m.host_uuid), "BA25FDD8-FC20-3CC5-9606-996FED0E1891");
    snprintf(m.macos_build, sizeof(m.macos_build), "26B131");
    memset(m.hardware_model_sha256, 'a', 64);
    memset(m.machine_id_sha256, 'b', 64);
    m.cpu_count = 4;
    m.memory_bytes = 8 * GIB;
    m.display_width_px = 1440;
    m.display_height_px = 900;
    m.display_ppi = 144;
    m.saved_unix_s = 1798000000ULL;
    return m;
}

static void test_warm_meta(void)
{
    char path[SCRY_MAX_PATH], dir[SCRY_MAX_PATH];
    tmp_path(dir, sizeof(dir), "warm/nested");
    snprintf(path, sizeof(path), "%s/%s", dir, SCRY_VM_FILE_WARM_META);
    ScryVmWarmMeta m = base_meta();
    CHECK_I64(scry_vm_warm_meta_write(&m, path), 0);
    struct stat st;
    CHECK(stat(path, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0777) == 0600);
    CHECK_I64(count_entries(dir), 1);
    ScryVmWarmMeta r;
    CHECK_I64(scry_vm_warm_meta_read(path, &r), 0);
    CHECK_STR(r.host_uuid, m.host_uuid);
    CHECK_STR(r.macos_build, m.macos_build);
    CHECK_STR(r.hardware_model_sha256, m.hardware_model_sha256);
    CHECK_STR(r.machine_id_sha256, m.machine_id_sha256);
    CHECK_U64(r.cpu_count, 4);
    CHECK_U64(r.memory_bytes, 8 * GIB);
    CHECK_U64(r.display_width_px, 1440);
    CHECK_U64(r.display_height_px, 900);
    CHECK_U64(r.display_ppi, 144);
    CHECK_U64(r.saved_unix_s, 1798000000ULL);
    char reason[256] = "stale";
    CHECK(scry_vm_warm_meta_is_compatible(&r, &m, reason, sizeof(reason)));
    CHECK_STR(reason, "");
    ScryVmWarmMeta cur;
    cur = base_meta();
    snprintf(cur.host_uuid, sizeof(cur.host_uuid), "OTHER-HOST");
    CHECK(!scry_vm_warm_meta_is_compatible(&m, &cur, reason, sizeof(reason)));
    CHECK_HAS(reason, "host_uuid mismatch: saved='BA25FDD8-FC20-3CC5-9606-996FED0E1891' current='OTHER-HOST'");
    cur = base_meta();
    snprintf(cur.macos_build, sizeof(cur.macos_build), "26C1");
    CHECK(!scry_vm_warm_meta_is_compatible(&m, &cur, reason, sizeof(reason)));
    CHECK_HAS(reason, "macos_build mismatch");
    cur = base_meta();
    cur.hardware_model_sha256[0] = 'c';
    CHECK(!scry_vm_warm_meta_is_compatible(&m, &cur, reason, sizeof(reason)));
    CHECK_HAS(reason, "hardware_model_sha256 mismatch");
    cur = base_meta();
    cur.machine_id_sha256[63] = 'c';
    CHECK(!scry_vm_warm_meta_is_compatible(&m, &cur, reason, sizeof(reason)));
    CHECK_HAS(reason, "machine_id_sha256 mismatch");
    cur = base_meta();
    cur.cpu_count = 6;
    CHECK(!scry_vm_warm_meta_is_compatible(&m, &cur, reason, sizeof(reason)));
    CHECK_HAS(reason, "cpu_count mismatch: saved=4 current=6");
    cur = base_meta();
    cur.memory_bytes = 16 * GIB;
    CHECK(!scry_vm_warm_meta_is_compatible(&m, &cur, reason, sizeof(reason)));
    CHECK_HAS(reason, "memory_bytes mismatch");
    cur = base_meta();
    cur.display_width_px = 1920;
    CHECK(!scry_vm_warm_meta_is_compatible(&m, &cur, reason, sizeof(reason)));
    CHECK_HAS(reason, "display_width_px mismatch: saved=1440 current=1920");
    cur = base_meta();
    cur.display_height_px = 1080;
    CHECK(!scry_vm_warm_meta_is_compatible(&m, &cur, reason, sizeof(reason)));
    CHECK_HAS(reason, "display_height_px mismatch: saved=900 current=1080");
    cur = base_meta();
    cur.display_ppi = 220;
    CHECK(!scry_vm_warm_meta_is_compatible(&m, &cur, reason, sizeof(reason)));
    CHECK_HAS(reason, "display_ppi mismatch: saved=144 current=220");
    cur = base_meta();
    cur.saved_unix_s = 1;
    CHECK(scry_vm_warm_meta_is_compatible(&m, &cur, reason, sizeof(reason)));
    ScryVmWarmMeta empty = base_meta();
    empty.host_uuid[0] = '\0';
    cur = base_meta();
    cur.host_uuid[0] = '\0';
    CHECK(!scry_vm_warm_meta_is_compatible(&empty, &cur, reason, sizeof(reason)));
    CHECK_HAS(reason, "host_uuid mismatch");
    empty = base_meta();
    empty.machine_id_sha256[0] = '\0';
    cur = base_meta();
    cur.machine_id_sha256[0] = '\0';
    CHECK(!scry_vm_warm_meta_is_compatible(&empty, &cur, reason, sizeof(reason)));
    CHECK(!scry_vm_warm_meta_is_compatible(NULL, &m, reason, sizeof(reason)));
    CHECK_HAS(reason, "missing");
    char bad[SCRY_MAX_PATH];
    tmp_path(bad, sizeof(bad), "bad_meta.json");
    const char *bodies[] = {
        "not json",
        "[1,2]",
        "{\"host_uuid\":\"h\"}",
        "{\"host_uuid\":\"h\",\"macos_build\":\"b\",\"hardware_model_sha256\":\"x\",\"machine_id_sha256\":\"y\",\"cpu_count\":-4,\"memory_bytes\":1,\"display_width_px\":1,\"display_height_px\":1,\"display_ppi\":1,\"saved_unix_s\":1}",
        "{\"host_uuid\":\"h\",\"macos_build\":\"b\",\"hardware_model_sha256\":\"x\",\"machine_id_sha256\":\"y\",\"cpu_count\":4294967296,\"memory_bytes\":1,\"display_width_px\":1,\"display_height_px\":1,\"display_ppi\":1,\"saved_unix_s\":1}",
        "{\"host_uuid\":\"\",\"macos_build\":\"b\",\"hardware_model_sha256\":\"x\",\"machine_id_sha256\":\"y\",\"cpu_count\":4,\"memory_bytes\":1,\"display_width_px\":1,\"display_height_px\":1,\"display_ppi\":1,\"saved_unix_s\":1}",
        "{\"host_uuid\":\"h\",\"host_uuid\":\"h\",\"macos_build\":\"b\",\"hardware_model_sha256\":\"x\",\"machine_id_sha256\":\"y\",\"cpu_count\":4,\"memory_bytes\":1,\"display_width_px\":1,\"display_height_px\":1,\"display_ppi\":1,\"saved_unix_s\":1}",
        "",
    };
    for (size_t i = 0; i < sizeof(bodies) / sizeof(bodies[0]); i++) {
        CHECK(write_bytes(bad, bodies[i], strlen(bodies[i])));
        ScryVmWarmMeta junk = base_meta();
        CHECK_I64(scry_vm_warm_meta_read(bad, &junk), -1);
        CHECK_STR(junk.host_uuid, "");
    }
    char link[SCRY_MAX_PATH];
    tmp_path(link, sizeof(link), "meta-link.json");
    CHECK(symlink(path, link) == 0);
    CHECK_I64(scry_vm_warm_meta_read(link, &r), -1);
    CHECK_I64(scry_vm_warm_meta_read("/nonexistent/scry/warm_meta.json", &r), -1);
    CHECK_I64(scry_vm_warm_meta_write(NULL, path), -1);
    CHECK_I64(scry_vm_warm_meta_read(path, NULL), -1);
}

static const uint8_t PNG_1X1[] = {
    0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x01,
    0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00, 0x00, 0x1f, 0x15, 0xc4, 0x89, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x44, 0x41,
    0x54, 0x78, 0x9c, 0x63, 0xf8, 0xcf, 0xc0, 0xf0, 0x1f, 0x00, 0x05, 0x00, 0x01, 0xff, 0x89, 0x99, 0x3d, 0x1d, 0x00, 0x00,
    0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82,
};

static char *b64(const uint8_t *data, size_t len)
{
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char *out = malloc(((len + 2) / 3) * 4 + 1);
    size_t o = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t)data[i] << 16;
        if (i + 1 < len) v |= (uint32_t)data[i + 1] << 8;
        if (i + 2 < len) v |= data[i + 2];
        out[o++] = tbl[(v >> 18) & 63];
        out[o++] = tbl[(v >> 12) & 63];
        out[o++] = i + 1 < len ? tbl[(v >> 6) & 63] : '=';
        out[o++] = i + 2 < len ? tbl[v & 63] : '=';
    }
    out[o] = '\0';
    return out;
}

typedef struct {
    int host_fd;
    int guest_fd;
    const char *evidence;
    pid_t remap_pid;
    volatile int stop;
    ScryVsockBridgeStats stats;
    int rc;
    int err;
    volatile int done;
} BridgeRun;

static void *bridge_thread(void *arg)
{
    BridgeRun *r = arg;
    r->rc = r->remap_pid > 0
        ? scry_vsock_bridge_run_ex(r->host_fd, r->guest_fd, r->evidence, r->remap_pid, &r->stop, &r->stats)
        : scry_vsock_bridge_run(r->host_fd, r->guest_fd, r->evidence, &r->stop, &r->stats);
    r->err = errno;
    r->done = 1;
    return NULL;
}

static bool write_fragmented(int fd, const char *s, size_t chunk)
{
    size_t len = strlen(s);
    for (size_t off = 0; off < len; off += chunk) {
        size_t n = len - off < chunk ? len - off : chunk;
        if (write(fd, s + off, n) != (ssize_t)n) return false;
        if (chunk < 8) usleep(100);
    }
    return true;
}

static char *read_line_fd(int fd, int timeout_ms)
{
    size_t cap = 4096, n = 0;
    char *buf = malloc(cap);
    for (;;) {
        struct pollfd p = {fd, POLLIN, 0};
        if (poll(&p, 1, timeout_ms) <= 0) break;
        char c;
        if (read(fd, &c, 1) != 1) break;
        if (n + 2 >= cap) buf = realloc(buf, cap *= 2);
        buf[n++] = c;
        if (c == '\n') {
            buf[n] = '\0';
            return buf;
        }
    }
    free(buf);
    return NULL;
}

static bool wait_done(BridgeRun *r, int timeout_ms)
{
    for (int i = 0; i < timeout_ms && !r->done; i++) usleep(1000);
    return r->done;
}

static void join_bridge(pthread_t th, BridgeRun *r, int timeout_ms, int host_peer, int guest_peer)
{
    if (!CHECK(wait_done(r, timeout_ms))) {
        shutdown(host_peer, SHUT_RDWR);
        shutdown(guest_peer, SHUT_RDWR);
    }
    pthread_join(th, NULL);
}

static bool eof_within(int fd, int timeout_ms)
{
    struct pollfd p = {fd, POLLIN, 0};
    char c;
    return poll(&p, 1, timeout_ms) > 0 && read(fd, &c, 1) == 0;
}

static void test_vsock_bridge(void)
{
    char evidence[SCRY_MAX_PATH], real_evidence[PATH_MAX];
    tmp_path(evidence, sizeof(evidence), "evidence/deep");
    int h[2], g[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, h) == 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, g) == 0);
    BridgeRun run = {.host_fd = h[1], .guest_fd = g[1], .evidence = evidence, .remap_pid = 4242};
    pthread_t th;
    CHECK(pthread_create(&th, NULL, bridge_thread, &run) == 0);
    uint64_t host_bytes = 0, guest_bytes = 0;
    const char *hello_unresolved = "{\"v\":1,\"type\":\"hello\",\"protocol\":\"scry-probe\",\"pid\":0,\"bundle_id\":\"dev.scry.guest\",\"stage\":\"glass\",\"host\":\"vm\",\"backing_scale\":2.0,\"nominal_hz\":60,\"capabilities\":0}\n";
    CHECK(write_fragmented(g[0], hello_unresolved, 9));
    guest_bytes += strlen(hello_unresolved);
    char *line = read_line_fd(h[0], 3000);
    json_t *hj = line ? json_loads(line, 0, NULL) : NULL;
    CHECK(json_is_object(hj));
    CHECK_I64(json_integer_value(json_object_get(hj, "pid")), 0);
    CHECK_I64(json_integer_value(json_object_get(hj, "guest_pid")), 0);
    CHECK(json_is_true(json_object_get(hj, "guest_target_unresolved")));
    json_decref(hj);
    free(line);
    const char *hello = "{\"v\":1,\"type\":\"hello\",\"protocol\":\"scry-probe\",\"pid\":777,\"bundle_id\":\"dev.scry.guest\",\"stage\":\"glass\",\"host\":\"vm\",\"backing_scale\":2.0,\"nominal_hz\":60,\"capabilities\":0}\n";
    CHECK(write_fragmented(g[0], hello, 9));
    guest_bytes += strlen(hello);
    line = read_line_fd(h[0], 3000);
    hj = line ? json_loads(line, 0, NULL) : NULL;
    CHECK(json_is_object(hj));
    CHECK_I64(json_integer_value(json_object_get(hj, "pid")), 4242);
    CHECK_I64(json_integer_value(json_object_get(hj, "guest_pid")), 777);
    CHECK(json_object_get(hj, "guest_target_unresolved") == NULL);
    CHECK_STR(json_string_value(json_object_get(hj, "stage")), "glass");
    CHECK_STR(json_string_value(json_object_get(hj, "host")), "vm");
    CHECK_STR(json_string_value(json_object_get(hj, "protocol")), "scry-probe");
    json_decref(hj);
    free(line);
    const char *req = "{\"v\":1,\"id\":1,\"op\":\"see\",\"params\":{}}\n";
    CHECK(write_fragmented(h[0], req, 1));
    host_bytes += strlen(req);
    line = read_line_fd(g[0], 3000);
    CHECK_STR(line, req);
    free(line);
    const char *req2 = "{\"v\":1,\"id\":2,\"op\":\"look\"}\r\n{\"v\":1,\"id\":3,\"op\":\"ping\"}\n";
    CHECK(write_fragmented(h[0], req2, 5));
    host_bytes += strlen(req2);
    line = read_line_fd(g[0], 3000);
    CHECK_STR(line, "{\"v\":1,\"id\":2,\"op\":\"look\"}\n");
    free(line);
    line = read_line_fd(g[0], 3000);
    CHECK_STR(line, "{\"v\":1,\"id\":3,\"op\":\"ping\"}\n");
    free(line);
    const char *plain = "{\"v\":1,\"type\":\"reply\",\"id\":1,\"ok\":true,\"data\":{\"elements\":[]}}\n";
    CHECK(write_fragmented(g[0], plain, 3));
    guest_bytes += strlen(plain);
    line = read_line_fd(h[0], 3000);
    CHECK_STR(line, plain);
    free(line);
    char *png = b64(PNG_1X1, sizeof(PNG_1X1));
    uint8_t png2_bytes[sizeof(PNG_1X1) + 16];
    memcpy(png2_bytes, PNG_1X1, sizeof(PNG_1X1));
    fill_pattern(png2_bytes + sizeof(PNG_1X1), 16, 42);
    char *png2 = b64(png2_bytes, sizeof(png2_bytes));
    size_t cap = strlen(png) + strlen(png2) + 2048;
    char *art = malloc(cap);
    snprintf(art, cap,
             "{\"v\":1,\"type\":\"reply\",\"id\":2,\"action_id\":10,\"ok\":true,\"data\":{\"frame\":{\"path\":\"/guest/look.png\",\"png_base64\":\"%s\",\"width\":1}}}\n",
             png);
    CHECK(write_fragmented(g[0], art, 7));
    guest_bytes += strlen(art);
    line = read_line_fd(h[0], 3000);
    CHECK(line != NULL && strstr(line, "\"png_base64\":") == NULL);
    json_t *j = line ? json_loads(line, 0, NULL) : NULL;
    CHECK(json_is_object(j) && json_is_true(json_object_get(j, "ok")));
    CHECK(realpath(evidence, real_evidence) != NULL);
    json_t *data = json_object_get(j, "data");
    json_t *frame = json_object_get(data, "frame");
    char want[SCRY_MAX_PATH];
    snprintf(want, sizeof(want), "%s/frame-1.png", real_evidence);
    CHECK_STR(json_string_value(json_object_get(frame, "path")), want);
    CHECK_I64(json_integer_value(json_object_get(frame, "width")), 1);
    CHECK(file_equals(want, PNG_1X1, sizeof(PNG_1X1)));
    struct stat st;
    CHECK(stat(want, &st) == 0 && (st.st_mode & 0777) == 0600);
    json_decref(j);
    free(line);
    size_t half = sizeof(png2_bytes) / 2;
    char *c0 = b64(png2_bytes, half);
    char *c1 = b64(png2_bytes + half, sizeof(png2_bytes) - half);
    snprintf(art, cap,
             "{\"v\":1,\"type\":\"artifact_chunk\",\"artifact_id\":\"art-1\",\"seq\":0,\"total_chunks\":2,\"total_bytes\":%zu,\"data_base64\":\"%s\"}\n"
             "{\"v\":1,\"type\":\"artifact_chunk\",\"artifact_id\":\"art-1\",\"seq\":1,\"total_chunks\":2,\"total_bytes\":%zu,\"data_base64\":\"%s\"}\n"
             "{\"v\":1,\"type\":\"artifact_chunk\",\"artifact_id\":\"art-2\",\"seq\":0,\"total_chunks\":1,\"total_bytes\":%zu,\"data_base64\":\"%s\"}\n"
             "{\"v\":1,\"type\":\"reply\",\"id\":3,\"action_id\":11,\"ok\":true,\"data\":{\"manifest_path\":\"/guest/m.json\",\"dir\":\"/guest\",\"action_id\":11,\"nominal_hz\":60,\"backing_scale\":2.0,\"frame_count\":2,\"dropped_frames\":0,\"continuous\":true,\"promotion_120hz_measured\":false,\"median_interval_ms\":16.6,\"frames\":[{\"path\":\"/guest/f0.png\",\"artifact_id\":\"art-1\",\"frame_index\":0,\"width\":1,\"height\":1,\"stride_bytes\":4},{\"path\":\"/guest/f1.png\",\"artifact_id\":\"art-2\",\"frame_index\":1,\"width\":1,\"height\":1,\"stride_bytes\":4}]}}\n",
             sizeof(png2_bytes), c0, sizeof(png2_bytes), c1, sizeof(PNG_1X1), png);
    free(c0);
    free(c1);
    CHECK(write_fragmented(g[0], art, 13));
    guest_bytes += strlen(art);
    line = read_line_fd(h[0], 3000);
    CHECK(line != NULL && strstr(line, "artifact_chunk") == NULL && strstr(line, "\"artifact_id\":") == NULL);
    j = line ? json_loads(line, 0, NULL) : NULL;
    CHECK(json_is_object(j) && json_is_true(json_object_get(j, "ok")));
    data = json_object_get(j, "data");
    const char *mpath = json_string_value(json_object_get(data, "manifest_path"));
    const char *fdir = json_string_value(json_object_get(data, "dir"));
    CHECK(mpath != NULL && strncmp(mpath, real_evidence, strlen(real_evidence)) == 0);
    CHECK(fdir != NULL && strncmp(fdir, real_evidence, strlen(real_evidence)) == 0);
    json_t *frames = json_object_get(data, "frames");
    CHECK_U64(json_array_size(frames), 2);
    const char *p0 = json_string_value(json_object_get(json_array_get(frames, 0), "path"));
    const char *p1 = json_string_value(json_object_get(json_array_get(frames, 1), "path"));
    char first_film_dir[SCRY_MAX_PATH], first_p0[SCRY_MAX_PATH];
    snprintf(first_film_dir, sizeof(first_film_dir), "%s", fdir ? fdir : "");
    snprintf(first_p0, sizeof(first_p0), "%s", p0 ? p0 : "");
    CHECK(p0 != NULL && file_equals(p0, png2_bytes, sizeof(png2_bytes)));
    CHECK(p1 != NULL && file_equals(p1, PNG_1X1, sizeof(PNG_1X1)));
    json_t *mj = mpath ? json_load_file(mpath, 0, NULL) : NULL;
    CHECK(json_is_object(mj));
    CHECK_I64(json_integer_value(json_object_get(mj, "frame_count")), 2);
    CHECK_STR(json_string_value(json_object_get(json_array_get(json_object_get(mj, "frames"), 0), "path")), p0);
    json_decref(mj);
    json_decref(j);
    free(line);
    const char *bad_replies[] = {
        "{\"v\":1,\"type\":\"reply\",\"id\":4,\"action_id\":12,\"ok\":true,\"data\":{\"frame\":{\"path\":\"/guest/only.png\"}}}\n",
        "{\"v\":1,\"type\":\"reply\",\"id\":5,\"action_id\":13,\"ok\":true,\"data\":{\"frame\":{\"png_base64\":\"Zm9vYmFy\"}}}\n",
        "{\"v\":1,\"type\":\"reply\",\"id\":6,\"action_id\":14,\"ok\":true,\"data\":{\"frame\":{\"png_base64\":\"!!!!\"}}}\n",
        "{\"v\":1,\"type\":\"reply\",\"id\":7,\"action_id\":15,\"ok\":true,\"data\":{\"frame\":{\"artifact_id\":\"missing-art\"}}}\n",
    };
    for (size_t i = 0; i < sizeof(bad_replies) / sizeof(bad_replies[0]); i++) {
        CHECK(write_fragmented(g[0], bad_replies[i], 11));
        guest_bytes += strlen(bad_replies[i]);
        line = read_line_fd(h[0], 3000);
        j = line ? json_loads(line, 0, NULL) : NULL;
        CHECK(json_is_object(j) && json_is_false(json_object_get(j, "ok")));
        CHECK_STR(json_string_value(json_object_get(json_object_get(j, "error"), "code")), SCRY_VM_ERR_ARTIFACT_INVALID);
        json_decref(j);
        free(line);
    }
    const char *tail = "{\"v\":1,\"id\":9,\"op\":\"quit\"}";
    CHECK(write(h[0], tail, strlen(tail)) == (ssize_t)strlen(tail));
    host_bytes += strlen(tail);
    CHECK(shutdown(h[0], SHUT_WR) == 0);
    line = read_line_fd(g[0], 3000);
    CHECK_STR(line, "{\"v\":1,\"id\":9,\"op\":\"quit\"}\n");
    free(line);
    CHECK(eof_within(g[0], 3000));
    CHECK(!run.done);
    const char *last = "{\"v\":1,\"type\":\"event\",\"event\":{\"kind\":\"bye\"}}\n";
    CHECK(write(g[0], last, strlen(last)) == (ssize_t)strlen(last));
    guest_bytes += strlen(last);
    CHECK(shutdown(g[0], SHUT_WR) == 0);
    line = read_line_fd(h[0], 3000);
    CHECK_STR(line, last);
    free(line);
    join_bridge(th, &run, 3000, h[0], g[0]);
    CHECK_I64(run.rc, 0);
    CHECK_U64(run.stats.artifacts_materialized, 3);
    CHECK_U64(run.stats.artifact_errors, 4);
    CHECK_U64(run.stats.frames_host_to_guest, 4);
    CHECK_U64(run.stats.frames_guest_to_host, 13);
    CHECK_U64(run.stats.bytes_host_to_guest, host_bytes);
    CHECK_U64(run.stats.bytes_guest_to_host, guest_bytes);
    CHECK(eof_within(h[0], 3000));
    close(h[0]);
    close(h[1]);
    close(g[0]);
    close(g[1]);
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, h) == 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, g) == 0);
    BridgeRun reconnect = {.host_fd = h[1], .guest_fd = g[1], .evidence = evidence};
    CHECK(pthread_create(&th, NULL, bridge_thread, &reconnect) == 0);
    size_t big_len = 1024u * 1024u + 64u;
    uint8_t *big_png = malloc(big_len);
    CHECK(big_png != NULL);
    memcpy(big_png, PNG_1X1, sizeof(PNG_1X1));
    memset(big_png + sizeof(PNG_1X1), 0x5a, big_len - sizeof(PNG_1X1));
    size_t chunk_raw = 256u * 1024u;
    size_t total_chunks = (big_len + chunk_raw - 1u) / chunk_raw;
    char *chunk_b64[5];
    for (size_t ci = 0; ci < total_chunks; ci++) {
        size_t off = ci * chunk_raw;
        size_t clen = big_len - off < chunk_raw ? big_len - off : chunk_raw;
        chunk_b64[ci] = b64(big_png + off, clen);
    }
    json_t *big_frames = json_array();
    size_t big_count = 66;
    char *chunk_line = malloc(512u * 1024u);
    CHECK(chunk_line != NULL);
    for (size_t fi = 0; fi < big_count; fi++) {
        char aid[32];
        snprintf(aid, sizeof(aid), "big-%zu", fi);
        for (size_t ci = 0; ci < total_chunks; ci++) {
            int wn = snprintf(
                chunk_line,
                512u * 1024u,
                "{\"v\":1,\"type\":\"artifact_chunk\",\"artifact_id\":\"%s\",\"seq\":%zu,\"total_chunks\":%zu,\"total_bytes\":%zu,\"data_base64\":\"%s\"}\n",
                aid,
                ci,
                total_chunks,
                big_len,
                chunk_b64[ci]
            );
            CHECK(wn > 0 && write_fragmented(g[0], chunk_line, 65536));
        }
        json_array_append_new(
            big_frames,
            json_pack("{s:s,s:s,s:I,s:i,s:i,s:i}", "path", "/guest/big.png", "artifact_id", aid, "frame_index", (json_int_t)fi, "width", 1, "height", 1, "stride_bytes", 4)
        );
    }
    for (size_t ci = 0; ci < total_chunks; ci++) free(chunk_b64[ci]);
    free(chunk_line);
    json_t *big_reply = json_pack("{s:i,s:s,s:i,s:i,s:b,s:{s:s,s:s,s:i,s:i,s:f,s:I,s:i,s:b,s:b,s:f,s:o}}",
        "v", 1, "type", "reply", "id", 20, "action_id", 20, "ok", 1, "data",
        "manifest_path", "/guest/big/manifest.json", "dir", "/guest/big", "action_id", 20,
        "nominal_hz", 60, "backing_scale", 2.0, "frame_count", (json_int_t)big_count,
        "dropped_frames", 0, "continuous", 1, "promotion_120hz_measured", 0, "median_interval_ms", 16.6,
        "frames", big_frames);
    char *big_reply_str = json_dumps(big_reply, JSON_COMPACT);
    json_decref(big_reply);
    CHECK(big_reply_str != NULL);
    CHECK(write_fragmented(g[0], big_reply_str, 4096) && write(g[0], "\n", 1) == 1);
    free(big_reply_str);
    line = read_line_fd(h[0], 10000);
    j = line ? json_loads(line, 0, NULL) : NULL;
    CHECK(json_is_object(j) && json_is_true(json_object_get(j, "ok")));
    const char *second_dir = json_string_value(json_object_get(json_object_get(j, "data"), "dir"));
    CHECK(second_dir != NULL && strcmp(second_dir, first_film_dir) != 0);
    CHECK(file_equals(first_p0, png2_bytes, sizeof(png2_bytes)));
    CHECK(file_equals(want, PNG_1X1, sizeof(PNG_1X1)));
    const char *last_big_path = json_string_value(json_object_get(json_array_get(json_object_get(json_object_get(j, "data"), "frames"), big_count - 1), "path"));
    CHECK(last_big_path != NULL && file_equals(last_big_path, big_png, big_len));
    json_decref(j);
    free(line);
    free(big_png);
    reconnect.stop = 1;
    join_bridge(th, &reconnect, 3000, h[0], g[0]);
    CHECK_I64(reconnect.rc, 0);
    CHECK_U64(reconnect.stats.artifacts_materialized, big_count);
    CHECK_U64(reconnect.stats.artifact_errors, 0);
    close(h[0]);
    close(h[1]);
    close(g[0]);
    close(g[1]);
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, h) == 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, g) == 0);
    BridgeRun passthrough = {.host_fd = h[1], .guest_fd = g[1], .evidence = NULL};
    CHECK(pthread_create(&th, NULL, bridge_thread, &passthrough) == 0);
    snprintf(art, cap, "{\"data\":{\"frame\":{\"png_base64\":\"%s\"}}}\n", png);
    CHECK(write_fragmented(g[0], art, 4096));
    line = read_line_fd(h[0], 3000);
    CHECK_STR(line, art);
    free(line);
    CHECK(!passthrough.done);
    passthrough.stop = 1;
    join_bridge(th, &passthrough, 2000, h[0], g[0]);
    CHECK_I64(passthrough.rc, 0);
    CHECK_U64(passthrough.stats.artifacts_materialized, 0);
    CHECK_U64(passthrough.stats.frames_guest_to_host, 1);
    CHECK(fcntl(h[1], F_GETFL) >= 0 && (fcntl(h[1], F_GETFL) & O_NONBLOCK) == 0);
    close(h[0]);
    close(h[1]);
    close(g[0]);
    close(g[1]);
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, h) == 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, g) == 0);
    BridgeRun guest_first = {.host_fd = h[1], .guest_fd = g[1], .evidence = NULL};
    CHECK(pthread_create(&th, NULL, bridge_thread, &guest_first) == 0);
    close(g[0]);
    CHECK(eof_within(h[0], 3000));
    close(h[0]);
    join_bridge(th, &guest_first, 3000, h[1], g[1]);
    CHECK_I64(guest_first.rc, 0);
    close(h[1]);
    close(g[1]);
    ScryVsockBridgeStats stats;
    errno = 0;
    CHECK_I64(scry_vsock_bridge_run(-1, 3, NULL, NULL, &stats), -1);
    CHECK_I64(errno, EBADF);
    free(art);
    free(png);
    free(png2);
}

typedef struct {
    const char *name;
    void (*fn)(void);
} TestCase;

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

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
    snprintf(g_tmp, sizeof(g_tmp), "/tmp/scry-vm-unit-XXXXXX");
    if (!mkdtemp(g_tmp)) {
        fprintf(stderr, "mkdtemp: %s\n", strerror(errno));
        return 1;
    }
    const TestCase cases[] = {
        {"validate_config", test_validate_config},
        {"slots", test_slots},
        {"clone", test_clone},
        {"warm_meta", test_warm_meta},
        {"vsock_bridge", test_vsock_bridge},
    };
    size_t n = sizeof(cases) / sizeof(cases[0]);
    for (size_t i = 0; i < n; i++) {
        g_test = cases[i].name;
        g_test_failures = 0;
        int checks_before = g_checks;
        uint64_t t0 = now_us();
        cases[i].fn();
        uint64_t us = now_us() - t0;
        g_tests++;
        if (g_verbose || g_test_failures > 0) {
            printf("%s %-22s %5d checks %8" PRIu64 " us\n", g_test_failures == 0 ? "ok  " : "FAIL", cases[i].name, g_checks - checks_before, us);
        }
    }
    rm_tree(g_tmp);
    printf("vm unit: %d tests, %d checks, %d failures\n", g_tests, g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
