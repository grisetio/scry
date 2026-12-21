#ifndef SCRY_WORLD_INTERNAL_H
#define SCRY_WORLD_INTERNAL_H

#include "world.h"

#include "scry/ipc.h"

#include <limits.h>
#include <pthread.h>

#define WORLD_MAX_PATH_SEGMENTS 64
#define WORLD_UPSTREAM_TIMEOUT_NS (30ULL * 1000000000ULL)
#define WORLD_MAX_HTTP_HEADER_BYTES (64u * 1024u)

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} WorldBuf;

typedef enum {
    WORLD_EP_UNIX = 0,
    WORLD_EP_HTTP = 1
} WorldEpKind;

typedef struct {
    WorldEpKind kind;
    char name[SCRY_MAX_ID];
    char logical[SCRY_MAX_PATH];
    char upstream[SCRY_MAX_PATH];
    char bound[SCRY_MAX_PATH];
    char link[SCRY_MAX_PATH];
    int listen_fd;
    uint16_t port;
    uint16_t up_port;
    char up_prefix[SCRY_MAX_PATH];
} WorldEndpoint;

typedef enum {
    WORLD_CONN_READING = 0,
    WORLD_CONN_UPSTREAM = 1,
    WORLD_CONN_PENDING = 2,
    WORLD_CONN_WRITING = 3
} WorldConnState;

typedef struct WorldConn {
    struct WorldConn *next;
    uint64_t id;
    WorldEndpoint *ep;
    int fd;
    WorldConnState st;
    WorldBuf in;
    WorldBuf out;
    size_t out_off;
    bool peer_eof;
    bool dead;
    bool reply_ready;
    bool drop;
    bool timer_armed;
    uint64_t deadline_ns;
    char hold_id[SCRY_MAX_ID];
    char target[SCRY_MAX_TEXT];
    bool close_after_write;
    json_t *req_id;
    json_t *req_v;
    bool req_has_v;
    bool req_jsonrpc;
    json_t *req_params;
    json_t *rule_error;
    char method[16];
    char path[SCRY_MAX_PATH];
    int up_fd;
    bool up_connecting;
    WorldBuf up_out;
    size_t up_off;
    WorldBuf up_in;
    uint64_t up_deadline_mono;
    bool up_eof;
    char cache_key[SCRY_MAX_TEXT];
    bool cache_whole;
} WorldConn;

typedef struct {
    char id[SCRY_MAX_ID];
    char target[SCRY_MAX_TEXT];
    bool captured;
} WorldHold;

typedef struct WorldEvent {
    struct WorldEvent *next;
    char *kind;
    char *target;
    char *detail;
    uint64_t virtual_ns;
} WorldEvent;

struct ScryWorld {
    pthread_mutex_t mu;
    pthread_mutex_t cb_mu;
    pthread_t thread;
    bool running;
    bool stopping;
    int wake_r;
    int wake_w;
    char socket_dir[PATH_MAX];
    char state_dir[PATH_MAX];
    char home[PATH_MAX];
    ScryWorldEventFn cb;
    void *cb_ctx;
    WorldEndpoint **eps;
    size_t ep_count;
    size_t ep_cap;
    WorldConn *conns;
    size_t conn_count;
    uint64_t next_conn_id;
    int loop_errno;
    WorldHold *holds;
    size_t hold_count;
    size_t hold_cap;
    char preset[SCRY_MAX_PATH];
    json_t *truth;
    json_t *overrides;
    json_t *proxy_overrides;
    json_t *rules;
    json_t *cache;
    json_t *cache_meta;
    json_t *initial;
    bool frozen;
    uint64_t virtual_ns;
    uint64_t wall_anchor_ns;
    WorldEvent *ev_head;
    WorldEvent *ev_tail;
    uint64_t requests_total;
};

void world_set_err(char *err_buf, size_t err_size, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

void world_emit_locked(ScryWorld *w, const char *kind, const char *target, const char *detail);
void world_flush_events(ScryWorld *w);
void world_wake(ScryWorld *w);
uint64_t world_now_locked(const ScryWorld *w);
void world_release_all_holds_locked(ScryWorld *w, const char *reason);

json_t *world_json_get_path(json_t *root, const char *path);
int world_json_set_path(json_t *root, const char *path, json_t *value_stolen);
int world_json_delete_path(json_t *root, const char *path);
json_t *world_json_merge_patch(const json_t *target, const json_t *patch);
void world_json_deep_merge(json_t *dst, const json_t *src);
json_t *world_parse_scalar(const char *text);

void world_cache_put_locked(ScryWorld *w, const char *key, const json_t *value);
void world_cache_whole_locked(ScryWorld *w);
void world_snapshot_initial_locked(ScryWorld *w);
int world_install_state_locked(ScryWorld *w, const json_t *doc, char *err_buf, size_t err_size);
int world_validate_rules(const json_t *rules, char *err_buf, size_t err_size);
json_t *world_builtin_preset(const char *name);

int world_buf_append(WorldBuf *b, const void *data, size_t n);
void world_buf_consume(WorldBuf *b, size_t n);
void world_buf_reset(WorldBuf *b);
void world_buf_free(WorldBuf *b);

void *world_loop_main(void *arg);
bool world_target_matches(const char *pattern, const WorldEndpoint *ep, const char *target);
size_t world_release_held_conns_locked(ScryWorld *w, const char *hold_id_or_null, const char *reason);
size_t world_fire_due_timers_locked(ScryWorld *w);
bool world_next_timer_locked(const ScryWorld *w, uint64_t *out_deadline_ns, size_t *out_armed);
json_t *world_pending_json_locked(const ScryWorld *w);

#endif
