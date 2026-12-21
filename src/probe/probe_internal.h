#ifndef SCRY_PROBE_INTERNAL_H
#define SCRY_PROBE_INTERNAL_H

#include "scry/probe.h"
#include <jansson.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SCRY_POLICY_ALLOW = 0,
    SCRY_POLICY_REDIRECT = 1,
    SCRY_POLICY_RECORD = 2,
    SCRY_POLICY_DENY = 3
} ScryPolicyAction;

typedef struct {
    ScryPolicyAction action;
    char redirect_path[SCRY_MAX_PATH];
    char reason[SCRY_MAX_TEXT];
} ScryPolicyDecision;

typedef struct {
    char original_path[SCRY_MAX_PATH];
    char proxy_path[SCRY_MAX_PATH];
} ScryWorldMapEntry;

typedef struct {
    ScrySandboxMode mode;
    uint32_t flags;
    char control_socket[SCRY_MAX_PATH];
    char evidence_dir[SCRY_MAX_PATH];
    ScryWorldMapEntry *entries;
    size_t entry_count;
    size_t entry_cap;
    uint16_t *ports;
    size_t port_count;
} ScrySandboxPolicy;

typedef void (*ScryRingEmitFn)(const char *ndjson_line, size_t len, void *ctx);
typedef void (*ScryIpcRequestFn)(int64_t req_id, uint64_t action_id, const char *op, json_t *params, void *ctx);

void scry_utf8_copy(char *dst, size_t dst_cap, const char *src);

void scry_clock_init(uint64_t initial_virtual_ns, bool frozen);
void scry_clock_reset(void);
uint64_t scry_clock_monotonic_ns(void);
uint64_t scry_clock_mach_ticks_to_ns(uint64_t ticks);
uint64_t scry_clock_virtual_ns(void);
uint64_t scry_clock_wall_ns(void);
bool scry_clock_is_frozen(void);
bool scry_clock_is_virtual_active(void);
void scry_clock_freeze(uint64_t time_ns, bool has_time);
void scry_clock_resume(void);
int scry_clock_step_ns(int64_t delta_ns);
uint64_t scry_clock_timer_add(
    uint64_t delay_ns,
    uint64_t interval_ns,
    bool repeats,
    ScryProbeTimerFn fn,
    void *ctx
);
bool scry_clock_timer_cancel(uint64_t timer_id);
bool scry_clock_timer_pop_due(uint64_t deadline, uint64_t *id, ScryProbeTimerFn *fn, void **ctx);
bool scry_clock_timer_pop_next(
    uint64_t *timer_id_out,
    uint64_t *fire_ns_out,
    ScryProbeTimerFn *fn_out,
    void **ctx_out
);
size_t scry_clock_timer_count(void);
bool scry_clock_next_fire_ns(uint64_t *fire_ns_out);

int scry_sandbox_policy_init(
    ScrySandboxPolicy *policy,
    ScrySandboxMode mode,
    uint32_t flags,
    const char *control_socket,
    const char *evidence_dir,
    const char *world_map_str
);
void scry_sandbox_policy_destroy(ScrySandboxPolicy *policy);
ScryPolicyDecision scry_sandbox_eval_unix_connect(const ScrySandboxPolicy *policy, const char *path);
ScryPolicyDecision scry_sandbox_eval_inet_connect(const ScrySandboxPolicy *policy, const char *addr_desc);
ScryPolicyDecision scry_sandbox_eval_effect(
    const ScrySandboxPolicy *policy,
    const char *category,
    const char *target
);
bool scry_sandbox_validate_out_path(
    const ScrySandboxPolicy *policy,
    const char *path,
    char *resolved_out,
    size_t resolved_cap,
    char *err_out,
    size_t err_cap
);

int scry_sandbox_global_configure(
    ScrySandboxMode mode,
    uint32_t flags,
    const char *control_socket,
    const char *evidence_dir,
    const char *world_map_str
);
void scry_sandbox_global_reset(void);
ScrySandboxMode scry_sandbox_global_mode(void);
uint32_t scry_sandbox_global_flags(void);
ScryPolicyDecision scry_sandbox_global_eval_unix_connect(const char *path);
ScryPolicyDecision scry_sandbox_global_eval_inet_connect(const char *addr_desc);
ScryPolicyDecision scry_sandbox_global_eval_effect(const char *category, const char *target);
bool scry_sandbox_global_validate_out_path(
    const char *path,
    char *resolved_out,
    size_t resolved_cap,
    char *err_out,
    size_t err_cap
);

void scry_ring_init(size_t event_cap, size_t finding_cap);
void scry_ring_destroy(void);
void scry_ring_set_emitter(ScryRingEmitFn fn, void *ctx);
uint32_t scry_ring_generation(void);
uint32_t scry_ring_bump_generation(void);
uint64_t scry_ring_current_seq(void);
uint64_t scry_ring_next_action_id(void);
uint64_t scry_ring_push_event(
    uint64_t action_id,
    uint64_t parent_seq,
    const char *kind,
    const char *target_id,
    const char *detail,
    const char *source_loc
);
int scry_ring_push_finding(const ScryFinding *finding);
uint64_t scry_ring_dropped_events(void);
uint64_t scry_ring_dropped_findings(void);
uint64_t scry_ring_total_events(void);
uint64_t scry_ring_total_findings(void);
uint64_t scry_ring_defect_count(ScryDefectCode code);
json_t *scry_json_from_event(const ScryEvent *ev);
json_t *scry_json_from_finding(const ScryFinding *f);
json_t *scry_json_from_fidelity(const ScryFidelityLedger *ledger);
json_t *scry_ring_findings_json_range(uint64_t start_seq, uint64_t end_seq, uint64_t action_id);
json_t *scry_ring_events_json_range(uint64_t start_seq, uint64_t end_seq, uint64_t action_id);
char *scry_ipc_encode_line(json_t *obj, size_t *len_out);
char *scry_ipc_encode_reply(int64_t id, uint64_t action_id, const char *code, const char *message,
                            json_t *data_borrowed, size_t *len_out);
int scry_ipc_parse_request(
    const char *line,
    size_t len,
    int64_t *id_out,
    uint64_t *action_id_out,
    char *op_out,
    size_t op_cap,
    json_t **params_out,
    char *err_out,
    size_t err_cap
);

int scry_ipc_start(
    const char *socket_path,
    const char *auth_token,
    json_t *hello_payload,
    ScryIpcRequestFn on_request,
    void *ctx
);
void scry_ipc_stop(void);
bool scry_ipc_is_connected(void);
int scry_ipc_send_line(const char *line, size_t len);
int scry_ipc_send_response_line(const char *line, size_t len);
int scry_ipc_send_reply(int64_t req_id, uint64_t action_id, const char *code, const char *message, json_t *data_steal);
int scry_ipc_send_ok(int64_t req_id, uint64_t action_id, json_t *data_steal);
int scry_ipc_send_error(int64_t req_id, uint64_t action_id, const char *error_msg);
uint64_t scry_ipc_dropped_frames(void);

void scry_sandbox_hooks_install(void);
bool scry_sandbox_hooks_has_posix_interpose(void);

#ifdef __OBJC__
@class NSView, NSWindow;
void scry_exchange_method(Class cls, SEL selector, SEL replacement);
void scry_instrument_identify(NSView *view);
void scry_instrument_first_tree(void);
void scry_driver_note_sender(id sender, id target);
void scry_driver_commit(void);
NSString *scry_capture_film_frame(NSWindow *window, NSString *directory, json_t *frames, BOOL mid);
NSArray<NSWindow *> *scry_driver_windows(void);
BOOL scry_driver_status_window(NSWindow *window);
#endif
uint64_t scry_instrument_image_revision(void);
void scry_instrument_install(uint32_t stall_threshold_ms);
void scry_instrument_stop(void);
void scry_instrument_watchdog_pause(void);
void scry_instrument_watchdog_resume(void);
void scry_instrument_register_activity(uint64_t activity_id, uint64_t action_id);
uint64_t scry_instrument_causal_action(void);
void scry_instrument_set_active_action(uint64_t action_id);
void scry_instrument_begin_action(uint64_t action_id);
uint64_t scry_instrument_active_action(void);
json_t *scry_instrument_collect_metrics(bool reset_deltas);
json_t *scry_instrument_snapshot_ivars(void);
json_t *scry_instrument_diff_ivars(json_t *before, json_t *after);

json_t *scry_capture_perform(json_t *params, char *err_out, size_t err_cap);

void scry_driver_init(bool offscreen_windows);
void scry_driver_stop(void);
void scry_driver_handle_request(int64_t req_id, uint64_t action_id, const char *op, json_t *params);
void scry_driver_notify_modal_entered(void *window_ptr);
void scry_driver_notify_modal_exited(void *window_ptr);
double scry_driver_backing_scale(void);
const char *scry_driver_bundle_id(void);

#ifdef __cplusplus
}
#endif

#endif
