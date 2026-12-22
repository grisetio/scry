#ifndef SCRY_GLASS_HOST_H
#define SCRY_GLASS_HOST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "scry/contracts.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SCRY_GLASS_HOST_PROTOCOL_VERSION 1
#ifndef SCRY_APP_VERSION
#define SCRY_APP_VERSION "0.1.0"
#endif
#define SCRY_DEFAULT_BUNDLE_ID "io.griset.scry"
#define SCRY_APP_EXECUTABLE_NAME "ScryApp"

#define SCRY_ENV_GLASS_HOST_SOCKET "SCRY_GLASS_HOST_SOCKET"
#define SCRY_ENV_GLASS_AUTH_TOKEN "SCRY_GLASS_AUTH_TOKEN"
#define SCRY_ENV_APP_BUNDLE "SCRY_APP_BUNDLE"
#define SCRY_ENV_DISABLE_DEFAULT_APP_DISCOVERY "SCRY_DISABLE_DEFAULT_APP_DISCOVERY"

#define SCRY_GLASS_HOST_DEFAULT_TTL_MS 300000ULL
#define SCRY_GLASS_HOST_MAX_TTL_MS 1800000ULL
#define SCRY_GLASS_HOST_AUTH_WAIT_MS 60000ULL

#define SCRY_GLASS_HOST_SUN_PATH_CAP 104u
#define SCRY_GLASS_HOST_PROBE_SUFFIX_BYTES 24u
#define SCRY_GLASS_HOST_PROBE_TOKEN_HEX 12u
#define SCRY_GLASS_HOST_APP_SUPPORT_SUBDIR "Library/Application Support/Scry"
#define SCRY_GLASS_HOST_TEMP_SUBDIR "scry-host"
#define SCRY_GLASS_HOST_SOCKET_NAME "glass-host.sock"
#define SCRY_GLASS_HOST_LOCK_NAME "glass-host.lock"
#define SCRY_GLASS_HOST_PROBE_PARENT "s"
#define SCRY_GLASS_HOST_PROBE_SOCKET_NAME "p.sock"

#define SCRY_GLASS_ERR_HOST_APP_MISSING "HOST_APP_MISSING"
#define SCRY_GLASS_ERR_HOST_NOT_RUNNING "HOST_NOT_RUNNING"
#define SCRY_GLASS_ERR_HOST_INSTALLATION_MISMATCH "HOST_INSTALLATION_MISMATCH"
#define SCRY_GLASS_ERR_HOST_VERSION_MISMATCH "HOST_VERSION_MISMATCH"
#define SCRY_GLASS_ERR_HOST_CALLER_UNTRUSTED "HOST_CALLER_UNTRUSTED"
#define SCRY_GLASS_ERR_HOST_ADHOC_UNTRUSTED "HOST_ADHOC_UNTRUSTED"
#define SCRY_GLASS_ERR_DAEMON_SIGNATURE_MISMATCH "DAEMON_SIGNATURE_MISMATCH"
#define SCRY_GLASS_ERR_HOST_AUTH_REQUIRED "HOST_AUTH_REQUIRED"
#define SCRY_GLASS_ERR_HOST_AUTH_DENIED "HOST_AUTH_DENIED"
#define SCRY_GLASS_ERR_HOST_AUTH_EXPIRED "HOST_AUTH_EXPIRED"
#define SCRY_GLASS_ERR_HOST_AUTH_REVOKED "HOST_AUTH_REVOKED"
#define SCRY_GLASS_ERR_HOST_AUTH_SCOPE_MISMATCH "HOST_AUTH_SCOPE_MISMATCH"
#define SCRY_GLASS_ERR_HOST_TARGET_FORBIDDEN "HOST_TARGET_FORBIDDEN"
#define SCRY_GLASS_ERR_HOST_DISPLAY_UNAVAILABLE "HOST_DISPLAY_UNAVAILABLE"
#define SCRY_GLASS_ERR_HOST_SESSION_LOCKED "HOST_SESSION_LOCKED"
#define SCRY_GLASS_ERR_HOST_DISCONNECTED "HOST_DISCONNECTED"

#define SCRY_PEER_TEAM_ID_CAP 64u

typedef struct {
    pid_t pid;
    uid_t euid;
    int32_t asid;
    uint64_t start_tvsec;
    uint64_t start_tvusec;
    char path[SCRY_MAX_PATH];
    char signing_id[SCRY_MAX_ID];
    char team_id[SCRY_PEER_TEAM_ID_CAP];
    bool has_audit_token;
    bool signature_valid;
    bool is_adhoc;
    bool hardened_runtime;
    bool anchor_apple_generic;
} ScryPeerIdentity;

int scry_peer_inspect_fd(int fd, ScryPeerIdentity *out);
int scry_peer_inspect_self(ScryPeerIdentity *out);
int scry_peer_inspect_path(const char *path, ScryPeerIdentity *out);
bool scry_peer_matches_signed(
    const ScryPeerIdentity *peer,
    const char *expected_signing_id,
    const char *expected_team_id,
    char *reason,
    size_t reason_cap
);
bool scry_peer_fd_satisfies_requirement(int fd, const char *requirement_text, char *reason, size_t reason_cap);
int scry_proc_identity(pid_t pid, char *canon_path, size_t path_cap, uint64_t *start_sec_out, uint64_t *start_usec_out);
bool scry_peer_verify_app_bundle(
    const char *app_bundle_path,
    const char *expected_bundle_id,
    const char *expected_team_id,
    ScryPeerIdentity *out,
    char *reason,
    size_t reason_cap
);

typedef struct {
    bool accessibility;
    bool screen_recording;
    bool post_event;
    bool listen_event;
    bool probed;
    bool display_online;
    bool display_active;
    bool display_asleep;
    uint32_t display_id;
    uint32_t nominal_hz;
    double refresh_hz;
    double backing_scale;
    bool gui_available;
    bool on_console;
    bool login_done;
    bool uid_matches;
    int screen_locked;
} ScryGlassHostReadiness;

typedef enum {
    SCRY_READINESS_TCC_NOT_PROBED = 1u << 0,
    SCRY_READINESS_ACCESSIBILITY = 1u << 1,
    SCRY_READINESS_SCREEN_RECORDING = 1u << 2,
    SCRY_READINESS_POST_EVENT = 1u << 3,
    SCRY_READINESS_LISTEN_EVENT = 1u << 4,
    SCRY_READINESS_DISPLAY_OFFLINE = 1u << 5,
    SCRY_READINESS_DISPLAY_INACTIVE = 1u << 6,
    SCRY_READINESS_DISPLAY_ASLEEP = 1u << 7,
    SCRY_READINESS_NO_GUI_SESSION = 1u << 8,
    SCRY_READINESS_OFF_CONSOLE = 1u << 9,
    SCRY_READINESS_LOGIN_INCOMPLETE = 1u << 10,
    SCRY_READINESS_UID_MISMATCH = 1u << 11,
    SCRY_READINESS_SCREEN_LOCKED = 1u << 12
} ScryGlassReadinessBlocker;

#define SCRY_READINESS_PERMISSION_MASK                                                                                  \
    (SCRY_READINESS_TCC_NOT_PROBED | SCRY_READINESS_ACCESSIBILITY | SCRY_READINESS_SCREEN_RECORDING |                  \
     SCRY_READINESS_POST_EVENT | SCRY_READINESS_LISTEN_EVENT)
#define SCRY_READINESS_MAX_BLOCKERS 13u

typedef struct {
    uint32_t bit;
    const char *code;
    const char *dimension;
    const char *message;
} ScryGlassReadinessItem;

typedef struct {
    bool permissions_ready;
    bool availability_ready;
    bool ready;
    bool lock_state_verified;
    const char *screen_locked;
    uint32_t blocker_mask;
    size_t blocker_count;
    ScryGlassReadinessItem blockers[SCRY_READINESS_MAX_BLOCKERS];
    const char *permissions_code;
    const char *permissions_message;
    const char *availability_code;
    const char *availability_message;
    size_t gap_count;
    const char *gaps[2];
} ScryGlassReadinessVerdict;

void scry_glass_readiness_classify(const ScryGlassHostReadiness *in, ScryGlassReadinessVerdict *out);

const char *scry_glass_target_path_forbidden_reason(const char *canon_path, const char *self_path);
const char *scry_glass_target_forbidden_reason(
    pid_t pid,
    pid_t self_pid,
    const char *canon_path,
    const char *self_path,
    const char *bundle_id,
    const char *self_bundle_id
);
bool scry_glass_target_is_forbidden(
    pid_t pid,
    pid_t self_pid,
    const char *canon_path,
    const char *self_path,
    const char *bundle_id,
    const char *self_bundle_id
);

int scry_glass_host_select_dir(const char *home, const char *temp_dir, char *out, size_t out_cap);
int scry_glass_host_default_dir(char *out, size_t out_cap);
int scry_glass_host_resolve_socket(char *out, size_t out_cap);
int scry_glass_host_resolve_lock(char *out, size_t out_cap);
int scry_glass_host_ensure_private_dir(const char *dir, char *err, size_t err_cap);
int scry_glass_host_create_probe_dir(
    const char *runtime_dir,
    char *dir_out,
    size_t dir_cap,
    char *socket_out,
    size_t socket_cap,
    char *err,
    size_t err_cap
);
int scry_glass_host_cleanup_probe_dir(const char *dir, const char *socket_path);

bool scry_glass_sandbox_hello_matches(
    const char *requested_sandbox_mode,
    const char *hello_sandbox,
    bool hello_posix_interpose,
    char *err,
    size_t err_cap
);
bool scry_glass_sandbox_mode_requires_probe(const char *requested_sandbox_mode);
bool scry_glass_embedded_op_allowed(const char *op);

#ifdef __cplusplus
}
#endif

#endif
