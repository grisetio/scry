#ifndef SCRY_GLASS_INTERNAL_H
#define SCRY_GLASS_INTERNAL_H

#include <jansson.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "scry/glass.h"
#include "scry/glass_engine.h"
#include "scry/glass_host.h"

#define SCRY_GLASS_ERR_INVALID_REQUEST "INVALID_REQUEST"
#define SCRY_GLASS_MAX_ELEMENTS 4096u
#define SCRY_GLASS_MAX_DEPTH 48u
#define SCRY_GLASS_PROBE_TIMEOUT_MS 5000
#define SCRY_GLASS_IO_TIMEOUT_MS 5000
#define SCRY_GLASS_AX_TIMEOUT_S 0.5f
#define SCRY_GLASS_BASE64_PNG_LIMIT (((SCRY_MAX_LINE_BYTES - 65536u) / 4u) * 3u)
#define SCRY_GLASS_ARTIFACT_CHUNK_BYTES 262144u
#define SCRY_GLASS_MODE_TEXT_CAP 32u

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
} ScryGlassLineBuf;

typedef void (*ScryGlassFrameSink)(void *ctx, const char *line, size_t len);

typedef struct {
    int listen_fd;
    int fd;
    bool listen_mode;
    bool owns_socket_path;
    char socket_path[SCRY_MAX_PATH];
    pid_t peer_pid;
    json_t *hello;
    int64_t next_id;
    uint64_t active_action_id;
    uint32_t generation;
    bool ca_commits_observed;
    bool schedule_observed;
    bool modals_observed;
    uint64_t frames_forwarded;
    uint64_t frames_rejected;
    uint64_t stale_replies;
    uint64_t sink_dropped_frames;
    uint64_t probe_dropped_frames;
    char expect_sandbox[SCRY_GLASS_MODE_TEXT_CAP];
    char sandbox_mode[SCRY_GLASS_MODE_TEXT_CAP];
    bool sandbox_enforced;
    bool posix_interpose;
    ScryGlassLineBuf line;
    ScryGlassFrameSink sink;
    void *sink_ctx;
} ScryGlassProbeBridge;

typedef struct {
    char ref[SCRY_MAX_REF];
    char role[SCRY_MAX_ROLE];
    char locator[SCRY_MAX_LOCATOR];
    ScryRect frame_global;
    void *ax_element;
} ScryGlassRefEntry;

typedef enum {
    SCRY_GLASS_TAP_IDLE = 0,
    SCRY_GLASS_TAP_STARTING = 1,
    SCRY_GLASS_TAP_READY = 2,
    SCRY_GLASS_TAP_FAILED = 3
} ScryGlassTapStartState;

typedef void (*ScryGlassTickHook)(void);

typedef struct {
    ScryGlassMode mode;
    ScryGlassAttachMode attach_mode;
    ScryGlassTccState tcc;
    ScryGlassLease lease;
    pthread_mutex_t lease_mutex;
    bool opt_in_host_lease;
    uint64_t lease_ttl_ms;
    char lease_owner[SCRY_MAX_ID];
    pid_t target_pid;
    pid_t bound_pid;
    char bundle_id[SCRY_MAX_ID];
    char bundle_buf[SCRY_MAX_ID];
    char evidence_dir[SCRY_MAX_PATH];
    int evidence_dir_fd;
    char probe_socket[SCRY_MAX_PATH];
    char probe_dir[SCRY_MAX_PATH];
    char probe_startup_error[SCRY_MAX_TEXT];
    bool hv_vmm_present;
    bool vsock_transport;
    bool include_base64;
    double backing_scale;
    uint32_t nominal_hz;
    double refresh_hz;
    uint32_t display_id;
    ScryRect capture_rect;
    bool capture_rect_valid;
    uint64_t image_rev;
    uint32_t generation;
    uint64_t active_action_id;
    ScryGlassRefEntry *refs;
    size_t ref_count;
    bool see_popover;
    bool see_statusbar;
    bool see_modal;
    bool virtual_time;
    ScryGlassFidelityInput evidence;
    ScryGlassProbeBridge bridge;
    bool embedded_host;
    bool session_greybox;
    char sandbox_mode[SCRY_GLASS_MODE_TEXT_CAP];
    char bound_binary[SCRY_MAX_PATH];
    uint64_t bound_start_sec;
    uint64_t bound_start_usec;
    bool target_lost;
    _Atomic uint64_t grant_expires_ns;
    atomic_bool stop;
    atomic_bool cancelled;
    int wake_fds[2];
    int session_cancel_fd;
    pthread_mutex_t term_mutex;
    char termination_code[64];
    char termination_msg[SCRY_MAX_TEXT];
    atomic_bool cancel_gesture;
    atomic_bool pause_pending;
    atomic_uint_fast64_t synthetic_seen;
    atomic_uint_fast64_t human_seen;
    atomic_uint_fast64_t tap_disabled_count;
    atomic_uint_fast64_t artifact_seq;
    void *hid_source;
    pthread_mutex_t hid_lock;
    uint32_t hid_buttons;
    uint32_t hid_modifiers;
    pthread_mutex_t tap_lock;
    void *tap_port;
    _Atomic(void *) tap_loop;
    pthread_t tap_thread;
    bool tap_thread_live;
    atomic_bool tap_stop;
    pthread_mutex_t tap_start_mu;
    pthread_cond_t tap_start_cv;
    ScryGlassTapStartState tap_start_state;
    uint64_t tap_events_of_interest;
    bool tap_keyboard_verified;
    bool tap_running;
    char tap_error[SCRY_MAX_TEXT];
    int client_fd;
    ScryGlassTickHook tick_hook;
} ScryGlassDaemon;

uint64_t scry_glass_now_monotonic_ns(void);
uint64_t scry_glass_now_uptime_ns(void);
uint64_t scry_glass_mach_ticks_to_ns(uint64_t ticks);
int scry_glass_set_error(char *code, size_t code_cap, char *msg, size_t msg_cap, const char *code_value, const char *fmt, ...)
    __attribute__((format(printf, 6, 7)));
json_t *scry_glass_ledger_json(const ScryFidelityLedger *ledger);
json_t *scry_glass_cap_names_json(uint32_t mask);
int scry_glass_ensure_dir(const char *path);
int scry_glass_write_file_atomic(const char *path, const void *bytes, size_t len);
int scry_glass_write_file_atomic_at(int dirfd, const char *name, const void *bytes, size_t len);
int scry_glass_open_private_dir_at(int dirfd, const char *name, bool create);
int scry_glass_open_evidence_dir(const char *path, char *err, size_t err_cap);
int scry_glass_manifest_write_at(const ScryGlassFilmManifest *manifest, int dirfd, const char *name);

void scry_glass_linebuf_free(ScryGlassLineBuf *lb);
int scry_glass_linebuf_take(ScryGlassLineBuf *lb, char **line_out, size_t *len_out);
int scry_glass_linebuf_fill(int fd, ScryGlassLineBuf *lb, size_t max_bytes);
int scry_glass_read_line(int fd, ScryGlassLineBuf *lb, size_t max_bytes, int timeout_ms, char **line_out, size_t *len_out);
int scry_glass_peek_line(int fd, size_t max_bytes, char **line_out, size_t *len_out);
int scry_glass_consume_bytes(int fd, size_t len);
int scry_glass_write_all(int fd, const char *bytes, size_t len, int timeout_ms);
int scry_glass_peer_check(int fd, pid_t *peer_pid_out);
int scry_glass_listen_unix(const char *path, char *err, size_t err_cap);

void scry_glass_bridge_init(ScryGlassProbeBridge *bridge);
void scry_glass_bridge_expect_sandbox(ScryGlassProbeBridge *bridge, const char *sandbox_mode);
int scry_glass_bridge_listen(ScryGlassProbeBridge *bridge, const char *path, char *err, size_t err_cap);
int scry_glass_bridge_connect(ScryGlassProbeBridge *bridge, const char *path, pid_t expected_pid, int timeout_ms, char *err, size_t err_cap);
int scry_glass_bridge_service(ScryGlassProbeBridge *bridge, pid_t expected_pid, int timeout_ms, int cancel_wake_fd, char *err, size_t err_cap);
bool scry_glass_bridge_connected(const ScryGlassProbeBridge *bridge);
json_t *scry_glass_bridge_call(
    ScryGlassProbeBridge *bridge,
    const char *op,
    json_t *params,
    uint64_t action_id,
    int timeout_ms,
    int cancel_wake_fd,
    char *code,
    size_t code_cap,
    char *msg,
    size_t msg_cap
);
int scry_glass_bridge_drain(ScryGlassProbeBridge *bridge);
void scry_glass_bridge_disconnect(ScryGlassProbeBridge *bridge);
void scry_glass_bridge_close(ScryGlassProbeBridge *bridge);
json_t *scry_glass_bridge_status_json(const ScryGlassProbeBridge *bridge);

bool scry_glass_session_gate(ScryGlassDaemon *d, char *code, size_t code_cap, char *msg, size_t msg_cap);
int scry_glass_daemon_cancel_fd(const ScryGlassDaemon *d);

void scry_glass_tcc_preflight(ScryGlassTccState *tcc);
bool scry_glass_ax_trusted(void);
int scry_glass_hid_init(ScryGlassDaemon *d, char *err, size_t err_cap);
void scry_glass_hid_destroy(ScryGlassDaemon *d);
int scry_glass_tap_start(ScryGlassDaemon *d, char *err, size_t err_cap);
void scry_glass_tap_refresh(ScryGlassDaemon *d);
void scry_glass_tap_stop(ScryGlassDaemon *d);
bool scry_glass_tap_demonstrated(ScryGlassDaemon *d);
void scry_glass_hid_release_held(ScryGlassDaemon *d);
json_t *scry_glass_hid_perform(ScryGlassDaemon *d, const char *op, json_t *params, char *code, size_t code_cap, char *msg, size_t msg_cap);
bool scry_glass_hid_gate(ScryGlassDaemon *d, char *code, size_t code_cap, char *msg, size_t msg_cap);
bool scry_glass_hid_click_global(ScryGlassDaemon *d, double x, double y, char *code, size_t code_cap, char *msg, size_t msg_cap);
bool scry_glass_hid_key_named(ScryGlassDaemon *d, const char *key, char *code, size_t code_cap, char *msg, size_t msg_cap);

pid_t scry_glass_resolve_target(ScryGlassDaemon *d);
bool scry_glass_bound_identity_valid(ScryGlassDaemon *d);
void scry_glass_on_target_pid_change(ScryGlassDaemon *d, pid_t next_pid);
void scry_glass_refs_clear(ScryGlassDaemon *d);
const ScryGlassRefEntry *scry_glass_ref_lookup(const ScryGlassDaemon *d, const char *ref);
json_t *scry_glass_ax_see(ScryGlassDaemon *d, json_t *params, char *code, size_t code_cap, char *msg, size_t msg_cap);
json_t *scry_glass_ax_resize(ScryGlassDaemon *d, json_t *params, char *code, size_t code_cap, char *msg, size_t msg_cap);
int scry_glass_ax_modal_button(
    ScryGlassDaemon *d,
    const char *action,
    const char *ref,
    ScryRect *button_global_out,
    bool *has_button_out,
    char *code,
    size_t code_cap,
    char *msg,
    size_t msg_cap
);
int scry_glass_ax_focus_target(ScryGlassDaemon *d);
pid_t scry_glass_focused_pid(void);
bool scry_glass_verify_point_owner(ScryGlassDaemon *d, double x, double y, char *code, size_t code_cap, char *msg, size_t msg_cap);
bool scry_glass_verify_keyboard_focus(ScryGlassDaemon *d, char *code, size_t code_cap, char *msg, size_t msg_cap);
void scry_glass_check_capture_surfaces(ScryGlassDaemon *d, bool *popover_in_rect, bool *statusbar_in_rect);

void scry_glass_display_query(ScryGlassDaemon *d);
json_t *scry_glass_display_json(const ScryGlassDaemon *d);
void scry_glass_readiness_query(ScryGlassHostReadiness *out, uint32_t display_id);
json_t *scry_glass_readiness_json(const ScryGlassHostReadiness *readiness);
bool scry_glass_availability_gate(ScryGlassDaemon *d, char *code, size_t code_cap, char *msg, size_t msg_cap);
int scry_glass_resolve_capture_rect(ScryGlassDaemon *d);
json_t *scry_glass_look(ScryGlassDaemon *d, json_t *params, char *code, size_t code_cap, char *msg, size_t msg_cap);
json_t *scry_glass_film(ScryGlassDaemon *d, json_t *params, char *code, size_t code_cap, char *msg, size_t msg_cap);
bool scry_glass_emit_artifact_chunks(ScryGlassDaemon *d, const uint8_t *bytes, size_t len, char *artifact_id_out, size_t id_cap);

ScryGlassDaemon *scry_glass_engine_daemon(ScryGlassEngine *eng);
json_t *scry_glass_engine_doctor_json(ScryGlassEngine *eng);
int scry_glass_engine_start_standalone(ScryGlassEngine *eng, char *code, size_t code_cap, char *msg, size_t msg_cap);
int scry_glass_engine_wait_probe(ScryGlassEngine *eng, int timeout_ms, char *err, size_t err_cap);
int scry_glass_engine_serve_standalone(ScryGlassEngine *eng, int client_fd);
void scry_glass_engine_tick(ScryGlassEngine *eng);
void scry_glass_engine_request_stop(ScryGlassEngine *eng);
bool scry_glass_engine_stopping(ScryGlassEngine *eng);
void scry_glass_engine_shutdown_standalone(ScryGlassEngine *eng);

#ifdef __OBJC__
#include <ApplicationServices/ApplicationServices.h>
void scry_glass_ax_set_timeout(AXUIElementRef elem);
#endif

#endif
