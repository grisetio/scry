#ifndef SCRY_GLASS_H
#define SCRY_GLASS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "scry/contracts.h"
#include "scry/ipc.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SCRY_GLASS_ABI_VERSION 1u
#define SCRY_GLASS_PROTOCOL_NAME SCRY_PROBE_PROTOCOL_NAME
#define SCRY_VM_PROTOCOL_NAME "scry-vm"

#define SCRY_ENV_GLASS_SOCKET "SCRY_GLASS_SOCKET"
#define SCRY_ENV_VM_SOCKET "SCRY_VM_SOCKET"
#define SCRY_ENV_VM_IMAGE_DIR "SCRY_VM_IMAGE_DIR"
#define SCRY_ENV_GLASS_STATE_DIR "SCRY_GLASS_STATE_DIR"
#define SCRY_ENV_GLASS_EVIDENCE_DIR "SCRY_GLASS_EVIDENCE_DIR"
#define SCRY_ENV_GLASS_ALLOW_TEST_LOCK "SCRY_GLASS_ALLOW_TEST_LOCK"

#define SCRY_VM_MAX_CONCURRENT_MACOS 2u
#define SCRY_VM_DEFAULT_VSOCK_PORT 55100u
#define SCRY_VM_MIN_CPUS 2u
#define SCRY_VM_MIN_MEMORY_BYTES (4ULL * 1024ULL * 1024ULL * 1024ULL)
#define SCRY_VM_MEMORY_ALIGN_BYTES (1024ULL * 1024ULL)

#define SCRY_GLASS_EVENT_SOURCE_MAGIC ((int64_t)0x53435259474C4153LL)
#define SCRY_GLASS_DEFAULT_LEASE_TTL_MS 300000ULL
#define SCRY_GLASS_MAX_BURST_FRAMES 240u
#define SCRY_GLASS_MAX_ARTIFACT_BYTES (32u * 1024u * 1024u)
#define SCRY_GLASS_CAP_ALL (((uint32_t)SCRY_CAP_PROMOTION_120HZ << 1) - 1u)
#define SCRY_GLASS_CAP_BLACKBOX_CEILING_60 \
    (SCRY_CAP_GEOMETRY | SCRY_CAP_SEMANTICS | SCRY_CAP_LAYER_PIXELS | \
     SCRY_CAP_COMPOSITED_GLASS | SCRY_CAP_LIVE_BACKDROP | SCRY_CAP_HID_ROUTING | \
     SCRY_CAP_REAL_POPOVER | SCRY_CAP_STATUSBAR | SCRY_CAP_MODALS)
#define SCRY_GLASS_CAP_BLACKBOX_CEILING_120 \
    (SCRY_GLASS_CAP_BLACKBOX_CEILING_60 | SCRY_CAP_PROMOTION_120HZ)

#define SCRY_GLASS_ERR_TCC_DENIED "TCC_PREFLIGHT_DENIED"
#define SCRY_GLASS_ERR_HOST_LEASE_REQUIRED "HOST_LEASE_REQUIRED"
#define SCRY_GLASS_ERR_HOST_LEASE_BUSY "HOST_LEASE_BUSY"
#define SCRY_GLASS_ERR_HOST_LEASE_EXPIRED "HOST_LEASE_EXPIRED"
#define SCRY_GLASS_ERR_HOST_LEASE_PAUSED "HOST_LEASE_PAUSED_HUMAN_INPUT"
#define SCRY_GLASS_ERR_HOST_LEASE_OWNER "HOST_LEASE_OWNER_MISMATCH"
#define SCRY_GLASS_ERR_TARGET_MISSING "TARGET_NOT_FOUND"
#define SCRY_GLASS_ERR_TARGET_STALE "STALE_TARGET"
#define SCRY_GLASS_ERR_PROBE_BRIDGE "PROBE_BRIDGE_ERROR"
#define SCRY_GLASS_ERR_CAPTURE_FAILED "CAPTURE_FAILED"
#define SCRY_GLASS_ERR_HID_FAILED "HID_INPUT_FAILED"
#define SCRY_GLASS_ERR_UNSUPPORTED "UNSUPPORTED_OPERATION"
#define SCRY_GLASS_ERR_INVALID_ARG "INVALID_ARGUMENT"
#define SCRY_GLASS_ERR_CANCELLED "SESSION_CANCELLED"

#define SCRY_VM_ERR_CONCURRENCY_LIMIT "VM_CONCURRENCY_LIMIT"
#define SCRY_VM_ERR_UNSUPPORTED "VM_UNSUPPORTED"
#define SCRY_VM_ERR_ENTITLEMENT "VM_ENTITLEMENT_MISSING"
#define SCRY_VM_ERR_IMAGE_MISSING "VM_IMAGE_MISSING"
#define SCRY_VM_ERR_CLONE_FAILED "VM_CLONE_FAILED"
#define SCRY_VM_ERR_STATE_ERROR "VM_STATE_ERROR"
#define SCRY_VM_ERR_VSOCK_ERROR "VSOCK_TRANSPORT_ERROR"
#define SCRY_VM_ERR_CONFIG_INVALID "VM_CONFIG_INVALID"
#define SCRY_VM_ERR_NOT_FOUND "VM_NOT_FOUND"
#define SCRY_VM_ERR_ARTIFACT_INVALID "VM_ARTIFACT_INVALID"

typedef enum {
    SCRY_GLASS_MODE_VM_GUEST = 0,
    SCRY_GLASS_MODE_HOST_LEASE = 1
} ScryGlassMode;

typedef enum {
    SCRY_GLASS_ATTACH_BLACKBOX = 0,
    SCRY_GLASS_ATTACH_GREYBOX = 1
} ScryGlassAttachMode;

typedef enum {
    SCRY_TCC_NONE = 0,
    SCRY_TCC_ACCESSIBILITY = 1u << 0,
    SCRY_TCC_POST_EVENT = 1u << 1,
    SCRY_TCC_SCREEN_RECORDING = 1u << 2,
    SCRY_TCC_LISTEN_EVENT = 1u << 3
} ScryGlassTccFlags;

typedef struct {
    bool screen_recording;
    bool post_event;
    bool listen_event;
    bool accessibility;
    bool probed;
} ScryGlassTccState;

typedef enum {
    SCRY_LEASE_RELEASED = 0,
    SCRY_LEASE_ACTIVE = 1,
    SCRY_LEASE_PAUSED_HUMAN_INPUT = 2,
    SCRY_LEASE_EXPIRED = 3
} ScryGlassLeaseState;

typedef enum {
    SCRY_LEASE_PAUSE_NONE = 0,
    SCRY_LEASE_PAUSE_HUMAN_HID = 1,
    SCRY_LEASE_PAUSE_TAP_DISABLED = 2,
    SCRY_LEASE_PAUSE_TAP_COVERAGE_LOST = 3
} ScryGlassPauseReason;

typedef struct {
    ScryGlassLeaseState state;
    ScryGlassPauseReason pause_reason;
    char owner_id[SCRY_MAX_ID];
    char lock_path[SCRY_MAX_PATH];
    int lock_fd;
    uint64_t acquired_ns;
    uint64_t ttl_ns;
    uint64_t expires_ns;
    uint64_t paused_ns;
    uint64_t last_human_input_ns;
    uint64_t human_event_count;
    uint64_t synthetic_event_count;
    uint32_t held_buttons_mask;
    uint32_t held_modifiers_mask;
    bool explicit_opt_in;
    bool tap_active;
    bool tap_keyboard_covered;
} ScryGlassLease;

typedef struct {
    ScryGlassMode mode;
    ScryGlassAttachMode attach_mode;
    ScryGlassTccState tcc;
    ScryTimeSource time_source;
    bool ax_geometry_observed;
    bool ax_semantics_observed;
    bool hid_routing_observed;
    bool layer_pixels_observed;
    bool composited_glass_observed;
    bool live_backdrop_observed;
    bool real_popover_observed;
    bool statusbar_observed;
    bool modals_observed;
    bool promotion_120hz_measured;
    bool probe_connected;
    bool probe_ca_commits_observed;
    bool probe_schedule_observed;
    double backing_scale;
    uint32_t nominal_hz;
} ScryGlassFidelityInput;

typedef struct {
    uint32_t frame_index;
    uint32_t width;
    uint32_t height;
    uint32_t stride_bytes;
    double backing_scale;
    uint32_t nominal_hz;
    uint64_t capture_ns;
    uint64_t display_time_ns;
    uint64_t image_rev;
    char path[SCRY_MAX_PATH];
} ScryGlassFrameRecord;

typedef struct {
    uint64_t action_id;
    uint32_t nominal_hz;
    double backing_scale;
    uint32_t frame_count;
    uint32_t dropped_frames;
    bool continuous;
    bool promotion_120hz_measured;
    double median_interval_ms;
    ScryGlassFrameRecord *frames;
} ScryGlassFilmManifest;

typedef enum {
    SCRY_VM_STOPPED = 0,
    SCRY_VM_BOOTING = 1,
    SCRY_VM_RESTORING = 2,
    SCRY_VM_RUNNING = 3,
    SCRY_VM_PAUSING = 4,
    SCRY_VM_PAUSED = 5,
    SCRY_VM_SAVING = 6,
    SCRY_VM_STOPPING = 7,
    SCRY_VM_CRASHED = 8
} ScryVmState;

typedef struct {
    char session_id[SCRY_MAX_ID];
    char golden_dir[SCRY_MAX_PATH];
    char session_dir[SCRY_MAX_PATH];
    char snapshot_dir[SCRY_MAX_PATH];
    uint32_t cpu_count;
    uint64_t memory_bytes;
    uint32_t display_width_px;
    uint32_t display_height_px;
    uint32_t display_ppi;
    uint32_t vsock_port;
    uint64_t ttl_ms;
    bool prefer_warm_restore;
} ScryVmConfig;

typedef struct {
    char host_uuid[SCRY_MAX_ID];
    char macos_build[64];
    char hardware_model_sha256[65];
    char machine_id_sha256[65];
    uint32_t cpu_count;
    uint64_t memory_bytes;
    uint32_t display_width_px;
    uint32_t display_height_px;
    uint32_t display_ppi;
    uint64_t saved_unix_s;
} ScryVmWarmMeta;

typedef struct {
    char state_dir[SCRY_MAX_PATH];
    int slot_fds[SCRY_VM_MAX_CONCURRENT_MACOS];
    char slot_sessions[SCRY_VM_MAX_CONCURRENT_MACOS][SCRY_MAX_ID];
    bool slot_held[SCRY_VM_MAX_CONCURRENT_MACOS];
} ScryVmSlotTable;

typedef struct {
    uint64_t bytes_host_to_guest;
    uint64_t bytes_guest_to_host;
    uint64_t frames_host_to_guest;
    uint64_t frames_guest_to_host;
    uint64_t artifacts_materialized;
    uint64_t artifact_errors;
} ScryVsockBridgeStats;

const char *scry_glass_mode_name(ScryGlassMode mode);
const char *scry_glass_attach_mode_name(ScryGlassAttachMode attach_mode);
const char *scry_glass_lease_state_name(ScryGlassLeaseState state);
const char *scry_glass_pause_reason_name(ScryGlassPauseReason reason);
const char *scry_vm_state_name(ScryVmState state);

uint32_t scry_glass_tcc_missing(const ScryGlassTccState *tcc, uint32_t required_mask);
int scry_glass_format_tcc_error(uint32_t missing_mask, char *buf, size_t buf_cap);
uint32_t scry_glass_required_tcc_for_op(ScryGlassMode mode, ScryGlassAttachMode attach_mode, const char *op);

ScryFidelityLedger scry_glass_compute_fidelity(const ScryGlassFidelityInput *input);
uint32_t scry_glass_advertised_caps(ScryGlassMode mode, ScryGlassAttachMode attach_mode, const ScryGlassTccState *tcc, uint32_t nominal_hz);
bool scry_glass_measure_promotion_120hz(const uint64_t *display_times_ns, size_t count, uint32_t nominal_hz, double *median_interval_ms_out);

bool scry_glass_validate_guest_context(bool hv_vmm_present, bool has_vsock_transport);

void scry_glass_lease_init(ScryGlassLease *lease, const char *lock_path);
int scry_glass_lease_acquire(
    ScryGlassLease *lease,
    const char *owner_id,
    bool explicit_opt_in,
    uint64_t now_ns,
    uint64_t ttl_ms,
    char *err_code,
    size_t code_cap,
    char *err_msg,
    size_t msg_cap
);
void scry_glass_lease_set_tap_status(ScryGlassLease *lease, bool active, bool keyboard_covered, uint64_t now_ns);
bool scry_glass_is_synthetic_event(int64_t event_source_user_data, pid_t source_pid, pid_t self_pid);
bool scry_glass_lease_on_hid_event(
    ScryGlassLease *lease,
    int64_t event_source_user_data,
    pid_t source_pid,
    pid_t self_pid,
    uint64_t now_ns
);
void scry_glass_lease_on_tap_disabled(ScryGlassLease *lease, uint64_t now_ns);
void scry_glass_lease_note_synthetic_state(ScryGlassLease *lease, uint32_t held_buttons_mask, uint32_t held_modifiers_mask);
int scry_glass_lease_check_actuation(
    ScryGlassLease *lease,
    const char *owner_id,
    uint64_t now_ns,
    char *err_code,
    size_t code_cap,
    char *err_msg,
    size_t msg_cap
);
int scry_glass_lease_resume(
    ScryGlassLease *lease,
    const char *owner_id,
    uint64_t now_ns,
    uint64_t extend_ttl_ms,
    char *err_code,
    size_t code_cap,
    char *err_msg,
    size_t msg_cap
);
int scry_glass_lease_release(
    ScryGlassLease *lease,
    const char *owner_id,
    char *err_code,
    size_t code_cap,
    char *err_msg,
    size_t msg_cap
);
void scry_glass_lease_force_release(ScryGlassLease *lease);
bool scry_glass_lease_expire_if_due(ScryGlassLease *lease, uint64_t now_ns);
void scry_glass_lease_clamp_expiry(ScryGlassLease *lease, uint64_t max_expires_ns);

int scry_glass_translate_sandbox_mode(const char *daemon_mode, char *probe_mode_out, size_t out_cap);
int scry_glass_translate_world_map_json(
    const char *world_map_json,
    char *probe_map_out,
    size_t out_cap,
    size_t *unsupported_http_count_out,
    char *err_out,
    size_t err_cap
);
int scry_glass_translate_clock_action(const char *daemon_action, char *probe_action_out, size_t out_cap);

int scry_glass_manifest_to_json_string(const ScryGlassFilmManifest *manifest, char **json_out);
int scry_glass_manifest_write_file(const ScryGlassFilmManifest *manifest, const char *path);

int scry_glass_parse_request_line(
    const char *line,
    size_t len,
    int64_t *id_out,
    uint64_t *action_id_out,
    char *op_out,
    size_t op_cap,
    char **params_json_out,
    char *err_code_out,
    size_t code_cap,
    char *err_msg_out,
    size_t msg_cap
);
char *scry_glass_encode_reply_ok(int64_t id, uint64_t action_id, const char *data_json);
char *scry_glass_encode_reply_err(int64_t id, uint64_t action_id, const char *err_code, const char *err_msg);
char *scry_glass_normalize_probe_frame(
    const char *probe_line,
    size_t len,
    uint64_t active_action_id,
    uint32_t generation
);

int scry_vm_validate_config(
    const ScryVmConfig *cfg,
    uint32_t host_min_cpus,
    uint32_t host_max_cpus,
    uint64_t host_min_mem,
    uint64_t host_max_mem,
    char *err_out,
    size_t err_cap
);

int scry_vm_slots_init(ScryVmSlotTable *table, const char *state_dir);
void scry_vm_slots_destroy(ScryVmSlotTable *table);
int scry_vm_slots_acquire(
    ScryVmSlotTable *table,
    const char *session_id,
    uint32_t *slot_index_out,
    char *err_out,
    size_t err_cap
);
int scry_vm_slots_release(ScryVmSlotTable *table, const char *session_id);
uint32_t scry_vm_slots_active_count(const ScryVmSlotTable *table);
uint32_t scry_vm_slots_probe_occupied_count(const char *state_dir);

int scry_vm_clone_session_storage(
    const char *golden_dir,
    const char *session_parent_dir,
    const char *session_id,
    bool include_warm_files,
    char *created_dir_out,
    size_t created_dir_cap,
    char *err_out,
    size_t err_cap
);
int scry_vm_cleanup_session_storage(const char *session_dir);

int scry_vm_warm_meta_write(const ScryVmWarmMeta *meta, const char *path);
int scry_vm_warm_meta_read(const char *path, ScryVmWarmMeta *meta_out);
bool scry_vm_warm_meta_is_compatible(
    const ScryVmWarmMeta *saved,
    const ScryVmWarmMeta *current,
    char *reason_out,
    size_t reason_cap
);

int scry_vsock_bridge_run(
    int host_fd,
    int guest_fd,
    const char *evidence_dir,
    volatile int *stop_flag,
    ScryVsockBridgeStats *stats_out
);

int scry_vsock_bridge_run_ex(
    int host_fd,
    int guest_fd,
    const char *evidence_dir,
    pid_t remap_hello_pid,
    volatile int *stop_flag,
    ScryVsockBridgeStats *stats_out
);

#ifdef __cplusplus
}
#endif

#endif
