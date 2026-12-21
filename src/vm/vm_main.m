#import "vm_internal.h"

#import <Foundation/Foundation.h>

#import <errno.h>
#import <fcntl.h>
#import <poll.h>
#import <signal.h>
#import <stdio.h>
#import <stdlib.h>
#import <string.h>
#import <sys/socket.h>
#import <sys/stat.h>
#import <sys/ucred.h>
#import <sys/un.h>
#import <unistd.h>

static volatile sig_atomic_t g_stop = 0;

static void handle_stop_signal(int signo) {
    (void)signo;
    g_stop = 1;
}

static void print_usage(FILE *stream) {
    fprintf(
        stream,
        "Usage: scry-vmd [--socket PATH] [--state-dir PATH] [--golden-dir PATH] [--doctor] [--json]\n"
    );
}

static bool verify_client_peercred(int fd) {
    struct xucred cred;
    socklen_t len = sizeof(cred);
    memset(&cred, 0, sizeof(cred));
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERCRED, &cred, &len) != 0) {
        return false;
    }
    return cred.cr_version == XUCRED_VERSION && cred.cr_uid == geteuid();
}

static int bind_control_socket(const char *sock_path) {
    if (!sock_path || sock_path[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    if (strlen(sock_path) >= sizeof(addr.sun_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    char dir[SCRY_MAX_PATH];
    snprintf(dir, sizeof(dir), "%s", sock_path);
    char *slash = strrchr(dir, '/');
    if (slash && slash != dir) {
        *slash = '\0';
        if (scry_vm_mkdir_p(dir, 0700) != 0) {
            return -1;
        }
    }
    struct stat st;
    if (lstat(sock_path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode) || st.st_uid != geteuid()) {
            errno = EEXIST;
            return -1;
        }
        int probe_fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (probe_fd >= 0) {
            addr.sun_family = AF_UNIX;
            snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
            int conn_rc = connect(probe_fd, (struct sockaddr *)&addr, sizeof(addr));
            int conn_err = errno;
            close(probe_fd);
            if (conn_rc == 0) {
                errno = EADDRINUSE;
                return -1;
            }
            if (conn_err != ECONNREFUSED && conn_err != ENOENT) {
                errno = conn_err;
                return -1;
            }
        }
        (void)unlink(sock_path);
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    (void)chmod(sock_path, 0600);
    if (listen(fd, 16) != 0) {
        int saved = errno;
        close(fd);
        (void)unlink(sock_path);
        errno = saved;
        return -1;
    }
    int flags = fcntl(fd, F_GETFL);
    if (flags >= 0) {
        (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
    return fd;
}

static int write_all_line(int fd, const char *line, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = write(fd, line + sent, len - sent);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd p = {.fd = fd, .events = POLLOUT};
                if (poll(&p, 1, 1000) <= 0) {
                    return -1;
                }
                continue;
            }
            return -1;
        }
        sent += (size_t)n;
    }
    return 0;
}

static ssize_t read_ndjson_line(
    int fd,
    char **out_buf,
    size_t max_bytes,
    int timeout_ms,
    ScryVmManager *mgr,
    uint64_t *last_reap_ns
) {
    *out_buf = NULL;
    size_t cap = 4096;
    size_t len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) {
        return -1;
    }
    uint64_t start_ns = scry_vm_monotonic_ns();
    uint64_t timeout_ns = timeout_ms > 0 ? (uint64_t)timeout_ms * 1000000ULL : 0ULL;
    for (;;) {
        if (g_stop) {
            free(buf);
            return 0;
        }
        uint64_t now_ns = scry_vm_monotonic_ns();
        if (mgr && last_reap_ns && now_ns - *last_reap_ns >= 250ULL * 1000000ULL) {
            (void)scry_vm_manager_reap(mgr);
            *last_reap_ns = now_ns;
        }
        int wait_ms = 250;
        if (timeout_ms >= 0) {
            if (now_ns - start_ns >= timeout_ns) {
                free(buf);
                errno = ETIMEDOUT;
                return -1;
            }
            uint64_t rem_ms = (timeout_ns - (now_ns - start_ns) + 999999ULL) / 1000000ULL;
            if (rem_ms < (uint64_t)wait_ms) {
                wait_ms = (int)rem_ms;
            }
        }
        struct pollfd p = {.fd = fd, .events = POLLIN};
        int pr = poll(&p, 1, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            free(buf);
            return -1;
        }
        if (pr == 0) {
            continue;
        }
        char peek[4096];
        ssize_t pn = recv(fd, peek, sizeof(peek), MSG_PEEK);
        if (pn < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            free(buf);
            return -1;
        }
        if (pn == 0) {
            if (len == 0) {
                free(buf);
                return 0;
            }
            buf[len] = '\0';
            *out_buf = buf;
            return (ssize_t)len;
        }
        char *nl = (char *)memchr(peek, '\n', (size_t)pn);
        size_t take = nl ? (size_t)(nl - peek + 1) : (size_t)pn;
        if (len + take > max_bytes + 1u) {
            free(buf);
            errno = EMSGSIZE;
            return -1;
        }
        if (len + take + 1u > cap) {
            while (cap < len + take + 1u) {
                cap *= 2u;
            }
            char *nb = (char *)realloc(buf, cap);
            if (!nb) {
                free(buf);
                return -1;
            }
            buf = nb;
        }
        size_t got = 0;
        while (got < take) {
            ssize_t rn = recv(fd, buf + len + got, take - got, 0);
            if (rn < 0) {
                if (errno == EINTR) {
                    continue;
                }
                free(buf);
                return -1;
            }
            if (rn == 0) {
                break;
            }
            got += (size_t)rn;
        }
        len += got;
        if (nl) {
            while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) {
                len--;
            }
            buf[len] = '\0';
            *out_buf = buf;
            return (ssize_t)len;
        }
    }
}

static json_t *make_ok_reply(int64_t req_id, json_t *data_owned) {
    return json_pack(
        "{s:I, s:s, s:I, s:b, s:o}",
        "v",
        (json_int_t)SCRY_GLASS_ABI_VERSION,
        "protocol",
        SCRY_VM_PROTOCOL_NAME,
        "id",
        (json_int_t)req_id,
        "ok",
        1,
        "data",
        data_owned ? data_owned : json_object()
    );
}

static json_t *make_err_reply(int64_t req_id, const char *code, const char *msg) {
    return json_pack(
        "{s:I, s:s, s:I, s:b, s:{s:s, s:s}}",
        "v",
        (json_int_t)SCRY_GLASS_ABI_VERSION,
        "protocol",
        SCRY_VM_PROTOCOL_NAME,
        "id",
        (json_int_t)req_id,
        "ok",
        0,
        "error",
        "code",
        (code && code[0]) ? code : SCRY_VM_ERR_STATE_ERROR,
        "message",
        (msg && msg[0]) ? msg : "request failed"
    );
}

static json_t *dispatch_vm_request(ScryVmManager *mgr, const char *line, size_t len) {
    json_error_t jerr;
    json_t *req = json_loadb(line, len, JSON_REJECT_DUPLICATES, &jerr);
    if (!req || !json_is_object(req)) {
        if (req) {
            json_decref(req);
        }
        return make_err_reply(0, SCRY_VM_ERR_CONFIG_INVALID, "invalid JSON request");
    }

    int64_t req_id = 0;
    json_t *id_val = json_object_get(req, "id");
    if (json_is_integer(id_val)) {
        req_id = (int64_t)json_integer_value(id_val);
    }

    json_t *v_val = json_object_get(req, "v");
    if (!json_is_integer(v_val) || json_integer_value(v_val) != (json_int_t)SCRY_GLASS_ABI_VERSION) {
        json_decref(req);
        return make_err_reply(req_id, SCRY_VM_ERR_CONFIG_INVALID, "unsupported protocol version; expected v=1");
    }

    json_t *op_val = json_object_get(req, "op");
    if (!json_is_string(op_val)) {
        json_decref(req);
        return make_err_reply(req_id, SCRY_VM_ERR_CONFIG_INVALID, "missing string 'op'");
    }
    const char *op = json_string_value(op_val);
    json_t *params = json_object_get(req, "params");

    json_t *reply = NULL;
    char err_code[64] = {0};
    char err_msg[256] = {0};

    if (strcmp(op, "ping") == 0) {
        uint32_t occupied = scry_vm_slots_probe_occupied_count(scry_vm_manager_state_dir(mgr));
        reply = make_ok_reply(
            req_id,
            json_pack(
                "{s:s, s:I, s:I, s:I, s:I, s:I}",
                "protocol",
                SCRY_VM_PROTOCOL_NAME,
                "version",
                (json_int_t)SCRY_GLASS_ABI_VERSION,
                "pid",
                (json_int_t)getpid(),
                "active_vms",
                (json_int_t)scry_vm_manager_active_count(mgr),
                "occupied_slots",
                (json_int_t)occupied,
                "max_concurrent_macos",
                (json_int_t)SCRY_VM_MAX_CONCURRENT_MACOS
            )
        );
    } else if (strcmp(op, "doctor") == 0) {
        const char *gdir = NULL;
        if (json_is_object(params)) {
            json_t *gv = json_object_get(params, "golden_dir");
            if (json_is_string(gv)) {
                gdir = json_string_value(gv);
            }
        }
        reply = make_ok_reply(req_id, scry_vm_manager_doctor_json(mgr, gdir));
    } else if (strcmp(op, "vm.list") == 0) {
        reply = make_ok_reply(req_id, scry_vm_manager_list_json(mgr));
    } else if (strcmp(op, "vm.start") == 0) {
        json_t *data = scry_vm_manager_start(mgr, params, err_code, sizeof(err_code), err_msg, sizeof(err_msg));
        reply = data ? make_ok_reply(req_id, data) : make_err_reply(req_id, err_code, err_msg);
    } else if (strcmp(op, "vm.save_state") == 0) {
        json_t *data = scry_vm_manager_save_state(mgr, params, err_code, sizeof(err_code), err_msg, sizeof(err_msg));
        reply = data ? make_ok_reply(req_id, data) : make_err_reply(req_id, err_code, err_msg);
    } else if (strcmp(op, "vm.stop") == 0) {
        json_t *data = scry_vm_manager_stop(mgr, params, err_code, sizeof(err_code), err_msg, sizeof(err_msg));
        reply = data ? make_ok_reply(req_id, data) : make_err_reply(req_id, err_code, err_msg);
    } else if (strcmp(op, "vm.status") == 0) {
        json_t *data = scry_vm_manager_status(mgr, params, err_code, sizeof(err_code), err_msg, sizeof(err_msg));
        reply = data ? make_ok_reply(req_id, data) : make_err_reply(req_id, err_code, err_msg);
    } else if (strcmp(op, "quit") == 0) {
        g_stop = 1;
        reply = make_ok_reply(req_id, json_pack("{s:b}", "stopping", 1));
    } else {
        reply = make_err_reply(req_id, SCRY_VM_ERR_UNSUPPORTED, "unknown op");
    }

    json_decref(req);
    return reply;
}

static void print_doctor_human(json_t *doc) {
    json_t *host = json_object_get(doc, "host");
    json_t *slots = json_object_get(doc, "slots");
    json_t *golden = json_object_get(doc, "golden");
    json_t *gaps = json_object_get(doc, "unverified_gaps");

    printf("scry-vmd doctor\n");
    printf(
        "  ready_cold_boot=%s ready_warm_restore=%s\n",
        json_boolean_value(json_object_get(doc, "ready_cold_boot")) ? "true" : "false",
        json_boolean_value(json_object_get(doc, "ready_warm_restore")) ? "true" : "false"
    );
    printf(
        "  vz_supported=%s entitlement_virtualization=%s apfs_clone=%s\n",
        json_boolean_value(json_object_get(host, "vz_supported")) ? "true" : "false",
        json_boolean_value(json_object_get(host, "entitlement_virtualization")) ? "true" : "false",
        json_boolean_value(json_object_get(host, "apfs_clone_supported")) ? "true" : "false"
    );
    printf(
        "  host_cpus=[%lld..%lld] host_mem_bytes=[%lld..%lld] macos_build=%s\n",
        (long long)json_integer_value(json_object_get(host, "min_cpus")),
        (long long)json_integer_value(json_object_get(host, "max_cpus")),
        (long long)json_integer_value(json_object_get(host, "min_memory_bytes")),
        (long long)json_integer_value(json_object_get(host, "max_memory_bytes")),
        json_string_value(json_object_get(host, "macos_build")) ?: "unknown"
    );
    printf(
        "  slots: occupied=%lld / max=%lld\n",
        (long long)json_integer_value(json_object_get(slots, "occupied")),
        (long long)json_integer_value(json_object_get(slots, "max_concurrent_macos"))
    );
    printf(
        "  golden_dir=%s disk=%s aux=%s hw_model=%s warm_compatible=%s\n",
        json_string_value(json_object_get(golden, "dir")) ?: "",
        json_boolean_value(json_object_get(golden, "has_disk")) ? "yes" : "no",
        json_boolean_value(json_object_get(golden, "has_aux")) ? "yes" : "no",
        json_boolean_value(json_object_get(golden, "has_hardware_model")) ? "yes" : "no",
        json_boolean_value(json_object_get(golden, "warm_compatible")) ? "yes" : "no"
    );
    if (json_is_array(gaps) && json_array_size(gaps) > 0) {
        printf("  unverified_gaps:\n");
        size_t n = json_array_size(gaps);
        for (size_t i = 0; i < n; i++) {
            const char *g = json_string_value(json_array_get(gaps, i));
            if (g) {
                printf("    - %s\n", g);
            }
        }
    }
}

int main(int argc, char **argv) {
    @autoreleasepool {
        char state_dir[SCRY_MAX_PATH] = {0};
        char golden_dir[SCRY_MAX_PATH] = {0};
        char socket_path[SCRY_MAX_PATH] = {0};
        bool doctor_mode = false;
        bool json_mode = false;

        const char *env_state = getenv(SCRY_ENV_STATE_DIR);
        if (env_state && env_state[0] != '\0') {
            snprintf(state_dir, sizeof(state_dir), "%s/vm", env_state);
        } else {
            snprintf(state_dir, sizeof(state_dir), "/tmp/scry-vm-%ld", (long)geteuid());
        }

        const char *env_golden = getenv(SCRY_ENV_VM_IMAGE_DIR);
        if (env_golden && env_golden[0] != '\0') {
            snprintf(golden_dir, sizeof(golden_dir), "%s", env_golden);
        }

        const char *env_sock = getenv(SCRY_ENV_VM_SOCKET);
        if (env_sock && env_sock[0] != '\0') {
            snprintf(socket_path, sizeof(socket_path), "%s", env_sock);
        }

        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--doctor") == 0) {
                doctor_mode = true;
            } else if (strcmp(argv[i], "--json") == 0) {
                json_mode = true;
            } else if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
                snprintf(socket_path, sizeof(socket_path), "%s", argv[++i]);
            } else if (strcmp(argv[i], "--state-dir") == 0 && i + 1 < argc) {
                snprintf(state_dir, sizeof(state_dir), "%s", argv[++i]);
            } else if (strcmp(argv[i], "--golden-dir") == 0 && i + 1 < argc) {
                snprintf(golden_dir, sizeof(golden_dir), "%s", argv[++i]);
            } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
                print_usage(stdout);
                return 0;
            } else {
                fprintf(stderr, "unknown or incomplete argument: %s\n", argv[i]);
                print_usage(stderr);
                return 2;
            }
        }

        if (golden_dir[0] == '\0') {
            snprintf(golden_dir, sizeof(golden_dir), "%s/golden", state_dir);
        }
        if (socket_path[0] == '\0') {
            snprintf(socket_path, sizeof(socket_path), "%s/vmd.sock", state_dir);
            if (strlen(socket_path) >= SCRY_SUN_PATH_SAFE_MAX) {
                snprintf(socket_path, sizeof(socket_path), "/tmp/scry-vmd-%ld.sock", (long)geteuid());
            }
        }

        ScryVmManager *mgr = scry_vm_manager_create(state_dir, golden_dir);
        if (!mgr) {
            fprintf(stderr, "scry-vmd: failed to initialize state dir '%s': %s\n", state_dir, strerror(errno));
            return 1;
        }

        if (doctor_mode) {
            json_t *doc = scry_vm_manager_doctor_json(mgr, golden_dir);
            if (json_mode) {
                char *out = json_dumps(doc, JSON_INDENT(2) | JSON_SORT_KEYS);
                if (out) {
                    printf("%s\n", out);
                    free(out);
                }
            } else {
                print_doctor_human(doc);
            }
            json_decref(doc);
            scry_vm_manager_destroy(mgr);
            return 0;
        }

        signal(SIGPIPE, SIG_IGN);
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = handle_stop_signal;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGINT, &sa, NULL);
        sigaction(SIGTERM, &sa, NULL);

        int listen_fd = bind_control_socket(socket_path);
        if (listen_fd < 0) {
            fprintf(stderr, "scry-vmd: failed to bind control socket '%s': %s\n", socket_path, strerror(errno));
            scry_vm_manager_destroy(mgr);
            return 1;
        }

        uint64_t last_reap_ns = scry_vm_monotonic_ns();
        while (!g_stop) {
            uint64_t now_ns = scry_vm_monotonic_ns();
            if (now_ns - last_reap_ns >= 250ULL * 1000000ULL) {
                (void)scry_vm_manager_reap(mgr);
                last_reap_ns = now_ns;
            }
            struct pollfd p = {.fd = listen_fd, .events = POLLIN};
            int pr = poll(&p, 1, 100);
            if (pr < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            if (pr == 0 || !(p.revents & POLLIN)) {
                continue;
            }
            int client_fd = accept(listen_fd, NULL, NULL);
            if (client_fd < 0) {
                continue;
            }
            (void)fcntl(client_fd, F_SETFD, FD_CLOEXEC);
            int one = 1;
            (void)setsockopt(client_fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
            if (!verify_client_peercred(client_fd)) {
                close(client_fd);
                continue;
            }

            while (!g_stop) {
                char *line = NULL;
                ssize_t n = read_ndjson_line(client_fd, &line, SCRY_MAX_LINE_BYTES, 30000, mgr, &last_reap_ns);
                if (n <= 0) {
                    free(line);
                    break;
                }
                json_t *reply = dispatch_vm_request(mgr, line, (size_t)n);
                free(line);
                if (!reply) {
                    break;
                }
                char *encoded = json_dumps(reply, JSON_COMPACT);
                json_decref(reply);
                if (!encoded) {
                    break;
                }
                size_t elen = strlen(encoded);
                char *framed = (char *)malloc(elen + 2u);
                if (!framed) {
                    free(encoded);
                    break;
                }
                memcpy(framed, encoded, elen);
                framed[elen] = '\n';
                framed[elen + 1u] = '\0';
                free(encoded);
                int wrc = write_all_line(client_fd, framed, elen + 1u);
                free(framed);
                if (wrc != 0) {
                    break;
                }
            }
            close(client_fd);
        }

        close(listen_fd);
        (void)unlink(socket_path);
        scry_vm_manager_destroy(mgr);
        return 0;
    }
}
