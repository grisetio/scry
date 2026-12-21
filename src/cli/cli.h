#ifndef SCRY_CLI_H
#define SCRY_CLI_H

#include <jansson.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "glass_host_client.h"
#include "scry/contracts.h"
#include "scry/ipc.h"

typedef struct {
    bool json_output;
    bool verbose;
    bool show_help;
    bool is_local_doctor;
    bool is_local_host;
    bool show_version;
    bool has_explicit_socket;
    char session[SCRY_MAX_ID];
    char state_dir[SCRY_MAX_PATH];
    char socket_path[SCRY_MAX_PATH];
    char cmd[64];
    json_t *args;
} ScryCliCommand;

int scry_cli_parse_argv(
    int argc,
    char **argv,
    ScryCliCommand *out,
    char *err_buf,
    size_t err_size);

int scry_cli_parse_subcommand(
    int argc,
    char **argv,
    char *out_cmd,
    size_t cmd_size,
    json_t **out_args,
    char *err_buf,
    size_t err_size);

void scry_cli_command_free(ScryCliCommand *cmd);

void scry_cli_print_usage(void);

int scry_cli_render_receipt(const json_t *response, bool json_output, bool verbose);

int scry_cli_run_doctor(const ScryCliCommand *cmd);

int scry_cli_run_host(const ScryCliCommand *cmd);

typedef struct {
    char *items[48];
    size_t count;
} ScryCliLines;

typedef struct {
    ScryAppInstall app;
    bool queried;
    bool reachable;
    bool trusted;
    bool installation_match;
    bool status_ok;
    bool version_compatible;
    bool transport_authorized;
    bool permissions_ready;
    bool availability_ready;
    bool ready;
    char socket_path[SCRY_MAX_PATH];
    char code[SCRY_HOST_CODE_CAP];
    char message[SCRY_HOST_MSG_CAP];
    char recovery[SCRY_HOST_MSG_CAP];
    json_t *status;
    json_t *service;
} ScryHostReport;

void scry_cli_host_report(ScryHostReport *r, const char *app_override);
void scry_cli_host_report_free(ScryHostReport *r);
void scry_cli_host_report_lines(ScryHostReport *r, ScryCliLines *lines);
const char *scry_cli_tcc_value(json_t *tcc, const char *key);


void scry_cli_line(ScryCliLines *lines, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void scry_cli_lines_free(ScryCliLines *lines);
int scry_cli_emit_local(
    const char *cmd,
    const char *session,
    uint64_t start_ns,
    const char *summary,
    const char *code,
    const char *message,
    json_t *data,
    ScryCliLines *lines,
    bool json_output);

int scry_cli_resolve_self_path(char *out_path, size_t out_size);

int scry_cli_resolve_self_dir(char *out_dir, size_t out_size);

int scry_cli_find_artifact(
    const char *env_var,
    const char *name,
    bool require_executable,
    bool check_build_dir,
    char *out_path,
    size_t out_size);

int scry_cli_resolve_daemon(
    const ScryPeerIdentity *self,
    bool check_build_dir,
    char *out_canon,
    size_t out_size);

#endif
