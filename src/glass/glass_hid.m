#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>

#include "glass_internal.h"

#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum {
    BUTTON_LEFT = 1u << 0,
    BUTTON_RIGHT = 1u << 1
};

#define FOCUS_WAIT_MS 250ULL

typedef struct {
    const char *name;
    uint32_t bit;
    CGEventFlags flag;
    CGKeyCode key;
} ScryModifier;

typedef struct {
    const char *name;
    CGKeyCode key;
} ScryKeyName;

static const ScryModifier MODIFIERS[] = {
    {"cmd", 1u << 0, kCGEventFlagMaskCommand, 55},   {"command", 1u << 0, kCGEventFlagMaskCommand, 55},
    {"shift", 1u << 1, kCGEventFlagMaskShift, 56},   {"opt", 1u << 2, kCGEventFlagMaskAlternate, 58},
    {"option", 1u << 2, kCGEventFlagMaskAlternate, 58}, {"alt", 1u << 2, kCGEventFlagMaskAlternate, 58},
    {"ctrl", 1u << 3, kCGEventFlagMaskControl, 59},  {"control", 1u << 3, kCGEventFlagMaskControl, 59},
    {"fn", 1u << 4, kCGEventFlagMaskSecondaryFn, 63},
};

static const ScryKeyName KEYS[] = {
    {"a", 0},       {"s", 1},          {"d", 2},          {"f", 3},       {"h", 4},        {"g", 5},
    {"z", 6},       {"x", 7},          {"c", 8},          {"v", 9},       {"b", 11},       {"q", 12},
    {"w", 13},      {"e", 14},         {"r", 15},         {"y", 16},      {"t", 17},       {"1", 18},
    {"2", 19},      {"3", 20},         {"4", 21},         {"6", 22},      {"5", 23},       {"=", 24},
    {"9", 25},      {"7", 26},         {"-", 27},         {"8", 28},      {"0", 29},       {"]", 30},
    {"o", 31},      {"u", 32},         {"[", 33},         {"i", 34},      {"p", 35},       {"return", 36},
    {"l", 37},      {"j", 38},         {"'", 39},         {"k", 40},      {";", 41},       {"\\", 42},
    {",", 43},      {"/", 44},         {"n", 45},         {"m", 46},      {".", 47},       {"tab", 48},
    {"space", 49},  {"`", 50},         {"delete", 51},    {"backspace", 51}, {"escape", 53}, {"esc", 53},
    {"enter", 76},  {"f17", 64},       {"f18", 79},       {"f19", 80},    {"f20", 90},     {"f5", 96},
    {"f6", 97},     {"f7", 98},        {"f3", 99},        {"f8", 100},    {"f9", 101},     {"f11", 103},
    {"f13", 105},   {"f16", 106},      {"f14", 107},      {"f10", 109},   {"f12", 111},    {"f15", 113},
    {"help", 114},  {"home", 115},     {"pageup", 116},   {"forwarddelete", 117}, {"f4", 118}, {"end", 119},
    {"f2", 120},    {"pagedown", 121}, {"f1", 122},       {"left", 123},  {"right", 124},  {"down", 125},
    {"up", 126},    {"minus", 27},     {"equal", 24},     {"comma", 43},  {"period", 47},  {"slash", 44},
};

#define SOURCE(d) ((CGEventSourceRef)(d)->hid_source)
#define TAP_START_TIMEOUT_NS (2ULL * NSEC_PER_SEC)

static const CGEventMask KEYBOARD_EVENTS = CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventKeyUp) | CGEventMaskBit(kCGEventFlagsChanged);

void scry_glass_tcc_preflight(ScryGlassTccState *tcc) {
    tcc->screen_recording = CGPreflightScreenCaptureAccess();
    tcc->post_event = CGPreflightPostEventAccess();
    tcc->listen_event = CGPreflightListenEventAccess();
    tcc->accessibility = AXIsProcessTrusted();
    tcc->probed = true;
}

bool scry_glass_ax_trusted(void) {
    return AXIsProcessTrusted();
}

int scry_glass_hid_init(ScryGlassDaemon *d, char *err, size_t err_cap) {
    if (d->hid_source) return 0;
    CGEventSourceRef source = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
    if (!source) {
        snprintf(err, err_cap, "CGEventSourceCreate(kCGEventSourceStateHIDSystemState) failed");
        return -1;
    }
    CGEventSourceSetUserData(source, SCRY_GLASS_EVENT_SOURCE_MAGIC);
    CGEventSourceSetLocalEventsSuppressionInterval(source, 0.0);
    CGEventSourceSetLocalEventsFilterDuringSuppressionState(source, kCGEventFilterMaskPermitAllEvents,
                                                            kCGEventSuppressionStateSuppressionInterval);
    CGEventSourceSetLocalEventsFilterDuringSuppressionState(source, kCGEventFilterMaskPermitAllEvents,
                                                            kCGEventSuppressionStateRemoteMouseDrag);
    d->hid_source = (void *)source;
    return 0;
}

void scry_glass_hid_destroy(ScryGlassDaemon *d) {
    scry_glass_hid_release_held(d);
    pthread_mutex_lock(&d->hid_lock);
    if (d->hid_source) CFRelease((CGEventSourceRef)d->hid_source);
    d->hid_source = NULL;
    pthread_mutex_unlock(&d->hid_lock);
}

static void note_held(ScryGlassDaemon *d, uint32_t buttons, uint32_t modifiers) {
    pthread_mutex_lock(&d->lease_mutex);
    scry_glass_lease_note_synthetic_state(&d->lease, buttons, modifiers);
    pthread_mutex_unlock(&d->lease_mutex);
}

static void post_locked(CGEventRef ev) {
    if (!ev) return;
    CGEventSetIntegerValueField(ev, kCGEventSourceUserData, SCRY_GLASS_EVENT_SOURCE_MAGIC);
    CGEventPost(kCGHIDEventTap, ev);
    CFRelease(ev);
}

static CGPoint cursor_location(void) {
    CGEventRef probe = CGEventCreate(NULL);
    CGPoint p = probe ? CGEventGetLocation(probe) : CGPointZero;
    if (probe) CFRelease(probe);
    return p;
}

static CGEventFlags flags_for(uint32_t bits) {
    CGEventFlags f = 0;
    for (size_t i = 0; i < sizeof(MODIFIERS) / sizeof(MODIFIERS[0]); i++) {
        if (bits & MODIFIERS[i].bit) f |= MODIFIERS[i].flag;
    }
    return f;
}

static const ScryModifier *modifier_named(const char *name, size_t len) {
    for (size_t i = 0; i < sizeof(MODIFIERS) / sizeof(MODIFIERS[0]); i++) {
        if (strlen(MODIFIERS[i].name) == len && !strncasecmp(MODIFIERS[i].name, name, len)) return &MODIFIERS[i];
    }
    return NULL;
}

static const ScryModifier *modifier_for_bit(uint32_t bit) {
    for (size_t i = 0; i < sizeof(MODIFIERS) / sizeof(MODIFIERS[0]); i++) {
        if (MODIFIERS[i].bit == bit) return &MODIFIERS[i];
    }
    return NULL;
}

static bool parse_modifier_list(const char *text, uint32_t *bits) {
    const char *p = text;
    while (p && *p) {
        const char *end = p + strcspn(p, ",+ ");
        if (end > p) {
            const ScryModifier *m = modifier_named(p, (size_t)(end - p));
            if (!m) return false;
            *bits |= m->bit;
        }
        p = *end ? end + 1 : end;
    }
    return true;
}

static bool parse_modifiers(json_t *value, uint32_t *bits) {
    if (!value || json_is_null(value)) return true;
    if (json_is_string(value)) return parse_modifier_list(json_string_value(value), bits);
    if (!json_is_array(value)) return false;
    size_t i;
    json_t *item;
    json_array_foreach(value, i, item) {
        if (!json_is_string(item) || !parse_modifier_list(json_string_value(item), bits)) return false;
    }
    return true;
}

static bool key_named(const char *name, CGKeyCode *key) {
    for (size_t i = 0; i < sizeof(KEYS) / sizeof(KEYS[0]); i++) {
        if (!strcasecmp(KEYS[i].name, name)) {
            *key = KEYS[i].key;
            return true;
        }
    }
    return false;
}

void scry_glass_hid_release_held(ScryGlassDaemon *d) {
    pthread_mutex_lock(&d->hid_lock);
    uint32_t buttons = d->hid_buttons, modifiers = d->hid_modifiers;
    d->hid_buttons = 0;
    d->hid_modifiers = 0;
    CGEventSourceRef source = SOURCE(d);
    if (source && (buttons || modifiers)) {
        CGPoint at = cursor_location();
        if (buttons & BUTTON_LEFT) post_locked(CGEventCreateMouseEvent(source, kCGEventLeftMouseUp, at, kCGMouseButtonLeft));
        if (buttons & BUTTON_RIGHT) post_locked(CGEventCreateMouseEvent(source, kCGEventRightMouseUp, at, kCGMouseButtonRight));
        for (uint32_t bit = 1; bit <= (1u << 4); bit <<= 1) {
            const ScryModifier *m = (modifiers & bit) ? modifier_for_bit(bit) : NULL;
            if (m) post_locked(CGEventCreateKeyboardEvent(source, m->key, false));
        }
    }
    pthread_mutex_unlock(&d->hid_lock);
    note_held(d, 0, 0);
}

static void pause_now(ScryGlassDaemon *d) {
    atomic_store(&d->cancel_gesture, true);
    atomic_store(&d->pause_pending, true);
    scry_glass_hid_release_held(d);
}

static CGEventRef tap_callback(CGEventTapProxy proxy, CGEventType type, CGEventRef event, void *ctx) {
    (void)proxy;
    ScryGlassDaemon *d = ctx;
    uint64_t now = scry_glass_now_monotonic_ns();
    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
        atomic_fetch_add(&d->tap_disabled_count, 1);
        pthread_mutex_lock(&d->lease_mutex);
        bool held = d->lease.state == SCRY_LEASE_ACTIVE || d->lease.state == SCRY_LEASE_PAUSED_HUMAN_INPUT;
        scry_glass_lease_on_tap_disabled(&d->lease, now);
        pthread_mutex_unlock(&d->lease_mutex);
        if (held) pause_now(d);
        if (d->tap_port && !atomic_load(&d->tap_stop)) CGEventTapEnable((CFMachPortRef)d->tap_port, true);
        return event;
    }
    int64_t user_data = CGEventGetIntegerValueField(event, kCGEventSourceUserData);
    pid_t source_pid = (pid_t)CGEventGetIntegerValueField(event, kCGEventSourceUnixProcessID);
    if (scry_glass_is_synthetic_event(user_data, source_pid, getpid())) atomic_fetch_add(&d->synthetic_seen, 1);
    else atomic_fetch_add(&d->human_seen, 1);
    pthread_mutex_lock(&d->lease_mutex);
    bool paused = scry_glass_lease_on_hid_event(&d->lease, user_data, source_pid, getpid(), now);
    pthread_mutex_unlock(&d->lease_mutex);
    if (paused) pause_now(d);
    return event;
}

static void tap_signal(ScryGlassDaemon *d, ScryGlassTapStartState state) {
    pthread_mutex_lock(&d->tap_start_mu);
    d->tap_start_state = state;
    pthread_cond_broadcast(&d->tap_start_cv);
    pthread_mutex_unlock(&d->tap_start_mu);
}

static void *tap_thread_main(void *arg) {
    ScryGlassDaemon *d = arg;
    CFMachPortRef port = (CFMachPortRef)d->tap_port;
    CFRunLoopSourceRef source = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, port, 0);
    if (!source) {
        tap_signal(d, SCRY_GLASS_TAP_FAILED);
        return NULL;
    }
    CFRunLoopRef loop = CFRunLoopGetCurrent();
    CFRunLoopAddSource(loop, source, kCFRunLoopCommonModes);
    atomic_store(&d->tap_loop, (void *)loop);
    CGEventTapEnable(port, true);
    bool installed = CFRunLoopContainsSource(loop, source, kCFRunLoopDefaultMode) && CGEventTapIsEnabled(port);
    tap_signal(d, installed ? SCRY_GLASS_TAP_READY : SCRY_GLASS_TAP_FAILED);
    while (installed && !atomic_load(&d->tap_stop)) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.25, false);
    CGEventTapEnable(port, false);
    atomic_store(&d->tap_loop, NULL);
    CFRunLoopRemoveSource(loop, source, kCFRunLoopCommonModes);
    CFRelease(source);
    return NULL;
}

static uint64_t verified_tap_mask(bool *found) {
    *found = false;
    uint32_t count = 0;
    if (CGGetEventTapList(0, NULL, &count) != kCGErrorSuccess || count == 0 || count > 4096) return 0;
    CGEventTapInformation *list = calloc(count, sizeof(*list));
    if (!list) return 0;
    uint64_t mask = 0;
    uint32_t got = 0;
    if (CGGetEventTapList(count, list, &got) == kCGErrorSuccess) {
        for (uint32_t i = 0; i < got && i < count; i++) {
            if (list[i].tappingProcess != getpid() || !list[i].enabled || list[i].options != kCGEventTapOptionListenOnly) continue;
            mask |= list[i].eventsOfInterest;
            *found = true;
        }
    }
    free(list);
    return mask;
}

static void tap_join_locked(ScryGlassDaemon *d) {
    if (!d->tap_thread_live) return;
    atomic_store(&d->tap_stop, true);
    if (d->tap_port) CGEventTapEnable((CFMachPortRef)d->tap_port, false);
    CFRunLoopRef loop = (CFRunLoopRef)atomic_load(&d->tap_loop);
    if (loop) {
        CFRunLoopStop(loop);
        CFRunLoopWakeUp(loop);
    }
    pthread_join(d->tap_thread, NULL);
    d->tap_thread_live = false;
    atomic_store(&d->tap_loop, NULL);
}

static void tap_release_locked(ScryGlassDaemon *d) {
    tap_join_locked(d);
    if (d->tap_port) CFRelease((CFMachPortRef)d->tap_port);
    d->tap_port = NULL;
    d->tap_running = false;
    d->tap_keyboard_verified = false;
    d->tap_events_of_interest = 0;
    pthread_mutex_lock(&d->tap_start_mu);
    d->tap_start_state = SCRY_GLASS_TAP_IDLE;
    pthread_mutex_unlock(&d->tap_start_mu);
}

static int tap_fail_locked(ScryGlassDaemon *d, char *err, size_t err_cap, const char *text) {
    tap_release_locked(d);
    snprintf(err, err_cap, "%s", text);
    snprintf(d->tap_error, sizeof(d->tap_error), "%s", text);
    return -1;
}

int scry_glass_tap_start(ScryGlassDaemon *d, char *err, size_t err_cap) {
    pthread_mutex_lock(&d->tap_lock);
    if (d->tap_running) {
        pthread_mutex_unlock(&d->tap_lock);
        return 0;
    }
    tap_release_locked(d);
    CGEventMask mask = CGEventMaskBit(kCGEventMouseMoved) | CGEventMaskBit(kCGEventLeftMouseDown) |
                       CGEventMaskBit(kCGEventLeftMouseUp) | CGEventMaskBit(kCGEventRightMouseDown) |
                       CGEventMaskBit(kCGEventRightMouseUp) | CGEventMaskBit(kCGEventOtherMouseDown) |
                       CGEventMaskBit(kCGEventOtherMouseUp) | CGEventMaskBit(kCGEventLeftMouseDragged) |
                       CGEventMaskBit(kCGEventRightMouseDragged) | CGEventMaskBit(kCGEventOtherMouseDragged) |
                       CGEventMaskBit(kCGEventScrollWheel) | KEYBOARD_EVENTS;
    CFMachPortRef port = CGEventTapCreate(kCGSessionEventTap, kCGHeadInsertEventTap, kCGEventTapOptionListenOnly, mask, tap_callback, d);
    int rc = 0;
    if (!port) {
        rc = tap_fail_locked(d, err, err_cap, "CGEventTapCreate(listen-only session tap) failed; Input Monitoring is required");
    } else {
        d->tap_port = (void *)port;
        atomic_store(&d->tap_stop, false);
        pthread_mutex_lock(&d->tap_start_mu);
        d->tap_start_state = SCRY_GLASS_TAP_STARTING;
        pthread_mutex_unlock(&d->tap_start_mu);
        if (pthread_create(&d->tap_thread, NULL, tap_thread_main, d) != 0) {
            rc = tap_fail_locked(d, err, err_cap, "cannot start event tap thread");
        } else {
            d->tap_thread_live = true;
            struct timespec until;
            clock_gettime(CLOCK_REALTIME, &until);
            uint64_t ns = (uint64_t)until.tv_nsec + TAP_START_TIMEOUT_NS;
            until.tv_sec += (time_t)(ns / NSEC_PER_SEC);
            until.tv_nsec = (long)(ns % NSEC_PER_SEC);
            pthread_mutex_lock(&d->tap_start_mu);
            while (d->tap_start_state == SCRY_GLASS_TAP_STARTING) {
                if (pthread_cond_timedwait(&d->tap_start_cv, &d->tap_start_mu, &until) == ETIMEDOUT) break;
            }
            ScryGlassTapStartState state = d->tap_start_state;
            pthread_mutex_unlock(&d->tap_start_mu);
            if (state != SCRY_GLASS_TAP_READY) {
                rc = tap_fail_locked(d, err, err_cap, state == SCRY_GLASS_TAP_STARTING ? "event tap thread did not install its run-loop source within 2 s"
                                                                                       : "event tap run-loop source could not be installed");
            } else {
                bool found = false;
                uint64_t actual = verified_tap_mask(&found);
                d->tap_events_of_interest = actual;
                d->tap_keyboard_verified = found && (actual & KEYBOARD_EVENTS) == KEYBOARD_EVENTS;
                d->tap_running = true;
                d->tap_error[0] = '\0';
                if (!found) snprintf(d->tap_error, sizeof(d->tap_error), "event tap installed but not listed by CGGetEventTapList; keyboard coverage unverified");
                else if (!d->tap_keyboard_verified) snprintf(d->tap_error, sizeof(d->tap_error), "event tap mask 0x%llx lacks keyboard events", (unsigned long long)actual);
            }
        }
    }
    pthread_mutex_unlock(&d->tap_lock);
    scry_glass_tap_refresh(d);
    return rc;
}

void scry_glass_tap_refresh(ScryGlassDaemon *d) {
    pthread_mutex_lock(&d->tap_lock);
    bool active = d->tap_running && d->tap_port && CGEventTapIsEnabled((CFMachPortRef)d->tap_port);
    bool covered = active && d->tap_keyboard_verified && CGPreflightListenEventAccess();
    pthread_mutex_unlock(&d->tap_lock);
    pthread_mutex_lock(&d->lease_mutex);
    bool was_active = d->lease.state == SCRY_LEASE_ACTIVE;
    scry_glass_lease_set_tap_status(&d->lease, active, covered, scry_glass_now_monotonic_ns());
    bool paused = was_active && d->lease.state == SCRY_LEASE_PAUSED_HUMAN_INPUT;
    pthread_mutex_unlock(&d->lease_mutex);
    if (paused) pause_now(d);
}

bool scry_glass_tap_demonstrated(ScryGlassDaemon *d) {
    pthread_mutex_lock(&d->tap_lock);
    bool out = d->tap_running && d->tap_keyboard_verified && d->tap_port && CGEventTapIsEnabled((CFMachPortRef)d->tap_port);
    pthread_mutex_unlock(&d->tap_lock);
    return out;
}

void scry_glass_tap_stop(ScryGlassDaemon *d) {
    scry_glass_hid_release_held(d);
    pthread_mutex_lock(&d->tap_lock);
    tap_release_locked(d);
    pthread_mutex_unlock(&d->tap_lock);
    pthread_mutex_lock(&d->lease_mutex);
    scry_glass_lease_set_tap_status(&d->lease, false, false, scry_glass_now_monotonic_ns());
    pthread_mutex_unlock(&d->lease_mutex);
}

static bool step_gate(ScryGlassDaemon *d, char *code, size_t code_cap, char *msg, size_t msg_cap) {
    if (!scry_glass_session_gate(d, code, code_cap, msg, msg_cap)) return false;
    if (d->mode != SCRY_GLASS_MODE_HOST_LEASE) return true;
    if (atomic_load(&d->cancel_gesture)) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_HOST_LEASE_PAUSED,
                             "human input or tap loss cancelled the synthetic gesture");
        return false;
    }
    pthread_mutex_lock(&d->lease_mutex);
    int rc = scry_glass_lease_check_actuation(&d->lease, d->lease_owner, scry_glass_now_monotonic_ns(), code, code_cap, msg, msg_cap);
    pthread_mutex_unlock(&d->lease_mutex);
    return rc == 0;
}

bool scry_glass_hid_gate(ScryGlassDaemon *d, char *code, size_t code_cap, char *msg, size_t msg_cap) {
    if (!d->hid_source) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_HID_FAILED, "HID event source is not initialized");
        return false;
    }
    if (d->mode == SCRY_GLASS_MODE_HOST_LEASE) scry_glass_tap_refresh(d);
    if (!step_gate(d, code, code_cap, msg, msg_cap)) return false;
    return scry_glass_availability_gate(d, code, code_cap, msg, msg_cap);
}

static bool hold(ScryGlassDaemon *d, uint64_t ms, char *code, size_t code_cap, char *msg, size_t msg_cap) {
    uint64_t end = scry_glass_now_monotonic_ns() + ms * 1000000ULL;
    for (;;) {
        if (!step_gate(d, code, code_cap, msg, msg_cap)) return false;
        uint64_t now = scry_glass_now_monotonic_ns();
        if (now >= end) return true;
        uint64_t left = (end - now) / 1000ULL;
        usleep((useconds_t)(left > 4000 ? 4000 : left));
    }
}

static void post_mouse(ScryGlassDaemon *d, CGEventType type, CGPoint at, CGMouseButton button, CGEventFlags flags, int64_t clicks, uint32_t set,
                       uint32_t clear) {
    pthread_mutex_lock(&d->hid_lock);
    CGEventRef ev = CGEventCreateMouseEvent(SOURCE(d), type, at, button);
    if (ev) {
        CGEventSetFlags(ev, flags);
        if (clicks > 0) CGEventSetIntegerValueField(ev, kCGMouseEventClickState, clicks);
    }
    post_locked(ev);
    d->hid_buttons = (d->hid_buttons | set) & ~clear;
    pthread_mutex_unlock(&d->hid_lock);
}

static void post_key(ScryGlassDaemon *d, CGKeyCode key, bool down, CGEventFlags flags, const UniChar *chars, UniCharCount count, uint32_t set,
                     uint32_t clear) {
    pthread_mutex_lock(&d->hid_lock);
    CGEventRef ev = CGEventCreateKeyboardEvent(SOURCE(d), key, down);
    if (ev) {
        CGEventSetFlags(ev, flags);
        if (chars && count) CGEventKeyboardSetUnicodeString(ev, count, chars);
    }
    post_locked(ev);
    d->hid_modifiers = (d->hid_modifiers | set) & ~clear;
    pthread_mutex_unlock(&d->hid_lock);
}

static void post_scroll(ScryGlassDaemon *d, int32_t dy, int32_t dx, int64_t phase, int64_t momentum) {
    pthread_mutex_lock(&d->hid_lock);
    CGEventRef ev = CGEventCreateScrollWheelEvent2(SOURCE(d), kCGScrollEventUnitPixel, 2, dy, dx, 0);
    if (ev) {
        if (phase) CGEventSetIntegerValueField(ev, kCGScrollWheelEventScrollPhase, phase);
        if (momentum) CGEventSetIntegerValueField(ev, kCGScrollWheelEventMomentumPhase, momentum);
    }
    post_locked(ev);
    pthread_mutex_unlock(&d->hid_lock);
}

static uint32_t held_buttons(ScryGlassDaemon *d) {
    pthread_mutex_lock(&d->hid_lock);
    uint32_t b = d->hid_buttons;
    pthread_mutex_unlock(&d->hid_lock);
    return b;
}

static uint32_t held_modifiers(ScryGlassDaemon *d) {
    pthread_mutex_lock(&d->hid_lock);
    uint32_t m = d->hid_modifiers;
    pthread_mutex_unlock(&d->hid_lock);
    return m;
}

static bool number_pair(json_t *obj, const char *xk, const char *yk, double *x, double *y) {
    json_t *a = json_object_get(obj, xk), *b = json_object_get(obj, yk);
    if (!json_is_number(a) || !json_is_number(b)) return false;
    *x = json_number_value(a);
    *y = json_number_value(b);
    return isfinite(*x) && isfinite(*y);
}

static bool origin(ScryGlassDaemon *d, CGPoint *o, char *code, size_t code_cap, char *msg, size_t msg_cap) {
    if (!d->capture_rect_valid && scry_glass_resolve_capture_rect(d) != 0) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_TARGET_MISSING, "no on-screen target window to anchor coordinates");
        return false;
    }
    *o = CGPointMake(d->capture_rect.x, d->capture_rect.y);
    return true;
}

static int resolve_point(ScryGlassDaemon *d, json_t *p, const char *ref_key, const char *point_key, CGPoint *out,
                         char *code, size_t code_cap, char *msg, size_t msg_cap) {
    uint32_t gen_before = d->generation;
    pid_t target = scry_glass_resolve_target(d);
    if (target <= 0) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_TARGET_MISSING, "no running target process");
        return -1;
    }
    if (d->generation != gen_before) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_TARGET_STALE,
                             "target process changed (generation %u -> %u); run see first", gen_before, d->generation);
        return -1;
    }
    double x = NAN, y = NAN;
    json_t *at = point_key ? json_object_get(p, point_key) : NULL;
    bool have = false;
    if (point_key && !strcmp(point_key, "at") && number_pair(p, "x", "y", &x, &y)) have = true;
    else if (json_is_object(at) && number_pair(at, "x", "y", &x, &y)) have = true;
    else if (json_is_array(at) && json_array_size(at) == 2 && json_is_number(json_array_get(at, 0)) &&
             json_is_number(json_array_get(at, 1))) {
        x = json_number_value(json_array_get(at, 0));
        y = json_number_value(json_array_get(at, 1));
        have = isfinite(x) && isfinite(y);
    }
    if (have) {
        CGPoint o;
        if (!origin(d, &o, code, code_cap, msg, msg_cap)) return -1;
        *out = CGPointMake(o.x + x, o.y + y);
    } else {
        json_t *ref = ref_key ? json_object_get(p, ref_key) : NULL;
        if (!json_is_string(ref)) return 0;
        const ScryGlassRefEntry *e = scry_glass_ref_lookup(d, json_string_value(ref));
        if (!e) {
            scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_TARGET_STALE, "unknown or stale reference %s; run see first",
                                 json_string_value(ref));
            return -1;
        }
        *out = CGPointMake(e->frame_global.x + e->frame_global.w / 2.0, e->frame_global.y + e->frame_global.h / 2.0);
    }
    uint32_t displays = 0;
    if (CGGetDisplaysWithPoint(*out, 0, NULL, &displays) != kCGErrorSuccess || displays == 0) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_INVALID_ARG, "point (%.1f, %.1f) is not on any display", out->x, out->y);
        return -1;
    }
    return 1;
}

static json_t *point_json(ScryGlassDaemon *d, CGPoint p) {
    double ox = d->capture_rect_valid ? d->capture_rect.x : 0, oy = d->capture_rect_valid ? d->capture_rect.y : 0;
    return json_pack("{s:f,s:f,s:f,s:f}", "x", p.x - ox, "y", p.y - oy, "screen_x", p.x, "screen_y", p.y);
}

static void post_modifier_downs(ScryGlassDaemon *d, uint32_t bits, CGEventFlags *flags) {
    for (uint32_t bit = 1; bit <= (1u << 4); bit <<= 1) {
        const ScryModifier *m = (bits & bit) ? modifier_for_bit(bit) : NULL;
        if (!m) continue;
        *flags |= m->flag;
        post_key(d, m->key, true, *flags, NULL, 0, bit, 0);
    }
}

static void post_modifier_ups(ScryGlassDaemon *d, uint32_t bits, CGEventFlags *flags) {
    for (uint32_t bit = 1u << 4; bit; bit >>= 1) {
        const ScryModifier *m = (bits & bit) ? modifier_for_bit(bit) : NULL;
        if (!m) continue;
        *flags &= ~m->flag;
        post_key(d, m->key, false, *flags, NULL, 0, 0, bit);
    }
}

static bool do_click(ScryGlassDaemon *d, CGPoint at, bool right, uint32_t mods, int64_t count, char *code, size_t code_cap,
                     char *msg, size_t msg_cap) {
    CGEventFlags flags = flags_for(mods);
    CGMouseButton button = right ? kCGMouseButtonRight : kCGMouseButtonLeft;
    CGEventType down = right ? kCGEventRightMouseDown : kCGEventLeftMouseDown;
    CGEventType up = right ? kCGEventRightMouseUp : kCGEventLeftMouseUp;
    uint32_t bit = right ? BUTTON_RIGHT : BUTTON_LEFT;
    if (!scry_glass_verify_point_owner(d, at.x, at.y, code, code_cap, msg, msg_cap)) return false;
    post_mouse(d, kCGEventMouseMoved, at, kCGMouseButtonLeft, flags, 0, 0, 0);
    if (!hold(d, 12, code, code_cap, msg, msg_cap)) return false;
    for (int64_t i = 1; i <= count; i++) {
        if (!scry_glass_verify_point_owner(d, at.x, at.y, code, code_cap, msg, msg_cap)) return false;
        post_mouse(d, down, at, button, flags, i, bit, 0);
        note_held(d, held_buttons(d), held_modifiers(d));
        post_mouse(d, up, at, button, flags, i, 0, bit);
        note_held(d, held_buttons(d), held_modifiers(d));
        if (i < count && !hold(d, 40, code, code_cap, msg, msg_cap)) return false;
    }
    return true;
}

bool scry_glass_hid_click_global(ScryGlassDaemon *d, double x, double y, char *code, size_t code_cap, char *msg, size_t msg_cap) {
    if (!scry_glass_hid_gate(d, code, code_cap, msg, msg_cap)) return false;
    return do_click(d, CGPointMake(x, y), false, 0, 1, code, code_cap, msg, msg_cap);
}

static bool press_key(ScryGlassDaemon *d, CGKeyCode key, const UniChar *chars, UniCharCount count, uint32_t mods,
                      char *code, size_t code_cap, char *msg, size_t msg_cap) {
    if (!scry_glass_verify_keyboard_focus(d, code, code_cap, msg, msg_cap)) return false;
    CGEventFlags flags = 0;
    post_modifier_downs(d, mods, &flags);
    note_held(d, held_buttons(d), held_modifiers(d));
    bool ok = hold(d, 4, code, code_cap, msg, msg_cap) && scry_glass_verify_keyboard_focus(d, code, code_cap, msg, msg_cap);
    if (ok) {
        post_key(d, key, true, flags, chars, count, 0, 0);
        post_key(d, key, false, flags, chars, count, 0, 0);
    }
    post_modifier_ups(d, mods, &flags);
    note_held(d, held_buttons(d), held_modifiers(d));
    return ok;
}

bool scry_glass_hid_key_named(ScryGlassDaemon *d, const char *key, char *code, size_t code_cap, char *msg, size_t msg_cap) {
    CGKeyCode k;
    if (!key_named(key, &k)) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_INVALID_ARG, "unknown key %s", key);
        return false;
    }
    if (!scry_glass_hid_gate(d, code, code_cap, msg, msg_cap)) return false;
    if (!scry_glass_verify_keyboard_focus(d, code, code_cap, msg, msg_cap)) return false;
    return press_key(d, k, NULL, 0, 0, code, code_cap, msg, msg_cap);
}

static bool split_key_spec(const char *spec, uint32_t *mods, char *key, size_t key_cap) {
    const char *last = spec;
    size_t len = strlen(spec);
    if (len > 1) {
        const char *plus = strrchr(spec, '+');
        if (plus && plus[1]) {
            char prefix[128];
            size_t n = (size_t)(plus - spec);
            if (n >= sizeof(prefix)) return false;
            memcpy(prefix, spec, n);
            prefix[n] = '\0';
            if (!parse_modifier_list(prefix, mods)) return false;
            last = plus + 1;
        }
    }
    if (!*last || strlen(last) >= key_cap) return false;
    snprintf(key, key_cap, "%s", last);
    return true;
}

static bool focus_ref(ScryGlassDaemon *d, json_t *p, json_t *data, char *code, size_t code_cap, char *msg, size_t msg_cap) {
    CGPoint at;
    int rc = resolve_point(d, p, "ref", NULL, &at, code, code_cap, msg, msg_cap);
    if (rc < 0) return false;
    if (rc == 0) {
        pid_t target = scry_glass_resolve_target(d);
        if (target > 0 && scry_glass_focused_pid() == target) return true;
        bool activated = scry_glass_ax_focus_target(d) == 0;
        json_object_set_new(data, "focus_activated", json_boolean(activated));
        uint64_t end = scry_glass_now_monotonic_ns() + FOCUS_WAIT_MS * 1000000ULL;
        while (target > 0 && scry_glass_focused_pid() != target && scry_glass_now_monotonic_ns() < end) {
            if (!hold(d, 5, code, code_cap, msg, msg_cap)) return false;
        }
        return scry_glass_verify_keyboard_focus(d, code, code_cap, msg, msg_cap);
    }
    json_object_set_new(data, "focus_click", point_json(d, at));
    return do_click(d, at, false, 0, 1, code, code_cap, msg, msg_cap) && hold(d, 30, code, code_cap, msg, msg_cap) &&
           scry_glass_verify_keyboard_focus(d, code, code_cap, msg, msg_cap);
}

static bool op_type(ScryGlassDaemon *d, json_t *p, json_t *data, char *code, size_t code_cap, char *msg, size_t msg_cap) {
    json_t *text = json_object_get(p, "text");
    if (!json_is_string(text)) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_INVALID_ARG, "type requires text");
        return false;
    }
    if (json_is_true(json_object_get(p, "ime"))) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_UNSUPPORTED,
                             "IME marked-text composition is not available through HID; use stage=layout");
        return false;
    }
    if (!focus_ref(d, p, data, code, code_cap, msg, msg_cap)) return false;
    NSString *s = [[NSString alloc] initWithBytes:json_string_value(text) length:json_string_length(text) encoding:NSUTF8StringEncoding];
    if (!s) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_INVALID_ARG, "text is not valid UTF-8");
        return false;
    }
    NSUInteger typed = 0;
    for (NSUInteger i = 0; i < s.length;) {
        NSRange r = [s rangeOfComposedCharacterSequenceAtIndex:i];
        UniChar chars[32];
        NSUInteger n = r.length > 32 ? 32 : r.length;
        [s getCharacters:chars range:NSMakeRange(r.location, n)];
        if (!step_gate(d, code, code_cap, msg, msg_cap) || !scry_glass_verify_keyboard_focus(d, code, code_cap, msg, msg_cap)) {
            json_object_set_new(data, "typed_characters", json_integer((json_int_t)typed));
            return false;
        }
        post_key(d, 0, true, 0, chars, n, 0, 0);
        post_key(d, 0, false, 0, chars, n, 0, 0);
        typed++;
        i = NSMaxRange(r);
        if (!hold(d, 6, code, code_cap, msg, msg_cap)) {
            json_object_set_new(data, "typed_characters", json_integer((json_int_t)typed));
            return false;
        }
    }
    json_object_set_new(data, "typed_characters", json_integer((json_int_t)typed));
    return true;
}

static bool op_press(ScryGlassDaemon *d, json_t *p, json_t *data, char *code, size_t code_cap, char *msg, size_t msg_cap) {
    json_t *key = json_object_get(p, "key");
    uint32_t mods = 0;
    char name[64];
    if (!json_is_string(key) || !split_key_spec(json_string_value(key), &mods, name, sizeof(name)) ||
        !parse_modifiers(json_object_get(p, "modifiers"), &mods)) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_INVALID_ARG, "press requires a key and known modifiers");
        return false;
    }
    if (!focus_ref(d, p, data, code, code_cap, msg, msg_cap)) return false;
    CGKeyCode k = 0;
    UniChar chars[8];
    UniCharCount count = 0;
    if (!key_named(name, &k)) {
        NSString *s = [NSString stringWithUTF8String:name];
        if (!s || s.length == 0 || s.length > 8 || [s rangeOfComposedCharacterSequenceAtIndex:0].length != s.length) {
            scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_INVALID_ARG, "unknown key %s", name);
            return false;
        }
        [s getCharacters:chars range:NSMakeRange(0, s.length)];
        count = s.length;
    }
    json_object_set_new(data, "key", json_string(name));
    json_object_set_new(data, "keycode", count ? json_null() : json_integer(k));
    json_object_set_new(data, "modifier_flags", json_integer((json_int_t)flags_for(mods)));
    return press_key(d, k, count ? chars : NULL, count, mods, code, code_cap, msg, msg_cap);
}

static bool op_drag(ScryGlassDaemon *d, json_t *p, json_t *data, char *code, size_t code_cap, char *msg, size_t msg_cap) {
    CGPoint from, to;
    int rc = resolve_point(d, p, "ref", "at", &from, code, code_cap, msg, msg_cap);
    if (rc <= 0) {
        if (rc == 0) scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_INVALID_ARG, "drag requires a source ref or point");
        return false;
    }
    double dx = 0, dy = 0;
    json_t *by = json_object_get(p, "by");
    rc = resolve_point(d, p, "to_ref", "to", &to, code, code_cap, msg, msg_cap);
    if (rc < 0) return false;
    if (rc == 0) {
        if (!json_is_object(by) || !number_pair(by, "dx", "dy", &dx, &dy)) {
            scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_INVALID_ARG, "drag requires to_ref, to {x,y} or by {dx,dy}");
            return false;
        }
        to = CGPointMake(from.x + dx, from.y + dy);
    }
    json_int_t steps = json_integer_value(json_object_get(p, "steps"));
    json_int_t step_ms = json_integer_value(json_object_get(p, "step_ms"));
    if (steps <= 0) steps = 16;
    if (steps > 240) steps = 240;
    if (step_ms <= 0) step_ms = 8;
    if (step_ms > 200) step_ms = 200;
    bool cancel = json_is_true(json_object_get(p, "cancel"));
    json_object_set_new(data, "from", point_json(d, from));
    json_object_set_new(data, "to", point_json(d, to));
    if (!scry_glass_verify_point_owner(d, from.x, from.y, code, code_cap, msg, msg_cap)) return false;
    post_mouse(d, kCGEventMouseMoved, from, kCGMouseButtonLeft, 0, 0, 0, 0);
    if (!hold(d, 12, code, code_cap, msg, msg_cap)) return false;
    post_mouse(d, kCGEventLeftMouseDown, from, kCGMouseButtonLeft, 0, 1, BUTTON_LEFT, 0);
    note_held(d, held_buttons(d), held_modifiers(d));
    json_int_t done = 0;
    for (json_int_t i = 1; i <= steps; i++) {
        if (!hold(d, (uint64_t)step_ms, code, code_cap, msg, msg_cap)) {
            scry_glass_hid_release_held(d);
            json_object_set_new(data, "steps_completed", json_integer(done));
            return false;
        }
        double t = (double)i / (double)steps;
        CGPoint at = CGPointMake(from.x + (to.x - from.x) * t, from.y + (to.y - from.y) * t);
        post_mouse(d, kCGEventLeftMouseDragged, at, kCGMouseButtonLeft, 0, 1, 0, 0);
        done = i;
    }
    json_object_set_new(data, "steps_completed", json_integer(done));
    if (cancel) {
        if (!scry_glass_verify_keyboard_focus(d, code, code_cap, msg, msg_cap)) {
            scry_glass_hid_release_held(d);
            return false;
        }
        post_key(d, 53, true, 0, NULL, 0, 0, 0);
        post_key(d, 53, false, 0, NULL, 0, 0, 0);
        json_object_set_new(data, "cancelled_with_escape", json_true());
        if (!hold(d, 16, code, code_cap, msg, msg_cap)) {
            scry_glass_hid_release_held(d);
            return false;
        }
    }
    post_mouse(d, kCGEventLeftMouseUp, to, kCGMouseButtonLeft, 0, 1, 0, BUTTON_LEFT);
    note_held(d, held_buttons(d), held_modifiers(d));
    return true;
}

static bool op_scroll(ScryGlassDaemon *d, json_t *p, json_t *data, char *code, size_t code_cap, char *msg, size_t msg_cap) {
    CGPoint at;
    int rc = resolve_point(d, p, "ref", "at", &at, code, code_cap, msg, msg_cap);
    if (rc < 0) return false;
    json_t *jdx = json_object_get(p, "dx"), *jdy = json_object_get(p, "dy");
    double dx = json_is_number(jdx) ? json_number_value(jdx) : 0, dy = json_is_number(jdy) ? json_number_value(jdy) : 0;
    if (!isfinite(dx) || !isfinite(dy) || fabs(dx) > 100000 || fabs(dy) > 100000 || (dx == 0 && dy == 0)) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_INVALID_ARG, "scroll requires finite non-zero dx/dy pixels");
        return false;
    }
    CGPoint dest = rc > 0 ? at : cursor_location();
    if (!scry_glass_verify_point_owner(d, dest.x, dest.y, code, code_cap, msg, msg_cap)) return false;
    if (rc > 0) {
        post_mouse(d, kCGEventMouseMoved, at, kCGMouseButtonLeft, 0, 0, 0, 0);
        json_object_set_new(data, "at", point_json(d, at));
        if (!hold(d, 12, code, code_cap, msg, msg_cap)) return false;
    }
    bool momentum = json_is_true(json_object_get(p, "momentum"));
    int32_t qy = (int32_t)lround(dy / 4.0), qx = (int32_t)lround(dx / 4.0);
    int32_t ry = (int32_t)lround(dy) - 3 * qy, rx = (int32_t)lround(dx) - 3 * qx;
    post_scroll(d, 0, 0, 1, 0);
    for (int i = 0; i < 4; i++) {
        if (!hold(d, 8, code, code_cap, msg, msg_cap)) return false;
        post_scroll(d, i < 3 ? qy : ry, i < 3 ? qx : rx, 2, 0);
    }
    post_scroll(d, 0, 0, 4, 0);
    int momentum_events = 0;
    if (momentum) {
        double vy = dy / 8.0, vx = dx / 8.0;
        post_scroll(d, (int32_t)lround(vy), (int32_t)lround(vx), 0, 1);
        momentum_events++;
        for (int i = 0; i < 8; i++) {
            if (!hold(d, 16, code, code_cap, msg, msg_cap)) return false;
            vy *= 0.7;
            vx *= 0.7;
            post_scroll(d, (int32_t)lround(vy), (int32_t)lround(vx), 0, 2);
            momentum_events++;
        }
        post_scroll(d, 0, 0, 0, 3);
        momentum_events++;
    }
    json_object_set_new(data, "dx", json_real(dx));
    json_object_set_new(data, "dy", json_real(dy));
    json_object_set_new(data, "momentum_events", json_integer(momentum_events));
    return true;
}

static bool op_pointer(ScryGlassDaemon *d, const char *op, json_t *p, json_t *data, char *code, size_t code_cap, char *msg, size_t msg_cap) {
    CGPoint at;
    int rc = resolve_point(d, p, "ref", "at", &at, code, code_cap, msg, msg_cap);
    if (rc < 0) return false;
    bool up = !strcmp(op, "up");
    if (rc == 0 && !up) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_INVALID_ARG, "%s requires a ref or point", op);
        return false;
    }
    if (rc == 0) at = cursor_location();
    uint32_t mods = 0;
    if (!parse_modifiers(json_object_get(p, "modifiers"), &mods)) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_INVALID_ARG, "unknown modifier");
        return false;
    }
    json_t *button = json_object_get(p, "button");
    bool right = json_is_string(button) && !strcmp(json_string_value(button), "right");
    json_object_set_new(data, "at", point_json(d, at));
    if (!strcmp(op, "click")) {
        json_int_t count = json_integer_value(json_object_get(p, "count"));
        if (json_is_true(json_object_get(p, "double"))) count = 2;
        if (count <= 0) count = 1;
        if (count > 3) count = 3;
        json_object_set_new(data, "click_count", json_integer(count));
        return do_click(d, at, right, mods, count, code, code_cap, msg, msg_cap);
    }
    if (!strcmp(op, "down")) {
        if (!scry_glass_verify_point_owner(d, at.x, at.y, code, code_cap, msg, msg_cap)) return false;
        post_mouse(d, kCGEventMouseMoved, at, kCGMouseButtonLeft, flags_for(mods), 0, 0, 0);
        if (!hold(d, 12, code, code_cap, msg, msg_cap)) return false;
        post_mouse(d, right ? kCGEventRightMouseDown : kCGEventLeftMouseDown, at, right ? kCGMouseButtonRight : kCGMouseButtonLeft,
                   flags_for(mods), 1, right ? BUTTON_RIGHT : BUTTON_LEFT, 0);
        note_held(d, held_buttons(d), held_modifiers(d));
        return true;
    }
    if (up) {
        uint32_t bit = right ? BUTTON_RIGHT : BUTTON_LEFT;
        json_object_set_new(data, "was_held", json_boolean(held_buttons(d) & bit));
        post_mouse(d, right ? kCGEventRightMouseUp : kCGEventLeftMouseUp, at, right ? kCGMouseButtonRight : kCGMouseButtonLeft,
                   flags_for(mods), 1, 0, bit);
        note_held(d, held_buttons(d), held_modifiers(d));
        return true;
    }
    if (!scry_glass_verify_point_owner(d, at.x, at.y, code, code_cap, msg, msg_cap)) return false;
    post_mouse(d, kCGEventMouseMoved, at, kCGMouseButtonLeft, flags_for(mods), 0, 0, 0);
    json_int_t hold_ms = json_integer_value(json_object_get(p, "hold_ms"));
    json_t *until = json_object_get(p, "until");
    if (hold_ms <= 0 && json_is_string(until)) hold_ms = 1500;
    if (hold_ms > 30000) hold_ms = 30000;
    if (hold_ms > 0 && !hold(d, (uint64_t)hold_ms, code, code_cap, msg, msg_cap)) return false;
    json_object_set_new(data, "hold_ms", json_integer(hold_ms));
    if (json_is_string(until)) {
        json_object_set(data, "until", until);
        json_object_set_new(data, "until_verified", json_false());
    }
    return true;
}

json_t *scry_glass_hid_perform(ScryGlassDaemon *d, const char *op, json_t *params, char *code, size_t code_cap, char *msg, size_t msg_cap) {
    if (!scry_glass_hid_gate(d, code, code_cap, msg, msg_cap)) return NULL;
    json_t *data = json_pack("{s:s,s:s}", "op", op, "input", "hid");
    uint64_t before = atomic_load(&d->synthetic_seen);
    uint64_t start = scry_glass_now_monotonic_ns();
    bool ok;
    if (!strcmp(op, "type")) ok = op_type(d, params, data, code, code_cap, msg, msg_cap);
    else if (!strcmp(op, "press")) ok = op_press(d, params, data, code, code_cap, msg, msg_cap);
    else if (!strcmp(op, "drag")) ok = op_drag(d, params, data, code, code_cap, msg, msg_cap);
    else if (!strcmp(op, "scroll")) ok = op_scroll(d, params, data, code, code_cap, msg, msg_cap);
    else if (!strcmp(op, "click") || !strcmp(op, "down") || !strcmp(op, "up") || !strcmp(op, "hover"))
        ok = op_pointer(d, op, params, data, code, code_cap, msg, msg_cap);
    else ok = scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_UNSUPPORTED, "unsupported HID op %s", op) == 0;
    if (!ok) {
        if (strcmp(op, "down")) scry_glass_hid_release_held(d);
        json_decref(data);
        return NULL;
    }
    json_int_t settle = json_integer_value(json_object_get(params, "settle_ms"));
    if (settle <= 0) settle = 40;
    if (settle > 2000) settle = 2000;
    uint64_t settle_end = scry_glass_now_monotonic_ns() + (uint64_t)settle * 1000000ULL;
    while (scry_glass_now_monotonic_ns() < settle_end && !atomic_load(&d->cancelled)) usleep(2000);
    bool routed = atomic_load(&d->synthetic_seen) > before;
    if (routed) d->evidence.hid_routing_observed = true;
    json_object_set_new(data, "routing_observed", json_boolean(routed));
    json_object_set_new(data, "routing_evidence", json_string(routed ? "session event tap observed tagged synthetic events" :
                                                              d->tap_running ? "tap running but no tagged synthetic event observed" :
                                                                               "no event tap; HID routing unverified"));
    json_object_set_new(data, "duration_us", json_integer((json_int_t)((scry_glass_now_monotonic_ns() - start) / 1000ULL)));
    return data;
}
