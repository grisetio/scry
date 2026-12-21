#ifndef SCRY_GLASS_ENGINE_H
#define SCRY_GLASS_ENGINE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "scry/glass.h"
#include "scry/glass_host.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ScryGlassEngine ScryGlassEngine;

typedef struct {
    bool embedded_host;
    ScryGlassMode mode;
    bool opt_in_host_lease;
    uint64_t default_ttl_ms;
    const char *lease_lock_path;
} ScryGlassEngineConfig;

typedef bool (*ScryGlassSessionGuardFn)(void *ctx, uint64_t *grant_expires_ns_out, char *code, size_t cc, char *msg, size_t mc);

typedef enum {
    SCRY_GLASS_SERVE_IO_ERROR = -2,
    SCRY_GLASS_SERVE_TERMINATED = -1,
    SCRY_GLASS_SERVE_CLOSED = 0,
    SCRY_GLASS_SERVE_CONTROL_PENDING = 1
} ScryGlassServeResult;

ScryGlassEngine *scry_glass_engine_create(const ScryGlassEngineConfig *cfg, char *err, size_t err_cap);
void scry_glass_engine_destroy(ScryGlassEngine *eng);
uint64_t scry_glass_engine_now_ns(void);
void scry_glass_engine_query_readiness(ScryGlassHostReadiness *out);
char *scry_glass_engine_readiness_json_alloc(void);
char *scry_glass_engine_lease_json_alloc(ScryGlassEngine *eng);
int scry_glass_engine_begin_session(
    ScryGlassEngine *eng,
    const char *session_owner,
    const char *target_binary,
    const char *attach_mode,
    const char *sandbox_mode,
    const char *probe_socket_path,
    const char *evidence_dir,
    uint64_t lease_ttl_ms,
    uint64_t grant_expires_ns,
    char *code,
    size_t cc,
    char *msg,
    size_t mc
);
int scry_glass_engine_begin_reload(
    ScryGlassEngine *eng,
    const char *new_probe_socket_path,
    uint64_t grant_expires_ns,
    char *code,
    size_t cc,
    char *msg,
    size_t mc
);
int scry_glass_engine_probe_socket_copy(ScryGlassEngine *eng, char *out, size_t out_cap);
int scry_glass_engine_attach_target(
    ScryGlassEngine *eng,
    pid_t target_pid,
    const char *expected_binary,
    int timeout_ms,
    int cancel_wake_fd,
    char *code,
    size_t cc,
    char *msg,
    size_t mc
);
char *scry_glass_engine_hello_json_alloc(ScryGlassEngine *eng);
int scry_glass_engine_serve_session_fd(
    ScryGlassEngine *eng,
    int client_fd,
    int cancel_wake_fd,
    ScryGlassSessionGuardFn guard_fn,
    void *guard_ctx,
    bool *reload_requested_out
);
void scry_glass_engine_cancel(ScryGlassEngine *eng, const char *code, const char *msg);
bool scry_glass_engine_termination_copy(ScryGlassEngine *eng, char *code, size_t cc, char *msg, size_t mc);
bool scry_glass_engine_session_active(ScryGlassEngine *eng);
void scry_glass_engine_end_session(ScryGlassEngine *eng);

#ifdef __cplusplus
}
#endif

#endif
