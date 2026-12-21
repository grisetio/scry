#import <AppKit/AppKit.h>
#include "probe_internal.h"
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>

extern void scry_sandbox_cancel_timers(void);

static pthread_mutex_t lifecycle = PTHREAD_MUTEX_INITIALIZER;
static ScryProbeConfig config;
static atomic_bool active;
static atomic_uint evidence, nominalHz;
static bool installed;
static uint64_t epoch;
static id launchObserver;

void scry_probe_link_anchor(void) {}
uint32_t scry_probe_abi_version(void) { return SCRY_PROBE_ABI_VERSION; }
bool scry_probe_is_active(void) { return active; }
bool scry_probe_has_posix_interpose(void) { return scry_sandbox_hooks_has_posix_interpose(); }
uint64_t scry_probe_now_ns(void) { return scry_clock_monotonic_ns(); }
uint64_t scry_probe_virtual_ns(void) { return scry_clock_virtual_ns(); }
bool scry_probe_virtual_clock_active(void) { return scry_clock_is_virtual_active(); }
int scry_probe_clock_freeze(uint64_t time_ns, bool has_time) {
    scry_clock_freeze(time_ns, has_time);
    return 0;
}
int scry_probe_clock_resume(void) {
    scry_clock_resume();
    return 0;
}
int scry_probe_clock_step_ns(int64_t delta_ns) { return scry_clock_step_ns(delta_ns); }
uint64_t scry_probe_timer_schedule(uint64_t delay, uint64_t interval, bool repeats, ScryProbeTimerFn fn, void *ctx) {
    return scry_clock_timer_add(delay, interval, repeats, fn, ctx);
}
bool scry_probe_timer_cancel(uint64_t id) { return scry_clock_timer_cancel(id); }
int scry_probe_clock_fire_next_timer(uint64_t *out) {
    ScryProbeTimerFn fn;
    void *context;
    uint64_t timerID;
    if (!scry_clock_timer_pop_next(&timerID, NULL, &fn, &context)) return -ENOENT;
    if (out) *out = timerID;
    fn(context);
    return 0;
}
uint64_t scry_probe_next_action_id(void) { return scry_ring_next_action_id(); }
uint64_t scry_probe_record_event(uint64_t action_id, uint64_t parent_seq, const char *kind,
                                 const char *target_id, const char *detail, const char *source_loc) {
    return scry_ring_push_event(action_id, parent_seq, kind, target_id, detail, source_loc);
}
int scry_probe_record_finding(const ScryFinding *finding) { return scry_ring_push_finding(finding); }

void scry_note_evidence(uint32_t observed) { atomic_fetch_or(&evidence, observed); }

ScryFidelityLedger scry_probe_fidelity_ledger(ScryCapturePath path, bool success, double scale) {
    uint32_t all = (SCRY_CAP_PROMOTION_120HZ << 1) - 1;
    uint32_t verified = evidence;
    if (scry_clock_is_virtual_active()) verified |= SCRY_CAP_SCHEDULE;
    if (success && (path == SCRY_CAPTURE_LAYER || path == SCRY_CAPTURE_SCSTREAM_SELF))
        verified |= SCRY_CAP_LAYER_PIXELS;
    return (ScryFidelityLedger){
        .stage = SCRY_STAGE_LAYOUT, .input_path = SCRY_INPUT_IN_PROCESS, .capture_path = path,
        .time_source = scry_clock_is_virtual_active() ? SCRY_TIME_VIRTUAL : SCRY_TIME_WALL,
        .verified_mask = verified, .unverified_mask = all & ~verified, .backing_scale = scale, .nominal_hz = nominalHz
    };
}

void scry_probe_config_default(ScryProbeConfig *cfg) {
    if (cfg) *cfg = (ScryProbeConfig){.sandbox_mode = SCRY_SANDBOX_DENY, .stall_threshold_ms = SCRY_PROBE_DEFAULT_STALL_MS};
}

static bool same_config(const ScryProbeConfig *cfg) {
    return !strcmp(config.socket_path ?: "", cfg->socket_path ?: "") &&
           !strcmp(config.world_map ?: "", cfg->world_map ?: "") &&
           !strcmp(config.auth_token ?: "", cfg->auth_token ?: "") &&
           !strcmp(config.evidence_dir ?: "", cfg->evidence_dir ?: "") &&
           config.sandbox_mode == cfg->sandbox_mode && config.sandbox_flags == cfg->sandbox_flags &&
           config.disable_offscreen == cfg->disable_offscreen && config.virtual_time_ns == cfg->virtual_time_ns &&
           config.virtual_time_frozen == cfg->virtual_time_frozen && config.stall_threshold_ms == cfg->stall_threshold_ms;
}

static void free_config(void) {
    free((void *)config.socket_path);
    free((void *)config.world_map);
    free((void *)config.auth_token);
    free((void *)config.evidence_dir);
    config = (ScryProbeConfig){0};
}

static void emit(const char *line, size_t length, void *unused) {
    (void)unused;
    scry_ipc_send_line(line, length);
}

static void request(int64_t id, uint64_t action_id, const char *op, json_t *params, void *unused) {
    (void)unused;
    scry_driver_handle_request(id, action_id, op, params);
}

static void stop_locked(void) {
    if (!active) return;
    if (launchObserver) [NSNotificationCenter.defaultCenter removeObserver:launchObserver];
    launchObserver = nil;
    scry_ring_set_emitter(NULL, NULL);
    scry_ipc_stop();
    if (installed) {
        scry_driver_stop();
        scry_instrument_stop();
        scry_sandbox_cancel_timers();
    }
    installed = false;
    active = false;
    scry_clock_reset();
    scry_ring_destroy();
    scry_sandbox_global_reset();
    free_config();
}

void scry_probe_stop(void) {
    pthread_mutex_lock(&lifecycle);
    stop_locked();
    pthread_mutex_unlock(&lifecycle);
}

static int activate_locked(void) {
    if (installed) return 0;
    installed = true;
    if (launchObserver) [NSNotificationCenter.defaultCenter removeObserver:launchObserver];
    launchObserver = nil;
    scry_sandbox_hooks_install();
    scry_driver_init(!config.disable_offscreen);
    scry_instrument_install(config.stall_threshold_ms);
    nominalHz = (uint32_t)NSScreen.mainScreen.maximumFramesPerSecond ?: 60;
    if (!config.socket_path || !*config.socket_path) return 0;
    const char *mode = config.sandbox_mode == SCRY_SANDBOX_DENY ? "deny" :
                       config.sandbox_mode == SCRY_SANDBOX_RECORD ? "record" : "off";
    int capabilities = SCRY_CAP_GEOMETRY | SCRY_CAP_SEMANTICS | SCRY_CAP_CA_COMMITS |
                       SCRY_CAP_SCHEDULE | SCRY_CAP_LAYER_PIXELS | SCRY_CAP_MODALS;
    json_t *hello = json_pack("{s:i,s:s,s:i,s:s,s:s,s:f,s:b,s:s,s:b,s:i,s:s,s:i,s:i}",
        "v", SCRY_IPC_VERSION, "type", "hello", "pid", getpid(), "bundle_id", scry_driver_bundle_id(),
        "stage", "layout", "backing_scale", scry_driver_backing_scale(), "offscreen", !config.disable_offscreen,
        "sandbox", mode, "posix_interpose", scry_probe_has_posix_interpose(), "abi_version", SCRY_PROBE_ABI_VERSION,
        "host", "local", "nominal_hz", (int)nominalHz, "capabilities", capabilities);
    int rc = hello ? scry_ipc_start(config.socket_path, config.auth_token, hello, request, NULL) : -ENOMEM;
    json_decref(hello);
    if (rc) return rc;
    scry_ring_set_emitter(emit, NULL);
    return 0;
}

static void deferred_start(uint64_t generation) {
    pthread_mutex_lock(&lifecycle);
    int rc = active && epoch == generation ? activate_locked() : 0;
    pthread_mutex_unlock(&lifecycle);
    if (rc) {
        fprintf(stderr, "scry: deferred probe start failed (%d)\n", rc);
        _exit(EXIT_FAILURE);
    }
}

static int start_locked(const ScryProbeConfig *cfg, bool defer) {
    if (active) return same_config(cfg) ? 0 : -EALREADY;
    if (cfg->sandbox_mode == SCRY_SANDBOX_DENY && !scry_probe_has_posix_interpose() &&
        !(cfg->sandbox_flags & SCRY_SANDBOX_FLAG_ALLOW_OBJC_ONLY)) return -ENOTSUP;
    config = *cfg;
    config.socket_path = cfg->socket_path ? strdup(cfg->socket_path) : NULL;
    config.world_map = cfg->world_map ? strdup(cfg->world_map) : NULL;
    config.auth_token = cfg->auth_token ? strdup(cfg->auth_token) : NULL;
    config.evidence_dir = cfg->evidence_dir ? strdup(cfg->evidence_dir) : NULL;
    if ((cfg->socket_path && !config.socket_path) || (cfg->world_map && !config.world_map) ||
        (cfg->auth_token && !config.auth_token) || (cfg->evidence_dir && !config.evidence_dir)) {
        free_config();
        return -ENOMEM;
    }
    int rc = scry_sandbox_global_configure(config.sandbox_mode, config.sandbox_flags,
                                          config.socket_path, config.evidence_dir, config.world_map);
    if (rc) { free_config(); return rc; }
    scry_clock_init(config.virtual_time_ns, config.virtual_time_frozen);
    scry_ring_init(8192, 1024);
    evidence = 0;
    active = true;
    uint64_t generation = ++epoch;
    if (defer || !pthread_main_np()) {
        launchObserver = [NSNotificationCenter.defaultCenter addObserverForName:NSApplicationDidFinishLaunchingNotification
            object:nil queue:nil usingBlock:^(NSNotification *note) {
                (void)note;
                deferred_start(generation);
            }];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
            deferred_start(generation);
        });
        return 0;
    }
    rc = activate_locked();
    if (rc) stop_locked();
    return rc;
}

int scry_probe_start(const ScryProbeConfig *cfg) {
    ScryProbeConfig defaults;
    scry_probe_config_default(&defaults);
    pthread_mutex_lock(&lifecycle);
    int rc = start_locked(cfg ?: &defaults, false);
    pthread_mutex_unlock(&lifecycle);
    return rc;
}

static bool flag(const char *name) {
    const char *value = getenv(name);
    return value && !strcmp(value, "1");
}

static int clear_launch_environment(void) {
    if (unsetenv("SCRY_PROBE_SOCKET")) return -errno;
    const char *libs = getenv("DYLD_INSERT_LIBRARIES");
    if (!libs) return 0;
    char *copy = strdup(libs);
    if (!copy) return -ENOMEM;
    char *cursor = copy, *output = copy, *entry;
    while ((entry = strsep(&cursor, ":"))) {
        const char *slash = strrchr(entry, '/');
        if (!*entry || !strcmp(slash ? slash + 1 : entry, "libscry_probe.dylib")) continue;
        size_t len = strlen(entry);
        if (output != copy) *output++ = ':';
        memmove(output, entry, len);
        output += len;
    }
    *output = '\0';
    int rc = *copy ? setenv("DYLD_INSERT_LIBRARIES", copy, 1) : unsetenv("DYLD_INSERT_LIBRARIES");
    int error = rc ? -errno : 0;
    free(copy);
    return error;
}

__attribute__((constructor))
static void auto_start(void) {
    const char *socket = getenv("SCRY_PROBE_SOCKET");
    const char *mode = getenv("SCRY_SANDBOX_MODE");
    if (!socket && !mode && !flag("SCRY_PROBE_AUTOSTART")) return;
    @autoreleasepool {
        ScryProbeConfig cfg;
        scry_probe_config_default(&cfg);
        cfg.socket_path = socket;
        cfg.world_map = getenv("SCRY_WORLD_MAP");
        cfg.auth_token = getenv("SCRY_PROBE_AUTH_TOKEN");
        cfg.evidence_dir = getenv("SCRY_PROBE_EVIDENCE_DIR");
        cfg.disable_offscreen = flag("SCRY_PROBE_DISABLE_OFFSCREEN");
        if (flag("SCRY_SANDBOX_ALLOW_OBJC_ONLY")) cfg.sandbox_flags = SCRY_SANDBOX_FLAG_ALLOW_OBJC_ONLY;
        if (mode && (!strcmp(mode, "record") || !strcmp(mode, "observe"))) cfg.sandbox_mode = SCRY_SANDBOX_RECORD;
        else if (mode && !strcmp(mode, "off")) cfg.sandbox_mode = SCRY_SANDBOX_OFF;
        else if (mode && strcmp(mode, "deny") && strcmp(mode, "deny-default")) {
            fprintf(stderr, "scry: unknown SCRY_SANDBOX_MODE\n");
            _exit(EXIT_FAILURE);
        }
        pthread_mutex_lock(&lifecycle);
        int rc = start_locked(&cfg, true);
        if (!rc) rc = clear_launch_environment();
        pthread_mutex_unlock(&lifecycle);
        if (rc) {
            fprintf(stderr, "scry: probe start failed (%d)\n", rc);
            _exit(EXIT_FAILURE);
        }
    }
}
