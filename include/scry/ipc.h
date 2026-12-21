#ifndef SCRY_IPC_H
#define SCRY_IPC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "contracts.h"

#define SCRY_IPC_PROTOCOL_NAME "scry-ipc"
#define SCRY_PROBE_PROTOCOL_NAME "scry-probe"
#define SCRY_CHECK_FORMAT_NAME "scry-check"

#define SCRY_ENV_STATE_DIR "SCRY_STATE_DIR"
#define SCRY_ENV_SOCKET "SCRY_SOCKET"
#define SCRY_ENV_PROBE_SOCKET "SCRY_PROBE_SOCKET"
#define SCRY_ENV_WORLD_MAP "SCRY_WORLD_MAP"
#define SCRY_ENV_SANDBOX_MODE "SCRY_SANDBOX_MODE"
#define SCRY_ENV_PROBE_DYLIB "SCRY_PROBE_DYLIB"
#define SCRY_ENV_DAEMON_BIN "SCRY_DAEMON_BIN"
#define SCRY_ENV_SESSION_TTL_MS "SCRY_SESSION_TTL_MS"
#define SCRY_ENV_HANDSHAKE_TIMEOUT_MS "SCRY_HANDSHAKE_TIMEOUT_MS"
#define SCRY_ENV_DOCTOR_NO_FRAMEWORKS "SCRY_DOCTOR_NO_FRAMEWORKS"
#define SCRY_ENV_PROBE_EVIDENCE_DIR "SCRY_PROBE_EVIDENCE_DIR"
#define SCRY_ENV_SESSION "SCRY_SESSION"
#define SCRY_ENV_GLASS_BIN "SCRY_GLASS_BIN"
#define SCRY_ENV_VM_BIN "SCRY_VM_BIN"
#define SCRY_ENV_VM_SOCKET "SCRY_VM_SOCKET"
#define SCRY_ENV_ALLOW_DIRECT_GLASS_MOCK "SCRY_ALLOW_DIRECT_GLASS_MOCK"
#define SCRY_ENV_ALLOW_MOCK_GLASS_HOST "SCRY_ALLOW_MOCK_GLASS_HOST"
#define SCRY_PROBE_DYLIB_NONE "none"

#define SCRY_DEFAULT_SESSION_NAME "default"
#define SCRY_DEFAULT_SESSION_TTL_MS 1800000ULL
#define SCRY_DEFAULT_HANDSHAKE_TIMEOUT_MS 5000
#define SCRY_MAX_LINE_BYTES (4u * 1024u * 1024u)
#define SCRY_MAX_RECEIPT_LINES 39u
#define SCRY_MAX_LOCATOR 256
#define SCRY_MAX_ROLE 64
#define SCRY_MAX_IVAR 64
#define SCRY_MAX_REF 32
#define SCRY_SUN_PATH_SAFE_MAX 96

#define SCRY_PROBE_OP_PING "ping"
#define SCRY_PROBE_OP_SEE "see"
#define SCRY_PROBE_OP_LOOK "look"
#define SCRY_PROBE_OP_FILM "film"
#define SCRY_PROBE_OP_CLICK "click"
#define SCRY_PROBE_OP_DOWN "down"
#define SCRY_PROBE_OP_UP "up"
#define SCRY_PROBE_OP_HOVER "hover"
#define SCRY_PROBE_OP_PRESS "press"
#define SCRY_PROBE_OP_TYPE "type"
#define SCRY_PROBE_OP_DRAG "drag"
#define SCRY_PROBE_OP_SCROLL "scroll"
#define SCRY_PROBE_OP_RESIZE "resize"
#define SCRY_PROBE_OP_MODAL "modal"
#define SCRY_PROBE_OP_CLOCK "clock"
#define SCRY_PROBE_OP_METRICS "metrics"
#define SCRY_PROBE_OP_QUIT "quit"

typedef struct {
    char ref[SCRY_MAX_REF];
    char parent_ref[SCRY_MAX_REF];
    uint32_t generation;
    int64_t window_number;
    char semantic_locator[SCRY_MAX_LOCATOR];
    char role[SCRY_MAX_ROLE];
    char class_name[SCRY_MAX_ROLE];
    char title[SCRY_MAX_TEXT];
    char identifier[SCRY_MAX_ID];
    char object_id[SCRY_MAX_ID];
    char value[SCRY_MAX_TEXT];
    char tooltip[SCRY_MAX_TEXT];
    char owning_ivar[SCRY_MAX_IVAR];
    char source_loc[SCRY_MAX_ID];
    ScryRect frame_pt;
    ScryRect clip_frame;
    double font_size_pt;
    double corner_radius_pt;
    double rasterization_scale;
    double text_extent_h_pt;
    bool clips_to_bounds;
    bool is_text;
    bool is_truncated;
    bool is_hairline;
    bool is_container;
    bool is_selected;
    bool layer_rasterizes;
    bool enabled;
    bool visible;
    bool focused;
    bool occluded;
} ScryElementSnapshot;

typedef struct {
    char path[SCRY_MAX_PATH];
    char format[16];
    uint32_t width;
    uint32_t height;
    uint32_t stride_bytes;
    uint64_t image_rev;
    double backing_scale;
    uint64_t capture_ns;
    uint64_t display_time_ns;
} ScryFrameArtifact;

typedef struct {
    double oklab_delta_e;
    double local_ssim;
    double changed_pixel_ratio;
    double flash_score;
    double flow_dx;
    double flow_dy;
    bool computed_by_core;
    bool perceptual_valid;
    bool flow_valid;
} ScryDiffMetrics;

typedef struct {
    void *ctx;
    int (*analyze_action)(
        void *ctx,
        uint64_t action_id,
        const ScryEvent *events,
        size_t event_count,
        const ScryFrameView *frames,
        size_t frame_count,
        const ScryElementSnapshot *before_elems,
        size_t before_count,
        const ScryElementSnapshot *after_elems,
        size_t after_count,
        ScryFinding *out_findings,
        size_t max_findings,
        size_t *out_count);
    int (*analyze_frame)(
        void *ctx,
        const ScryFrameView *frame,
        const ScryElementSnapshot *elements,
        size_t element_count,
        ScryFinding *out_findings,
        size_t max_findings,
        size_t *out_count);
    int (*diff_frames)(
        void *ctx,
        const ScryFrameView *frame_a,
        const ScryFrameView *frame_b,
        ScryDiffMetrics *out_metrics);
    int (*compose_evidence)(
        void *ctx,
        const char *kind,
        const char *out_path,
        const ScryFrameView *frames,
        size_t frame_count,
        const ScryRect *roi);
} ScryOracleHooks;

void scry_oracle_register_hooks(const ScryOracleHooks *hooks);
const ScryOracleHooks *scry_oracle_get_hooks(void);
const ScryOracleHooks *scry_oracle_builtin_hooks(void);

const char *scry_ipc_stage_name(ScryStage stage);
const char *scry_stage_host_name(ScryStage stage);
const char *scry_ipc_input_path_name(ScryInputPath path);
const char *scry_ipc_capture_path_name(ScryCapturePath path);
const char *scry_ipc_time_source_name(ScryTimeSource src);
const char *scry_ipc_severity_name(ScrySeverity sev);
const char *scry_defect_name(ScryDefectCode code);
ScryDefectCode scry_defect_from_name(const char *name);
int scry_format_cap_mask(uint32_t mask, char *buf, size_t buf_size);
int scry_format_fidelity_stamp(
    const ScryFidelityLedger *ledger,
    const char *host_override,
    char *buf,
    size_t buf_size);
int scry_build_semantic_locator(
    const ScryElementSnapshot *elem,
    char *out_buf,
    size_t out_size);

uint64_t scry_monotonic_ns(void);
uint64_t scry_fnv1a_64(const void *data, size_t len);
int scry_ipc_mkdir_p(const char *path, mode_t mode);
int scry_ipc_rm_rf(const char *path);
int scry_ipc_resolve_state_dir(const char *override_dir, char *out_dir, size_t out_size);
int scry_ipc_resolve_socket_path(
    const char *state_dir,
    const char *name,
    char *out_sock_path,
    size_t out_size,
    char *out_link_path,
    size_t link_size);
void scry_ipc_cleanup_socket(const char *sock_path, const char *link_path);
int scry_ipc_listen_unix(const char *sock_path, int backlog);
int scry_ipc_connect_unix(const char *sock_path, int timeout_ms);
int scry_ipc_write_line(int fd, const char *json_line, size_t len);
ssize_t scry_ipc_read_line(int fd, char **out_buf, size_t max_bytes, int timeout_ms);

#endif
