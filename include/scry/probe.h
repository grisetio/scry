#ifndef SCRY_PROBE_H
#define SCRY_PROBE_H

#include "scry/contracts.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SCRY_PROBE_ABI_VERSION 1u
#define SCRY_PROBE_MAX_SUN_PATH 104u
#define SCRY_PROBE_MAX_FRAME_BYTES (4u * 1024u * 1024u)
#define SCRY_PROBE_DEFAULT_STALL_MS 8u

typedef enum {
    SCRY_SANDBOX_DENY = 0,
    SCRY_SANDBOX_RECORD = 1,
    SCRY_SANDBOX_OFF = 2
} ScrySandboxMode;

typedef enum {
    SCRY_SANDBOX_FLAG_NONE = 0,
    SCRY_SANDBOX_FLAG_ALLOW_OBJC_ONLY = 1u << 0
} ScrySandboxFlags;

typedef struct {
    const char *socket_path;
    const char *world_map;
    const char *auth_token;
    const char *evidence_dir;
    ScrySandboxMode sandbox_mode;
    uint32_t sandbox_flags;
    bool disable_offscreen;
    uint64_t virtual_time_ns;
    bool virtual_time_frozen;
    uint32_t stall_threshold_ms;
} ScryProbeConfig;

typedef void (*ScryProbeTimerFn)(void *ctx);

void scry_probe_link_anchor(void);
uint32_t scry_probe_abi_version(void);
void scry_probe_config_default(ScryProbeConfig *cfg);
int scry_probe_start(const ScryProbeConfig *cfg);
void scry_probe_stop(void);
bool scry_probe_is_active(void);
bool scry_probe_has_posix_interpose(void);

uint64_t scry_probe_now_ns(void);
uint64_t scry_probe_virtual_ns(void);
bool scry_probe_virtual_clock_active(void);
int scry_probe_clock_freeze(uint64_t time_ns, bool has_time);
int scry_probe_clock_resume(void);
int scry_probe_clock_step_ns(int64_t delta_ns);
uint64_t scry_probe_timer_schedule(
    uint64_t delay_ns,
    uint64_t interval_ns,
    bool repeats,
    ScryProbeTimerFn fn,
    void *ctx
);
bool scry_probe_timer_cancel(uint64_t timer_id);
int scry_probe_clock_fire_next_timer(uint64_t *fired_timer_id_out);

uint64_t scry_probe_next_action_id(void);
uint64_t scry_probe_record_event(
    uint64_t action_id,
    uint64_t parent_seq,
    const char *kind,
    const char *target_id,
    const char *detail,
    const char *source_loc
);
int scry_probe_record_finding(const ScryFinding *finding);
ScryFidelityLedger scry_probe_fidelity_ledger(
    ScryCapturePath capture_path,
    bool capture_succeeded,
    double backing_scale
);

#ifdef __cplusplus
}
#endif

#endif
