#define _DARWIN_C_SOURCE

#include "cli.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

static const uint32_t ALL_CAPS =
    SCRY_CAP_GEOMETRY | SCRY_CAP_SEMANTICS | SCRY_CAP_CA_COMMITS | SCRY_CAP_SCHEDULE | SCRY_CAP_LAYER_PIXELS |
    SCRY_CAP_COMPOSITED_GLASS | SCRY_CAP_LIVE_BACKDROP | SCRY_CAP_HID_ROUTING | SCRY_CAP_REAL_POPOVER |
    SCRY_CAP_STATUSBAR | SCRY_CAP_MODALS | SCRY_CAP_PROMOTION_120HZ;

void scry_cli_line(ScryCliLines *lines, const char *fmt, ...) {
    if (!lines || lines->count >= sizeof(lines->items) / sizeof(lines->items[0])) return;
    va_list ap;
    va_start(ap, fmt);
    char *text = NULL;
    if (vasprintf(&text, fmt, ap) >= 0 && text) {
        for (char *p = text; *p; p++) {
            if (*p == '\n' || *p == '\r') *p = ' ';
        }
        lines->items[lines->count++] = text;
    }
    va_end(ap);
}

void scry_cli_lines_free(ScryCliLines *lines) {
    for (size_t i = 0; lines && i < lines->count; i++) free(lines->items[i]);
    if (lines) lines->count = 0;
}

static json_t *local_fidelity(char *stamp, size_t stamp_cap, char *unverified, size_t unverified_cap) {
    ScryFidelityLedger ledger;
    memset(&ledger, 0, sizeof(ledger));
    ledger.stage = SCRY_STAGE_LAYOUT;
    ledger.input_path = SCRY_INPUT_IN_PROCESS;
    ledger.capture_path = SCRY_CAPTURE_LAYER;
    ledger.time_source = SCRY_TIME_WALL;
    ledger.unverified_mask = ALL_CAPS;
    ledger.backing_scale = 1.0;
    ledger.nominal_hz = 60u;
    scry_format_fidelity_stamp(&ledger, "local", stamp, stamp_cap);
    scry_format_cap_mask(ALL_CAPS, unverified, unverified_cap);
    json_t *names = json_array();
    char copy[256];
    snprintf(copy, sizeof(copy), "%s", unverified);
    char *save = NULL;
    for (char *p = strtok_r(copy, ",", &save); p; p = strtok_r(NULL, ",", &save)) json_array_append_new(names, json_string(p));
    json_t *fid = json_object();
    json_object_set_new(fid, "stage", json_string("layout"));
    json_object_set_new(fid, "host", json_string("local"));
    json_object_set_new(fid, "input", json_string("in-process"));
    json_object_set_new(fid, "capture", json_string("layer"));
    json_object_set_new(fid, "time", json_string("wall"));
    json_object_set_new(fid, "verified_mask", json_integer(0));
    json_object_set_new(fid, "unverified_mask", json_integer((json_int_t)ALL_CAPS));
    json_object_set_new(fid, "verified", json_array());
    json_object_set_new(fid, "unverified", names);
    json_object_set_new(fid, "stamp", json_string(stamp));
    return fid;
}

int scry_cli_emit_local(
    const char *cmd,
    const char *session,
    uint64_t start_ns,
    const char *summary,
    const char *code,
    const char *message,
    json_t *data,
    ScryCliLines *lines,
    bool json_output) {
    bool ok = !(code && code[0]);
    char stamp[256], unverified[256];
    json_t *fid = local_fidelity(stamp, sizeof(stamp), unverified, sizeof(unverified));
    uint64_t duration_us = (scry_monotonic_ns() - start_ns) / 1000ULL;
    if (json_output) {
        json_t *res = json_object();
        json_object_set_new(res, "cmd", json_string(cmd));
        json_object_set_new(res, "session", json_string(session && session[0] ? session : SCRY_DEFAULT_SESSION_NAME));
        json_object_set_new(res, "action_id", json_integer(0));
        json_object_set_new(res, "generation", json_integer(0));
        json_object_set_new(res, "duration_us", json_integer((json_int_t)duration_us));
        json_object_set_new(res, "summary", json_string(summary ? summary : cmd));
        json_object_set_new(res, "deltas", json_array());
        json_object_set_new(res, "findings", json_array());
        json_object_set_new(res, "fidelity", fid);
        json_object_set_new(res, "data", data ? json_incref(data) : json_object());
        json_t *resp = json_object();
        json_object_set_new(resp, "v", json_integer(SCRY_IPC_VERSION));
        json_object_set_new(resp, "id", json_integer(0));
        json_object_set_new(resp, "ok", json_boolean(ok));
        json_object_set_new(resp, "error", ok ? json_null() : json_pack("{s:s,s:s}", "code", code, "message",
                                                                        message ? message : code));
        json_object_set_new(resp, "result", res);
        char *dumped = json_dumps(resp, JSON_INDENT(2));
        if (dumped) {
            fputs(dumped, stdout);
            fputc('\n', stdout);
            free(dumped);
        }
        json_decref(resp);
        return ok ? 0 : 1;
    }
    json_decref(fid);
    printf("%s %s · %lluus · action #0 · gen 0\n", ok ? "OK" : "FAIL", summary ? summary : cmd,
           (unsigned long long)duration_us);
    size_t budget = SCRY_MAX_RECEIPT_LINES - 4;
    size_t used = 0;
    if (!ok) {
        printf("error: [%s] %s\n", code, message ? message : code);
        used++;
    }
    for (size_t i = 0; lines && i < lines->count && used < budget; i++, used++) printf("%s\n", lines->items[i]);
    if (used == budget && lines && lines->count + (ok ? 0 : 1) > budget) printf("... (use --json for the full report)\n");
    printf("%s\n", stamp);
    printf("verified=[]\n");
    printf("unverified=[%s]\n", unverified);
    return ok ? 0 : 1;
}

const char *scry_cli_tcc_value(json_t *tcc, const char *key) {
    json_t *value = json_object_get(tcc, key);
    if (!json_is_true(json_object_get(tcc, "probed")) || !json_is_boolean(value)) return "unverified";
    return json_is_true(value) ? "granted" : "denied";
}

static const char *jtext(json_t *obj, const char *key) {
    const char *v = json_string_value(json_object_get(obj, key));
    return v ? v : "";
}

static json_t *peer_json(const ScryPeerIdentity *p) {
    return json_pack("{s:i,s:s,s:s,s:s,s:b,s:b,s:b,s:i,s:i}", "pid", (int)p->pid, "path", p->path, "signing_id",
                     p->signing_id, "team_id", p->team_id, "signature_valid", p->signature_valid, "adhoc", p->is_adhoc,
                     "anchor_apple_generic", p->anchor_apple_generic, "uid", (int)p->euid, "audit_session", (int)p->asid);
}

static void set_block(ScryHostReport *r, const char *code, const char *message, const char *recovery) {
    if (r->code[0]) return;
    snprintf(r->code, sizeof(r->code), "%s", code);
    snprintf(r->message, sizeof(r->message), "%s", message);
    snprintf(r->recovery, sizeof(r->recovery), "%s", recovery);
}

static const char *recovery_for(const char *code) {
    if (!strcmp(code, SCRY_GLASS_ERR_HOST_APP_MISSING))
        return "install Scry.app into /Applications (or set SCRY_APP_BUNDLE), then run `scry host start`";
    if (!strcmp(code, SCRY_GLASS_ERR_HOST_NOT_RUNNING)) return "run `scry host start` (or open Scry.app), then re-run `scry doctor`";
    if (!strcmp(code, SCRY_GLASS_ERR_HOST_INSTALLATION_MISMATCH))
        return "quit the Scry.app copy serving glass-host.sock, then run `scry host start` to launch the selected installation";
    if (!strcmp(code, SCRY_GLASS_ERR_HOST_VERSION_MISMATCH)) return "install matching versions of Scry.app and scry";
    if (!strcmp(code, SCRY_GLASS_ERR_HOST_CALLER_UNTRUSTED))
        return "use the signed scry inside Scry.app (Scry.app/Contents/MacOS/scry) so Scry.app can authenticate the caller";
    if (!strcmp(code, "TCC_PREFLIGHT_DENIED"))
        return "open Scry.app and grant the missing permissions in System Settings > Privacy & Security";
    if (!strcmp(code, SCRY_GLASS_ERR_HOST_DISPLAY_UNAVAILABLE)) return "wake the display, then re-run `scry doctor`";
    if (!strcmp(code, SCRY_GLASS_ERR_HOST_SESSION_LOCKED)) return "unlock the console session, then re-run `scry doctor`";
    if (!strcmp(code, "HOST_LEASE_BUSY")) return "wait for the active Glass session to end or stop it from Scry.app";
    return "see Scry.app for details";
}

static void first_blocker(json_t *status, const char *dimension, char *code, size_t cc, char *msg, size_t mc) {
    json_t *blockers = json_object_get(json_object_get(status, "readiness"), "blockers");
    size_t i;
    json_t *item;
    json_array_foreach(blockers, i, item) {
        const char *dim = json_string_value(json_object_get(item, "dimension"));
        if (dim && strcmp(dim, dimension)) continue;
        const char *c = json_string_value(json_object_get(item, "code"));
        const char *m = json_string_value(json_object_get(item, "message"));
        snprintf(code, cc, "%s", c && c[0] ? c : (strcmp(dimension, "permissions") ? "HOST_UNAVAILABLE" : "TCC_PREFLIGHT_DENIED"));
        snprintf(msg, mc, "%s", m ? m : code);
        return;
    }
    snprintf(code, cc, "%s", strcmp(dimension, "permissions") ? "HOST_UNAVAILABLE" : "TCC_PREFLIGHT_DENIED");
    snprintf(msg, mc, "Scry.app reports %s are not ready", dimension);
}

void scry_cli_host_report(ScryHostReport *r, const char *app_override) {
    memset(r, 0, sizeof(*r));
    r->queried = true;
    scry_app_discover(app_override, &r->app);
    ScryHostConn c;
    scry_host_conn_init(&c);
    scry_host_connect(&c, &r->app, SCRY_HOST_CONNECT_TIMEOUT_MS);
    snprintf(r->socket_path, sizeof(r->socket_path), "%s", c.socket_path);
    r->reachable = c.reachable;
    r->trusted = c.reachable && c.trusted;
    r->installation_match = c.installation_checked && c.installation_match;
    char code[SCRY_HOST_CODE_CAP] = "", msg[SCRY_HOST_MSG_CAP] = "";
    if (!scry_host_require_trusted(&c, &r->app, code, sizeof(code), msg, sizeof(msg))) {
        set_block(r, code, msg, recovery_for(code));
    } else if (!c.installation_checked) {
        set_block(r, SCRY_GLASS_ERR_HOST_APP_MISSING,
                  "glass-host.sock answers, but no Scry.app installation is selected to match it against",
                  recovery_for(SCRY_GLASS_ERR_HOST_APP_MISSING));
    }
    if (r->trusted) {
        char vcode[SCRY_HOST_CODE_CAP] = "", vmsg[SCRY_HOST_MSG_CAP] = "";
        bool ok = scry_host_verify_status(&c, &r->app, "cli", &r->status, vcode, sizeof(vcode), vmsg, sizeof(vmsg));
        r->status_ok = r->status != NULL;
        r->version_compatible = ok;
        if (!ok) set_block(r, vcode, vmsg, recovery_for(vcode));
    }
    scry_host_close(&c);
    json_t *st = r->status;
    json_t *caller = json_object_get(st, "caller");
    json_t *readiness = json_object_get(st, "readiness");
    r->transport_authorized = json_is_true(json_object_get(caller, "transport_authorized"));
    r->permissions_ready = json_is_true(json_object_get(readiness, "permissions_ready"));
    r->availability_ready = json_is_true(json_object_get(readiness, "availability_ready"));
    if (r->version_compatible && !r->transport_authorized) {
        const char *why = json_string_value(json_object_get(caller, "reject_reason"));
        snprintf(msg, sizeof(msg), "Scry.app does not authorize this caller: %s", why && why[0] ? why : "no reason given");
        set_block(r, SCRY_GLASS_ERR_HOST_CALLER_UNTRUSTED, msg, recovery_for(SCRY_GLASS_ERR_HOST_CALLER_UNTRUSTED));
    }
    const char *host_recovery = json_string_value(json_object_get(readiness, "recovery"));
    if (r->version_compatible && !r->permissions_ready) {
        first_blocker(st, "permissions", code, sizeof(code), msg, sizeof(msg));
        set_block(r, code, msg, host_recovery && host_recovery[0] ? host_recovery : recovery_for(code));
    }
    if (r->version_compatible && !r->availability_ready) {
        first_blocker(st, "availability", code, sizeof(code), msg, sizeof(msg));
        set_block(r, code, msg, host_recovery && host_recovery[0] ? host_recovery : recovery_for(code));
    }
    r->ready = r->reachable && r->trusted && r->installation_match && r->version_compatible && r->transport_authorized &&
               r->permissions_ready && r->availability_ready && !r->code[0];
    json_t *svc = json_object();
    json_object_set_new(svc, "queried", json_true());
    json_object_set_new(svc, "installed", json_boolean(r->app.installed));
    json_object_set_new(svc, "app_path", json_string(r->app.app_path));
    json_object_set_new(svc, "app_source", json_string(r->app.source));
    json_object_set_new(svc, "app_executable", json_string(r->app.exec_path));
    json_object_set_new(svc, "bundle_id", json_string(r->app.bundle_id));
    json_object_set_new(svc, "installed_version", json_string(r->app.version));
    if (r->app.installed) {
        ScryPeerIdentity disk;
        if (scry_peer_inspect_path(r->app.app_path, &disk) == 0) json_object_set_new(svc, "app_signature", peer_json(&disk));
        else json_object_set_new(svc, "app_signature", json_null());
    }
    json_object_set_new(svc, "running", json_boolean(r->reachable));
    json_object_set_new(svc, "reachable", json_boolean(r->reachable));
    json_object_set_new(svc, "socket_path", json_string(r->socket_path));
    json_object_set_new(svc, "peer", c.peer_inspected ? peer_json(&c.peer) : json_null());
    json_object_set_new(svc, "peer_trusted", json_boolean(r->trusted));
    json_object_set_new(svc, "trust_reason", json_string(c.trust_reason));
    json_object_set_new(svc, "mock_host", json_boolean(c.mock_host));
    json_object_set_new(svc, "installation_checked", json_boolean(c.installation_checked));
    json_object_set_new(svc, "installation_match", json_boolean(r->installation_match));
    json_object_set_new(svc, "version_compatible", json_boolean(r->version_compatible));
    json_object_set_new(svc, "client_version", json_string(SCRY_APP_VERSION));
    json_object_set_new(svc, "client_protocol_version", json_integer(SCRY_GLASS_HOST_PROTOCOL_VERSION));
    const char *copied[] = {"protocol_version", "app_version", "host_owner", "pid", "executable_path", "recommended_cli_path",
                            "launch_context", "launch_context_evidence", "signing", "caller", "display", "gui_session",
                            "lease", "grants", "readiness", "tcc"};
    for (size_t i = 0; i < sizeof(copied) / sizeof(copied[0]); i++) {
        json_t *v = json_object_get(st, copied[i]);
        json_object_set(svc, copied[i], v ? v : json_null());
    }
    json_object_set_new(svc, "transport_authorized", json_boolean(r->transport_authorized));
    json_object_set_new(svc, "ready", json_boolean(r->ready));
    json_object_set_new(svc, "blocker", r->code[0] ? json_pack("{s:s,s:s}", "code", r->code, "message", r->message) : json_null());
    json_object_set_new(svc, "recovery", json_string(r->code[0] ? r->recovery : ""));
    r->service = svc;
}

void scry_cli_host_report_free(ScryHostReport *r) {
    json_decref(r->status);
    json_decref(r->service);
    r->status = r->service = NULL;
}

void scry_cli_host_report_lines(ScryHostReport *r, ScryCliLines *lines) {
    const char *state = !r->reachable ? (r->app.installed ? "not running" : "app missing")
                        : !r->trusted ? "untrusted peer" : !r->version_compatible ? "version mismatch" : "reachable";
    scry_cli_line(lines, "host_service: %s app=%s socket=%s", state, r->app.installed ? r->app.app_path : "missing", r->socket_path);
    scry_cli_line(lines, "installation: match=%s version=%s caller=%s", r->installation_match ? "yes" : "no",
                  r->version_compatible ? SCRY_APP_VERSION : (r->status ? "mismatch" : "unknown"),
                  r->transport_authorized ? "authorized" : "unauthorized");
    json_t *tcc = json_object_get(r->status, "tcc");
    bool live = r->status && r->version_compatible;
    scry_cli_line(lines, "tcc (%s): screen=%s post=%s listen=%s ax=%s", live ? "host-service/Scry.app" : "unverified",
                  live ? scry_cli_tcc_value(tcc, "screen_recording") : "unverified",
                  live ? scry_cli_tcc_value(tcc, "post_event") : "unverified",
                  live ? scry_cli_tcc_value(tcc, "listen_event") : "unverified",
                  live ? scry_cli_tcc_value(tcc, "accessibility") : "unverified");
    json_t *display = json_object_get(r->status, "display");
    json_t *gui = json_object_get(r->status, "gui_session");
    json_t *lease = json_object_get(r->status, "lease");
    const char *locked = json_string_value(json_object_get(gui, "screen_locked"));
    const char *lease_state = json_string_value(json_object_get(lease, "state"));
    scry_cli_line(lines, "availability: display=%s session=%s lease=%s%s", !display ? "unknown" :
                  json_is_true(json_object_get(display, "asleep")) ? "asleep" :
                  json_is_true(json_object_get(display, "online")) ? "online" : "offline",
                  locked ? locked : "unknown", lease_state ? lease_state : "unknown",
                  json_is_true(json_object_get(lease, "busy")) ? " (busy)" : "");
}

static int host_status(const ScryCliCommand *cmd, uint64_t t0) {
    ScryHostReport r;
    scry_cli_host_report(&r, NULL);
    ScryCliLines lines = {0};
    scry_cli_host_report_lines(&r, &lines);
    if (r.code[0]) scry_cli_line(&lines, "readiness: unavailable [%s] recovery: %s", r.code, r.recovery);
    else scry_cli_line(&lines, "readiness: ready for a local Glass session");
    bool ok = r.reachable && r.trusted && r.version_compatible;
    json_t *data = json_deep_copy(r.service);
    int rc = scry_cli_emit_local("host.status", cmd->session, t0, ok ? "host status" : "host status unavailable",
                                 ok ? NULL : r.code, r.message, data, &lines, cmd->json_output);
    json_decref(data);
    scry_cli_lines_free(&lines);
    scry_cli_host_report_free(&r);
    return rc;
}

static bool connect_verified(const char *app_override, ScryAppInstall *app, ScryHostConn *c, json_t **status, char *code,
                             size_t cc, char *msg, size_t mc) {
    scry_app_discover(app_override, app);
    scry_host_conn_init(c);
    scry_host_connect(c, app, SCRY_HOST_CONNECT_TIMEOUT_MS);
    if (scry_host_verify_status(c, app, "cli", status, code, cc, msg, mc)) return true;
    scry_host_close(c);
    return false;
}

static void sleep_ms(int ms) {
    struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

static int host_start(const ScryCliCommand *cmd, uint64_t t0) {
    const char *app_override = json_string_value(json_object_get(cmd->args, "app"));
    json_int_t wait_ms = json_integer_value(json_object_get(cmd->args, "wait_ms"));
    if (wait_ms <= 0) wait_ms = 15000;
    char code[SCRY_HOST_CODE_CAP] = "", msg[SCRY_HOST_MSG_CAP] = "";
    ScryAppInstall app;
    ScryHostConn c;
    json_t *status = NULL;
    ScryCliLines lines = {0};
    bool launched = false;
    bool ok = connect_verified(app_override, &app, &c, &status, code, sizeof(code), msg, sizeof(msg));
    if (!ok && !c.reachable && !app.installed) {
        snprintf(code, sizeof(code), "%s", SCRY_GLASS_ERR_HOST_APP_MISSING);
        snprintf(msg, sizeof(msg), "cannot start Scry.app: %s", app.reason[0] ? app.reason : "no installation found");
    } else if (!ok && !c.reachable) {
        pid_t pid = 0;
        char *argv[] = {"/usr/bin/open", "-g", "-j", "-a", app.app_path, "--args", "--background", NULL};
        int sp = posix_spawn(&pid, argv[0], NULL, NULL, argv, environ);
        int status_code = 0;
        if (sp == 0) {
            while (waitpid(pid, &status_code, 0) < 0 && errno == EINTR) {
            }
        }
        if (sp != 0 || !WIFEXITED(status_code) || WEXITSTATUS(status_code) != 0) {
            snprintf(code, sizeof(code), "%s", SCRY_GLASS_ERR_HOST_NOT_RUNNING);
            snprintf(msg, sizeof(msg), "/usr/bin/open could not launch %s (%s)", app.app_path,
                     sp ? strerror(sp) : "open exited non-zero");
        } else {
            launched = true;
            uint64_t deadline = scry_monotonic_ns() + (uint64_t)wait_ms * 1000000ULL;
            for (;;) {
                code[0] = msg[0] = '\0';
                ok = connect_verified(app_override, &app, &c, &status, code, sizeof(code), msg, sizeof(msg));
                if (ok || (c.reachable && strcmp(code, SCRY_GLASS_ERR_HOST_DISCONNECTED) != 0)) break;
                if (scry_monotonic_ns() >= deadline) {
                    snprintf(code, sizeof(code), "%s", SCRY_GLASS_ERR_HOST_NOT_RUNNING);
                    snprintf(msg, sizeof(msg), "Scry.app was launched but did not serve %s within %lld ms", c.socket_path,
                             (long long)wait_ms);
                    break;
                }
                sleep_ms(100);
            }
        }
    }
    json_t *data = json_object();
    json_object_set_new(data, "app_path", json_string(app.app_path));
    json_object_set_new(data, "launched", json_boolean(launched));
    json_object_set_new(data, "socket_path", json_string(c.socket_path));
    json_object_set_new(data, "running", json_boolean(ok));
    if (ok) {
        json_object_set_new(data, "pid", json_integer(c.peer.pid));
        json_object_set_new(data, "app_version", json_string(jtext(status, "app_version")));
        scry_cli_line(&lines, "host_service: running pid=%d %s", (int)c.peer.pid, launched ? "(launched)" : "(already running)");
        scry_cli_line(&lines, "app: %s socket=%s", app.app_path, c.socket_path);
    } else {
        scry_cli_line(&lines, "recovery: %s", recovery_for(code));
    }
    scry_host_close(&c);
    json_decref(status);
    int rc = scry_cli_emit_local("host.start", cmd->session, t0, ok ? "host start" : "host start failed",
                                 ok ? NULL : code, msg, data, &lines, cmd->json_output);
    json_decref(data);
    scry_cli_lines_free(&lines);
    return rc;
}

static bool write_all_fd(int fd, const char *bytes, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, bytes + off, len - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        off += (size_t)n;
    }
    return true;
}

static int host_authorize(const ScryCliCommand *cmd, uint64_t t0) {
    json_t *args = cmd->args;
    const char *target = json_string_value(json_object_get(args, "target"));
    const char *attach = json_string_value(json_object_get(args, "attach_mode"));
    const char *sandbox = json_string_value(json_object_get(args, "sandbox_mode"));
    json_int_t ttl = json_integer_value(json_object_get(args, "ttl_ms"));
    json_int_t wait_ms = json_integer_value(json_object_get(args, "wait_ms"));
    bool print_token = json_is_true(json_object_get(args, "print_token"));
    json_t *fd_value = json_object_get(args, "token_out_fd");
    int out_fd = json_is_integer(fd_value) ? (int)json_integer_value(fd_value) : -1;
    char code[SCRY_HOST_CODE_CAP] = "", msg[SCRY_HOST_MSG_CAP] = "";
    char canon[PATH_MAX] = "";
    char token[SCRY_HOST_TOKEN_CAP] = "";
    ScryCliLines lines = {0};
    json_t *data = NULL;
    struct stat st;
    if (!target || !realpath(target, canon) || stat(canon, &st) != 0 || !S_ISREG(st.st_mode) || access(canon, X_OK) != 0) {
        snprintf(code, sizeof(code), "BINARY_NOT_EXECUTABLE");
        snprintf(msg, sizeof(msg), "authorize target not found or not executable: %s", target ? target : "(none)");
    } else if (out_fd >= 0 && fcntl(out_fd, F_GETFD) < 0) {
        snprintf(code, sizeof(code), "INVALID_ARGUMENT");
        snprintf(msg, sizeof(msg), "--token-out-fd %d is not an open file descriptor", out_fd);
    } else {
        ScryAppInstall app;
        ScryHostConn c;
        json_t *status = NULL;
        if (connect_verified(NULL, &app, &c, &status, code, sizeof(code), msg, sizeof(msg))) {
            json_t *params = scry_host_base_params(NULL);
            json_object_set_new(params, "session", json_string(cmd->session));
            json_object_set_new(params, "target_binary", json_string(canon));
            json_object_set_new(params, "attach_mode", json_string(attach));
            json_object_set_new(params, "sandbox_mode", json_string(sandbox));
            json_object_set_new(params, "kind", json_string("timed"));
            json_object_set_new(params, "ttl_ms", json_integer(ttl));
            json_object_set_new(params, "caller_label", json_string("scry host authorize"));
            json_object_set_new(params, "wait_ms", json_integer(wait_ms));
            data = scry_host_call(&c, "auth.request", params, NULL, NULL, (int)wait_ms + 15000, code, sizeof(code), msg,
                                  sizeof(msg));
            json_decref(params);
            scry_host_close(&c);
        }
        json_decref(status);
    }
    if (data) {
        const char *raw = json_string_value(json_object_get(data, "auth_token"));
        if (!raw || !scry_secret_valid(raw) || strlen(raw) >= sizeof(token)) {
            snprintf(code, sizeof(code), "HOST_PROTOCOL");
            snprintf(msg, sizeof(msg), "Scry.app returned grant %s without a usable token", jtext(data, "grant_id"));
        } else {
            memcpy(token, raw, strlen(raw) + 1);
        }
        scry_secret_zero_json(data, "auth_token");
    }
    const char *grant = json_string_value(json_object_get(data, "grant_id"));
    if (data && !code[0] && out_fd >= 0) {
        size_t n = strlen(token);
        token[n] = '\n';
        bool wrote = write_all_fd(out_fd, token, n + 1);
        token[n] = '\0';
        close(out_fd);
        if (!wrote) {
            snprintf(code, sizeof(code), "AUTH_TOKEN_OUTPUT");
            snprintf(msg, sizeof(msg), "could not write the token for grant %s to fd %d: %s (revoke it with `scry host revoke %s`)",
                     grant ? grant : "?", out_fd, strerror(errno), grant ? grant : "<id>");
        } else {
            json_object_set_new(data, "token_out_fd", json_integer(out_fd));
        }
    }
    if (data && !code[0] && print_token) json_object_set_new(data, "auth_token", json_string(token));
    if (data && !code[0]) {
        scry_cli_line(&lines, "grant %s kind=%s session=%s", grant ? grant : "?", jtext(data, "kind"), jtext(data, "session"));
        scry_cli_line(&lines, "scope: %s attach=%s sandbox=%s", canon, attach, sandbox);
        scry_cli_line(&lines, "expires_in_ms=%lld", (long long)json_integer_value(json_object_get(data, "expires_in_ms")));
        if (out_fd >= 0) scry_cli_line(&lines, "token: written to fd %d", out_fd);
        if (print_token) scry_cli_line(&lines, "token: %s", token);
    }
    int rc = scry_cli_emit_local("host.authorize", cmd->session, t0, code[0] ? "host authorize failed" : "host authorize",
                                 code[0] ? code : NULL, msg, data, &lines, cmd->json_output);
    if (data) scry_secret_zero_json(data, "auth_token");
    scry_secret_zero(token, sizeof(token));
    json_decref(data);
    scry_cli_lines_free(&lines);
    return rc;
}

static int host_control(const ScryCliCommand *cmd, uint64_t t0, bool revoke) {
    char code[SCRY_HOST_CODE_CAP] = "", msg[SCRY_HOST_MSG_CAP] = "";
    ScryAppInstall app;
    ScryHostConn c;
    json_t *status = NULL, *data = NULL;
    ScryCliLines lines = {0};
    if (connect_verified(NULL, &app, &c, &status, code, sizeof(code), msg, sizeof(msg))) {
        json_t *params = scry_host_base_params(NULL);
        if (revoke) {
            const char *grant = json_string_value(json_object_get(cmd->args, "grant_id"));
            json_object_set_new(params, "grant_id", json_string(grant ? grant : ""));
            json_object_set_new(params, "all", json_boolean(json_is_true(json_object_get(cmd->args, "all"))));
        }
        data = scry_host_call(&c, revoke ? "auth.revoke" : "auth.list", params, NULL, NULL, SCRY_HOST_CONTROL_TIMEOUT_MS,
                              code, sizeof(code), msg, sizeof(msg));
        json_decref(params);
        scry_host_close(&c);
    }
    json_decref(status);
    if (data) scry_secret_zero_json(data, "auth_token");
    json_t *grants = json_object_get(data, "grants");
    size_t i;
    json_t *g;
    json_array_foreach(grants, i, g) {
        scry_secret_zero_json(g, "auth_token");
        scry_cli_line(&lines, "grant %s %s %s session=%s %s attach=%s sandbox=%s expires_in_ms=%lld", jtext(g, "grant_id"),
                      jtext(g, "kind"), jtext(g, "state"), jtext(g, "session"), jtext(g, "target_binary"),
                      jtext(g, "attach_mode"), jtext(g, "sandbox_mode"),
                      (long long)json_integer_value(json_object_get(g, "expires_in_ms")));
    }
    if (data && !revoke && !json_array_size(grants)) scry_cli_line(&lines, "no active grants");
    if (data && revoke) {
        scry_cli_line(&lines, "revoked %lld grant(s)%s", (long long)json_integer_value(json_object_get(data, "revoked_count")),
                      json_is_true(json_object_get(data, "stopped_active_session")) ? "; stopped the active session" : "");
    }
    char summary[64];
    snprintf(summary, sizeof(summary), "host %s%s", revoke ? "revoke" : "grants", data ? "" : " failed");
    int rc = scry_cli_emit_local(revoke ? "host.revoke" : "host.grants", cmd->session, t0, summary, data ? NULL : code,
                                 msg, data, &lines, cmd->json_output);
    json_decref(data);
    scry_cli_lines_free(&lines);
    return rc;
}

int scry_cli_run_host(const ScryCliCommand *cmd) {
    uint64_t t0 = scry_monotonic_ns();
    if (!strcmp(cmd->cmd, "host.status")) return host_status(cmd, t0);
    if (!strcmp(cmd->cmd, "host.start")) return host_start(cmd, t0);
    if (!strcmp(cmd->cmd, "host.authorize")) return host_authorize(cmd, t0);
    if (!strcmp(cmd->cmd, "host.grants")) return host_control(cmd, t0, false);
    if (!strcmp(cmd->cmd, "host.revoke")) return host_control(cmd, t0, true);
    return scry_cli_emit_local(cmd->cmd, cmd->session, t0, "host", "CLI_USAGE", "unknown host subcommand", NULL, NULL,
                               cmd->json_output);
}
