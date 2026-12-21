#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/runtime.h>
#include "probe_internal.h"
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>

extern void scry_note_evidence(uint32_t observed);
static atomic_bool enabled, dirty;
static atomic_uint_fast64_t actionID, commits, maxStall, unsatisfiable;
static CFRunLoopObserverRef observer;
static NSHashTable<NSView *> *views;
static uint64_t created, previousCreated, previousDeallocated;
static pthread_t watchdog;
static bool watching;
static uint32_t threshold;
static uint64_t loopPass;

uint64_t scry_instrument_active_action(void) { return atomic_load(&actionID); }
void scry_instrument_set_active_action(uint64_t value) { atomic_store(&actionID, value); }
uint64_t scry_instrument_image_revision(void) { return atomic_load(&commits); }

static uint64_t trace(const char *kind, id object, const char *detail) {
    return scry_ring_push_event(scry_instrument_active_action(), 0, kind,
                                object ? object_getClassName(object) : "", detail, NULL);
}

static void defect(ScryDefectCode code, const char *kind, id target, const char *message,
                   double measured, double limit) {
    ScryFinding f = {
        .code = code, .severity = SCRY_SEVERITY_FAIL, .action_id = scry_instrument_active_action(),
        .measured_value = measured, .threshold_value = limit
    };
    scry_utf8_copy(f.target_id, sizeof(f.target_id), target ? object_getClassName(target) : "main");
    scry_utf8_copy(f.summary, sizeof(f.summary), message);
    f.start_seq = f.end_seq = scry_ring_push_event(f.action_id, 0, kind, f.target_id, message, NULL);
    scry_ring_push_finding(&f);
}

static void mutation(NSView *view, SEL selector, BOOL changes) {
    if (!enabled) return;
    if (![NSThread isMainThread])
        defect(SCRY_DEFECT_MAIN_THREAD_VIOLATION, "main_thread_violation", view, sel_getName(selector), 0, 0);
    if (changes) dirty = true;
}

static void constraint_error(id object) {
    if (!enabled) return;
    unsatisfiable++;
    defect(SCRY_DEFECT_AMBIGUOUS_LAYOUT, "unsatisfiable_constraints", object,
           "Constraint conflict reported by AppKit", 1, 0);
}

static void modal_event(id object, NSWindow *window, bool enter) {
    if (!enabled) return;
    trace(enter ? "modal_enter" : "modal_exit", object, window.title.UTF8String);
    if (enter) scry_driver_notify_modal_entered((__bridge void *)window);
    else scry_driver_notify_modal_exited((__bridge void *)window);
}

static void note_stall(uint64_t us) {
    uint_fast64_t previous = maxStall;
    while (previous < us && !atomic_compare_exchange_weak(&maxStall, &previous, us)) {}
}

@implementation NSApplication (ScryTrace)
- (void)scry_sendEvent:(NSEvent *)event {
    if (enabled && ((NSEventMaskFromType(event.type) & (NSEventMaskLeftMouseDown | NSEventMaskLeftMouseUp |
        NSEventMaskLeftMouseDragged | NSEventMaskMouseMoved | NSEventMaskRightMouseDown | NSEventMaskRightMouseUp |
        NSEventMaskKeyDown | NSEventMaskKeyUp | NSEventMaskScrollWheel)) != 0)) {
        char detail[80];
        snprintf(detail, sizeof(detail), "type=%ld window=%ld", (long)event.type, (long)event.windowNumber);
        trace("send_event", event, detail);
        dirty = true;
    }
    [self scry_sendEvent:event];
}
- (BOOL)scry_sendAction:(SEL)action to:(id)target from:(id)sender {
    if (enabled) {
        char detail[SCRY_MAX_TEXT];
        snprintf(detail, sizeof(detail), "%s target=%s sender=%s", sel_getName(action),
                 target ? object_getClassName(target) : "responder", sender ? object_getClassName(sender) : "nil");
        trace("send_action", target, detail);
        dirty = true;
    }
    if (!enabled || ![NSThread isMainThread]) return [self scry_sendAction:action to:target from:sender];
    uint64_t pass = loopPass, failures = scry_ring_defect_count(SCRY_DEFECT_MAIN_THREAD_STALL);
    uint64_t start = scry_clock_monotonic_ns();
    BOOL result = [self scry_sendAction:action to:target from:sender];
    uint64_t us = (scry_clock_monotonic_ns() - start) / 1000;
    if (enabled && pass == loopPass && us > (uint64_t)threshold * 1000) {
        note_stall(us);
        if (failures == scry_ring_defect_count(SCRY_DEFECT_MAIN_THREAD_STALL))
            defect(SCRY_DEFECT_MAIN_THREAD_STALL, "main_thread_stall", target, sel_getName(action), us / 1000., threshold);
    }
    return result;
}
- (NSModalResponse)scry_runModalForWindow:(NSWindow *)window {
    modal_event(self, window, true);
    @try { return [self scry_runModalForWindow:window]; }
    @finally { modal_event(self, window, false); }
}
- (void)scry_stopModal {
    modal_event(self, self.modalWindow, false);
    [self scry_stopModal];
}
- (void)scry_abortModal {
    modal_event(self, self.modalWindow, false);
    [self scry_abortModal];
}
@end

@implementation NSAlert (ScryTrace)
- (NSModalResponse)scry_runModal {
    modal_event(self, self.window, true);
    @try { return [self scry_runModal]; }
    @finally { modal_event(self, self.window, false); }
}
@end

@implementation NSWindow (ScryTrace)
- (void)scry_visualizeConstraints:(NSArray *)constraints {
    if (constraints.count) constraint_error(self);
    [self scry_visualizeConstraints:constraints];
}
@end

@interface NSView (ScryTrace)
- (instancetype)scry_initWithFrame:(NSRect)frame __attribute__((objc_method_family(init)));
@end

@implementation NSView (ScryTrace)
- (instancetype)scry_initWithFrame:(NSRect)frame {
    self = [self scry_initWithFrame:frame];
    if (enabled && self) {
        @synchronized (views) {
            [views addObject:self];
            created++;
        }
    }
    return self;
}
- (NSView *)scry_hitTest:(NSPoint)point {
    NSView *hit = [self scry_hitTest:point];
    if (enabled && scry_instrument_active_action()) trace("hit_test", hit ?: self, hit ? "hit" : "miss");
    return hit;
}
- (void)scry_layoutSubtreeIfNeeded {
    [self scry_layoutSubtreeIfNeeded];
    if (enabled && (dirty || scry_instrument_active_action())) {
        trace("layout", self, "layoutSubtreeIfNeeded");
        dirty = true;
    }
}
- (void)scry_setNeedsDisplay:(BOOL)value {
    mutation(self, @selector(setNeedsDisplay:), value);
    [self scry_setNeedsDisplay:value];
}
- (void)scry_setNeedsLayout:(BOOL)value {
    mutation(self, @selector(setNeedsLayout:), value);
    [self scry_setNeedsLayout:value];
}
- (void)scry_setFrame:(NSRect)frame {
    mutation(self, @selector(setFrame:), YES);
    [self scry_setFrame:frame];
}
@end

void scry_exchange_method(Class cls, SEL selector, SEL replacement) {
    Method method = class_getInstanceMethod(cls, selector);
    Method other = class_getInstanceMethod(cls, replacement);
    if (!method || !other) return;
    class_addMethod(cls, selector, method_getImplementation(method), method_getTypeEncoding(method));
    method_exchangeImplementations(class_getInstanceMethod(cls, selector), other);
}

static void hook_constraint_failure(Class cls) {
    SEL sel = NSSelectorFromString(@"engine:willBreakConstraint:dueToMutuallyExclusiveConstraints:");
    Method method = class_getInstanceMethod(cls, sel);
    if (!method || method_getNumberOfArguments(method) != 5 || method_getTypeEncoding(method)[0] != 'v') return;
    void (*original)(id, SEL, id, id, id) = (void (*)(id, SEL, id, id, id))method_getImplementation(method);
    class_replaceMethod(cls, sel, imp_implementationWithBlock(^(id object, id engine, id broken, id exclusive) {
        constraint_error(object);
        original(object, sel, engine, broken, exclusive);
    }), method_getTypeEncoding(method));
}

static void *watch_main(void *unused) {
    (void)unused;
    pthread_setname_np("scry.main-watch");
    while (enabled) {
        @autoreleasepool {
            dispatch_semaphore_t ack = dispatch_semaphore_create(0);
            __block uint64_t answered = 0;
            uint64_t start = scry_clock_monotonic_ns();
            CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopCommonModes, ^{
                answered = scry_clock_monotonic_ns();
                dispatch_semaphore_signal(ack);
            });
            CFRunLoopWakeUp(CFRunLoopGetMain());
            bool reported = false;
            while (enabled) {
                int64_t wait = (int64_t)MIN(threshold, 20u) * NSEC_PER_MSEC;
                bool done = dispatch_semaphore_wait(ack, dispatch_time(DISPATCH_TIME_NOW, wait)) == 0;
                uint64_t us = ((done ? answered : scry_clock_monotonic_ns()) - start) / 1000;
                if (enabled && us > (uint64_t)threshold * 1000) {
                    note_stall(us);
                    if (!reported) {
                        defect(SCRY_DEFECT_MAIN_THREAD_STALL, "main_thread_stall", nil,
                               "Main run loop exceeded response threshold", us / 1000., threshold);
                        reported = true;
                    }
                }
                if (done) break;
            }
        }
        if (enabled) usleep(20000);
    }
    return NULL;
}

void scry_instrument_install(uint32_t stall_threshold_ms) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
#define TRACE(cls, name) scry_exchange_method(cls.class, @selector(name), @selector(scry_##name))
        TRACE(NSApplication, sendEvent:);
        TRACE(NSApplication, sendAction:to:from:);
        TRACE(NSApplication, runModalForWindow:);
        TRACE(NSApplication, stopModal);
        TRACE(NSApplication, abortModal);
        TRACE(NSAlert, runModal);
        TRACE(NSView, initWithFrame:);
        TRACE(NSView, hitTest:);
        TRACE(NSView, layoutSubtreeIfNeeded);
        TRACE(NSView, setNeedsDisplay:);
        TRACE(NSView, setNeedsLayout:);
        TRACE(NSView, setFrame:);
        TRACE(NSWindow, visualizeConstraints:);
        hook_constraint_failure(NSWindow.class);
        hook_constraint_failure(NSView.class);
    });
    if (enabled) return;
    views = [NSHashTable hashTableWithOptions:NSPointerFunctionsWeakMemory | NSPointerFunctionsObjectPointerPersonality];
    previousCreated = previousDeallocated = created = 0;
    commits = maxStall = unsatisfiable = 0;
    threshold = stall_threshold_ms ?: SCRY_PROBE_DEFAULT_STALL_MS;
    enabled = true;
    dirty = false;
    observer = CFRunLoopObserverCreateWithHandler(kCFAllocatorDefault, kCFRunLoopBeforeWaiting, true, 2000001,
        ^(CFRunLoopObserverRef obs, CFRunLoopActivity activity) {
            (void)obs;
            (void)activity;
            loopPass++;
            if (enabled && atomic_exchange(&dirty, false)) {
                commits++;
                scry_note_evidence(SCRY_CAP_CA_COMMITS);
                trace("ca_commit", nil, "order=2000001");
            }
        });
    CFRunLoopRef main = CFRunLoopGetMain();
    CFRunLoopAddObserver(main, observer, kCFRunLoopCommonModes);
    CFRunLoopAddObserver(main, observer, (__bridge CFStringRef)NSEventTrackingRunLoopMode);
    CFRunLoopAddObserver(main, observer, (__bridge CFStringRef)NSModalPanelRunLoopMode);
    watching = pthread_create(&watchdog, NULL, watch_main, NULL) == 0;
}

void scry_instrument_stop(void) {
    enabled = false;
    if (watching) pthread_join(watchdog, NULL);
    watching = false;
    if (observer) {
        CFRunLoopObserverInvalidate(observer);
        CFRelease(observer);
        observer = NULL;
    }
    scry_instrument_set_active_action(0);
}

static json_t *scalar(Ivar ivar, id obj) {
    const char *type = ivar_getTypeEncoding(ivar);
    ptrdiff_t offset = ivar_getOffset(ivar);
    if (!type || !*type || type[1] || !strchr("cBiIqQlLsSfd", *type) || offset < 0) return NULL;
    NSUInteger bytes = 0;
    NSGetSizeAndAlignment(type, &bytes, NULL);
    if ((size_t)offset + bytes > class_getInstanceSize(object_getClass(obj))) return NULL;
    union { signed char c; bool B; int i; unsigned I; long long q; unsigned long long Q;
            long l; unsigned long L; short s; unsigned short S; float f; double d; } value;
    if (bytes > sizeof(value)) return NULL;
    memcpy(&value, (const uint8_t *)(__bridge const void *)obj + offset, bytes);
    switch (*type) {
        case 'c': return json_boolean(value.c);
        case 'B': return json_boolean(value.B);
        case 'i': return json_integer(value.i);
        case 'I': return json_integer(value.I);
        case 'q': return json_integer(value.q);
        case 'Q': case 'L': {
            if (value.Q <= INT64_MAX) return json_integer((json_int_t)value.Q);
            char digits[24];
            snprintf(digits, sizeof(digits), "%llu", value.Q);
            return json_string(digits);
        }
        case 'l': return json_integer(value.l);
        case 's': return json_integer(value.s);
        case 'S': return json_integer(value.S);
        case 'f': return json_real(value.f);
        case 'd': return json_real(value.d);
        default: return NULL;
    }
}

bool scry_user_class(Class cls) {
    const char *name = class_getName(cls);
    const char *image = class_getImageName(cls);
    return name[0] != '_' && strncmp(name, "NS", 2) && strncmp(name, "CA", 2) && strncmp(name, "CF", 2) &&
           (!image || (strncmp(image, "/System/", 8) && strncmp(image, "/usr/lib/", 9)));
}

static void snapshot(json_t *dict, id obj, int depth) {
    if (!obj) return;
    char key[SCRY_MAX_TEXT];
    snprintf(key, sizeof(key), "%s:%p", object_getClassName(obj), (__bridge void *)obj);
    for (Class c = object_getClass(obj); c && scry_user_class(c); c = class_getSuperclass(c)) {
        unsigned count;
        Ivar *ivars = class_copyIvarList(c, &count);
        for (unsigned i = 0; i < count; ++i) {
            json_t *number = scalar(ivars[i], obj);
            if (!number) continue;
            if (!json_object_get(dict, key)) json_object_set_new(dict, key, json_object());
            json_object_set_new(json_object_get(dict, key), ivar_getName(ivars[i]), number);
        }
        free(ivars);
    }
    if (depth > 0) for (NSView *child in [(NSView *)obj subviews]) snapshot(dict, child, depth - 1);
}

json_t *scry_instrument_snapshot_ivars(void) {
    json_t *dict = json_object();
    for (NSWindow *window in NSApp.windows) {
        snapshot(dict, window, 0);
        snapshot(dict, window.delegate, 0);
        snapshot(dict, window.windowController, 0);
        snapshot(dict, window.contentView, 3);
    }
    return dict;
}

json_t *scry_instrument_diff_ivars(json_t *before, json_t *after) {
    json_t *diff = json_array();
    const char *object, *name;
    json_t *fields, *old;
    json_object_foreach(before, object, fields) {
        json_object_foreach(fields, name, old) {
            json_t *value = json_object_get(json_object_get(after, object), name);
            if (value && !json_equal(value, old))
                json_array_append_new(diff, json_pack("{s:s,s:s,s:O,s:O}", "object", object, "ivar", name,
                                                      "before", old, "after", value));
        }
    }
    return diff;
}

static size_t ambiguous(NSView *view) {
    size_t count = view.hasAmbiguousLayout;
    for (NSView *child in view.subviews) count += ambiguous(child);
    return count;
}

json_t *scry_instrument_collect_metrics(bool reset_deltas) {
    json_t *metrics = json_object();
    task_power_info_data_t power;
    mach_msg_type_number_t count = TASK_POWER_INFO_COUNT;
    kern_return_t rc = task_info(mach_task_self(), TASK_POWER_INFO, (task_info_t)&power, &count);
    json_t *energy = json_pack("{s:b,s:i}", "available", rc == KERN_SUCCESS, "kern_return", rc);
    if (rc == KERN_SUCCESS) {
        json_object_set_new(energy, "interrupt_wakeups", json_integer(power.task_interrupt_wakeups));
        json_object_set_new(energy, "platform_idle_wakeups", json_integer(power.task_platform_idle_wakeups));
        json_object_set_new(energy, "total_user_ns", json_integer(scry_clock_mach_ticks_to_ns(power.total_user)));
        json_object_set_new(energy, "total_system_ns", json_integer(scry_clock_mach_ticks_to_ns(power.total_system)));
    }
    json_object_set_new(metrics, "task_power_info", energy);
    task_vm_info_data_t vm;
    count = TASK_VM_INFO_COUNT;
    rc = task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vm, &count);
    json_t *memory = json_pack("{s:b,s:i}", "available", rc == KERN_SUCCESS, "kern_return", rc);
    if (rc == KERN_SUCCESS) json_object_set_new(memory, "phys_footprint_bytes", json_integer(vm.phys_footprint));
    json_object_set_new(metrics, "task_vm_info", memory);
    size_t ambiguousCount = 0;
    for (NSWindow *window in NSApp.windows) ambiguousCount += ambiguous(window.contentView);
#define METRIC(key, value) json_object_set_new(metrics, key, json_integer((json_int_t)(value)))
    METRIC("ambiguous_layout", ambiguousCount);
    METRIC("unsatisfiable_constraints", unsatisfiable);
    @synchronized (views) {
        uint64_t live = views.allObjects.count;
        uint64_t deallocated = created - live;
        METRIC("tracked_views", views.count);
        METRIC("live_views", live);
        METRIC("created_views", created);
        METRIC("deallocated_views", deallocated);
        METRIC("view_churn", created - previousCreated + deallocated - previousDeallocated);
        if (reset_deltas) {
            previousCreated = created;
            previousDeallocated = deallocated;
        }
    }
    json_object_set_new(metrics, "watchdog_available", json_boolean(watching));
    METRIC("stalls_count", scry_ring_defect_count(SCRY_DEFECT_MAIN_THREAD_STALL));
    METRIC("max_stall_us", maxStall);
    METRIC("denied_effects", scry_ring_defect_count(SCRY_DEFECT_DENIED_EFFECT));
    METRIC("main_thread_violations", scry_ring_defect_count(SCRY_DEFECT_MAIN_THREAD_VIOLATION));
    METRIC("events_total", scry_ring_total_events());
    METRIC("dropped_events", scry_ring_dropped_events());
    METRIC("dropped_findings", scry_ring_dropped_findings());
    METRIC("dropped_ipc_frames", scry_ipc_dropped_frames());
    METRIC("ca_commits", commits);
    return metrics;
}
