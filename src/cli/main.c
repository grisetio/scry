#define _DARWIN_C_SOURCE

#include "cli.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void emit_cli_error(bool json_output, const char *code, const char *message) {
    if (json_output) {
        json_t *err = json_object();
        json_object_set_new(err, "code", json_string(code ? code : "CLI_ERROR"));
        json_object_set_new(err, "message", json_string(message ? message : "error"));
        json_t *resp = json_object();
        json_object_set_new(resp, "v", json_integer(SCRY_IPC_VERSION));
        json_object_set_new(resp, "id", json_integer(0));
        json_object_set_new(resp, "ok", json_false());
        json_object_set_new(resp, "error", err);
        json_object_set_new(resp, "result", json_null());
        char *dumped = json_dumps(resp, JSON_INDENT(2));
        if (dumped) {
            fputs(dumped, stdout);
            fputc('\n', stdout);
            free(dumped);
        }
        json_decref(resp);
    } else {
        fprintf(stderr, "scry: %s\n", message ? message : "error");
    }
}

static json_t *build_no_daemon_close_response(const ScryCliCommand *cmd) {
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
    char stamp[256];
    scry_format_fidelity_stamp(&ledger, "local", stamp, sizeof(stamp));

    json_t *unver_arr = json_array();
    const char *cap_names[] = {
        "geometry", "semantics", "ca_commits", "schedule",
        "layer_pixels", "composited_glass", "live_backdrop", "hid_routing",
        "real_popover", "statusbar", "modals", "promotion_120hz"
    };
    for (size_t i = 0; i < sizeof(cap_names) / sizeof(cap_names[0]); i++) {
        json_array_append_new(unver_arr, json_string(cap_names[i]));
    }

    json_t *fid = json_object();
    json_object_set_new(fid, "stage", json_string("layout"));
    json_object_set_new(fid, "host", json_string("local"));
    json_object_set_new(fid, "input", json_string("in-process"));
    json_object_set_new(fid, "capture", json_string("layer"));
    json_object_set_new(fid, "time", json_string("wall"));
    json_object_set_new(fid, "verified_mask", json_integer(0));
    json_object_set_new(fid, "unverified_mask", json_integer((json_int_t)all_caps));
    json_object_set_new(fid, "verified", json_array());
    json_object_set_new(fid, "unverified", unver_arr);
    json_object_set_new(fid, "stamp", json_string(stamp));

    json_t *data = json_object();
    json_object_set_new(data, "daemon_running", json_false());

    json_t *res = json_object();
    json_object_set_new(res, "cmd", json_string(cmd->cmd));
    json_object_set_new(res, "session", json_string(cmd->session));
    json_object_set_new(res, "action_id", json_integer(0));
    json_object_set_new(res, "generation", json_integer(0));
    json_object_set_new(res, "duration_us", json_integer(0));
    json_object_set_new(res, "summary", json_string("no active daemon running"));
    json_object_set_new(res, "deltas", json_array());
    json_object_set_new(res, "findings", json_array());
    json_object_set_new(res, "fidelity", fid);
    json_object_set_new(res, "data", data);

    json_t *resp = json_object();
    json_object_set_new(resp, "v", json_integer(SCRY_IPC_VERSION));
    json_object_set_new(resp, "id", json_integer(1));
    json_object_set_new(resp, "ok", json_true());
    json_object_set_new(resp, "error", json_null());
    json_object_set_new(resp, "result", res);
    return resp;
}

static void sleep_ms(int ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

static int spawn_and_connect_daemon(
    const char *state_dir,
    const char *sock_path,
    bool pass_explicit_socket,
    char *err_buf,
    size_t err_size) {
    char daemon_bin[SCRY_MAX_PATH];
    if (scry_cli_find_artifact(SCRY_ENV_DAEMON_BIN, "scryd", true, false, daemon_bin, sizeof(daemon_bin)) != 0) {
        snprintf(err_buf, err_size, "could not locate scryd binary (set %s or place scryd alongside scry / in PATH)", SCRY_ENV_DAEMON_BIN);
        return -1;
    }
    if (scry_ipc_mkdir_p(state_dir, 0700) != 0) {
        snprintf(err_buf, err_size, "failed to create state dir '%s': %s", state_dir, strerror(errno));
        return -1;
    }

    char log_path[SCRY_MAX_PATH];
    snprintf(log_path, sizeof(log_path), "%s/scryd.log", state_dir);

    pid_t pid = fork();
    if (pid < 0) {
        snprintf(err_buf, err_size, "failed to fork scryd: %s", strerror(errno));
        return -1;
    }
    if (pid == 0) {
        setsid();
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
        }
        int log_fd = open(log_path, O_WRONLY | O_CREAT | O_APPEND, 0600);
        int out_fd = (log_fd >= 0) ? log_fd : devnull;
        if (out_fd >= 0) {
            dup2(out_fd, STDOUT_FILENO);
            dup2(out_fd, STDERR_FILENO);
        }
        if (log_fd >= 0 && log_fd > STDERR_FILENO) {
            close(log_fd);
        }
        if (devnull >= 0 && devnull > STDERR_FILENO) {
            close(devnull);
        }

        const char *argv[8];
        int argc = 0;
        argv[argc++] = daemon_bin;
        argv[argc++] = "--state-dir";
        argv[argc++] = state_dir;
        if (pass_explicit_socket && sock_path && sock_path[0] != '\0') {
            argv[argc++] = "--socket";
            argv[argc++] = sock_path;
        }
        argv[argc++] = "--foreground";
        argv[argc] = NULL;

        execv(daemon_bin, (char *const *)argv);
        _exit(127);
    }

    uint64_t deadline = scry_monotonic_ns() + 3000ULL * 1000000ULL;
    int backoff_ms = 15;
    for (;;) {
        int fd = scry_ipc_connect_unix(sock_path, 150);
        if (fd >= 0) {
            return fd;
        }
        int status = 0;
        pid_t reaped = waitpid(pid, &status, WNOHANG);
        if (reaped == pid) {
            int fd_retry = scry_ipc_connect_unix(sock_path, 150);
            if (fd_retry >= 0) {
                return fd_retry;
            }
            snprintf(
                err_buf,
                err_size,
                "scryd exited early during startup (see %s)",
                log_path);
            return -1;
        }
        if (scry_monotonic_ns() >= deadline) {
            snprintf(
                err_buf,
                err_size,
                "timed out waiting 3000ms for scryd socket '%s' (see %s)",
                sock_path,
                log_path);
            return -1;
        }
        sleep_ms(backoff_ms);
        if (backoff_ms < 100) {
            backoff_ms *= 2;
            if (backoff_ms > 100) {
                backoff_ms = 100;
            }
        }
    }
}

static int rpc_timeout_ms_for_cmd(const char *cmd) {
    if (!cmd) {
        return 30000;
    }
    if (strcmp(cmd, "open") == 0 ||
        strcmp(cmd, "reload") == 0 ||
        strcmp(cmd, "stage") == 0 ||
        strcmp(cmd, "sweep") == 0 ||
        strcmp(cmd, "hunt") == 0 ||
        strcmp(cmd, "verify") == 0 ||
        strcmp(cmd, "matrix") == 0 ||
        strcmp(cmd, "do") == 0 ||
        strcmp(cmd, "world.record") == 0) {
        return 120000;
    }
    return 30000;
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);

    ScryCliCommand cmd;
    char err_buf[512];
    err_buf[0] = '\0';

    if (scry_cli_parse_argv(argc, argv, &cmd, err_buf, sizeof(err_buf)) != 0) {
        emit_cli_error(cmd.json_output, "CLI_USAGE", err_buf);
        scry_cli_command_free(&cmd);
        return 2;
    }

    if (cmd.show_help) {
        scry_cli_print_usage();
        scry_cli_command_free(&cmd);
        return 0;
    }

    if (cmd.is_local_doctor) {
        int rc = scry_cli_run_doctor(&cmd);
        scry_cli_command_free(&cmd);
        return rc;
    }

    char resolved_state_dir[SCRY_MAX_PATH];
    if (scry_ipc_resolve_state_dir(
            cmd.state_dir[0] != '\0' ? cmd.state_dir : NULL,
            resolved_state_dir,
            sizeof(resolved_state_dir)) != 0) {
        emit_cli_error(cmd.json_output, "STATE_DIR_ERROR", "failed to resolve state directory");
        scry_cli_command_free(&cmd);
        return 1;
    }

    char resolved_sock[SCRY_MAX_PATH];
    bool explicit_sock = cmd.has_explicit_socket;
    if (cmd.socket_path[0] != '\0') {
        snprintf(resolved_sock, sizeof(resolved_sock), "%s", cmd.socket_path);
    } else {
        const char *env_sock = getenv(SCRY_ENV_SOCKET);
        if (env_sock && env_sock[0] != '\0') {
            snprintf(resolved_sock, sizeof(resolved_sock), "%s", env_sock);
            explicit_sock = true;
        } else if (scry_ipc_resolve_socket_path(
                       resolved_state_dir,
                       "scryd.sock",
                       resolved_sock,
                       sizeof(resolved_sock),
                       NULL,
                       0) != 0) {
            emit_cli_error(cmd.json_output, "SOCKET_PATH_ERROR", "failed to resolve scryd socket path");
            scry_cli_command_free(&cmd);
            return 1;
        }
    }

    int fd = scry_ipc_connect_unix(resolved_sock, 500);
    if (fd < 0) {
        int conn_err = errno;
        if (strcmp(cmd.cmd, "close") == 0 || strcmp(cmd.cmd, "shutdown") == 0) {
            if (conn_err == ENOENT || conn_err == ECONNREFUSED) {
                json_t *resp = build_no_daemon_close_response(&cmd);
                int rc = scry_cli_render_receipt(resp, cmd.json_output, cmd.verbose);
                json_decref(resp);
                scry_cli_command_free(&cmd);
                return rc;
            }
            char io_err[256];
            snprintf(io_err, sizeof(io_err), "failed connecting to scryd socket: %s", strerror(conn_err));
            emit_cli_error(cmd.json_output, "IPC_CONNECT_ERROR", io_err);
            scry_cli_command_free(&cmd);
            return 1;
        }
        char start_err[512];
        start_err[0] = '\0';
        fd = spawn_and_connect_daemon(
            resolved_state_dir,
            resolved_sock,
            explicit_sock,
            start_err,
            sizeof(start_err));
        if (fd < 0) {
            emit_cli_error(cmd.json_output, "DAEMON_UNAVAILABLE", start_err);
            scry_cli_command_free(&cmd);
            return 1;
        }
    }

    json_t *req = json_object();
    json_object_set_new(req, "v", json_integer(SCRY_IPC_VERSION));
    json_object_set_new(req, "id", json_integer(1));
    json_object_set_new(req, "session", json_string(cmd.session));
    json_object_set_new(req, "cmd", json_string(cmd.cmd));
    json_object_set(req, "args", cmd.args ? cmd.args : json_object());

    char *wire = json_dumps(req, JSON_COMPACT);
    json_decref(req);
    if (!wire) {
        close(fd);
        emit_cli_error(cmd.json_output, "ENCODE_ERROR", "failed to encode RPC request");
        scry_cli_command_free(&cmd);
        return 1;
    }

    if (scry_ipc_write_line(fd, wire, strlen(wire)) != 0) {
        char io_err[256];
        snprintf(io_err, sizeof(io_err), "failed writing request to scryd: %s", strerror(errno));
        free(wire);
        close(fd);
        emit_cli_error(cmd.json_output, "IPC_WRITE_ERROR", io_err);
        scry_cli_command_free(&cmd);
        return 1;
    }
    free(wire);

    char *reply_line = NULL;
    int read_timeout = rpc_timeout_ms_for_cmd(cmd.cmd);
    ssize_t nread = scry_ipc_read_line(fd, &reply_line, SCRY_MAX_LINE_BYTES, read_timeout);
    int saved_errno = errno;
    close(fd);

    if (nread <= 0 || !reply_line) {
        char io_err[256];
        if (nread == 0) {
            snprintf(io_err, sizeof(io_err), "scryd closed connection without reply");
        } else {
            snprintf(io_err, sizeof(io_err), "failed reading reply from scryd: %s", strerror(saved_errno));
        }
        free(reply_line);
        emit_cli_error(cmd.json_output, "IPC_READ_ERROR", io_err);
        scry_cli_command_free(&cmd);
        return 1;
    }

    json_error_t jerr;
    json_t *resp = json_loads(reply_line, 0, &jerr);
    free(reply_line);
    if (!resp) {
        char parse_err[256];
        snprintf(parse_err, sizeof(parse_err), "invalid JSON reply from scryd: %s", jerr.text);
        emit_cli_error(cmd.json_output, "IPC_DECODE_ERROR", parse_err);
        scry_cli_command_free(&cmd);
        return 1;
    }

    int rc = scry_cli_render_receipt(resp, cmd.json_output, cmd.verbose);
    json_decref(resp);
    scry_cli_command_free(&cmd);
    return rc;
}
