#include "glass_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach/mach_time.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define NS_PER_MS 1000000ULL

static const char *const CAP_NAMES[] = {
    "geometry", "semantics", "ca_commits", "schedule", "layer_pixels", "composited_glass",
    "live_backdrop", "hid_routing", "real_popover", "statusbar", "modals", "promotion_120hz"
};

static const char *const ACTUATION_OPS[] = {
    "click", "down", "up", "hover", "press", "type", "drag", "scroll", "resize", "modal"
};

uint64_t scry_glass_now_monotonic_ns(void) {
    return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
}

uint64_t scry_glass_now_uptime_ns(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

uint64_t scry_glass_mach_ticks_to_ns(uint64_t ticks) {
    static mach_timebase_info_data_t base;
    if (base.denom == 0) mach_timebase_info(&base);
    if (base.denom == 0) return 0;
    return (uint64_t)(((__uint128_t)ticks * base.numer) / base.denom);
}

static void copy_text(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    snprintf(dst, cap, "%s", src ? src : "");
}

int scry_glass_set_error(char *code, size_t code_cap, char *msg, size_t msg_cap, const char *code_value, const char *fmt, ...) {
    copy_text(code, code_cap, code_value);
    if (msg && msg_cap > 0) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(msg, msg_cap, fmt, ap);
        va_end(ap);
    }
    return -1;
}

static void clear_error(char *code, size_t code_cap, char *msg, size_t msg_cap) {
    if (code && code_cap) code[0] = '\0';
    if (msg && msg_cap) msg[0] = '\0';
}

const char *scry_glass_mode_name(ScryGlassMode mode) {
    switch (mode) {
    case SCRY_GLASS_MODE_VM_GUEST:
        return "vm-guest";
    case SCRY_GLASS_MODE_HOST_LEASE:
        return "host-lease";
    }
    return "unknown";
}

const char *scry_glass_attach_mode_name(ScryGlassAttachMode attach_mode) {
    switch (attach_mode) {
    case SCRY_GLASS_ATTACH_BLACKBOX:
        return "blackbox";
    case SCRY_GLASS_ATTACH_GREYBOX:
        return "greybox";
    }
    return "unknown";
}

const char *scry_glass_lease_state_name(ScryGlassLeaseState state) {
    switch (state) {
    case SCRY_LEASE_RELEASED:
        return "released";
    case SCRY_LEASE_ACTIVE:
        return "active";
    case SCRY_LEASE_PAUSED_HUMAN_INPUT:
        return "paused-human-input";
    case SCRY_LEASE_EXPIRED:
        return "expired";
    }
    return "unknown";
}

const char *scry_glass_pause_reason_name(ScryGlassPauseReason reason) {
    switch (reason) {
    case SCRY_LEASE_PAUSE_NONE:
        return "none";
    case SCRY_LEASE_PAUSE_HUMAN_HID:
        return "human-hid";
    case SCRY_LEASE_PAUSE_TAP_DISABLED:
        return "tap-disabled";
    case SCRY_LEASE_PAUSE_TAP_COVERAGE_LOST:
        return "tap-coverage-lost";
    }
    return "unknown";
}

uint32_t scry_glass_tcc_missing(const ScryGlassTccState *tcc, uint32_t required_mask) {
    if (!tcc) return required_mask;
    uint32_t missing = 0;
    if ((required_mask & SCRY_TCC_ACCESSIBILITY) && !tcc->accessibility) missing |= SCRY_TCC_ACCESSIBILITY;
    if ((required_mask & SCRY_TCC_POST_EVENT) && !tcc->post_event) missing |= SCRY_TCC_POST_EVENT;
    if ((required_mask & SCRY_TCC_SCREEN_RECORDING) && !tcc->screen_recording) missing |= SCRY_TCC_SCREEN_RECORDING;
    if ((required_mask & SCRY_TCC_LISTEN_EVENT) && !tcc->listen_event) missing |= SCRY_TCC_LISTEN_EVENT;
    return missing | (required_mask & ~(uint32_t)(SCRY_TCC_ACCESSIBILITY | SCRY_TCC_POST_EVENT |
                                                  SCRY_TCC_SCREEN_RECORDING | SCRY_TCC_LISTEN_EVENT));
}

int scry_glass_format_tcc_error(uint32_t missing_mask, char *buf, size_t buf_cap) {
    if (!buf || buf_cap == 0) return -1;
    buf[0] = '\0';
    if (missing_mask == 0) return 0;
    static const struct {
        uint32_t bit;
        const char *name;
    } names[] = {
        {SCRY_TCC_ACCESSIBILITY, "Accessibility (AXIsProcessTrusted)"},
        {SCRY_TCC_POST_EVENT, "PostEvent (CGPreflightPostEventAccess)"},
        {SCRY_TCC_SCREEN_RECORDING, "Screen Recording (CGPreflightScreenCaptureAccess)"},
        {SCRY_TCC_LISTEN_EVENT, "Input Monitoring (CGPreflightListenEventAccess)"},
    };
    size_t pos = 0;
    int n = snprintf(buf, buf_cap, "%s: missing ", SCRY_GLASS_ERR_TCC_DENIED);
    if (n < 0 || (size_t)n >= buf_cap) return -1;
    pos = (size_t)n;
    bool first = true;
    uint32_t known = 0;
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        known |= names[i].bit;
        if (!(missing_mask & names[i].bit)) continue;
        n = snprintf(buf + pos, buf_cap - pos, "%s%s", first ? "" : ", ", names[i].name);
        if (n < 0 || (size_t)n >= buf_cap - pos) return -1;
        pos += (size_t)n;
        first = false;
    }
    if (missing_mask & ~known) {
        n = snprintf(buf + pos, buf_cap - pos, "%sunknown(0x%x)", first ? "" : ", ", missing_mask & ~known);
        if (n < 0 || (size_t)n >= buf_cap - pos) return -1;
        pos += (size_t)n;
    }
    return (int)pos;
}

static bool is_actuation_op(const char *op) {
    for (size_t i = 0; i < sizeof(ACTUATION_OPS) / sizeof(ACTUATION_OPS[0]); i++) {
        if (!strcmp(op, ACTUATION_OPS[i])) return true;
    }
    return false;
}

uint32_t scry_glass_required_tcc_for_op(ScryGlassMode mode, ScryGlassAttachMode attach_mode, const char *op) {
    if (!op) return SCRY_TCC_NONE;
    if (is_actuation_op(op)) {
        uint32_t mask = mode == SCRY_GLASS_MODE_HOST_LEASE ? (SCRY_TCC_POST_EVENT | SCRY_TCC_LISTEN_EVENT) : SCRY_TCC_POST_EVENT;
        if (!strcmp(op, "resize") || !strcmp(op, "modal")) mask |= SCRY_TCC_ACCESSIBILITY;
        return mask;
    }
    if (!strcmp(op, "see")) return attach_mode == SCRY_GLASS_ATTACH_GREYBOX ? SCRY_TCC_NONE : SCRY_TCC_ACCESSIBILITY;
    if (!strcmp(op, "look") || !strcmp(op, "film")) return SCRY_TCC_SCREEN_RECORDING;
    return SCRY_TCC_NONE;
}

ScryFidelityLedger scry_glass_compute_fidelity(const ScryGlassFidelityInput *input) {
    ScryGlassFidelityInput none = {.mode = SCRY_GLASS_MODE_VM_GUEST, .time_source = SCRY_TIME_WALL};
    const ScryGlassFidelityInput *in = input ? input : &none;
    ScryFidelityLedger l = {0};
    l.stage = in->mode == SCRY_GLASS_MODE_VM_GUEST ? SCRY_STAGE_GLASS_VM : SCRY_STAGE_GLASS_HOST;
    l.input_path = SCRY_INPUT_HID;
    l.time_source = (in->time_source == SCRY_TIME_VIRTUAL || in->time_source == SCRY_TIME_WALL) ? in->time_source : SCRY_TIME_WALL;
    l.backing_scale = (isfinite(in->backing_scale) && in->backing_scale > 0.0) ? in->backing_scale : 1.0;
    l.nominal_hz = in->nominal_hz > 0 ? in->nominal_hz : 60u;
    l.capture_path = l.nominal_hz >= 120u ? SCRY_CAPTURE_DISPLAY_120 : SCRY_CAPTURE_DISPLAY_60;
    bool wall = l.time_source == SCRY_TIME_WALL;
    bool screen = in->tcc.screen_recording;
    uint32_t v = 0;
    if (in->ax_geometry_observed) v |= SCRY_CAP_GEOMETRY;
    if (in->ax_semantics_observed) v |= SCRY_CAP_SEMANTICS;
    if (in->hid_routing_observed && in->tcc.post_event) v |= SCRY_CAP_HID_ROUTING;
    if (in->modals_observed) v |= SCRY_CAP_MODALS;
    if (in->layer_pixels_observed && screen) v |= SCRY_CAP_LAYER_PIXELS;
    if (in->composited_glass_observed && screen && wall) v |= SCRY_CAP_COMPOSITED_GLASS;
    if (in->live_backdrop_observed && screen && wall) v |= SCRY_CAP_LIVE_BACKDROP;
    if (in->real_popover_observed && screen) v |= SCRY_CAP_REAL_POPOVER;
    if (in->statusbar_observed && screen) v |= SCRY_CAP_STATUSBAR;
    if (in->promotion_120hz_measured && screen && wall && l.nominal_hz >= 120u) v |= SCRY_CAP_PROMOTION_120HZ;
    if (in->attach_mode == SCRY_GLASS_ATTACH_GREYBOX && in->probe_connected) {
        if (in->probe_ca_commits_observed) v |= SCRY_CAP_CA_COMMITS;
        if (in->probe_schedule_observed) v |= SCRY_CAP_SCHEDULE;
    } else {
        v &= ~(uint32_t)(SCRY_CAP_CA_COMMITS | SCRY_CAP_SCHEDULE);
    }
    l.verified_mask = v & SCRY_GLASS_CAP_ALL;
    l.unverified_mask = SCRY_GLASS_CAP_ALL & ~l.verified_mask;
    return l;
}

uint32_t scry_glass_advertised_caps(ScryGlassMode mode, ScryGlassAttachMode attach_mode, const ScryGlassTccState *tcc, uint32_t nominal_hz) {
    ScryGlassTccState none = {0};
    const ScryGlassTccState *t = tcc ? tcc : &none;
    bool grey = attach_mode == SCRY_GLASS_ATTACH_GREYBOX;
    uint32_t caps = 0;
    if (t->accessibility || grey) caps |= SCRY_CAP_GEOMETRY | SCRY_CAP_SEMANTICS | SCRY_CAP_MODALS;
    if (t->post_event && (mode != SCRY_GLASS_MODE_HOST_LEASE || t->listen_event)) caps |= SCRY_CAP_HID_ROUTING;
    if (t->screen_recording) {
        caps |= SCRY_CAP_LAYER_PIXELS | SCRY_CAP_COMPOSITED_GLASS | SCRY_CAP_LIVE_BACKDROP |
                SCRY_CAP_REAL_POPOVER | SCRY_CAP_STATUSBAR;
        if (nominal_hz >= 120u) caps |= SCRY_CAP_PROMOTION_120HZ;
    }
    if (grey) caps |= SCRY_CAP_CA_COMMITS | SCRY_CAP_SCHEDULE;
    return caps & SCRY_GLASS_CAP_ALL;
}

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

bool scry_glass_measure_promotion_120hz(const uint64_t *display_times_ns, size_t count, uint32_t nominal_hz, double *median_interval_ms_out) {
    if (median_interval_ms_out) *median_interval_ms_out = 0.0;
    if (!display_times_ns || count < 2 || nominal_hz < 120u || count > SIZE_MAX / sizeof(double)) return false;
    for (size_t i = 0; i < count; i++) {
        if (display_times_ns[i] == 0 || (i > 0 && display_times_ns[i] <= display_times_ns[i - 1])) return false;
    }
    size_t n = count - 1;
    double *deltas = malloc(n * sizeof(double));
    if (!deltas) return false;
    for (size_t i = 0; i < n; i++) deltas[i] = (double)(display_times_ns[i + 1] - display_times_ns[i]) / 1e6;
    qsort(deltas, n, sizeof(double), cmp_double);
    double median = (n % 2) ? deltas[n / 2] : (deltas[n / 2 - 1] + deltas[n / 2]) / 2.0;
    free(deltas);
    if (median_interval_ms_out) *median_interval_ms_out = median;
    return isfinite(median) && median > 0.0 && median <= 10.5;
}

bool scry_glass_validate_guest_context(bool hv_vmm_present, bool has_vsock_transport) {
    (void)has_vsock_transport;
    return hv_vmm_present;
}

void scry_glass_lease_init(ScryGlassLease *lease, const char *lock_path) {
    if (!lease) return;
    memset(lease, 0, sizeof(*lease));
    lease->state = SCRY_LEASE_RELEASED;
    lease->pause_reason = SCRY_LEASE_PAUSE_NONE;
    lease->lock_fd = -1;
    if (lock_path && *lock_path) copy_text(lease->lock_path, sizeof(lease->lock_path), lock_path);
    else snprintf(lease->lock_path, sizeof(lease->lock_path), "/tmp/scry-host-lease-%u.lock", (unsigned)geteuid());
}

static void lease_close_lock(ScryGlassLease *lease) {
    if (lease->lock_fd < 0) return;
    int truncated = ftruncate(lease->lock_fd, 0);
    (void)truncated;
    flock(lease->lock_fd, LOCK_UN);
    close(lease->lock_fd);
    lease->lock_fd = -1;
}

static void lease_reset(ScryGlassLease *lease) {
    lease->state = SCRY_LEASE_RELEASED;
    lease->pause_reason = SCRY_LEASE_PAUSE_NONE;
    lease->owner_id[0] = '\0';
    lease->acquired_ns = 0;
    lease->ttl_ns = 0;
    lease->expires_ns = 0;
    lease->paused_ns = 0;
    lease->held_buttons_mask = 0;
    lease->held_modifiers_mask = 0;
    lease->explicit_opt_in = false;
}

static bool lease_held(const ScryGlassLease *lease) {
    return lease->state == SCRY_LEASE_ACTIVE || lease->state == SCRY_LEASE_PAUSED_HUMAN_INPUT;
}

static void lease_expire(ScryGlassLease *lease) {
    lease->state = SCRY_LEASE_EXPIRED;
    lease_close_lock(lease);
}

static bool lease_check_expiry(ScryGlassLease *lease, uint64_t now_ns) {
    if (lease->state == SCRY_LEASE_EXPIRED) {
        lease_close_lock(lease);
        return true;
    }
    if (lease_held(lease) && now_ns >= lease->expires_ns) {
        lease_expire(lease);
        return true;
    }
    return false;
}

bool scry_glass_lease_expire_if_due(ScryGlassLease *lease, uint64_t now_ns) {
    if (!lease || !lease_held(lease) || now_ns < lease->expires_ns) return false;
    lease_expire(lease);
    return true;
}

void scry_glass_lease_clamp_expiry(ScryGlassLease *lease, uint64_t max_expires_ns) {
    if (!lease || max_expires_ns == 0 || !lease_held(lease) || lease->expires_ns <= max_expires_ns) return;
    lease->expires_ns = max_expires_ns;
    lease->ttl_ns = max_expires_ns > lease->acquired_ns ? max_expires_ns - lease->acquired_ns : 0;
}

static void lease_pause(ScryGlassLease *lease, ScryGlassPauseReason reason, uint64_t now_ns) {
    if (lease->state == SCRY_LEASE_ACTIVE) lease->paused_ns = now_ns;
    lease->state = SCRY_LEASE_PAUSED_HUMAN_INPUT;
    lease->pause_reason = reason;
}

static bool ttl_to_ns(uint64_t now_ns, uint64_t ttl_ms, uint64_t *ttl_ns, uint64_t *expires_ns) {
    if (ttl_ms == 0 || ttl_ms > UINT64_MAX / NS_PER_MS) return false;
    uint64_t t = ttl_ms * NS_PER_MS;
    if (now_ns > UINT64_MAX - t) return false;
    *ttl_ns = t;
    *expires_ns = now_ns + t;
    return true;
}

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
) {
    clear_error(err_code, code_cap, err_msg, msg_cap);
    if (!lease) return scry_glass_set_error(err_code, code_cap, err_msg, msg_cap, SCRY_GLASS_ERR_INVALID_ARG, "lease is null");
    if (!explicit_opt_in) {
        return scry_glass_set_error(err_code, code_cap, err_msg, msg_cap, SCRY_GLASS_ERR_HOST_LEASE_REQUIRED,
                                    "host-lease actuation requires explicit opt-in (--opt-in-host-lease)");
    }
    if (!owner_id || !*owner_id || strlen(owner_id) >= sizeof(lease->owner_id)) {
        return scry_glass_set_error(err_code, code_cap, err_msg, msg_cap, SCRY_GLASS_ERR_INVALID_ARG,
                                    "lease owner must be a non-empty id shorter than %zu bytes", sizeof(lease->owner_id));
    }
    uint64_t ttl_ns = 0, expires_ns = 0;
    if (!ttl_to_ns(now_ns, ttl_ms, &ttl_ns, &expires_ns)) {
        return scry_glass_set_error(err_code, code_cap, err_msg, msg_cap, SCRY_GLASS_ERR_INVALID_ARG,
                                    "lease ttl must be positive and must not overflow the monotonic clock");
    }
    lease_check_expiry(lease, now_ns);
    if (lease->lock_fd >= 0 && lease_held(lease)) {
        return scry_glass_set_error(err_code, code_cap, err_msg, msg_cap, SCRY_GLASS_ERR_HOST_LEASE_BUSY,
                                    "host lease already held by %s; release it first", lease->owner_id);
    }
    lease_close_lock(lease);
    if (!lease->lock_path[0]) scry_glass_lease_init(lease, NULL);
    int fd = open(lease->lock_path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) {
        return scry_glass_set_error(err_code, code_cap, err_msg, msg_cap, SCRY_GLASS_ERR_HOST_LEASE_BUSY,
                                    "cannot open lease lock %s: %s", lease->lock_path, strerror(errno));
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0077)) {
        close(fd);
        return scry_glass_set_error(err_code, code_cap, err_msg, msg_cap, SCRY_GLASS_ERR_HOST_LEASE_BUSY,
                                    "lease lock %s is not a private regular file owned by uid %u", lease->lock_path,
                                    (unsigned)geteuid());
    }
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        int e = errno;
        close(fd);
        if (e == EWOULDBLOCK) {
            return scry_glass_set_error(err_code, code_cap, err_msg, msg_cap, SCRY_GLASS_ERR_HOST_LEASE_BUSY,
                                        "another scry-glassd holds the host lease (%s)", lease->lock_path);
        }
        return scry_glass_set_error(err_code, code_cap, err_msg, msg_cap, SCRY_GLASS_ERR_HOST_LEASE_BUSY,
                                    "cannot lock %s: %s", lease->lock_path, strerror(e));
    }
    char meta[SCRY_MAX_ID + 96];
    int n = snprintf(meta, sizeof(meta), "owner=%s\npid=%d\nacquired_ns=%llu\nttl_ms=%llu\n", owner_id, (int)getpid(),
                     (unsigned long long)now_ns, (unsigned long long)ttl_ms);
    if (n < 0 || (size_t)n >= sizeof(meta) || ftruncate(fd, 0) != 0 || pwrite(fd, meta, (size_t)n, 0) != n) {
        int e = errno;
        flock(fd, LOCK_UN);
        close(fd);
        return scry_glass_set_error(err_code, code_cap, err_msg, msg_cap, SCRY_GLASS_ERR_HOST_LEASE_BUSY,
                                    "cannot record lease owner in %s: %s", lease->lock_path, strerror(e ? e : EIO));
    }
    lease->lock_fd = fd;
    copy_text(lease->owner_id, sizeof(lease->owner_id), owner_id);
    lease->state = SCRY_LEASE_ACTIVE;
    lease->pause_reason = SCRY_LEASE_PAUSE_NONE;
    lease->acquired_ns = now_ns;
    lease->ttl_ns = ttl_ns;
    lease->expires_ns = expires_ns;
    lease->paused_ns = 0;
    lease->explicit_opt_in = true;
    lease->held_buttons_mask = 0;
    lease->held_modifiers_mask = 0;
    return 0;
}

void scry_glass_lease_set_tap_status(ScryGlassLease *lease, bool active, bool keyboard_covered, uint64_t now_ns) {
    if (!lease) return;
    lease->tap_active = active;
    lease->tap_keyboard_covered = active && keyboard_covered;
    if (lease_check_expiry(lease, now_ns)) return;
    if (lease->state == SCRY_LEASE_ACTIVE && !active) lease_pause(lease, SCRY_LEASE_PAUSE_TAP_DISABLED, now_ns);
    else if (lease->state == SCRY_LEASE_ACTIVE && !keyboard_covered) lease_pause(lease, SCRY_LEASE_PAUSE_TAP_COVERAGE_LOST, now_ns);
}

bool scry_glass_is_synthetic_event(int64_t event_source_user_data, pid_t source_pid, pid_t self_pid) {
    return event_source_user_data == SCRY_GLASS_EVENT_SOURCE_MAGIC && (source_pid == 0 || source_pid == self_pid);
}

bool scry_glass_lease_on_hid_event(
    ScryGlassLease *lease,
    int64_t event_source_user_data,
    pid_t source_pid,
    pid_t self_pid,
    uint64_t now_ns
) {
    if (!lease) return false;
    bool synthetic = scry_glass_is_synthetic_event(event_source_user_data, source_pid, self_pid);
    if (lease->state != SCRY_LEASE_ACTIVE) {
        if (synthetic) lease->synthetic_event_count++;
        else if (lease->state == SCRY_LEASE_PAUSED_HUMAN_INPUT) {
            lease->human_event_count++;
            lease->last_human_input_ns = now_ns;
        }
        return false;
    }
    if (now_ns >= lease->expires_ns) {
        lease_expire(lease);
        return false;
    }
    if (synthetic) {
        lease->synthetic_event_count++;
        return false;
    }
    lease->human_event_count++;
    lease->last_human_input_ns = now_ns;
    lease->paused_ns = now_ns;
    lease->state = SCRY_LEASE_PAUSED_HUMAN_INPUT;
    lease->pause_reason = SCRY_LEASE_PAUSE_HUMAN_HID;
    return true;
}

void scry_glass_lease_on_tap_disabled(ScryGlassLease *lease, uint64_t now_ns) {
    if (!lease) return;
    lease->tap_active = false;
    lease->tap_keyboard_covered = false;
    if (lease_check_expiry(lease, now_ns)) return;
    if (lease_held(lease)) lease_pause(lease, SCRY_LEASE_PAUSE_TAP_DISABLED, now_ns);
}

void scry_glass_lease_note_synthetic_state(ScryGlassLease *lease, uint32_t held_buttons_mask, uint32_t held_modifiers_mask) {
    if (!lease) return;
    lease->held_buttons_mask = held_buttons_mask;
    lease->held_modifiers_mask = held_modifiers_mask;
}

static bool owner_matches(const ScryGlassLease *lease, const char *owner_id) {
    return owner_id && *owner_id && !strcmp(owner_id, lease->owner_id);
}

int scry_glass_lease_check_actuation(
    ScryGlassLease *lease,
    const char *owner_id,
    uint64_t now_ns,
    char *err_code,
    size_t code_cap,
    char *err_msg,
    size_t msg_cap
) {
    clear_error(err_code, code_cap, err_msg, msg_cap);
    if (!lease) return scry_glass_set_error(err_code, code_cap, err_msg, msg_cap, SCRY_GLASS_ERR_HOST_LEASE_REQUIRED, "no host lease");
    if (lease_check_expiry(lease, now_ns)) {
        return scry_glass_set_error(err_code, code_cap, err_msg, msg_cap, SCRY_GLASS_ERR_HOST_LEASE_EXPIRED,
                                    "host lease expired; acquire a new lease");
    }
    if (lease->state == SCRY_LEASE_RELEASED || lease->lock_fd < 0) {
        return scry_glass_set_error(err_code, code_cap, err_msg, msg_cap, SCRY_GLASS_ERR_HOST_LEASE_REQUIRED,
                                    "no active host lease; actuation refused");
    }
    if (!owner_matches(lease, owner_id)) {
        return scry_glass_set_error(err_code, code_cap, err_msg, msg_cap, SCRY_GLASS_ERR_HOST_LEASE_OWNER,
                                    "host lease is held by a different owner");
    }
    if (lease->state == SCRY_LEASE_PAUSED_HUMAN_INPUT) {
        return scry_glass_set_error(err_code, code_cap, err_msg, msg_cap, SCRY_GLASS_ERR_HOST_LEASE_PAUSED,
                                    "host lease paused (%s); resume explicitly with lease.resume",
                                    scry_glass_pause_reason_name(lease->pause_reason));
    }
    if (!lease->tap_active || !lease->tap_keyboard_covered) {
        lease_pause(lease, lease->tap_active ? SCRY_LEASE_PAUSE_TAP_COVERAGE_LOST : SCRY_LEASE_PAUSE_TAP_DISABLED, now_ns);
        return scry_glass_set_error(err_code, code_cap, err_msg, msg_cap, SCRY_GLASS_ERR_HOST_LEASE_PAUSED,
                                    "human-input event tap is %s; actuation refused",
                                    lease->tap_active ? "missing keyboard coverage" : "not active");
    }
    return 0;
}

int scry_glass_lease_resume(
    ScryGlassLease *lease,
    const char *owner_id,
    uint64_t now_ns,
    uint64_t extend_ttl_ms,
    char *err_code,
    size_t code_cap,
    char *err_msg,
    size_t msg_cap
) {
    clear_error(err_code, code_cap, err_msg, msg_cap);
    if (!lease || lease->state == SCRY_LEASE_RELEASED) {
        return scry_glass_set_error(err_code, code_cap, err_msg, msg_cap, SCRY_GLASS_ERR_HOST_LEASE_REQUIRED, "no host lease to resume");
    }
    if (lease_check_expiry(lease, now_ns)) {
        return scry_glass_set_error(err_code, code_cap, err_msg, msg_cap, SCRY_GLASS_ERR_HOST_LEASE_EXPIRED,
                                    "host lease expired; resume refused");
    }
    if (!owner_matches(lease, owner_id)) {
        return scry_glass_set_error(err_code, code_cap, err_msg, msg_cap, SCRY_GLASS_ERR_HOST_LEASE_OWNER,
                                    "host lease is held by a different owner");
    }
    if (!lease->tap_active || !lease->tap_keyboard_covered) {
        return scry_glass_set_error(err_code, code_cap, err_msg, msg_cap, SCRY_GLASS_ERR_HOST_LEASE_PAUSED,
                                    "human-input event tap is %s; resume refused",
                                    lease->tap_active ? "missing keyboard coverage" : "not active");
    }
    uint64_t ttl_ns = lease->ttl_ns, expires_ns = lease->expires_ns;
    if (extend_ttl_ms > 0 && !ttl_to_ns(now_ns, extend_ttl_ms, &ttl_ns, &expires_ns)) {
        return scry_glass_set_error(err_code, code_cap, err_msg, msg_cap, SCRY_GLASS_ERR_INVALID_ARG,
                                    "lease extension overflows the monotonic clock");
    }
    if (extend_ttl_ms > 0 && expires_ns > lease->expires_ns) {
        lease->ttl_ns = ttl_ns;
        lease->expires_ns = expires_ns;
    }
    lease->state = SCRY_LEASE_ACTIVE;
    lease->pause_reason = SCRY_LEASE_PAUSE_NONE;
    return 0;
}

int scry_glass_lease_release(
    ScryGlassLease *lease,
    const char *owner_id,
    char *err_code,
    size_t code_cap,
    char *err_msg,
    size_t msg_cap
) {
    clear_error(err_code, code_cap, err_msg, msg_cap);
    if (!lease) return scry_glass_set_error(err_code, code_cap, err_msg, msg_cap, SCRY_GLASS_ERR_INVALID_ARG, "lease is null");
    if (lease->state == SCRY_LEASE_RELEASED && lease->lock_fd < 0) return 0;
    if (!owner_matches(lease, owner_id)) {
        return scry_glass_set_error(err_code, code_cap, err_msg, msg_cap, SCRY_GLASS_ERR_HOST_LEASE_OWNER,
                                    "host lease is held by a different owner");
    }
    lease_close_lock(lease);
    lease_reset(lease);
    return 0;
}

void scry_glass_lease_force_release(ScryGlassLease *lease) {
    if (!lease) return;
    lease_close_lock(lease);
    lease_reset(lease);
}

int scry_glass_translate_sandbox_mode(const char *daemon_mode, char *probe_mode_out, size_t out_cap) {
    if (!daemon_mode || !probe_mode_out || out_cap == 0) return -1;
    const char *mapped = NULL;
    if (!strcmp(daemon_mode, "deny-default") || !strcmp(daemon_mode, "deny")) mapped = "deny";
    else if (!strcmp(daemon_mode, "observe") || !strcmp(daemon_mode, "record")) mapped = "record";
    else if (!strcmp(daemon_mode, "off")) mapped = "off";
    if (!mapped || strlen(mapped) >= out_cap) {
        probe_mode_out[0] = '\0';
        return -1;
    }
    memcpy(probe_mode_out, mapped, strlen(mapped) + 1);
    return 0;
}

static bool map_token_ok(const char *s) {
    return s && *s && !strpbrk(s, ",;=\n\r");
}

int scry_glass_translate_world_map_json(
    const char *world_map_json,
    char *probe_map_out,
    size_t out_cap,
    size_t *unsupported_http_count_out,
    char *err_out,
    size_t err_cap
) {
    if (unsupported_http_count_out) *unsupported_http_count_out = 0;
    if (err_out && err_cap) err_out[0] = '\0';
    if (!probe_map_out || out_cap == 0) return -1;
    probe_map_out[0] = '\0';
    if (!world_map_json || !*world_map_json) return 0;
    json_error_t jerr;
    json_t *root = json_loads(world_map_json, JSON_REJECT_DUPLICATES, &jerr);
    if (!json_is_object(root)) {
        if (err_out) snprintf(err_out, err_cap, "world map must be a JSON object: %s", root ? "not an object" : jerr.text);
        json_decref(root);
        return -1;
    }
    size_t pos = 0, http = 0;
    const char *key;
    json_t *value;
    int rc = 0;
    json_object_foreach(root, key, value) {
        if (!strncmp(key, "http://", 7) || !strncmp(key, "https://", 8)) {
            if (!json_is_string(value)) {
                if (err_out) snprintf(err_out, err_cap, "world map entry %s must map to a string", key);
                rc = -1;
                break;
            }
            http++;
            continue;
        }
        if (key[0] != '/' || !map_token_ok(key) || !json_is_string(value) || !map_token_ok(json_string_value(value))) {
            if (err_out) snprintf(err_out, err_cap, "unsupported world map entry %s (expected absolute socket path to string)", key);
            rc = -1;
            break;
        }
        int n = snprintf(probe_map_out + pos, out_cap - pos, "%s%s=%s", pos ? "," : "", key, json_string_value(value));
        if (n < 0 || (size_t)n >= out_cap - pos) {
            if (err_out) snprintf(err_out, err_cap, "translated world map exceeds %zu bytes", out_cap);
            rc = -1;
            break;
        }
        pos += (size_t)n;
    }
    json_decref(root);
    if (rc) {
        probe_map_out[0] = '\0';
        return -1;
    }
    if (unsupported_http_count_out) *unsupported_http_count_out = http;
    return 0;
}

int scry_glass_translate_clock_action(const char *daemon_action, char *probe_action_out, size_t out_cap) {
    if (!daemon_action || !probe_action_out || out_cap == 0) return -1;
    const char *mapped = NULL;
    if (!strcmp(daemon_action, "fire_next_timer") || !strcmp(daemon_action, "fire-next-timer")) mapped = "fire-next-timer";
    else if (!strcmp(daemon_action, "freeze") || !strcmp(daemon_action, "resume") || !strcmp(daemon_action, "step") ||
             !strcmp(daemon_action, "status")) mapped = daemon_action;
    if (!mapped || strlen(mapped) >= out_cap) {
        probe_action_out[0] = '\0';
        return -1;
    }
    memcpy(probe_action_out, mapped, strlen(mapped) + 1);
    return 0;
}

json_t *scry_glass_cap_names_json(uint32_t mask) {
    json_t *arr = json_array();
    for (size_t i = 0; arr && i < sizeof(CAP_NAMES) / sizeof(CAP_NAMES[0]); i++) {
        if (mask & (1u << i)) json_array_append_new(arr, json_string(CAP_NAMES[i]));
    }
    return arr;
}

json_t *scry_glass_ledger_json(const ScryFidelityLedger *l) {
    if (!l) return json_null();
    static const char *const capture[] = {"layer", "scstream", "display@60", "display@120"};
    const char *stage = l->stage == SCRY_STAGE_LAYOUT ? "layout" : "glass";
    const char *host = l->stage == SCRY_STAGE_GLASS_VM ? "vm" : "local";
    return json_pack("{s:s,s:s,s:s,s:s,s:s,s:o,s:o,s:I,s:I,s:f,s:I}", "stage", stage, "host", host, "input",
                     l->input_path == SCRY_INPUT_HID ? "hid" : "in-process", "capture",
                     (unsigned)l->capture_path < 4 ? capture[l->capture_path] : "unknown", "time",
                     l->time_source == SCRY_TIME_WALL ? "wall" : "virtual", "verified",
                     scry_glass_cap_names_json(l->verified_mask), "unverified", scry_glass_cap_names_json(l->unverified_mask),
                     "verified_mask", (json_int_t)l->verified_mask, "unverified_mask", (json_int_t)l->unverified_mask,
                     "backing_scale", l->backing_scale, "nominal_hz", (json_int_t)l->nominal_hz);
}

static bool valid_id(const char *s) {
    return s && *s;
}

static char *encode_line(json_t *obj) {
    if (!obj) return NULL;
    char *body = json_dumps(obj, JSON_COMPACT | JSON_ENCODE_ANY);
    json_decref(obj);
    if (!body) return NULL;
    size_t len = strlen(body);
    char *line = realloc(body, len + 2);
    if (!line) {
        free(body);
        return NULL;
    }
    line[len] = '\n';
    line[len + 1] = '\0';
    return line;
}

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
) {
    if (id_out) *id_out = -1;
    if (action_id_out) *action_id_out = 0;
    if (op_out && op_cap) op_out[0] = '\0';
    if (params_json_out) *params_json_out = NULL;
    clear_error(err_code_out, code_cap, err_msg_out, msg_cap);
    if (!line) return scry_glass_set_error(err_code_out, code_cap, err_msg_out, msg_cap, SCRY_GLASS_ERR_INVALID_REQUEST, "null request");
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) len--;
    if (len == 0 || len > SCRY_MAX_LINE_BYTES) {
        return scry_glass_set_error(err_code_out, code_cap, err_msg_out, msg_cap, SCRY_GLASS_ERR_INVALID_REQUEST,
                                    "request must be 1..%u bytes", SCRY_MAX_LINE_BYTES);
    }
    json_error_t jerr;
    json_t *root = json_loadb(line, len, JSON_REJECT_DUPLICATES, &jerr);
    if (!json_is_object(root)) {
        json_decref(root);
        return scry_glass_set_error(err_code_out, code_cap, err_msg_out, msg_cap, SCRY_GLASS_ERR_INVALID_REQUEST,
                                    "request must be a JSON object");
    }
    int rc = -1;
    json_t *id = json_object_get(root, "id");
    json_t *v = json_object_get(root, "v");
    json_t *op = json_object_get(root, "op");
    json_t *action = json_object_get(root, "action_id");
    json_t *params = json_object_get(root, "params");
    if (!json_is_integer(id)) {
        scry_glass_set_error(err_code_out, code_cap, err_msg_out, msg_cap, SCRY_GLASS_ERR_INVALID_REQUEST, "id must be an integer");
        goto done;
    }
    if (id_out) *id_out = (int64_t)json_integer_value(id);
    if (!json_is_integer(v) || json_integer_value(v) != SCRY_IPC_VERSION) {
        scry_glass_set_error(err_code_out, code_cap, err_msg_out, msg_cap, SCRY_GLASS_ERR_INVALID_REQUEST, "unsupported protocol version (expected v=1)");
        goto done;
    }
    if (!json_is_string(op) || json_string_length(op) == 0 || strlen(json_string_value(op)) != json_string_length(op) ||
        !op_out || json_string_length(op) >= op_cap) {
        scry_glass_set_error(err_code_out, code_cap, err_msg_out, msg_cap, SCRY_GLASS_ERR_INVALID_REQUEST, "op must be a short non-empty string");
        goto done;
    }
    if (action && !json_is_null(action) && (!json_is_integer(action) || json_integer_value(action) < 0)) {
        scry_glass_set_error(err_code_out, code_cap, err_msg_out, msg_cap, SCRY_GLASS_ERR_INVALID_REQUEST, "action_id must be a non-negative integer");
        goto done;
    }
    if (params && !json_is_null(params) && !json_is_object(params)) {
        scry_glass_set_error(err_code_out, code_cap, err_msg_out, msg_cap, SCRY_GLASS_ERR_INVALID_REQUEST, "params must be an object");
        goto done;
    }
    char *params_text = NULL;
    if (params_json_out) {
        params_text = json_is_object(params) ? json_dumps(params, JSON_COMPACT) : strdup("{}");
        if (!params_text) {
            scry_glass_set_error(err_code_out, code_cap, err_msg_out, msg_cap, SCRY_GLASS_ERR_INVALID_REQUEST, "out of memory");
            goto done;
        }
    }
    memcpy(op_out, json_string_value(op), json_string_length(op) + 1);
    if (action_id_out && json_is_integer(action)) *action_id_out = (uint64_t)json_integer_value(action);
    if (params_json_out) *params_json_out = params_text;
    rc = 0;
done:
    json_decref(root);
    return rc;
}

char *scry_glass_encode_reply_ok(int64_t id, uint64_t action_id, const char *data_json) {
    json_t *data = NULL;
    if (data_json && *data_json) {
        data = json_loads(data_json, 0, NULL);
        if (!json_is_object(data)) {
            json_decref(data);
            return NULL;
        }
    } else {
        data = json_object();
    }
    return encode_line(json_pack("{s:i,s:s,s:I,s:I,s:b,s:n,s:o}", "v", SCRY_IPC_VERSION, "type", "reply", "id", (json_int_t)id,
                                 "action_id", (json_int_t)action_id, "ok", 1, "error", "data", data));
}

char *scry_glass_encode_reply_err(int64_t id, uint64_t action_id, const char *err_code, const char *err_msg) {
    return encode_line(json_pack("{s:i,s:s,s:I,s:I,s:b,s:{s:s,s:s}}", "v", SCRY_IPC_VERSION, "type", "reply", "id",
                                 (json_int_t)id, "action_id", (json_int_t)action_id, "ok", 0, "error", "code",
                                 valid_id(err_code) ? err_code : "ERROR", "message", err_msg ? err_msg : ""));
}

static uint64_t frame_action(json_t *frame, uint64_t active) {
    json_t *a = json_object_get(frame, "action_id");
    if (json_is_integer(a) && json_integer_value(a) > 0) return (uint64_t)json_integer_value(a);
    return active;
}

static uint32_t frame_generation(json_t *frame, uint32_t fallback) {
    json_t *g = json_object_get(frame, "generation");
    if (json_is_integer(g) && json_integer_value(g) >= 0 && json_integer_value(g) <= UINT32_MAX) return (uint32_t)json_integer_value(g);
    return fallback;
}

static void copy_fields(json_t *dst, json_t *src, const char *const *keys, size_t count) {
    for (size_t i = 0; i < count; i++) {
        json_t *v = json_object_get(src, keys[i]);
        if (v && !json_is_null(v)) json_object_set(dst, keys[i], v);
    }
}

static const char *severity_text(json_t *v) {
    if (json_is_integer(v)) {
        switch (json_integer_value(v)) {
        case 0:
            return "info";
        case 1:
            return "warn";
        case 2:
            return "fail";
        default:
            return NULL;
        }
    }
    if (json_is_string(v)) {
        const char *s = json_string_value(v);
        if (!strcmp(s, "info") || !strcmp(s, "warn") || !strcmp(s, "fail")) return s;
    }
    return NULL;
}

static json_t *normalize_event(json_t *frame, uint64_t active, uint32_t generation) {
    json_t *inner = json_object_get(frame, "event");
    json_t *src = json_is_object(inner) ? inner : frame;
    json_t *kind = json_object_get(src, "kind");
    if (!json_is_string(kind) || json_string_length(kind) == 0) return NULL;
    json_t *event = json_object();
    static const char *const keys[] = {"seq", "parent_seq", "monotonic_ns", "virtual_ns", "target_id", "detail",
                                       "source_loc", "duration_us"};
    copy_fields(event, src, keys, sizeof(keys) / sizeof(keys[0]));
    const char *k = json_string_value(kind);
    if (!strcmp(k, "ca_commit")) {
        json_object_set_new(event, "kind", json_string("ca.commit"));
        json_object_set_new(event, "probe_kind", json_string(k));
    } else {
        json_object_set(event, "kind", kind);
    }
    return json_pack("{s:i,s:s,s:I,s:I,s:o}", "v", SCRY_IPC_VERSION, "type", "event", "action_id",
                     (json_int_t)frame_action(frame, active), "generation", (json_int_t)frame_generation(frame, generation),
                     "event", event);
}

static json_t *normalize_finding(json_t *frame, uint64_t active, uint32_t generation) {
    json_t *inner = json_object_get(frame, "finding");
    json_t *src = json_is_object(inner) ? inner : frame;
    json_t *name = json_object_get(src, "code_name");
    json_t *code = json_object_get(src, "code");
    json_t *severity = json_object_get(src, "severity_name");
    const char *sev = severity_text(severity) ? severity_text(severity) : severity_text(json_object_get(src, "severity"));
    if ((!json_is_string(name) && !json_is_string(code) && !json_is_integer(code)) || !sev) return NULL;
    json_t *finding = json_object();
    json_object_set(finding, "code", json_is_string(name) ? name : code);
    if (json_is_integer(code)) json_object_set(finding, "code_value", code);
    json_object_set_new(finding, "severity", json_string(sev));
    static const char *const keys[] = {"start_seq", "end_seq", "region_pt", "measured_value", "threshold_value",
                                       "target_id", "ivar_name", "source_loc", "summary", "evidence_path"};
    copy_fields(finding, src, keys, sizeof(keys) / sizeof(keys[0]));
    return json_pack("{s:i,s:s,s:I,s:I,s:o}", "v", SCRY_IPC_VERSION, "type", "finding", "action_id",
                     (json_int_t)frame_action(frame, active), "generation", (json_int_t)frame_generation(frame, generation),
                     "finding", finding);
}

static json_t *normalize_reply(json_t *frame, uint64_t active) {
    json_t *id = json_object_get(frame, "id");
    json_t *ok = json_object_get(frame, "ok");
    if (!json_is_integer(id) || !json_is_boolean(ok)) return NULL;
    json_t *out = json_pack("{s:i,s:s,s:O,s:I,s:O}", "v", SCRY_IPC_VERSION, "type", "reply", "id", id, "action_id",
                            (json_int_t)frame_action(frame, active), "ok", ok);
    if (!out) return NULL;
    if (json_is_true(ok)) {
        json_t *data = json_object_get(frame, "data");
        if (!data || json_is_null(data)) data = json_object_get(frame, "result");
        json_object_set_new(out, "error", json_null());
        if (json_is_object(data)) json_object_set(out, "data", data);
        else if (!data || json_is_null(data)) json_object_set_new(out, "data", json_object());
        else json_object_set_new(out, "data", json_pack("{s:O}", "value", data));
        return out;
    }
    json_t *err = json_object_get(frame, "error");
    if (json_is_object(err) && json_is_string(json_object_get(err, "code"))) {
        json_t *msg = json_object_get(err, "message");
        json_object_set_new(out, "error", json_pack("{s:O,s:s}", "code", json_object_get(err, "code"), "message",
                                                    json_is_string(msg) ? json_string_value(msg) : ""));
    } else {
        json_object_set_new(out, "error", json_pack("{s:s,s:s}", "code", "PROBE_ERROR", "message",
                                                    json_is_string(err) ? json_string_value(err) : "probe rejected operation"));
    }
    return out;
}

char *scry_glass_normalize_probe_frame(const char *probe_line, size_t len, uint64_t active_action_id, uint32_t generation) {
    if (!probe_line) return NULL;
    while (len > 0 && (probe_line[len - 1] == '\n' || probe_line[len - 1] == '\r')) len--;
    if (len == 0 || len > SCRY_MAX_LINE_BYTES) return NULL;
    json_t *frame = json_loadb(probe_line, len, JSON_REJECT_DUPLICATES, NULL);
    json_t *v = json_object_get(frame, "v");
    if (!json_is_object(frame) || !json_is_integer(v) || json_integer_value(v) != SCRY_IPC_VERSION) {
        json_decref(frame);
        return NULL;
    }
    json_t *type_value = json_object_get(frame, "type");
    const char *type = json_is_string(type_value) ? json_string_value(type_value) : NULL;
    json_t *out = NULL;
    if (type && !strcmp(type, "event")) out = normalize_event(frame, active_action_id, generation);
    else if (type && !strcmp(type, "finding")) out = normalize_finding(frame, active_action_id, generation);
    else if (type && !strcmp(type, "observation")) {
        json_t *key = json_object_get(frame, "key");
        json_t *value = json_object_get(frame, "value");
        if (json_is_string(key) && json_string_length(key) > 0 && value) {
            out = json_pack("{s:i,s:s,s:I,s:I,s:O,s:O}", "v", SCRY_IPC_VERSION, "type", "observation", "action_id",
                            (json_int_t)frame_action(frame, active_action_id), "generation",
                            (json_int_t)frame_generation(frame, generation), "key", key, "value", value);
        }
    } else if (type && !strcmp(type, "hello")) out = json_incref(frame);
    else if (!type || !strcmp(type, "reply")) out = normalize_reply(frame, active_action_id);
    json_decref(frame);
    return encode_line(out);
}

static json_t *finite_or_null(double x) {
    return isfinite(x) ? json_real(x) : json_null();
}

int scry_glass_manifest_to_json_string(const ScryGlassFilmManifest *m, char **json_out) {
    if (json_out) *json_out = NULL;
    if (!m || !json_out || (m->frame_count > 0 && !m->frames)) return -1;
    json_t *frames = json_array();
    for (uint32_t i = 0; frames && i < m->frame_count; i++) {
        const ScryGlassFrameRecord *f = &m->frames[i];
        json_t *item = json_pack("{s:I,s:s,s:s,s:I,s:I,s:I,s:o,s:I,s:I,s:I,s:I}", "frame_index", (json_int_t)f->frame_index,
                                 "path", f->path, "format", "png", "width", (json_int_t)f->width, "height",
                                 (json_int_t)f->height, "stride_bytes", (json_int_t)f->stride_bytes, "backing_scale",
                                 finite_or_null(f->backing_scale), "nominal_hz", (json_int_t)f->nominal_hz, "capture_ns",
                                 (json_int_t)f->capture_ns, "display_time_ns", (json_int_t)f->display_time_ns, "image_rev",
                                 (json_int_t)f->image_rev);
        if (!item || json_array_append_new(frames, item)) {
            json_decref(frames);
            return -1;
        }
    }
    json_t *root = json_pack("{s:i,s:I,s:I,s:o,s:I,s:I,s:b,s:b,s:o,s:o}", "v", SCRY_IPC_VERSION, "action_id",
                             (json_int_t)m->action_id, "nominal_hz", (json_int_t)m->nominal_hz, "backing_scale",
                             finite_or_null(m->backing_scale), "frame_count", (json_int_t)m->frame_count, "dropped_frames",
                             (json_int_t)m->dropped_frames, "continuous", m->continuous, "promotion_120hz_measured",
                             m->promotion_120hz_measured, "median_interval_ms", finite_or_null(m->median_interval_ms),
                             "frames", frames);
    if (!root) return -1;
    char *text = json_dumps(root, JSON_COMPACT);
    json_decref(root);
    if (!text) return -1;
    *json_out = text;
    return 0;
}

int scry_glass_write_file_atomic(const char *path, const void *bytes, size_t len) {
    if (!path || !*path || (!bytes && len)) return -EINVAL;
    char tmp[SCRY_MAX_PATH + 16];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp-XXXXXX", path) >= (int)sizeof(tmp)) return -ENAMETOOLONG;
    int fd = mkstemp(tmp);
    if (fd < 0) return -errno;
    int err = 0;
    for (size_t off = 0; off < len;) {
        ssize_t n = write(fd, (const char *)bytes + off, len - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            err = n < 0 ? errno : EIO;
            break;
        }
        off += (size_t)n;
    }
    if (!err && fchmod(fd, 0600) != 0) err = errno;
    if (!err && fsync(fd) != 0) err = errno;
    if (close(fd) != 0 && !err) err = errno;
    if (!err && rename(tmp, path) != 0) err = errno;
    if (err) unlink(tmp);
    return -err;
}

int scry_glass_ensure_dir(const char *path) {
    if (!path || !*path) return -EINVAL;
    char buf[SCRY_MAX_PATH];
    if (snprintf(buf, sizeof(buf), "%s", path) >= (int)sizeof(buf)) return -ENAMETOOLONG;
    for (char *p = buf + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        if (mkdir(buf, 0700) != 0 && errno != EEXIST) return -errno;
        *p = '/';
    }
    if (mkdir(buf, 0700) != 0 && errno != EEXIST) return -errno;
    struct stat st;
    if (stat(buf, &st) != 0) return -errno;
    return S_ISDIR(st.st_mode) ? 0 : -ENOTDIR;
}

int scry_glass_manifest_write_file(const ScryGlassFilmManifest *manifest, const char *path) {
    char *text = NULL;
    if (!path || !*path || scry_glass_manifest_to_json_string(manifest, &text) != 0) return -1;
    size_t len = strlen(text);
    char *with_newline = realloc(text, len + 2);
    if (!with_newline) {
        free(text);
        return -1;
    }
    with_newline[len] = '\n';
    with_newline[len + 1] = '\0';
    int rc = scry_glass_write_file_atomic(path, with_newline, len + 1);
    free(with_newline);
    return rc == 0 ? 0 : -1;
}

static bool safe_basename(const char *name) {
    if (!name || !*name || !strcmp(name, ".") || !strcmp(name, "..") || strlen(name) >= 256) return false;
    return strchr(name, '/') == NULL;
}

int scry_glass_write_file_atomic_at(int dirfd, const char *name, const void *bytes, size_t len) {
    if (dirfd < 0 || !safe_basename(name) || (!bytes && len)) return -EINVAL;
    char tmp[300];
    int fd = -1;
    for (int attempt = 0; attempt < 16 && fd < 0; attempt++) {
        snprintf(tmp, sizeof(tmp), ".%s.tmp-%08x", name, arc4random());
        fd = openat(dirfd, tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0 && errno != EEXIST) return -errno;
    }
    if (fd < 0) return -EEXIST;
    int err = 0;
    for (size_t off = 0; off < len;) {
        ssize_t n = write(fd, (const char *)bytes + off, len - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            err = n < 0 ? errno : EIO;
            break;
        }
        off += (size_t)n;
    }
    if (!err && fsync(fd) != 0) err = errno;
    if (close(fd) != 0 && !err) err = errno;
    if (!err && renameat(dirfd, tmp, dirfd, name) != 0) err = errno;
    if (err) unlinkat(dirfd, tmp, 0);
    return -err;
}

int scry_glass_open_private_dir_at(int dirfd, const char *name, bool create) {
    if (!safe_basename(name)) return -EINVAL;
    if (create && mkdirat(dirfd, name, 0700) != 0 && errno != EEXIST) return -errno;
    int fd = openat(dirfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -errno;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid()) {
        close(fd);
        return -EPERM;
    }
    return fd;
}

int scry_glass_open_evidence_dir(const char *path, char *err, size_t err_cap) {
    if (!path || path[0] != '/') {
        if (err && err_cap) snprintf(err, err_cap, "evidence dir must be an absolute path");
        return -EINVAL;
    }
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        int e = errno;
        if (err && err_cap) snprintf(err, err_cap, "open evidence dir %s: %s", path, strerror(e));
        return -e;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid()) {
        close(fd);
        if (err && err_cap) snprintf(err, err_cap, "evidence dir %s is not a directory owned by uid %u", path, (unsigned)geteuid());
        return -EPERM;
    }
    return fd;
}

int scry_glass_manifest_write_at(const ScryGlassFilmManifest *manifest, int dirfd, const char *name) {
    char *text = NULL;
    if (dirfd < 0 || scry_glass_manifest_to_json_string(manifest, &text) != 0) return -1;
    size_t len = strlen(text);
    char *with_newline = realloc(text, len + 2);
    if (!with_newline) {
        free(text);
        return -1;
    }
    with_newline[len] = '\n';
    with_newline[len + 1] = '\0';
    int rc = scry_glass_write_file_atomic_at(dirfd, name, with_newline, len + 1);
    free(with_newline);
    return rc == 0 ? 0 : -1;
}
