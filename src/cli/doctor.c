#define _DARWIN_C_SOURCE

#include "cli.h"

#include <errno.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/utsname.h>
#include <unistd.h>

int scry_cli_resolve_self_path(char *out_path, size_t out_size) {
    if (!out_path || out_size == 0) {
        return -1;
    }
    char raw[PATH_MAX];
    uint32_t sz = (uint32_t)sizeof(raw);
    if (_NSGetExecutablePath(raw, &sz) != 0) {
        return -1;
    }
    char canon[PATH_MAX];
    const char *src = realpath(raw, canon) ? canon : raw;
    int n = snprintf(out_path, out_size, "%s", src);
    return (n < 0 || (size_t)n >= out_size) ? -1 : 0;
}

int scry_cli_resolve_self_dir(char *out_dir, size_t out_size) {
    char self_path[SCRY_MAX_PATH];
    if (scry_cli_resolve_self_path(self_path, sizeof(self_path)) != 0) {
        return -1;
    }
    char *slash = strrchr(self_path, '/');
    if (!slash) {
        return -1;
    }
    if (slash == self_path) {
        slash[1] = '\0';
    } else {
        *slash = '\0';
    }
    int n = snprintf(out_dir, out_size, "%s", self_path);
    return (n < 0 || (size_t)n >= out_size) ? -1 : 0;
}

static bool file_ok(const char *path, bool require_exec) {
    if (!path || path[0] == '\0') {
        return false;
    }
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return false;
    }
    return access(path, require_exec ? X_OK : R_OK) == 0;
}

int scry_cli_find_artifact(
    const char *env_var,
    const char *name,
    bool require_executable,
    bool check_build_dir,
    char *out_path,
    size_t out_size) {
    if (!name || name[0] == '\0' || !out_path || out_size == 0) {
        return -1;
    }
    out_path[0] = '\0';

    if (env_var && env_var[0] != '\0') {
        const char *env_val = getenv(env_var);
        if (env_val && env_val[0] != '\0' && file_ok(env_val, require_executable)) {
            int n = snprintf(out_path, out_size, "%s", env_val);
            return (n < 0 || (size_t)n >= out_size) ? -1 : 0;
        }
    }

    char self_dir[SCRY_MAX_PATH];
    if (scry_cli_resolve_self_dir(self_dir, sizeof(self_dir)) == 0) {
        char cand[SCRY_MAX_PATH];
        int n = snprintf(cand, sizeof(cand), "%s/%s", self_dir, name);
        if (n > 0 && (size_t)n < sizeof(cand) && file_ok(cand, require_executable)) {
            int w = snprintf(out_path, out_size, "%s", cand);
            return (w < 0 || (size_t)w >= out_size) ? -1 : 0;
        }
        if (!require_executable) {
            n = snprintf(cand, sizeof(cand), "%s/../lib/%s", self_dir, name);
            if (n > 0 && (size_t)n < sizeof(cand) && file_ok(cand, false)) {
                int w = snprintf(out_path, out_size, "%s", cand);
                return (w < 0 || (size_t)w >= out_size) ? -1 : 0;
            }
        }
    }

    if (check_build_dir) {
        char cwd[SCRY_MAX_PATH];
        if (getcwd(cwd, sizeof(cwd)) != NULL) {
            char cand[SCRY_MAX_PATH];
            int n = snprintf(cand, sizeof(cand), "%s/build/%s", cwd, name);
            if (n > 0 && (size_t)n < sizeof(cand) && file_ok(cand, require_executable)) {
                int w = snprintf(out_path, out_size, "%s", cand);
                return (w < 0 || (size_t)w >= out_size) ? -1 : 0;
            }
        }
    }

    const char *path_env = getenv("PATH");
    if (path_env && path_env[0] != '\0') {
        const char *p = path_env;
        while (*p != '\0') {
            const char *colon = strchr(p, ':');
            size_t dlen = colon ? (size_t)(colon - p) : strlen(p);
            if (dlen > 0 && dlen < SCRY_MAX_PATH) {
                char dir[SCRY_MAX_PATH];
                memcpy(dir, p, dlen);
                dir[dlen] = '\0';
                char cand[SCRY_MAX_PATH];
                int n = snprintf(cand, sizeof(cand), "%s/%s", dir, name);
                if (n > 0 && (size_t)n < sizeof(cand) && file_ok(cand, require_executable)) {
                    int w = snprintf(out_path, out_size, "%s", cand);
                    return (w < 0 || (size_t)w >= out_size) ? -1 : 0;
                }
            }
            if (!colon) {
                break;
            }
            p = colon + 1;
        }
    }
    return -1;
}

int scry_cli_resolve_daemon(
    const ScryPeerIdentity *self,
    bool check_build_dir,
    char *out_canon,
    size_t out_size) {
    if (!out_canon || out_size == 0) {
        return -1;
    }
    out_canon[0] = '\0';
    char raw[SCRY_MAX_PATH];
    if (self && !self->is_adhoc) {
        char self_dir[SCRY_MAX_PATH];
        if (scry_cli_resolve_self_dir(self_dir, sizeof(self_dir)) != 0) {
            return -1;
        }
        int n = snprintf(raw, sizeof(raw), "%s/scryd", self_dir);
        if (n <= 0 || (size_t)n >= sizeof(raw) || !file_ok(raw, true)) {
            return -1;
        }
    } else if (scry_cli_find_artifact(SCRY_ENV_DAEMON_BIN, "scryd", true, check_build_dir, raw, sizeof(raw)) != 0) {
        return -1;
    }
    char canon[PATH_MAX];
    if (!realpath(raw, canon)) {
        return -1;
    }
    int w = snprintf(out_canon, out_size, "%s", canon);
    return (w < 0 || (size_t)w >= out_size) ? -1 : 0;
}

static int find_repo_artifact(const char *rel_path, bool require_executable, char *out_path, size_t out_size) {
    char dir[SCRY_MAX_PATH];
    if (!rel_path || !*rel_path || scry_cli_resolve_self_dir(dir, sizeof(dir)) != 0) {
        return -1;
    }
    for (int depth = 0; depth < 8; depth++) {
        char cand[SCRY_MAX_PATH];
        int n = snprintf(cand, sizeof(cand), "%s/%s", dir, rel_path);
        if (n > 0 && (size_t)n < sizeof(cand) && file_ok(cand, require_executable)) {
            char canon[PATH_MAX];
            const char *src = realpath(cand, canon) ? canon : cand;
            int w = snprintf(out_path, out_size, "%s", src);
            return (w < 0 || (size_t)w >= out_size) ? -1 : 0;
        }
        char *slash = strrchr(dir, '/');
        if (!slash || slash == dir) {
            break;
        }
        *slash = '\0';
    }
    return -1;
}

static void read_sysctl_str(const char *name, char *buf, size_t size, const char *fallback) {
    size_t len = size;
    if (sysctlbyname(name, buf, &len, NULL, 0) == 0 && len > 0) {
        buf[size - 1] = '\0';
        return;
    }
    snprintf(buf, size, "%s", fallback ? fallback : "unknown");
}

static bool ping_daemon_if_present(const char *sock_path) {
    if (!sock_path || sock_path[0] == '\0') {
        return false;
    }
    struct stat st;
    if (lstat(sock_path, &st) != 0) {
        return false;
    }
    int fd = scry_ipc_connect_unix(sock_path, 250);
    if (fd < 0) {
        return false;
    }
    const char *req = "{\"v\":1,\"id\":1,\"session\":\"default\",\"cmd\":\"ping\",\"args\":{}}";
    bool reachable = false;
    if (scry_ipc_write_line(fd, req, strlen(req)) == 0) {
        char *reply = NULL;
        ssize_t n = scry_ipc_read_line(fd, &reply, SCRY_MAX_LINE_BYTES, 500);
        if (n > 0 && reply) {
            json_t *parsed = json_loads(reply, 0, NULL);
            if (parsed) {
                reachable = json_is_true(json_object_get(parsed, "ok"));
                json_decref(parsed);
            }
            free(reply);
        }
    }
    close(fd);
    return reachable;
}

static json_t *make_binary_entry(bool found, const char *path) {
    json_t *obj = json_object();
    json_object_set_new(obj, "found", json_boolean(found));
    json_object_set_new(obj, "path", json_string(found && path ? path : ""));
    return obj;
}

static void resolve_doctor_socket(const ScryCliCommand *cmd, const char *state_dir, char *out_sock, size_t out_size) {
    out_sock[0] = '\0';
    if (cmd && cmd->socket_path[0] != '\0') {
        snprintf(out_sock, out_size, "%s", cmd->socket_path);
        return;
    }
    const char *env_sock = getenv(SCRY_ENV_SOCKET);
    if (env_sock && env_sock[0] != '\0') {
        snprintf(out_sock, out_size, "%s", env_sock);
        return;
    }
    struct stat st;
    if (state_dir && state_dir[0] != '\0' && stat(state_dir, &st) == 0 && S_ISDIR(st.st_mode)) {
        scry_ipc_resolve_socket_path(state_dir, "scryd.sock", out_sock, out_size, NULL, 0);
        return;
    }
    if (state_dir && state_dir[0] != '\0') {
        snprintf(out_sock, out_size, "%s/scryd.sock", state_dir);
    }
}

int scry_cli_run_doctor(const ScryCliCommand *cmd) {
    uint64_t t0 = scry_monotonic_ns();

    struct utsname uts;
    memset(&uts, 0, sizeof(uts));
    if (uname(&uts) != 0) {
        snprintf(uts.sysname, sizeof(uts.sysname), "Darwin");
        snprintf(uts.machine, sizeof(uts.machine), "unknown");
        snprintf(uts.release, sizeof(uts.release), "unknown");
    }

    char macos_ver[64];
    char os_build[64];
    read_sysctl_str("kern.osproductversion", macos_ver, sizeof(macos_ver), uts.release);
    read_sysctl_str("kern.osversion", os_build, sizeof(os_build), "unknown");

    char path_scry[SCRY_MAX_PATH];
    char path_scryd[SCRY_MAX_PATH];
    char path_probe[SCRY_MAX_PATH];
    char path_glassd[SCRY_MAX_PATH];
    char path_vmd[SCRY_MAX_PATH];

    ScryPeerIdentity self_peer;
    bool have_self_peer = (scry_peer_inspect_self(&self_peer) == 0);
    bool has_scry = (scry_cli_resolve_self_path(path_scry, sizeof(path_scry)) == 0);
    bool has_scryd = (scry_cli_resolve_daemon(have_self_peer ? &self_peer : NULL, true, path_scryd, sizeof(path_scryd)) == 0);
    bool has_probe = (scry_cli_find_artifact(SCRY_ENV_PROBE_DYLIB, "libscry_probe.dylib", false, true, path_probe, sizeof(path_probe)) == 0) ||
                     (find_repo_artifact("src/probe/build/libscry_probe.dylib", false, path_probe, sizeof(path_probe)) == 0);
    bool has_glassd = (scry_cli_find_artifact(SCRY_ENV_GLASS_BIN, "scry-glassd", true, true, path_glassd, sizeof(path_glassd)) == 0) ||
                      (find_repo_artifact("src/glass/build/scry-glassd", true, path_glassd, sizeof(path_glassd)) == 0);
    bool has_vmd = (scry_cli_find_artifact(SCRY_ENV_VM_BIN, "scry-vmd", true, true, path_vmd, sizeof(path_vmd)) == 0) ||
                   (find_repo_artifact("src/vm/build/scry-vmd", true, path_vmd, sizeof(path_vmd)) == 0);

    const char *no_fw = getenv(SCRY_ENV_DOCTOR_NO_FRAMEWORKS);
    bool skip_fw = (no_fw && no_fw[0] != '\0' && strcmp(no_fw, "0") != 0);

    const char *host_sock_env = getenv(SCRY_ENV_GLASS_HOST_SOCKET);
    bool query_host = !skip_fw || (host_sock_env && host_sock_env[0] != '\0');
    ScryHostReport report;
    memset(&report, 0, sizeof(report));
    if (query_host) {
        scry_cli_host_report(&report, NULL);
    }
    bool host_tcc_live = query_host && report.status && report.version_compatible;
    json_t *host_tcc = host_tcc_live ? json_object_get(report.status, "tcc") : NULL;
    const char *tcc_mode = "skipped";
    if (query_host) {
        tcc_mode = host_tcc_live ? "host-service" :
                   !report.reachable ? (report.app.installed ? "host-not-running" : "app-missing") : "host-untrusted";
    }
    const char *unknown = query_host ? "unverified" : "skipped";
    const char *tcc_screen = host_tcc_live ? scry_cli_tcc_value(host_tcc, "screen_recording") : unknown;
    const char *tcc_post = host_tcc_live ? scry_cli_tcc_value(host_tcc, "post_event") : unknown;
    const char *tcc_listen = host_tcc_live ? scry_cli_tcc_value(host_tcc, "listen_event") : unknown;
    const char *tcc_ax = host_tcc_live ? scry_cli_tcc_value(host_tcc, "accessibility") : unknown;

    char state_dir[SCRY_MAX_PATH];
    if (scry_ipc_resolve_state_dir(
            (cmd && cmd->state_dir[0] != '\0') ? cmd->state_dir : NULL,
            state_dir,
            sizeof(state_dir)) != 0) {
        snprintf(state_dir, sizeof(state_dir), ".run/scry");
    }
    char sock_path[SCRY_MAX_PATH];
    resolve_doctor_socket(cmd, state_dir, sock_path, sizeof(sock_path));
    bool daemon_reachable = ping_daemon_if_present(sock_path);

    const char *layout_status = "unavailable";
    const char *layout_reason = "scryd binary not found";
    if (has_scryd && has_probe) {
        layout_status = "ready";
        layout_reason = "scryd and libscry_probe.dylib available (zero TCC required)";
    } else if (has_scryd) {
        layout_status = "degraded";
        layout_reason = "scryd available; libscry_probe.dylib missing (mock/linked probes only)";
    }

    const char *glass_vm_status = "unavailable";
    const char *glass_vm_reason = "missing scry-glassd and/or scry-vmd";
    if (has_scryd && has_glassd && has_vmd) {
        glass_vm_reason = "binaries installed (scry-glassd, scry-vmd), but guest VM launch requires SCRY_VM_SOCKET, a golden macOS VM image, and guest target launcher";
    } else if (!has_scryd) {
        glass_vm_reason = "scryd binary not found";
    }

    const char *glass_host_status = "unavailable";
    const char *glass_host_code = "";
    const char *glass_host_recovery = "";
    char glass_host_reason[SCRY_HOST_MSG_CAP + 96];
    if (!query_host) {
        snprintf(glass_host_reason, sizeof(glass_host_reason),
                 "Scry.app host service not queried (SCRY_DOCTOR_NO_FRAMEWORKS=1 and SCRY_GLASS_HOST_SOCKET unset)");
    } else if (!has_scryd) {
        snprintf(glass_host_reason, sizeof(glass_host_reason), "scryd binary not found");
    } else if (report.ready) {
        glass_host_status = "ready";
        snprintf(glass_host_reason, sizeof(glass_host_reason),
                 "Scry.app host service reachable; installation, version, caller, permissions and availability ready");
    } else {
        glass_host_code = report.code;
        glass_host_recovery = report.recovery;
        snprintf(glass_host_reason, sizeof(glass_host_reason), "[%s] %s", report.code, report.message);
    }

    uint64_t duration_us = (scry_monotonic_ns() - t0) / 1000ULL;

    const uint32_t all_caps =
        SCRY_CAP_GEOMETRY | SCRY_CAP_SEMANTICS | SCRY_CAP_CA_COMMITS |
        SCRY_CAP_SCHEDULE | SCRY_CAP_LAYER_PIXELS | SCRY_CAP_COMPOSITED_GLASS |
        SCRY_CAP_LIVE_BACKDROP | SCRY_CAP_HID_ROUTING | SCRY_CAP_REAL_POPOVER |
        SCRY_CAP_STATUSBAR | SCRY_CAP_MODALS | SCRY_CAP_PROMOTION_120HZ;

    ScryFidelityLedger ledger;
    memset(&ledger, 0, sizeof(ledger));
    ledger.stage = SCRY_STAGE_LAYOUT;
    ledger.input_path = SCRY_INPUT_IN_PROCESS;
    ledger.capture_path = SCRY_CAPTURE_LAYER;
    ledger.time_source = SCRY_TIME_WALL;
    ledger.verified_mask = 0u;
    ledger.unverified_mask = all_caps;
    ledger.backing_scale = 1.0;
    ledger.nominal_hz = 60u;

    char stamp[256];
    scry_format_fidelity_stamp(&ledger, "local", stamp, sizeof(stamp));
    char unver_str[256];
    scry_format_cap_mask(all_caps, unver_str, sizeof(unver_str));

    if (cmd && cmd->json_output) {
        json_t *unver_arr = json_array();
        const char *cap_names[] = {
            "geometry", "semantics", "ca_commits", "schedule",
            "layer_pixels", "composited_glass", "live_backdrop", "hid_routing",
            "real_popover", "statusbar", "modals", "promotion_120hz"
        };
        for (size_t i = 0; i < sizeof(cap_names) / sizeof(cap_names[0]); i++) {
            json_array_append_new(unver_arr, json_string(cap_names[i]));
        }

        json_t *host_obj = json_object();
        json_object_set_new(host_obj, "os", json_string("macOS"));
        json_object_set_new(host_obj, "sysname", json_string(uts.sysname));
        json_object_set_new(host_obj, "macos_version", json_string(macos_ver));
        json_object_set_new(host_obj, "os_build", json_string(os_build));
        json_object_set_new(host_obj, "arch", json_string(uts.machine));
        json_object_set_new(host_obj, "jansson_version", json_string(JANSSON_VERSION));

        json_t *bins_obj = json_object();
        json_object_set_new(bins_obj, "scry", make_binary_entry(has_scry, path_scry));
        json_object_set_new(bins_obj, "scryd", make_binary_entry(has_scryd, path_scryd));
        json_object_set_new(bins_obj, "libscry_probe.dylib", make_binary_entry(has_probe, path_probe));
        json_object_set_new(bins_obj, "scry-glassd", make_binary_entry(has_glassd, path_glassd));
        json_object_set_new(bins_obj, "scry-vmd", make_binary_entry(has_vmd, path_vmd));

        json_t *tcc_obj = json_object();
        json_object_set_new(tcc_obj, "mode", json_string(tcc_mode));
        if (host_tcc_live) {
            json_object_set_new(tcc_obj, "owner", json_string("Scry.app"));
            json_object_set(tcc_obj, "missing", json_object_get(host_tcc, "missing") ? json_object_get(host_tcc, "missing") : json_array());
        }
        json_object_set_new(tcc_obj, "screen_capture", json_string(tcc_screen));
        json_object_set_new(tcc_obj, "post_event", json_string(tcc_post));
        json_object_set_new(tcc_obj, "listen_event", json_string(tcc_listen));
        json_object_set_new(tcc_obj, "accessibility", json_string(tcc_ax));

        json_t *daemon_obj = json_object();
        json_object_set_new(daemon_obj, "state_dir", json_string(state_dir));
        json_object_set_new(daemon_obj, "socket_path", json_string(sock_path));
        json_object_set_new(daemon_obj, "reachable", json_boolean(daemon_reachable));

        json_t *stages_obj = json_object();
        json_t *st_layout = json_object();
        json_object_set_new(st_layout, "status", json_string(layout_status));
        json_object_set_new(st_layout, "reason", json_string(layout_reason));
        json_object_set_new(stages_obj, "layout", st_layout);

        json_t *st_vm = json_object();
        json_object_set_new(st_vm, "status", json_string(glass_vm_status));
        json_object_set_new(st_vm, "reason", json_string(glass_vm_reason));
        json_object_set_new(stages_obj, "glass/vm", st_vm);

        const char *glass_keys[] = {"glass/host", "glass/local"};
        for (size_t gi = 0; gi < 2; gi++) {
            json_t *st_host = json_object();
            json_object_set_new(st_host, "status", json_string(glass_host_status));
            json_object_set_new(st_host, "reason", json_string(glass_host_reason));
            json_object_set_new(st_host, "code", json_string(glass_host_code));
            json_object_set_new(st_host, "recovery", json_string(glass_host_recovery));
            json_object_set_new(stages_obj, glass_keys[gi], st_host);
        }

        json_t *data_obj = json_object();
        json_object_set_new(data_obj, "host", host_obj);
        json_object_set_new(data_obj, "binaries", bins_obj);
        json_object_set_new(data_obj, "tcc", tcc_obj);
        if (report.service) {
            json_object_set(data_obj, "host_service", report.service);
        } else {
            json_object_set_new(data_obj, "host_service", json_pack("{s:b,s:s}", "queried", 0, "reason", glass_host_reason));
        }
        json_object_set_new(data_obj, "daemon", daemon_obj);
        json_object_set_new(data_obj, "stages", stages_obj);

        json_t *fid_obj = json_object();
        json_object_set_new(fid_obj, "stage", json_string("layout"));
        json_object_set_new(fid_obj, "host", json_string("local"));
        json_object_set_new(fid_obj, "input", json_string("in-process"));
        json_object_set_new(fid_obj, "capture", json_string("layer"));
        json_object_set_new(fid_obj, "time", json_string("wall"));
        json_object_set_new(fid_obj, "verified_mask", json_integer(0));
        json_object_set_new(fid_obj, "unverified_mask", json_integer((json_int_t)all_caps));
        json_object_set_new(fid_obj, "verified", json_array());
        json_object_set_new(fid_obj, "unverified", unver_arr);
        json_object_set_new(fid_obj, "stamp", json_string(stamp));

        char sum[128];
        snprintf(sum, sizeof(sum), "doctor macOS %s (%s)", macos_ver, uts.machine);

        json_t *res_obj = json_object();
        json_object_set_new(res_obj, "cmd", json_string("doctor"));
        json_object_set_new(res_obj, "session", json_string(cmd->session[0] ? cmd->session : SCRY_DEFAULT_SESSION_NAME));
        json_object_set_new(res_obj, "action_id", json_integer(0));
        json_object_set_new(res_obj, "generation", json_integer(0));
        json_object_set_new(res_obj, "duration_us", json_integer((json_int_t)duration_us));
        json_object_set_new(res_obj, "summary", json_string(sum));
        json_object_set_new(res_obj, "deltas", json_array());
        json_object_set_new(res_obj, "findings", json_array());
        json_object_set_new(res_obj, "fidelity", fid_obj);
        json_object_set_new(res_obj, "data", data_obj);

        json_t *resp = json_object();
        json_object_set_new(resp, "v", json_integer(SCRY_IPC_VERSION));
        json_object_set_new(resp, "id", json_integer(0));
        json_object_set_new(resp, "ok", json_true());
        json_object_set_new(resp, "error", json_null());
        json_object_set_new(resp, "result", res_obj);

        char *dumped = json_dumps(resp, JSON_INDENT(2));
        if (dumped) {
            fputs(dumped, stdout);
            fputc('\n', stdout);
            free(dumped);
        }
        json_decref(resp);
        scry_cli_host_report_free(&report);
        return 0;
    }

    printf("OK doctor macOS %s (%s) · %lluus · action #0 · gen 0\n", macos_ver, uts.machine, (unsigned long long)duration_us);
    printf("host: macOS %s (build %s) arch=%s jansson=%s\n", macos_ver, os_build, uts.machine, JANSSON_VERSION);
    printf("bin scry:                %s\n", has_scry ? path_scry : "missing");
    printf("bin scryd:               %s\n", has_scryd ? path_scryd : "missing");
    printf("lib libscry_probe.dylib: %s\n", has_probe ? path_probe : "missing");
    printf("bin scry-glassd:         %s\n", has_glassd ? path_glassd : "missing");
    printf("bin scry-vmd:            %s\n", has_vmd ? path_vmd : "missing");
    if (query_host) {
        ScryCliLines lines = {0};
        scry_cli_host_report_lines(&report, &lines);
        for (size_t li = 0; li < lines.count; li++) {
            printf("%s\n", lines.items[li]);
        }
        scry_cli_lines_free(&lines);
    } else {
        printf("host_service: not queried (SCRY_DOCTOR_NO_FRAMEWORKS=1)\n");
        printf("tcc (skipped): screen=%s post=%s listen=%s ax=%s\n", tcc_screen, tcc_post, tcc_listen, tcc_ax);
    }
    printf("daemon: %s (socket=%s)\n", daemon_reachable ? "reachable" : "not running", sock_path);
    printf("stage layout:      %-11s (%s)\n", layout_status, layout_reason);
    printf("stage glass/vm:    %-11s (%s)\n", glass_vm_status, glass_vm_reason);
    printf("stage glass/host:  %-11s (%s)\n", glass_host_status, glass_host_reason);
    printf("stage glass/local: %-11s (%s)\n", glass_host_status, glass_host_reason);
    if (glass_host_recovery[0] != '\0') {
        printf("recovery: %s\n", glass_host_recovery);
    }
    printf("%s\n", stamp);
    printf("verified=[]\n");
    printf("unverified=[%s]\n", unver_str);
    scry_cli_host_report_free(&report);
    return 0;
}
