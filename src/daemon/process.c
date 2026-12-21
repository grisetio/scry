#include "daemon.h"

#include <crt_externs.h>
#include <libgen.h>
#include <mach-o/dyld.h>
#include <ctype.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>

static bool executable(const char *path, char *out) {
    struct stat st;
    return path && *path && !stat(path, &st) && S_ISREG(st.st_mode) &&
           !access(path, X_OK) && realpath(path, out);
}

static bool find_binary(const char *binary, char *out) {
    if (strchr(binary, '/')) return executable(binary, out);
    const char *path = getenv("PATH");
    char candidate[SCRY_MAX_PATH];
    while (path) {
        size_t len = strcspn(path, ":");
        if (len < sizeof(candidate) &&
            snprintf(candidate, sizeof(candidate), "%.*s/%s", len ? (int)len : 1,
                     len ? path : ".", binary) < (int)sizeof(candidate) && executable(candidate, out))
            return true;
        path = path[len] ? path + len + 1 : NULL;
    }
    return executable(binary, out);
}

static const char *reserved_env[] = {SCRY_ENV_PROBE_SOCKET, SCRY_ENV_PROBE_EVIDENCE_DIR, SCRY_ENV_WORLD_MAP,
                                     SCRY_ENV_SANDBOX_MODE, "DYLD_INSERT_LIBRARIES", "HOME", "CFFIXED_USER_HOME"};

static bool executable_dir(char *out, size_t size) {
    char raw[SCRY_MAX_PATH], real[SCRY_MAX_PATH];
    uint32_t length = sizeof(raw);
    if (_NSGetExecutablePath(raw, &length) || !realpath(raw, real)) return false;
    char *dir = dirname(real);
    return dir && snprintf(out, size, "%s", dir) < (int)size;
}

static bool readable(const char *path, char *out) {
    struct stat st;
    return path && *path && !stat(path, &st) && S_ISREG(st.st_mode) && !access(path, R_OK) && realpath(path, out);
}

static bool default_probe(char *out) {
    char dir[SCRY_MAX_PATH], candidate[SCRY_MAX_PATH];
    if (!executable_dir(dir, sizeof(dir))) return false;
    const char *siblings[] = {"%s/libscry_probe.dylib", "%s/../lib/libscry_probe.dylib"};
    for (size_t i = 0; i < COUNT(siblings); i++) {
        if (snprintf(candidate, sizeof(candidate), siblings[i], dir) < (int)sizeof(candidate) &&
            readable(candidate, out)) return true;
    }
    for (int depth = 0; depth < 8; depth++) {
        if (snprintf(candidate, sizeof(candidate), "%s/src/probe/build/libscry_probe.dylib", dir) <
                (int)sizeof(candidate) && readable(candidate, out)) return true;
        char *slash = strrchr(dir, '/');
        if (!slash || slash == dir) break;
        *slash = 0;
    }
    return false;
}

static bool resolve_tool_binary(const char *env_name, const char *bin_name, const char *repo_rel, char *out) {
    const char *configured = env_name ? getenv(env_name) : NULL;
    if (configured && *configured) return executable(configured, out);
    char dir[SCRY_MAX_PATH], candidate[SCRY_MAX_PATH];
    if (!executable_dir(dir, sizeof(dir))) return false;
    if (snprintf(candidate, sizeof(candidate), "%s/%s", dir, bin_name) < (int)sizeof(candidate) &&
        executable(candidate, out)) return true;
    for (int depth = 0; repo_rel && depth < 8; depth++) {
        if (snprintf(candidate, sizeof(candidate), "%s/%s", dir, repo_rel) < (int)sizeof(candidate) &&
            executable(candidate, out)) return true;
        char *slash = strrchr(dir, '/');
        if (!slash || slash == dir) break;
        *slash = 0;
    }
    return false;
}

bool resolve_glassd(char *out) {
    return resolve_tool_binary(SCRY_ENV_GLASS_BIN, "scry-glassd", "src/glass/build/scry-glassd", out);
}

bool resolve_vmd(char *out) {
    return resolve_tool_binary(SCRY_ENV_VM_BIN, "scry-vmd", "src/vm/build/scry-vmd", out);
}

static bool probe_library(Action *a, json_t *options) {
    json_t *value = GET(options, "probe_dylib");
    if (value && !json_is_null(value) && !json_is_string(value)) {
        reject(a, "INVALID_ARGUMENT", "probe_dylib must be a path or none");
        return false;
    }
    const char *requested = json_string_value(value);
    if (eq(requested, SCRY_PROBE_DYLIB_NONE)) return true;
    const char *source = requested && *requested ? requested : getenv(SCRY_ENV_PROBE_DYLIB);
    char path[SCRY_MAX_PATH];
    if (eq(source, SCRY_PROBE_DYLIB_NONE)) {
        PUT(options, "probe_dylib", json_string(SCRY_PROBE_DYLIB_NONE));
        return true;
    }
    if (source && *source) {
        if (!readable(source, path)) {
            reject(a, "PROBE_DYLIB_MISSING", "Probe library not found: %s", source);
            return false;
        }
    } else if (!default_probe(path)) {
        reject(a, "PROBE_DYLIB_MISSING",
               "No libscry_probe.dylib beside scryd, in ../lib or src/probe/build; pass --probe-dylib PATH or none");
        return false;
    }
    PUT(options, "probe_dylib", json_string(path));
    return true;
}

static bool user_env(Action *a, json_t *options) {
    json_t *env = GET(options, "env");
    if (!env || json_is_null(env)) return true;
    if (!json_is_object(env)) {
        reject(a, "INVALID_ARGUMENT", "env must map names to string values");
        return false;
    }
    const char *key;
    json_t *value;
    json_object_foreach(env, key, value) {
        bool named = *key && !isdigit((unsigned char)*key);
        for (const char *p = key; *p; p++) {
            if (!isalnum((unsigned char)*p) && *p != '_') named = false;
        }
        if (!named || !json_is_string(value)) {
            reject(a, "INVALID_ARGUMENT", "Invalid environment entry %s", key);
            return false;
        }
        for (size_t i = 0; i < COUNT(reserved_env); i++) {
            if (eq(key, reserved_env[i])) {
                reject(a, "RESERVED_ENV", "%s is owned by scryd and cannot be overridden", key);
                return false;
            }
        }
    }
    return true;
}

static bool allow_direct_glass_mock(json_t *options) {
    return eq(getenv(SCRY_ENV_ALLOW_DIRECT_GLASS_MOCK), "1") &&
           eq(str(options, "probe_dylib", ""), SCRY_PROBE_DYLIB_NONE);
}

bool validate_stage_backend(Action *a, json_t *options) {
    const char *stage = str(options, "stage", "layout");
    const char *host = str(options, "host", eq(stage, "layout") ? "local" : "vm");
    if (eq(stage, "layout")) {
        json_object_del(options, "glass_bin");
        if (!eq(host, "local")) {
            reject(a, "STAGE_UNAVAILABLE", "layout/%s is unavailable: layout stage requires host=local", host);
            return false;
        }
        return true;
    }
    if (!eq(stage, "glass")) {
        reject(a, "INVALID_STAGE", "Expected layout or glass");
        return false;
    }
    if (eq(host, "local")) {
        const char *explicit_glass = getenv(SCRY_ENV_GLASS_BIN);
        if (allow_direct_glass_mock(options) && !(explicit_glass && *explicit_glass)) {
            json_object_del(options, "glass_bin");
            return true;
        }
        char glassd[SCRY_MAX_PATH] = "";
        if (!resolve_glassd(glassd)) {
            reject(a, "STAGE_UNAVAILABLE",
                   "glass/local is unavailable: scry-glassd binary not found (set %s or install it beside scryd)",
                   SCRY_ENV_GLASS_BIN);
            return false;
        }
        PUT(options, "glass_bin", json_string(glassd));
        return true;
    }
    if (eq(host, "vm")) {
        json_object_del(options, "glass_bin");
        if (allow_direct_glass_mock(options)) return true;
        char vmd[SCRY_MAX_PATH] = "";
        if (!resolve_vmd(vmd)) {
            reject(a, "STAGE_UNAVAILABLE",
                   "glass/vm is unavailable: scry-vmd binary not found (set %s or install it beside scryd)",
                   SCRY_ENV_VM_BIN);
            return false;
        }
        const char *vm_sock = getenv(SCRY_ENV_VM_SOCKET);
        if (!vm_sock || !*vm_sock) {
            reject(a, "STAGE_UNAVAILABLE",
                   "glass/vm is unavailable: scry-vmd found (%s), but guest VM launch requires %s and a provisioned golden macOS VM image",
                   vmd, SCRY_ENV_VM_SOCKET);
            return false;
        }
        reject(a, "STAGE_UNAVAILABLE",
               "glass/vm is unavailable: scry-vmd found (%s), but guest target launch over %s requires a provisioned guest target launcher",
               vmd, vm_sock);
        return false;
    }
    reject(a, "INVALID_STAGE", "Expected host local or vm");
    return false;
}

bool launch_options(Action *a, json_t *options) {
    char binary[SCRY_MAX_PATH];
    const char *input = str(options, "binary", "");
    if (!find_binary(input, binary)) {
        reject(a, "BINARY_NOT_EXECUTABLE", "Target not found or not executable: %s", input);
        return false;
    }
    PUT(options, "binary", json_string(binary));
    if (!user_env(a, options) || !probe_library(a, options)) return false;
    if (!validate_stage_backend(a, options)) return false;
    if (!GET(options, "argv")) PUT(options, "argv", json_array());
    json_t *args = GET(options, "argv");
    size_t i;
    json_t *item;
    bool valid = json_is_array(args);
    json_array_foreach(args, i, item) {
        if (!json_is_string(item)) valid = false;
    }
    json_int_t ttl = integer(options, "ttl_ms", (json_int_t)ttl_ms);
    json_int_t timeout = integer(options, "handshake_timeout_ms",
        (json_int_t)parse_ms(getenv(SCRY_ENV_HANDSHAKE_TIMEOUT_MS), SCRY_DEFAULT_HANDSHAKE_TIMEOUT_MS));
    const char *sandbox = str(options, "sandbox_mode", "deny-default");
    if (!valid || timeout <= 0 || timeout > INT_MAX || ttl <= 0 || (uint64_t)ttl > UINT64_MAX / NS_PER_MS ||
        (GET(options, "ttl_ms") && !json_is_integer(GET(options, "ttl_ms"))) ||
        (GET(options, "handshake_timeout_ms") && !json_is_integer(GET(options, "handshake_timeout_ms"))) ||
        (GET(options, "world") && !json_is_string(GET(options, "world"))) ||
        (GET(options, "sandbox_mode") && !json_is_string(GET(options, "sandbox_mode"))) ||
        !(eq(sandbox, "deny-default") || eq(sandbox, "observe"))) {
        reject(a, "INVALID_ARGUMENT", "Invalid argv, world, sandbox mode, TTL or handshake timeout");
        return false;
    }
    a->s->timeout_ms = (int)timeout;
    return true;
}

json_t *read_tail(const char *path) {
    char buf[8193];
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return json_string("");
    off_t size = lseek(fd, 0, SEEK_END);
    ssize_t n = pread(fd, buf, sizeof(buf) - 1, size > 8192 ? size - 8192 : 0);
    close(fd);
    if (n <= 0) return json_string("");
    json_t *value = json_stringn(buf, (size_t)n);
    if (!value) {
        for (ssize_t i = 0; i < n; i++) {
            if ((unsigned char)buf[i] >= 128 || !buf[i]) buf[i] = '?';
        }
        value = json_stringn(buf, (size_t)n);
    }
    return value;
}

static pid_t spawn_logged(char *const argv[], char *const env[], const char *path) {
    int log = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (log < 0) return -1;
    int input = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (input < 0) {
        close(log);
        return -1;
    }
    pid_t pid = fork();
    if (pid == 0) {
        signal(SIGPIPE, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        if (dup2(input, STDIN_FILENO) < 0 || dup2(log, STDOUT_FILENO) < 0 ||
            dup2(log, STDERR_FILENO) < 0) _exit(126);
        if (env) execve(argv[0], argv, env);
        else execv(argv[0], argv);
        const char message[] = "scryd: exec failed\n";
        write(STDERR_FILENO, message, sizeof(message) - 1);
        _exit(127);
    }
    close(input);
    close(log);
    return pid;
}

static bool wait_socket_ready(Session *s, const char *path, int timeout_ms) {
    uint64_t deadline = scry_monotonic_ns() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 2000) * NS_PER_MS;
    while (scry_monotonic_ns() < deadline) {
        struct stat st;
        if (!stat(path, &st) && S_ISSOCK(st.st_mode)) return true;
        if (glass_exited(s)) return false;
        poll(NULL, 0, 10);
    }
    return false;
}

static bool spawn_glassd_host(Action *a, const char *glassd, bool with_probe) {
    Session *s = a->s;
    if (snprintf(s->glass_log, sizeof(s->glass_log), "%s/glass.log", s->dir) >= (int)sizeof(s->glass_log)) {
        reject(a, "SPAWN_FAILED", "Glass log path is too long");
        return false;
    }
    if (with_probe) {
        if (scry_ipc_resolve_socket_path(s->dir, "glass-probe.sock", s->glass_socket, sizeof(s->glass_socket),
                                         s->glass_link, sizeof(s->glass_link))) {
            reject(a, "PROBE_SOCKET", "Cannot resolve glass probe socket path");
            return false;
        }
        scry_ipc_cleanup_socket(s->glass_socket, s->glass_link);
    }
    char pid_str[32] = "";
    char *argv[18];
    size_t n = 0;
    argv[n++] = (char *)glassd;
    argv[n++] = "--mode";
    argv[n++] = "host-lease";
    argv[n++] = "--opt-in-host-lease";
    argv[n++] = "--connect-socket";
    argv[n++] = s->socket;
    argv[n++] = "--evidence-dir";
    argv[n++] = s->evidence;
    argv[n++] = "--lease-owner";
    argv[n++] = s->name;
    if (with_probe) {
        argv[n++] = "--probe-socket";
        argv[n++] = s->glass_socket;
    } else if (s->pid > 0) {
        snprintf(pid_str, sizeof(pid_str), "%d", (int)s->pid);
        argv[n++] = "--target-pid";
        argv[n++] = pid_str;
    }
    argv[n] = NULL;
    s->glass_pid = spawn_logged(argv, NULL, s->glass_log);
    if (s->glass_pid <= 0) {
        reject(a, "SPAWN_FAILED", "Cannot start scry-glassd: %s", strerror(errno));
        return false;
    }
    if (with_probe) {
        int wait_ms = s->timeout_ms > 2000 ? 2000 : s->timeout_ms;
        if (!wait_socket_ready(s, s->glass_socket, wait_ms)) {
            json_t *tail = read_tail(s->glass_log);
            const char *msg = json_string_value(tail);
            reject(a, "STAGE_UNAVAILABLE", "scry-glassd failed to bind probe socket: %s",
                   msg && *msg ? msg : "timed out waiting for scry-glassd");
            json_decref(tail);
            terminate_glass(s);
            return false;
        }
    }
    return true;
}

bool spawn_target(Action *a) {
    Session *s = a->s;
    json_t *options = s->options;
    json_t *args = GET(options, "argv"), *user = GET(options, "env");
    json_t *map = scry_world_build_map_json(s->world);
    char *mapping = json_dumps(map, JSON_COMPACT | JSON_SORT_KEYS);
    PUT(a->data, "world_map", map);
    const char *glassd = str(options, "glass_bin", NULL);
    const char *dylib = str(options, "probe_dylib", NULL);
    bool use_dylib = dylib && *dylib && !eq(dylib, SCRY_PROBE_DYLIB_NONE);
    bool use_glass = glassd && *glassd;
    if (use_glass && use_dylib) {
        if (!spawn_glassd_host(a, glassd, true)) {
            free(mapping);
            return false;
        }
    }
    const char *sandbox = eq(str(options, "sandbox_mode", "deny-default"), "observe") ? "record" : "deny";
    const char *probe_sock = !use_glass ? s->socket : use_dylib ? s->glass_socket : NULL;
    const char *keys[] = {SCRY_ENV_PROBE_SOCKET, SCRY_ENV_WORLD_MAP, SCRY_ENV_SANDBOX_MODE,
                          SCRY_ENV_PROBE_EVIDENCE_DIR, "CFFIXED_USER_HOME", "HOME", "DYLD_INSERT_LIBRARIES",
                          "SCRY_STAGE", "SCRY_HOST", "SCRY_PROBE_DISABLE_OFFSCREEN"};
    const char *values[] = {probe_sock, mapping, sandbox, s->evidence, s->home, s->home,
                            use_dylib ? dylib : NULL, str(options, "stage", "layout"),
                            str(options, "host", "local"), use_glass ? "1" : NULL};
    char **parent = *_NSGetEnviron();
    size_t entries = 0, used = 0, extra = json_object_size(user);
    while (parent[entries]) entries++;
    char **env = calloc(entries + COUNT(keys) + extra + 1, sizeof(*env));
    char **argv = calloc(json_array_size(args) + 2, sizeof(*argv));
    bool ok = env && argv && mapping;
    for (size_t i = 0; ok && i < COUNT(keys); i++) {
        if (!values[i] || !*values[i]) continue;
        if (asprintf(&env[used], "%s=%s", keys[i], values[i]) < 0) ok = false;
        else used++;
    }
    const char *name;
    json_t *value;
    json_object_foreach(user, name, value) {
        if (!ok) break;
        if (asprintf(&env[used], "%s=%s", name, json_string_value(value)) < 0) ok = false;
        else used++;
    }
    size_t owned = used;
    for (size_t i = 0; ok && i < entries; i++) {
        bool replace = false;
        for (size_t k = 0; k < COUNT(keys); k++) {
            size_t n = strlen(keys[k]);
            if (!strncmp(parent[i], keys[k], n) && parent[i][n] == '=') replace = true;
        }
        json_object_foreach(user, name, value) {
            size_t n = strlen(name);
            if (!strncmp(parent[i], name, n) && parent[i][n] == '=') replace = true;
        }
        if (!replace) env[used++] = parent[i];
    }
    if (ok) {
        size_t n = 0;
        argv[n++] = (char *)str(options, "binary", "");
        for (size_t i = 0; i < json_array_size(args); i++)
            argv[n++] = (char *)json_string_value(json_array_get(args, i));
        s->pid = spawn_logged(argv, env, s->log);
        ok = s->pid > 0;
    }
    int saved = errno;
    for (size_t i = 0; i < owned; i++) free(env[i]);
    free(mapping);
    free(argv);
    free(env);
    if (!ok) {
        terminate_glass(s);
        reject(a, "SPAWN_FAILED", "Cannot start target: %s", strerror(saved));
        return false;
    }
    if (use_glass && !use_dylib) {
        if (!spawn_glassd_host(a, glassd, false)) {
            terminate_target(s);
            return false;
        }
    }
    return true;
}

static void remember_exit(Session *s, int status) {
    int signo = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
    char name[32] = "";
    if (signo > 0 && signo < NSIG) {
        snprintf(name, sizeof(name), "SIG%s", sys_signame[signo]);
        for (char *p = name; *p; p++) *p = (char)toupper((unsigned char)*p);
    }
    json_decref(s->exit_info);
    s->exit_info = json_pack("{s:i,s:o,s:i,s:s,s:o}", "pid", (int)s->pid, "exit_code",
        WIFEXITED(status) ? json_integer(WEXITSTATUS(status)) : json_null(),
        "signal", signo, "signal_name", name, "stderr_tail", read_tail(s->log));
    s->pid = 0;
}

bool glass_exited(Session *s) {
    if (s->glass_pid <= 0) return false;
    int status;
    pid_t result = waitpid(s->glass_pid, &status, WNOHANG);
    if (result > 0 || (result < 0 && errno == ECHILD)) {
        s->glass_pid = 0;
        return true;
    }
    return false;
}

void terminate_glass(Session *s) {
    if (s->glass_pid <= 0) return;
    if (glass_exited(s)) return;
    kill(s->glass_pid, SIGTERM);
    uint64_t deadline = scry_monotonic_ns() + 200 * NS_PER_MS;
    while (scry_monotonic_ns() < deadline) {
        if (glass_exited(s)) return;
        poll(NULL, 0, 5);
    }
    kill(s->glass_pid, SIGKILL);
    int status;
    pid_t rc;
    do {
        rc = waitpid(s->glass_pid, &status, 0);
    } while (rc < 0 && errno == EINTR);
    s->glass_pid = 0;
}

bool child_exited(Session *s) {
    if (s->pid <= 0) return true;
    int status;
    pid_t result = waitpid(s->pid, &status, WNOHANG);
    if (result > 0) remember_exit(s, status);
    else if (result < 0 && errno == ECHILD) s->pid = 0;
    return s->pid == 0;
}

void terminate_target(Session *s) {
    if (child_exited(s)) return;
    kill(s->pid, SIGTERM);
    uint64_t deadline = scry_monotonic_ns() + 200 * NS_PER_MS;
    while (scry_monotonic_ns() < deadline) {
        if (child_exited(s)) return;
        poll(NULL, 0, 5);
    }
    kill(s->pid, SIGKILL);
    int status;
    pid_t rc;
    do {
        rc = waitpid(s->pid, &status, 0);
    } while (rc < 0 && errno == EINTR);
    if (rc > 0) remember_exit(s, status);
    else s->pid = 0;
}

bool build_target(Action *a, const char *cmd) {
    char path[SCRY_MAX_PATH];
    if (!cmd || !*cmd) return true;
    if (snprintf(path, sizeof(path), "%s/build.log", a->s->dir) >= (int)sizeof(path)) {
        reject(a, "BUILD_FAILED", "Build log path is too long");
        return false;
    }
    char *argv[] = {"/bin/sh", "-c", (char *)cmd, NULL};
    pid_t pid = spawn_logged(argv, NULL, path);
    if (pid < 0) {
        reject(a, "BUILD_FAILED", "Cannot launch build: %s", strerror(errno));
        return false;
    }
    int status = 0;
    for (;;) {
        pid_t rc = waitpid(pid, &status, WNOHANG);
        if (rc == pid) break;
        if (rc < 0 && errno != EINTR) {
            reject(a, "BUILD_FAILED", "Cannot wait for build: %s", strerror(errno));
            return false;
        }
        if (stopping) kill(pid, SIGKILL);
        session_tick(a->s);
        probe_drain(a->s);
        poll(NULL, 0, 20);
    }
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    PUT(a->data, "build", json_pack("{s:i,s:o,s:s}", "exit_code", code, "output", read_tail(path), "log", path));
    if (code) reject(a, "BUILD_FAILED", "Build exited %d: %s", code, str(GET(a->data, "build"), "output", ""));
    return !code;
}
