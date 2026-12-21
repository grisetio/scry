#import <AppKit/AppKit.h>

#include "glass_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/un.h>
#include <sys/vsock.h>
#include <unistd.h>

typedef struct {
    const char *socket_path;
    const char *connect_path;
    uint32_t vsock_port;
    bool has_vsock;
    bool mode_set;
    bool doctor;
    bool json;
    const char *lease_lock;
    ScryGlassMode mode;
    bool opt_in;
    uint64_t ttl_ms;
    pid_t target_pid;
    char owner[SCRY_MAX_ID];
    char bundle_id[SCRY_MAX_ID];
    char probe_socket[SCRY_MAX_PATH];
    char evidence_dir[SCRY_MAX_PATH];
} ScryGlassArgs;

static ScryGlassEngine *g_engine;
static ScryGlassDaemon *g;

static void on_signal(int sig) {
    (void)sig;
    if (g_engine) scry_glass_engine_request_stop(g_engine);
}

static void pump_runloop(void) {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0, true);
}

static bool hv_vmm_present(void) {
    int value = 0;
    size_t len = sizeof(value);
    return sysctlbyname("kern.hv_vmm_present", &value, &len, NULL, 0) == 0 && value != 0;
}

static void print_doctor_text(json_t *doc) {
    json_t *t = json_object_get(doc, "tcc"), *disp = json_object_get(doc, "display");
    printf("scry-glassd doctor: %s (mode=%s)\n", json_is_true(json_object_get(doc, "ok")) ? "READY" : "NOT READY",
           json_string_value(json_object_get(doc, "mode")));
    printf("tcc: accessibility=%s post_event=%s listen_event=%s screen_recording=%s\n",
           json_is_true(json_object_get(t, "accessibility")) ? "granted" : "denied",
           json_is_true(json_object_get(t, "post_event")) ? "granted" : "denied",
           json_is_true(json_object_get(t, "listen_event")) ? "granted" : "denied",
           json_is_true(json_object_get(t, "screen_recording")) ? "granted" : "denied");
    printf("vm: hv_vmm_present=%d\n", json_is_true(json_object_get(doc, "hv_vmm_present")));
    printf("display: id=%lld nominal=%lldHz refresh=%.1fHz scale=%.2f asleep=%d\n", json_integer_value(json_object_get(disp, "display_id")),
           json_integer_value(json_object_get(doc, "nominal_hz")), json_number_value(json_object_get(disp, "refresh_hz")),
           json_number_value(json_object_get(doc, "backing_scale")), json_is_true(json_object_get(disp, "asleep")));
    char *adv = json_dumps(json_object_get(doc, "advertised"), JSON_COMPACT);
    char *ver = json_dumps(json_object_get(json_object_get(doc, "fidelity"), "verified"), JSON_COMPACT);
    printf("advertised: %s\nverified: %s\n", adv ? adv : "[]", ver ? ver : "[]");
    free(adv);
    free(ver);
    size_t i;
    json_t *gap;
    json_array_foreach(json_object_get(doc, "unverified_gaps"), i, gap) printf("gap: %s\n", json_string_value(gap));
}

static int set_client_flags(int fd) {
    int one = 1;
    int fl = fcntl(fd, F_GETFL);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) return -1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    return 0;
}

static int connect_unix(const char *path) {
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    if (strlen(path) >= sizeof(addr.sun_path)) return -ENAMETOOLONG;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -errno;
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, strlen(path) + 1);
    addr.sun_len = (unsigned char)SUN_LEN(&addr);
    if (connect(fd, (struct sockaddr *)&addr, (socklen_t)SUN_LEN(&addr)) != 0) {
        int e = errno;
        close(fd);
        return -e;
    }
    int rc = scry_glass_peer_check(fd, NULL);
    if (rc || set_client_flags(fd)) {
        close(fd);
        return rc ? rc : -EIO;
    }
    return fd;
}

static int listen_vsock(uint32_t port) {
    int fd = socket(AF_VSOCK, SOCK_STREAM, 0);
    if (fd < 0) return -errno;
    struct sockaddr_vm addr;
    memset(&addr, 0, sizeof(addr));
    addr.svm_len = sizeof(addr);
    addr.svm_family = AF_VSOCK;
    addr.svm_port = port;
    addr.svm_cid = VMADDR_CID_ANY;
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 4) != 0) {
        int e = errno;
        close(fd);
        return -e;
    }
    return fd;
}

static int accept_loop(int listener, bool unix_peer) {
    while (!scry_glass_engine_stopping(g_engine)) {
        struct pollfd p = {listener, POLLIN, 0};
        int pr = poll(&p, 1, 100);
        scry_glass_engine_tick(g_engine);
        if (pr <= 0) continue;
        int fd = accept(listener, NULL, NULL);
        if (fd < 0) continue;
        if ((unix_peer && scry_glass_peer_check(fd, NULL) != 0) || set_client_flags(fd) != 0) {
            close(fd);
            continue;
        }
        scry_glass_engine_serve_standalone(g_engine, fd);
        close(fd);
    }
    return 0;
}

static void startup_error(bool json, const char *code, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

static void startup_error(bool json, const char *code, const char *fmt, ...) {
    char msg[SCRY_MAX_TEXT];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (json) {
        json_t *e = json_pack("{s:i,s:s,s:b,s:{s:s,s:s}}", "v", SCRY_IPC_VERSION, "type", "error", "ok", 0, "error", "code", code, "message", msg);
        char *text = e ? json_dumps(e, JSON_COMPACT) : NULL;
        fprintf(stderr, "%s\n", text ? text : msg);
        free(text);
        json_decref(e);
    } else {
        fprintf(stderr, "scry-glassd: %s: %s\n", code, msg);
    }
}

static void usage(FILE *out) {
#ifdef SCRY_GLASS_ALLOW_STANDALONE_HOST_LEASE
    fprintf(out,
            "usage: scry-glassd --mode vm-guest|host-lease (--socket PATH | --connect-socket PATH | --vsock-port PORT)\n"
            "                   [--opt-in-host-lease] [--lease-ttl-ms MS] [--lease-owner ID] [--lease-lock PATH]\n"
            "                   [--target-pid PID | --bundle-id ID] [--probe-socket PATH] [--evidence-dir PATH]\n"
            "       scry-glassd --doctor [--json] [--mode vm-guest|host-lease]\n");
#else
    fprintf(out,
            "usage: scry-glassd --mode vm-guest (--socket PATH | --connect-socket PATH | --vsock-port PORT)\n"
            "                   [--target-pid PID | --bundle-id ID] [--probe-socket PATH] [--evidence-dir PATH]\n"
            "       scry-glassd --doctor [--json] [--mode vm-guest|host-lease]\n");
#endif
}

static bool parse_u64(const char *s, uint64_t max, uint64_t *out) {
    if (!s || !*s || *s == '-') return false;
    char *end = NULL;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno || !end || *end || v > max) return false;
    *out = v;
    return true;
}

static bool copy_arg(char *dst, size_t cap, const char *src) {
    if (!src || !*src || strlen(src) >= cap) return false;
    memcpy(dst, src, strlen(src) + 1);
    return true;
}

static int parse_args(int argc, char **argv, ScryGlassArgs *a) {
    enum { O_SOCKET = 1, O_CONNECT, O_VSOCK, O_MODE, O_OPTIN, O_TTL, O_OWNER, O_PID, O_BUNDLE, O_PROBE, O_EVIDENCE, O_DOCTOR, O_JSON, O_LOCK, O_HELP };
    static struct option opts[] = {
        {"socket", required_argument, NULL, O_SOCKET},     {"connect-socket", required_argument, NULL, O_CONNECT},
        {"vsock-port", required_argument, NULL, O_VSOCK},  {"mode", required_argument, NULL, O_MODE},
        {"opt-in-host-lease", no_argument, NULL, O_OPTIN}, {"lease-ttl-ms", required_argument, NULL, O_TTL},
        {"lease-owner", required_argument, NULL, O_OWNER}, {"target-pid", required_argument, NULL, O_PID},
        {"bundle-id", required_argument, NULL, O_BUNDLE},  {"probe-socket", required_argument, NULL, O_PROBE},
        {"evidence-dir", required_argument, NULL, O_EVIDENCE}, {"doctor", no_argument, NULL, O_DOCTOR},
        {"json", no_argument, NULL, O_JSON},               {"lease-lock", required_argument, NULL, O_LOCK},
        {"help", no_argument, NULL, O_HELP},               {NULL, 0, NULL, 0},
    };
    int c;
    uint64_t v;
    while ((c = getopt_long(argc, argv, "", opts, NULL)) != -1) {
        switch (c) {
        case O_SOCKET: a->socket_path = optarg; break;
        case O_CONNECT: a->connect_path = optarg; break;
        case O_VSOCK:
            if (!parse_u64(optarg, UINT32_MAX - 1, &v) || v == 0) return -1;
            a->vsock_port = (uint32_t)v;
            a->has_vsock = true;
            break;
        case O_MODE:
            if (!strcmp(optarg, "vm-guest")) a->mode = SCRY_GLASS_MODE_VM_GUEST;
            else if (!strcmp(optarg, "host-lease")) a->mode = SCRY_GLASS_MODE_HOST_LEASE;
            else return -1;
            a->mode_set = true;
            break;
        case O_OPTIN: a->opt_in = true; break;
        case O_TTL:
            if (!parse_u64(optarg, UINT64_MAX / 1000000ULL, &v) || v == 0) return -1;
            a->ttl_ms = v;
            break;
        case O_OWNER:
            if (!copy_arg(a->owner, sizeof(a->owner), optarg)) return -1;
            break;
        case O_PID:
            if (!parse_u64(optarg, INT_MAX, &v) || v == 0) return -1;
            a->target_pid = (pid_t)v;
            break;
        case O_BUNDLE:
            if (!copy_arg(a->bundle_id, sizeof(a->bundle_id), optarg)) return -1;
            break;
        case O_PROBE:
            if (!copy_arg(a->probe_socket, sizeof(a->probe_socket), optarg)) return -1;
            break;
        case O_EVIDENCE:
            if (!copy_arg(a->evidence_dir, sizeof(a->evidence_dir), optarg) || optarg[0] != '/') return -1;
            break;
        case O_DOCTOR: a->doctor = true; break;
        case O_JSON: a->json = true; break;
        case O_LOCK: a->lease_lock = optarg; break;
        case O_HELP: return 1;
        default: return -1;
        }
    }
    return optind == argc ? 0 : -1;
}

static void default_evidence_dir(void) {
    if (g->evidence_dir[0]) return;
    const char *env = getenv(SCRY_ENV_GLASS_EVIDENCE_DIR);
    const char *state = getenv(SCRY_ENV_GLASS_STATE_DIR);
    const char *tmp = getenv("TMPDIR");
    if (env && env[0] == '/') snprintf(g->evidence_dir, sizeof(g->evidence_dir), "%s", env);
    else if (state && state[0] == '/') snprintf(g->evidence_dir, sizeof(g->evidence_dir), "%s/evidence", state);
    else snprintf(g->evidence_dir, sizeof(g->evidence_dir), "%s/scry-glass-%u/evidence", tmp && tmp[0] == '/' ? tmp : "/tmp", (unsigned)geteuid());
    size_t n = strlen(g->evidence_dir);
    while (n > 1 && g->evidence_dir[n - 1] == '/') g->evidence_dir[--n] = '\0';
}

static void cleanup(void) {
    scry_glass_engine_shutdown_standalone(g_engine);
    scry_glass_engine_destroy(g_engine);
    g_engine = NULL;
    g = NULL;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        ScryGlassArgs args = {0};
        args.mode = SCRY_GLASS_MODE_VM_GUEST;
        int prc = parse_args(argc, argv, &args);
        if (prc) {
            usage(prc > 0 ? stdout : stderr);
            return prc > 0 ? 0 : 2;
        }
        const char *lock = NULL;
        if (args.lease_lock) {
            const char *allow = getenv(SCRY_ENV_GLASS_ALLOW_TEST_LOCK);
            if (!allow || strcmp(allow, "1")) {
                startup_error(args.json, SCRY_GLASS_ERR_INVALID_ARG, "--lease-lock requires %s=1 (test-only)", SCRY_ENV_GLASS_ALLOW_TEST_LOCK);
                return 2;
            }
            lock = args.lease_lock;
        }
        ScryGlassEngineConfig cfg = {
            .embedded_host = false,
            .mode = args.mode,
            .opt_in_host_lease = args.opt_in,
            .default_ttl_ms = args.ttl_ms ? args.ttl_ms : SCRY_GLASS_DEFAULT_LEASE_TTL_MS,
            .lease_lock_path = lock,
        };
        char err[SCRY_MAX_TEXT] = "";
        g_engine = scry_glass_engine_create(&cfg, err, sizeof(err));
        if (!g_engine) {
            startup_error(args.json, SCRY_GLASS_ERR_HID_FAILED, "%s", err);
            return 4;
        }
        g = scry_glass_engine_daemon(g_engine);
        g->tick_hook = pump_runloop;
        g->vsock_transport = args.has_vsock;
        g->target_pid = args.target_pid;
        snprintf(g->bundle_id, sizeof(g->bundle_id), "%s", args.bundle_id);
        snprintf(g->probe_socket, sizeof(g->probe_socket), "%s", args.probe_socket);
        snprintf(g->evidence_dir, sizeof(g->evidence_dir), "%s", args.evidence_dir);
        if (args.owner[0]) snprintf(g->lease_owner, sizeof(g->lease_owner), "%s", args.owner);
        else snprintf(g->lease_owner, sizeof(g->lease_owner), "scry-glassd-%d", (int)getpid());
        g->hv_vmm_present = hv_vmm_present();
        if (args.doctor) {
            json_t *doc = scry_glass_engine_doctor_json(g_engine);
            bool ok = json_is_true(json_object_get(doc, "ok"));
            if (args.json) {
                char *text = json_dumps(doc, JSON_INDENT(2) | JSON_SORT_KEYS);
                printf("%s\n", text ? text : "{}");
                free(text);
            } else {
                print_doctor_text(doc);
            }
            json_decref(doc);
            cleanup();
            return ok ? 0 : 1;
        }
        int transports = (args.socket_path != NULL) + (args.connect_path != NULL) + args.has_vsock;
        if (transports != 1) {
            usage(stderr);
            cleanup();
            return 2;
        }
        if (g->mode == SCRY_GLASS_MODE_VM_GUEST) {
            if (!scry_glass_validate_guest_context(g->hv_vmm_present, g->vsock_transport)) {
                startup_error(args.json, SCRY_GLASS_ERR_HOST_LEASE_REQUIRED,
                              "vm-guest mode requires kern.hv_vmm_present=1; on a bare-metal host local Glass is owned by Scry.app");
                cleanup();
                return 3;
            }
            g->include_base64 = true;
        } else {
#ifndef SCRY_GLASS_ALLOW_STANDALONE_HOST_LEASE
            startup_error(args.json, SCRY_GLASS_ERR_HOST_LEASE_REQUIRED,
                          "standalone scry-glassd does not serve local host leases; launch Scry.app to own local Glass");
            cleanup();
            return 3;
#else
            if (!g->opt_in_host_lease) {
                startup_error(args.json, SCRY_GLASS_ERR_HOST_LEASE_REQUIRED, "host-lease mode requires --opt-in-host-lease");
                cleanup();
                return 3;
            }
#endif
        }
        default_evidence_dir();
        signal(SIGPIPE, SIG_IGN);
        signal(SIGINT, on_signal);
        signal(SIGTERM, on_signal);
        char code[64] = "", msg[SCRY_MAX_TEXT] = "";
        int src = scry_glass_engine_start_standalone(g_engine, code, sizeof(code), msg, sizeof(msg));
        if (src) {
            startup_error(args.json, code[0] ? code : SCRY_GLASS_ERR_HID_FAILED, "%s", msg);
            cleanup();
            return src;
        }
        uint64_t deadline = scry_glass_now_monotonic_ns() + (uint64_t)SCRY_DEFAULT_HANDSHAKE_TIMEOUT_MS * 1000000ULL;
        while (!scry_glass_engine_stopping(g_engine) && scry_glass_resolve_target(g) <= 0 && g->bundle_id[0] &&
               scry_glass_now_monotonic_ns() < deadline) {
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, true);
        }
        if (g->probe_socket[0]) {
            int wrc = scry_glass_engine_wait_probe(g_engine, SCRY_DEFAULT_HANDSHAKE_TIMEOUT_MS, err, sizeof(err));
            if (wrc < 0) {
                snprintf(g->probe_startup_error, sizeof(g->probe_startup_error), "%s", err[0] ? err : "probe handshake rejected");
                startup_error(args.json, SCRY_GLASS_ERR_PROBE_BRIDGE, "%s", g->probe_startup_error);
                cleanup();
                return 4;
            }
        }
        int rc = 0;
        if (args.connect_path) {
            int fd = connect_unix(args.connect_path);
            if (fd < 0) {
                startup_error(args.json, SCRY_GLASS_ERR_PROBE_BRIDGE, "connect %s: %s", args.connect_path, strerror(-fd));
                rc = 4;
            } else {
                scry_glass_engine_serve_standalone(g_engine, fd);
                close(fd);
            }
        } else {
            int listener = args.socket_path ? scry_glass_listen_unix(args.socket_path, err, sizeof(err)) : listen_vsock(args.vsock_port);
            if (listener < 0) {
                startup_error(args.json, SCRY_GLASS_ERR_PROBE_BRIDGE, "listen failed: %s", err[0] ? err : strerror(-listener));
                rc = 4;
            } else {
                accept_loop(listener, args.socket_path != NULL);
                close(listener);
                if (args.socket_path) unlink(args.socket_path);
            }
        }
        cleanup();
        return rc;
    }
}
