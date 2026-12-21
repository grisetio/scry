#ifndef SCRY_DAEMON_H
#define SCRY_DAEMON_H

#define _DARWIN_C_SOURCE
#include "scry/ipc.h"
#include "glass_host_client.h"
#include "world.h"
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define EVENT_CAP 4096
#define FINDING_CAP 512
#define FRAME_LIMIT (128u * 1024u * 1024u)
#define NS_PER_MS 1000000ULL
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define COPY(dst, src) copy_text((dst), sizeof(dst), (src))
#define PUT(obj, key, val) json_object_set_new((obj), (key), (val))
#define GET(obj, key) json_object_get((obj), (key))

static inline void trim_utf8(char *text) {
    size_t n = strlen(text);
    if (!n || (unsigned char)text[n - 1] < 128) return;
    size_t i = n - 1;
    while (i && ((unsigned char)text[i] & 192) == 128) i--;
    unsigned char lead = (unsigned char)text[i];
    if (n - i < (lead >= 240 ? 4u : lead >= 224 ? 3u : 2u)) text[i] = 0;
}

static inline void copy_text(char *dst, size_t size, const char *src) {
    snprintf(dst, size, "%s", src);
    trim_utf8(dst);
}

static inline bool eq(const char *a, const char *b) {
    return a && b && strcmp(a, b) == 0;
}

static inline const char *str(json_t *obj, const char *key, const char *fallback) {
    const char *s = json_string_value(GET(obj, key));
    return s ? s : fallback;
}

static inline json_int_t integer(json_t *obj, const char *key, json_int_t fallback) {
    json_t *value = GET(obj, key);
    return json_is_integer(value) ? json_integer_value(value) : fallback;
}

static inline double number(json_t *obj, const char *key, double fallback) {
    json_t *value = GET(obj, key);
    return json_is_number(value) ? json_number_value(value) : fallback;
}

static inline bool flag(json_t *obj, const char *key) {
    return json_is_true(GET(obj, key));
}

typedef struct {
    char *bytes;
    size_t used, capacity;
} Line;

typedef struct {
    ScryElementSnapshot *items;
    size_t count;
    json_t *data, *index;
} Tree;

typedef struct {
    bool active;
    double x, y;
    ScryElementSnapshot element;
} Pointer;

typedef struct {
    uint8_t *bytes, *pixels;
    size_t length;
    ScryFrameView view;
} Image;

typedef enum { SUPPORT_UNKNOWN, SUPPORTED, UNSUPPORTED } Support;

typedef struct {
    pthread_mutex_t lock;
    uint64_t event_count, finding_count, reported;
    ScryEvent events[EVENT_CAP];
    uint64_t durations[EVENT_CAP];
    ScryFinding findings[FINDING_CAP];
    char names[FINDING_CAP][64];
} History;

typedef enum { CLOSED, RUNNING, CRASHED, REAPED } State;

typedef struct Session {
    struct Session *next;
    char *name;
    char dir[SCRY_MAX_PATH], home[SCRY_MAX_PATH], log[SCRY_MAX_PATH];
    char socket[SCRY_MAX_PATH], link[SCRY_MAX_PATH], evidence[SCRY_MAX_PATH];
    char host_probe_socket[SCRY_MAX_PATH];
    char host_termination_code[SCRY_HOST_CODE_CAP], host_termination_msg[SCRY_HOST_MSG_CAP];
    State state;
    pid_t pid;
    int probe, timeout_ms;
    unsigned executing;
    bool isolated, glass_host_owned;
    Line line;
    uint64_t last_activity, next_id, request_id, last_action, image_rev;
    atomic_uint_fast64_t active;
    atomic_uint generation;
    ScryFidelityLedger ledger;
    ScryStage baseline_stage;
    uint32_t advertised;
    Support look, metrics;
    ScryWorld *world;
    History *history;
    Tree bound, live;
    Pointer pointer;
    json_t *options, *hello, *exit_info, *journal, *films, *initial, *host_info;
    json_t *values, *reported_static, *samples;
} Session;

typedef enum { PHASE_IDLE, PHASE_SYNC, PHASE_ASYNC } Phase;

typedef struct {
    Session *s;
    const char *cmd;
    json_t *args, *data, *deltas, *findings, *error, *ledger;
    uint64_t id, start, finding_start;
    uint64_t dispatched, replied;
    json_t *ambient;
    Phase phase;
    char summary[SCRY_MAX_TEXT];
} Action;

extern char state_dir[SCRY_MAX_PATH];
extern volatile sig_atomic_t stopping;
extern uint64_t ttl_ms;

int receive_json(int fd, Line *line, json_t **value);
int listen_owned(const char *socket, const char *link);
int accept_peer(int fd);
int wait_ready(int fd, short events, uint64_t deadline);
uint64_t parse_ms(const char *raw, uint64_t fallback);
bool ensure_parent(const char *path);
bool write_artifact(const char *path, const void *bytes, size_t length);
uint8_t *read_artifact(const char *path, size_t limit, size_t *length);
uint8_t *decode_png(const uint8_t *bytes, size_t length, ScryFrameView *frame);
bool write_png(const char *path, const ScryFrameView *frame);
json_t *read_tail(const char *path);
void reject(Action *a, const char *code, const char *format, ...) __attribute__((format(printf, 3, 4)));
typedef struct {
    bool inspected;
    ScryPeerIdentity peer;
} Caller;

extern ScryPeerIdentity daemon_self;
extern bool daemon_self_known;

json_t *dispatch(json_t *request, const Caller *caller);
json_t *execute(Session *s, const char *cmd, json_t *args, bool record);
bool is_mutation(const char *cmd);
json_t *fidelity(Session *s);
void observe(Session *s, uint32_t mask);
void reconcile_glass_fidelity(Session *s, json_t *fid);
void set_time_source(Session *s, ScryTimeSource src);

Session *session_first(void);
Session *session_find(const char *name);
Session *session_new(const char *name);
void session_free(Session *s);
void session_tick(Session *busy);
void session_shutdown(void);
void session_prune(void);
bool child_exited(Session *s);
bool validate_stage_backend(Action *a, json_t *options);
bool launch_options(Action *a, json_t *options);
bool spawn_target(Action *a);
bool resolve_vmd(char *out);
void terminate_target(Session *s);
bool build_target(Action *a, const char *cmd);
void check_crash(Session *s);
void session_stop(Session *s, State state);
bool session_start(Action *a, json_t *options, json_t *initial);
void lifecycle(Action *a);
json_t *session_status(Session *s);

bool probe_hello(Action *a, int listener);
bool accept_hello(Action *a, json_t *frame);
bool async_frame(Session *s, json_t *frame);
void probe_lost(Session *s);
json_t *probe_call(Action *a, const char *op, json_t *params);
json_t *probe_call_timeout(Action *a, const char *op, json_t *params, int timeout_ms);
json_t *probe_optional(Action *a, const char *op, json_t *params);
void probe_drain(Session *s);
void probe_disconnect(Session *s);
void probe_quit(Session *s);
bool start_world(Action *a, json_t *initial);
void world_command(Action *a);
void world_step(Action *a, json_t *step);
void cached_observations(Action *a);

void world_event(void *ctx, const char *kind, const char *target, const char *detail, uint64_t ns);
void ingest(Session *s, json_t *frame);
void add_finding(Session *s, const ScryFinding *finding, const char *name);
void defect(Action *a, ScryDefectCode code, ScrySeverity level, const ScryElementSnapshot *elem, const char *summary);
void defect_named(Action *a, ScryDefectCode code, ScrySeverity level, const ScryElementSnapshot *elem, const char *summary);
void collect_findings(Action *a, uint64_t from, uint64_t action_id);
void history_command(Action *a);
void analyze(Action *a, const Tree *before, const ScryElementSnapshot *target,
             const ScryFrameView *frames, size_t frame_count);
void analyze_frame(Action *a, const ScryFrameView *frame, int64_t window, bool implicit);
void track_values(Action *a, const Tree *tree);
void record_sample(Session *s, json_t *metrics, uint64_t action_id);
void register_core_hooks(void);
json_t *rect_json(ScryRect rect);
ScryRect parse_rect(json_t *value);

void tree_clear(Tree *tree);
bool refresh(Action *a, bool bind);
bool tree_changed(const Tree *a, const Tree *b);
bool settle(Action *a, uint64_t budget_ms);
void compare(Action *a, const Tree *before);
bool world_activity(Session *s, uint64_t action_id);
bool action_has_event(Session *s, uint64_t action_id, const char *kind);
bool session_has_event(Session *s, const char *kind);
const ScryElementSnapshot *by_ref(const Tree *tree, const char *ref);
const ScryElementSnapshot *by_locator(const Tree *tree, const char *locator);
const ScryElementSnapshot *lookup(const Tree *tree, const char *query);
void see(Action *a);
void act(Action *a, json_t *step);
void perceive(Action *a);
json_t *capture(Action *a, json_t *params);
void image_release(Image *image);
bool image_load(Action *a, Image *image, const char *path, json_t *frame);
json_t *snapshot_frame(Action *a, Image *image, const char *tag);
bool evidence_path(Session *s, char *out, size_t size, const char *tag, const char *suffix);

bool glass_caller_trusted(Action *a);
bool glass_scope(Session *s, const char *cmd, json_t *args);
const char *request_auth_token(void);
bool request_has_auth_token(void);

bool host_glass_options(json_t *options);
const char *host_attach_mode(json_t *options);
const char *host_sandbox_mode(json_t *options);
bool host_prelaunch(Action *a, json_t *options, int *fd_out, Line *line_out, json_t **ready_out);
bool host_begin_reload(Action *a, json_t *options, json_t **ready_out);
void host_adopt(Session *s, int fd, Line *line, json_t *ready, json_t *options);
bool host_attach(Action *a);
void host_frame(Session *s, json_t *frame);
const char *host_stop_code(Session *s);
json_t *host_sandbox_json(Session *s);

json_t *journal_step(Action *a);
void journal_finish(Action *a, json_t *step, bool record);
bool journal_valid(json_t *steps);
void journal_command(Action *a);
void replay_film(Action *a, uint64_t id);
void replay(Action *a, json_t *steps, bool cross_stage);
void batch(Action *a);
#endif
