#ifndef SCRY_CLI_H
#define SCRY_CLI_H

#include <jansson.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "scry/contracts.h"
#include "scry/ipc.h"

typedef struct {
    bool json_output;
    bool verbose;
    bool show_help;
    bool is_local_doctor;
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

int scry_cli_resolve_self_path(char *out_path, size_t out_size);

int scry_cli_resolve_self_dir(char *out_dir, size_t out_size);

int scry_cli_find_artifact(
    const char *env_var,
    const char *name,
    bool require_executable,
    bool check_build_dir,
    char *out_path,
    size_t out_size);

#endif
