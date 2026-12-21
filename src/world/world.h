#ifndef SCRY_WORLD_H
#define SCRY_WORLD_H

#include <jansson.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct ScryWorld ScryWorld;

typedef void (*ScryWorldEventFn)(
    void *ctx,
    const char *kind,
    const char *target,
    const char *detail,
    uint64_t virtual_ns);

ScryWorld *scry_world_create(const char *socket_dir, const char *state_dir);
void scry_world_destroy(ScryWorld *world);
int scry_world_start(ScryWorld *world);
void scry_world_stop(ScryWorld *world);

void scry_world_set_event_callback(ScryWorld *world, ScryWorldEventFn fn, void *ctx);
void scry_world_set_home(ScryWorld *world, const char *home);

int scry_world_add_unix_endpoint(
    ScryWorld *world,
    const char *name,
    const char *logical_path,
    const char *upstream_path,
    char *out_bound_path,
    size_t out_size);

int scry_world_add_http_endpoint(
    ScryWorld *world,
    const char *name,
    const char *logical_url,
    const char *upstream_url,
    uint16_t *out_port,
    char *out_bound_url,
    size_t out_size);

json_t *scry_world_build_map_json(ScryWorld *world);
int scry_world_load_config(ScryWorld *world, const char *config_path, char *err_buf, size_t err_size);

int scry_world_preset_apply(ScryWorld *world, const char *name_or_path, char *err_buf, size_t err_size);
int scry_world_reset(ScryWorld *world);
json_t *scry_world_show_json(ScryWorld *world);

int scry_world_set_path(ScryWorld *world, const char *path_eq_val, char *err_buf, size_t err_size);
int scry_world_patch_endpoint(
    ScryWorld *world,
    const char *endpoint,
    const char *json_patch,
    char *err_buf,
    size_t err_size);

int scry_world_add_rule(
    ScryWorld *world,
    const char *target,
    int64_t delay_ms,
    const char *error_json,
    bool drop_conn,
    bool once,
    char *err_buf,
    size_t err_size);

int scry_world_hold(
    ScryWorld *world,
    const char *target,
    const char *hold_id,
    char *err_buf,
    size_t err_size);

int scry_world_release(
    ScryWorld *world,
    const char *hold_id,
    size_t *out_released,
    char *err_buf,
    size_t err_size);

int scry_world_record_socket(
    const char *socket_path,
    const char *out_preset_path,
    int timeout_ms,
    size_t *out_frames,
    char *err_buf,
    size_t err_size);

int scry_world_record_observation(ScryWorld *world, const char *key, const json_t *observed_val);
json_t *scry_world_diff_truth_vs_cache(ScryWorld *world);

json_t *scry_world_export_initial(ScryWorld *world);
json_t *scry_world_export_frozen(ScryWorld *world);
int scry_world_import_frozen(ScryWorld *world, const json_t *frozen, char *err_buf, size_t err_size);

int scry_world_clock_freeze(ScryWorld *world);
int scry_world_clock_resume(ScryWorld *world);
int scry_world_clock_step_ns(ScryWorld *world, uint64_t delta_ns, size_t *out_fired_timers);
int scry_world_clock_fire_next_timer(
    ScryWorld *world,
    uint64_t *out_new_ns,
    size_t *out_fired_timers);
int scry_world_parse_duration_ns(const char *spec, uint64_t *out_ns);
uint64_t scry_world_clock_now_ns(ScryWorld *world, bool *out_frozen);
json_t *scry_world_clock_json(ScryWorld *world);

#endif
