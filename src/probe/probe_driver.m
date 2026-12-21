#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include "probe_internal.h"
#include <pthread.h>
#include <stdatomic.h>

extern void scry_exchange_method(Class cls, SEL selector, SEL replacement);
extern bool scry_user_class(Class cls);
extern void scry_note_evidence(uint32_t observed);
extern uint64_t scry_instrument_image_revision(void);

static pthread_mutex_t queueLock = PTHREAD_MUTEX_INITIALIZER;
static NSMutableArray<dispatch_block_t> *queue;
static CFRunLoopSourceRef source;
static atomic_bool offscreen;
static bool busy;
static __weak NSWindow *pendingModal;

static void wake_queue(void) {
    pthread_mutex_lock(&queueLock);
    if (source && queue.count) {
        CFRunLoopSourceSignal(source);
        CFRunLoopWakeUp(CFRunLoopGetMain());
    }
    pthread_mutex_unlock(&queueLock);
}

static void enqueue(dispatch_block_t block) {
    pthread_mutex_lock(&queueLock);
    if (source) [queue addObject:[block copy]];
    pthread_mutex_unlock(&queueLock);
    wake_queue();
}

static void perform(void *info) {
    (void)info;
    if (busy) return;
    @autoreleasepool {
        pthread_mutex_lock(&queueLock);
        dispatch_block_t next = queue.firstObject;
        if (next) [queue removeObjectAtIndex:0];
        pthread_mutex_unlock(&queueLock);
        if (!next) return;
        busy = true;
        @try { next(); }
        @finally {
            busy = false;
            wake_queue();
        }
    }
}

static void park(NSWindow *window) {
    if (!offscreen) return;
    NSPoint origin = NSMakePoint(-20000, -20000);
    if (window.alphaValue != 0) window.alphaValue = 0;
    if (!NSEqualPoints(window.frame.origin, origin)) [window setFrameOrigin:origin];
}

@implementation NSWindow (ScryPlacement)
- (NSRect)scry_constrainFrameRect:(NSRect)rect toScreen:(NSScreen *)screen {
    if (offscreen && rect.origin.x <= -10000) return rect;
    return [self scry_constrainFrameRect:rect toScreen:screen];
}
- (void)scry_orderFront:(id)sender {
    park(self);
    [self scry_orderFront:sender];
}
- (void)scry_makeKeyAndOrderFront:(id)sender {
    if (offscreen) [self orderFront:sender];
    else [self scry_makeKeyAndOrderFront:sender];
}
- (void)scry_orderWindow:(NSWindowOrderingMode)place relativeTo:(NSInteger)number {
    if (place != NSWindowOut) park(self);
    [self scry_orderWindow:place relativeTo:number];
}
@end

NSArray<NSWindow *> *scry_driver_windows(void) {
    NSMutableArray *result = [NSMutableArray array];
    NSWindow *modal = NSApp.modalWindow ?: pendingModal;
    if (modal) [result addObject:modal];
    for (NSWindow *w in NSApp.windows) {
        if (w != modal && w.isVisible && w.contentView) [result addObject:w];
    }
    return result;
}

double scry_driver_backing_scale(void) {
    return scry_driver_windows().firstObject.backingScaleFactor ?: NSScreen.mainScreen.backingScaleFactor ?: 1.;
}

const char *scry_driver_bundle_id(void) {
    return (NSBundle.mainBundle.bundleIdentifier ?: NSProcessInfo.processInfo.processName).UTF8String;
}

static NSString *string_param(json_t *params, const char *key) {
    const char *str = json_string_value(json_object_get(params, key));
    return str ? @(str) : nil;
}

static double number_param(json_t *params, const char *key) {
    return json_number_value(json_object_get(params, key));
}

static json_t *fidelity(double scale) {
    ScryFidelityLedger ledger = scry_probe_fidelity_ledger(SCRY_CAPTURE_LAYER, false, scale);
    return scry_json_from_fidelity(&ledger);
}

@interface ScryTarget : NSObject
@property(nonatomic, weak) NSView *view;
@property(nonatomic, weak) NSWindow *window;
@property(nonatomic, copy) NSString *role, *title, *identifier, *locator, *owner, *parent, *value, *className;
@property(nonatomic) NSRect frame;
@property(nonatomic) BOOL enabled;
@property(nonatomic) NSInteger segment;
@end
@implementation ScryTarget
@end

static NSDictionary<NSString *, ScryTarget *> *refs;
static AXError warmupError;
static bool warmed;

static id ax(id obj, SEL selector) {
    if (![obj respondsToSelector:selector]) return nil;
    return ((id (*)(id, SEL))objc_msgSend)(obj, selector);
}

static NSString *text_value(id obj) {
    if ([obj isKindOfClass:NSString.class]) return obj;
    if ([obj isKindOfClass:NSAttributedString.class]) return [obj string];
    if ([obj isKindOfClass:NSNumber.class]) return [obj stringValue];
    return nil;
}

static NSString *ivar_owner(NSView *view) {
    NSWindow *w = view.window;
    for (id owner in @[(id)w.delegate ?: NSNull.null, w.windowController ?: NSNull.null, w.contentView ?: NSNull.null,
                       view.superview ?: NSNull.null, (id)NSApp.delegate ?: NSNull.null]) {
        for (Class c = object_getClass(owner); c && scry_user_class(c); c = class_getSuperclass(c)) {
            unsigned count;
            Ivar *list = class_copyIvarList(c, &count);
            NSString *found = nil;
            for (unsigned i = 0; i < count; ++i) {
                const char *type = ivar_getTypeEncoding(list[i]);
                if (type && *type == '@' && object_getIvar(owner, list[i]) == view) {
                    found = @(ivar_getName(list[i]));
                    break;
                }
            }
            free(list);
            if (found) return found;
        }
    }
    return @"";
}

static NSRect window_rect(NSWindow *w, NSRect r) {
    r.origin.y = NSHeight(w.frame) - NSMaxY(r);
    return r;
}

static NSRect ax_frame(id obj, NSWindow *window) {
    if (![obj respondsToSelector:@selector(accessibilityFrame)]) return NSZeroRect;
    NSRect rect = [obj accessibilityFrame];
    return window_rect(window, [window convertRectFromScreen:rect]);
}

static NSString *add_node(NSMutableDictionary *nodes, NSView *view, id obj, NSString *parent,
                          NSString *path, NSRect frame, NSInteger segment) {
    ScryTarget *node = [ScryTarget new];
    node.view = view;
    node.window = view.window;
    node.className = NSStringFromClass(object_getClass(obj));
    node.segment = segment;
    node.parent = parent ?: @"";
    node.frame = frame;
    node.owner = ivar_owner(view);
    node.enabled = ![view isKindOfClass:NSControl.class] || [(NSControl *)view isEnabled];
    if ([obj respondsToSelector:@selector(isAccessibilityEnabled)]) node.enabled &= [obj isAccessibilityEnabled];
    node.role = text_value(ax(obj, @selector(accessibilityRole))) ?: @"AXUnknown";
    node.title = text_value(ax(obj, @selector(accessibilityTitle)));
    if (!node.title.length) node.title = text_value(ax(obj, @selector(accessibilityLabel))) ?: @"";
    node.value = text_value(ax(obj, @selector(accessibilityValue))) ?: @"";
    node.identifier = text_value(ax(obj, @selector(accessibilityIdentifier)));
    if (!node.identifier.length) node.identifier = view.accessibilityIdentifier ?: view.identifier ?: @"";
    if ([view isKindOfClass:NSButton.class] && obj != view) {
        node.role = @"AXButton";
        node.title = [(NSButton *)view title];
    } else if (segment >= 0) {
        NSSegmentedControl *control = (NSSegmentedControl *)view;
        node.enabled &= [control isEnabledForSegment:segment];
        node.role = @"AXButton";
        node.title = [control labelForSegment:segment] ?: @"";
        node.value = [control isSelectedForSegment:segment] ? @"1" : @"0";
    }
    node.locator = [NSString stringWithFormat:@"%@/%@:%@:%@", path, node.role, node.identifier, node.title];
    NSString *ref = [NSString stringWithFormat:@"@e%lu", (unsigned long)nodes.count + 1];
    nodes[ref] = node;
    return ref;
}

static void walk_ax(NSMutableDictionary *nodes, NSView *host, id obj, NSString *parent,
                    NSString *path, NSHashTable *visited, unsigned depth) {
    if (depth > 32 || nodes.count >= 4096 || [visited containsObject:obj]) return;
    [visited addObject:obj];
    NSArray *children = ax(obj, @selector(accessibilityChildren));
    if (![children isKindOfClass:NSArray.class]) return;
    NSUInteger i = 0;
    for (id child in children) {
        if (nodes.count >= 4096) break;
        if ([visited containsObject:child]) continue;
        NSString *here = [path stringByAppendingFormat:@"/ax%lu", (unsigned long)i++];
        NSString *ref = add_node(nodes, host, child, parent, here, ax_frame(child, host.window), -1);
        walk_ax(nodes, host, child, ref, here, visited, depth + 1);
    }
}

static void walk_view(NSMutableDictionary *nodes, NSView *view, NSString *parent, NSString *path, unsigned depth) {
    if (!view || view.hidden || !view.window || nodes.count >= 4096 || depth > 64) return;
    BOOL hosting = [NSStringFromClass(object_getClass(view)) containsString:@"NSHostingView"];
    if (hosting && !warmed) {
        AXUIElementRef app = AXUIElementCreateApplication(getpid());
        CFTypeRef children = NULL;
        warmupError = AXUIElementCopyAttributeValue(app, kAXChildrenAttribute, &children);
        if (children) CFRelease(children);
        CFRelease(app);
        warmed = true;
    }
    NSRect frame = window_rect(view.window, [view convertRect:view.bounds toView:nil]);
    NSString *ref = add_node(nodes, view, view, parent, path, frame, -1);
    if (hosting) {
        walk_ax(nodes, view, view, ref, path, [NSHashTable hashTableWithOptions:NSPointerFunctionsObjectPointerPersonality], 0);
    }
    if ([view isKindOfClass:NSButton.class]) {
        add_node(nodes, view, [(NSButton *)view cell], ref, [path stringByAppendingString:@"/cell"], frame, -1);
    } else if ([view isKindOfClass:NSSegmentedControl.class]) {
        NSSegmentedControl *control = (NSSegmentedControl *)view;
        id cell = control.cell;
        NSString *cellPath = [path stringByAppendingString:@"/cell"];
        NSString *cellRef = add_node(nodes, view, cell, ref, cellPath, frame, -1);
        NSArray *children = ax(cell, @selector(accessibilityChildren));
        NSInteger count = control.segmentCount;
        CGFloat fixed = 0, x = frame.origin.x;
        NSInteger automatic = 0;
        for (NSInteger i = 0; i < count; ++i) {
            CGFloat width = [control widthForSegment:i];
            if (width > 0) fixed += width;
            else automatic++;
        }
        for (NSInteger i = 0; i < count && nodes.count < 4096; ++i) {
            id child = i < (NSInteger)children.count ? children[i] : nil;
            NSRect r = ax_frame(child, view.window);
            CGFloat width = [control widthForSegment:i];
            if (width <= 0) width = (NSWidth(frame) - fixed) / MAX(1, automatic);
            if (NSIsEmptyRect(r) || !NSIntersectsRect(r, frame) || NSEqualRects(r, frame))
                r = NSMakeRect(x, frame.origin.y, width, NSHeight(frame));
            x += width;
            add_node(nodes, view, child ?: cell, cellRef, [cellPath stringByAppendingFormat:@"/%ld", (long)i], r, i);
        }
    }
    NSUInteger index = 0;
    for (NSView *child in view.subviews) {
        NSString *next = [path stringByAppendingFormat:@"/%lu", (unsigned long)index++];
        walk_view(nodes, child, ref, next, depth + 1);
    }
}

static NSDictionary *live_tree(NSArray<NSWindow *> *windows) {
    NSMutableDictionary *nodes = [NSMutableDictionary dictionary];
    for (NSWindow *w in windows) {
        [w.contentView layoutSubtreeIfNeeded];
        walk_view(nodes, w.contentView, nil, [NSString stringWithFormat:@"window:%ld", (long)w.windowNumber], 0);
    }
    return nodes;
}

static json_t *describe(void) {
    NSArray *windows = scry_driver_windows();
    refs = live_tree(windows);
    if (refs.count) scry_note_evidence(SCRY_CAP_GEOMETRY | SCRY_CAP_SEMANTICS);
    uint32_t generation = scry_ring_bump_generation();
    json_t *list = json_array(), *elements = json_array();
    for (NSWindow *w in windows) {
        json_array_append_new(list, json_pack("{s:I,s:s,s:f,s:f,s:f,s:f,s:f,s:f,s:b}",
            "window_number", (json_int_t)w.windowNumber, "title", w.title.UTF8String, "backing_scale", (double)w.backingScaleFactor,
            "x", NSMinX(w.frame), "y", NSMinY(w.frame), "width", NSWidth(w.frame), "height", NSHeight(w.frame),
            "alpha", (double)w.alphaValue, "modal", w == (NSApp.modalWindow ?: pendingModal)));
    }
    for (NSUInteger i = 1; i <= refs.count; ++i) {
        NSString *ref = [NSString stringWithFormat:@"@e%lu", (unsigned long)i];
        ScryTarget *n = refs[ref];
        json_t *node = json_pack("{s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:b,s:I,s:I,s:f,s:I,s:s}",
            "ref", ref.UTF8String, "parent", n.parent.UTF8String, "class", n.className.UTF8String,
            "role", n.role.UTF8String, "title", n.title.UTF8String, "identifier", n.identifier.UTF8String,
            "value", n.value.UTF8String, "semantic_locator", n.locator.UTF8String, "owning_ivar", n.owner.UTF8String,
            "enabled", n.enabled, "window_number", (json_int_t)n.window.windowNumber, "generation", (json_int_t)generation,
            "backing_scale", (double)n.window.backingScaleFactor, "image_revision", (json_int_t)scry_instrument_image_revision(),
            "coordinate_origin", "window_top_left");
        json_object_set_new(node, "frame", json_pack("{s:f,s:f,s:f,s:f}", "x", NSMinX(n.frame), "y", NSMinY(n.frame),
                                                    "w", NSWidth(n.frame), "h", NSHeight(n.frame)));
        if (n.segment >= 0) json_object_set_new(node, "segment", json_integer(n.segment));
        json_array_append_new(elements, node);
    }
    json_t *result = json_pack("{s:I,s:I,s:s,s:o,s:o,s:b,s:o}", "generation", (json_int_t)generation,
        "image_revision", (json_int_t)scry_instrument_image_revision(), "coordinate_origin", "window_top_left",
        "windows", list, "elements", elements, "ax_warmed", warmed, "fidelity", fidelity(scry_driver_backing_scale()));
    if (warmed) json_object_set_new(result, "ax_warmup_result", json_integer(warmupError));
    return result;
}

@interface ScryAction : NSObject
@property(nonatomic) int64_t request;
@property(nonatomic) uint64_t action, start;
@property(nonatomic) BOOL sent;
@property(nonatomic) json_t *before, *result;
@property(nonatomic, strong) NSWindow *window;
@end
@implementation ScryAction
- (void)dealloc {
    json_decref(_before);
    json_decref(_result);
}
@end

@interface ScryGesture : NSObject
@property(nonatomic, weak) NSWindow *window;
@property(nonatomic) NSInteger number;
@property(nonatomic) NSPoint location;
@property(nonatomic) NSEventModifierFlags modifiers;
@property(nonatomic) uint64_t action;
@property(nonatomic) BOOL tracking;
@property(nonatomic, strong) ScryAction *releaseAction;
@end
@implementation ScryGesture
@end

static ScryAction *current;
static ScryGesture *gesture;
static ScryGesture *trackingGesture;

static void respond(ScryAction *action, const char *status, NSString *error) {
    if (!action || action.sent) return;
    action.sent = YES;
    uint64_t end = scry_ring_push_event(action.action, action.start, "action_end", "", status, NULL);
    json_t *after = scry_instrument_snapshot_ivars();
    json_t *receipt = action.result;
    json_object_set_new(receipt, "action_id", json_integer(action.action));
    json_object_set_new(receipt, "status", json_string(status));
    json_object_set_new(receipt, "start_seq", json_integer(action.start));
    json_object_set_new(receipt, "end_seq", json_integer(end));
    json_object_set_new(receipt, "generation", json_integer(scry_ring_generation()));
    json_object_set_new(receipt, "image_revision", json_integer(scry_instrument_image_revision()));
    json_object_set_new(receipt, "dropped_events", json_integer(scry_ring_dropped_events()));
    json_object_set_new(receipt, "dropped_findings", json_integer(scry_ring_dropped_findings()));
    json_object_set_new(receipt, "dropped_ipc_frames", json_integer(scry_ipc_dropped_frames()));
    json_object_set_new(receipt, "findings", scry_ring_findings_json_range(action.start, end, action.action));
    json_object_set_new(receipt, "ivar_diffs", scry_instrument_diff_ivars(action.before, after));
    json_object_set_new(receipt, "fidelity", fidelity(action.window.backingScaleFactor ?: scry_driver_backing_scale()));
    json_decref(after);
    if (!error) scry_ipc_send_ok(action.request, json_incref(receipt));
    else {
        json_t *response = json_pack("{s:i,s:I,s:b,s:s,s:O}", "v", SCRY_IPC_VERSION, "id", (json_int_t)action.request,
                                     "ok", 0, "error", error.UTF8String, "result", receipt);
        size_t length = 0;
        char *line = scry_ipc_encode_line(response, &length);
        if (line) scry_ipc_send_response_line(line, length);
        else scry_ipc_send_error(action.request, error.UTF8String);
        free(line);
        json_decref(response);
    }
}

void scry_driver_notify_modal_entered(void *ptr) {
    NSWindow *window = (__bridge NSWindow *)ptr;
    pendingModal = window;
    scry_note_evidence(SCRY_CAP_MODALS);
    park(window);
    if (offscreen && window.windowNumber <= 0) [window orderFront:nil];
    ScryAction *pending = (current && !current.sent) ? current : (trackingGesture ? trackingGesture.releaseAction : nil);
    if (pending && !pending.sent) {
        json_object_set_new(pending.result, "modal_window_number", json_integer(window.windowNumber));
        respond(pending, "modal_pending", nil);
        scry_instrument_set_active_action(0);
    }
    busy = false;
    wake_queue();
}

void scry_driver_notify_modal_exited(void *ptr) {
    if (pendingModal == (__bridge NSWindow *)ptr) pendingModal = nil;
}

static NSString *stale(NSString *ref, NSString *reason) {
    NSString *message = [NSString stringWithFormat:@"STALE %@: %@", ref ?: @"coordinate", reason];
    ScryFinding finding = {.code = SCRY_DEFECT_STALE_TARGET, .severity = SCRY_SEVERITY_FAIL, .action_id = current.action};
    scry_utf8_copy(finding.summary, sizeof(finding.summary), message.UTF8String);
    scry_utf8_copy(finding.target_id, sizeof(finding.target_id), ref.UTF8String);
    finding.start_seq = finding.end_seq = scry_ring_push_event(current.action, current.start, "stale_target",
                                                               finding.target_id, finding.summary, NULL);
    scry_ring_push_finding(&finding);
    return message;
}

static NSString *resolve(json_t *p, ScryTarget **target, NSPoint *location, BOOL requirePoint) {
    NSString *ref = string_param(p, "ref") ?: string_param(p, "target");
    json_t *expected = json_object_get(p, "expected_generation");
    if (expected && (!json_is_integer(expected) || json_integer_value(expected) != scry_ring_generation()))
        return stale(ref, @"generation changed");
    expected = json_object_get(p, "expected_image_revision");
    if (expected && (!json_is_integer(expected) || json_integer_value(expected) != (json_int_t)scry_instrument_image_revision()))
        return stale(ref, @"image revision changed");
    NSArray<NSWindow *> *windows = scry_driver_windows();
    NSWindow *window = windows.firstObject;
    json_t *number = json_object_get(p, "window_number");
    json_t *index = json_object_get(p, "window_index");
    if (number && index) return @"specify only one window selector";
    if (number) {
        window = nil;
        for (NSWindow *w in windows) if (w.windowNumber == json_integer_value(number)) window = w;
    }
    if (index) {
        NSUInteger i = (NSUInteger)json_integer_value(index);
        window = json_is_integer(index) && i < windows.count ? windows[i] : nil;
    }
    if (!window) return stale(ref, @"window no longer available");
    ScryTarget *node = nil;
    if (ref) {
        ScryTarget *old = refs[ref];
        if (!old || !old.view || !old.window || ![windows containsObject:old.window]) return stale(ref, @"element disappeared");
        if ((number || index) && old.window != window) return stale(ref, @"window changed");
        window = old.window;
        NSDictionary *live = live_tree(@[window]);
        for (ScryTarget *candidate in live.allValues) {
            if (candidate.view == old.view && [candidate.locator isEqual:old.locator] &&
                [candidate.owner isEqual:old.owner]) { node = candidate; break; }
        }
        if (!node) return stale(ref, @"semantic locator or owning ivar changed");
        *location = NSMakePoint(NSMidX(node.frame), NSHeight(window.frame) - NSMidY(node.frame));
        if (requirePoint && NSIsEmptyRect(node.frame)) return stale(ref, @"empty target frame");
    } else {
        json_t *x = json_object_get(p, "x"), *y = json_object_get(p, "y");
        if (requirePoint || x || y) {
            if (!json_is_number(x) || !json_is_number(y)) return @"expected ref or numeric x and y";
            *location = NSMakePoint(json_number_value(x), NSHeight(window.frame) - json_number_value(y));
            if (!NSPointInRect(*location, NSMakeRect(0, 0, NSWidth(window.frame), NSHeight(window.frame))))
                return stale(nil, @"coordinate outside window");
        }
    }
    for (NSString *key in @[@"title", @"role", @"identifier", @"semantic_locator"]) {
        NSString *param = [@"expected_" stringByAppendingString:key];
        if (!json_object_get(p, param.UTF8String)) continue;
        NSString *want = string_param(p, param.UTF8String);
        NSString *actual = [key isEqual:@"semantic_locator"] ? node.locator : [node valueForKey:key];
        if (!want || ![actual isEqual:want])
            return stale(ref, [NSString stringWithFormat:@"expected %@ %@, now %@", key, want, actual]);
    }
    if (NSApp.modalWindow && NSApp.modalWindow != window) return @"target is behind modal window";
    if (node && !node.enabled) return @"target is disabled";
    if (requirePoint) {
        NSView *hit = [window.contentView.superview hitTest:*location];
        for (NSView *v = hit; v; v = v.superview)
            if ([v isKindOfClass:NSControl.class] && ![(NSControl *)v isEnabled]) return @"target is disabled";
    }
    current.window = window;
    *target = node;
    return nil;
}

static NSEventModifierFlags modifiers(json_t *p) {
    json_t *value = json_object_get(p, "modifiers");
    if (json_is_integer(value)) return json_integer_value(value);
    NSString *names = string_param(p, "modifiers") ?: @"";
    NSEventModifierFlags flags = 0;
    for (NSString *name in [names componentsSeparatedByString:@","]) {
        if ([name isEqual:@"shift"]) flags |= NSEventModifierFlagShift;
        if ([name isEqual:@"cmd"]) flags |= NSEventModifierFlagCommand;
        if ([name isEqual:@"opt"]) flags |= NSEventModifierFlagOption;
        if ([name isEqual:@"ctrl"]) flags |= NSEventModifierFlagControl;
    }
    return flags;
}

static NSEvent *mouse(NSWindow *window, NSEventType type, NSPoint location, NSEventModifierFlags flags) {
    return [NSEvent mouseEventWithType:type location:location modifierFlags:flags
              timestamp:NSProcessInfo.processInfo.systemUptime windowNumber:window.windowNumber context:nil
              eventNumber:0 clickCount:type == NSEventTypeMouseMoved ? 0 : 1 pressure:type == NSEventTypeLeftMouseUp ? 0 : 1];
}

static void pump_mouse(void) {
    for (NSRunLoopMode mode in @[NSEventTrackingRunLoopMode, NSDefaultRunLoopMode]) {
        for (int i = 0; i < 4; ++i) {
            NSEvent *queued = [NSApp nextEventMatchingMask:NSEventMaskLeftMouseDragged | NSEventMaskLeftMouseUp
                                                 untilDate:NSDate.distantPast inMode:mode dequeue:YES];
            if (!queued) break;
            [NSApp sendEvent:queued];
        }
    }
}

static void commit_action(NSWindow *window) {
    [window.contentView layoutSubtreeIfNeeded];
    [window displayIfNeeded];
    [CATransaction flush];
    uint64_t revision = scry_instrument_image_revision();
    uint64_t deadline = scry_clock_monotonic_ns() + 100 * NSEC_PER_MSEC;
    do {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.002, false);
    } while (scry_instrument_image_revision() == revision && scry_clock_monotonic_ns() < deadline);
}

static NSString *mouse_input(NSString *op, json_t *p, NSPoint point) {
    NSWindow *window = current.window;
    NSEventModifierFlags flags = modifiers(p);
    if ([op isEqual:@"hover"]) {
        [NSApp sendEvent:mouse(window, NSEventTypeMouseMoved, point, flags)];
        return nil;
    }
    if (gesture) return @"mouse already down";
    NSEvent *down = mouse(window, NSEventTypeLeftMouseDown, point, flags);
    if ([op isEqual:@"down"]) {
        ScryGesture *held = [ScryGesture new];
        held.window = window;
        held.number = window.windowNumber;
        held.location = point;
        held.modifiers = flags;
        held.action = current.action;
        held.tracking = YES;
        gesture = held;
        trackingGesture = held;
        json_object_set_new(current.result, "gesture_id", json_integer(held.action));
        respond(current, "dispatched", nil);
        busy = false;
        wake_queue();
        @try { [NSApp sendEvent:down]; }
        @finally {
            held.tracking = NO;
            if (trackingGesture == held) trackingGesture = nil;
        }
        if (held.releaseAction && !held.releaseAction.sent) {
            ScryAction *release = held.releaseAction;
            scry_instrument_set_active_action(release.action);
            busy = true;
            commit_action(window);
            respond(release, "completed", nil);
        }
        return nil;
    }
    NSPoint end = point;
    if ([op isEqual:@"drag"]) {
        if (json_is_true(json_object_get(p, "cancel"))) end = NSMakePoint(-32, -32);
        else if (json_object_get(p, "to")) {
            NSString *ref = string_param(p, "to");
            if (!ref) return @"drag requires a destination ref";
            json_t *dst = json_pack("{s:s,s:I}", "ref", ref.UTF8String, "window_number", (json_int_t)window.windowNumber);
            ScryTarget *target;
            NSString *error = resolve(dst, &target, &end, YES);
            json_decref(dst);
            if (error) return error;
        } else {
            end.x += number_param(p, "dx");
            end.y -= number_param(p, "dy");
        }
        [NSApp postEvent:mouse(window, NSEventTypeLeftMouseDragged, end, flags) atStart:NO];
    }
    [NSApp postEvent:mouse(window, NSEventTypeLeftMouseUp, end, flags) atStart:NO];
    [NSApp sendEvent:down];
    pump_mouse();
    return nil;
}

static NSString *release_mouse(json_t *p) {
    ScryGesture *held = gesture;
    if (!held) return @"no active gesture";
    if (!held.window || held.window.windowNumber != held.number) {
        gesture = nil;
        return stale(nil, @"gesture window disappeared");
    }
    if (json_object_get(p, "gesture_id") && (uint64_t)json_integer_value(json_object_get(p, "gesture_id")) != held.action)
        return stale(nil, @"gesture changed");
    NSPoint end = held.location;
    if (!json_is_true(json_object_get(p, "same_position"))) {
        if (!json_is_number(json_object_get(p, "x")) || !json_is_number(json_object_get(p, "y")))
            return @"up requires same_position or numeric x and y";
        end = NSMakePoint(number_param(p, "x"), NSHeight(held.window.frame) - number_param(p, "y"));
    }
    current.window = held.window;
    json_object_set_new(current.result, "gesture_id", json_integer(held.action));
    gesture = nil;
    [NSApp postEvent:mouse(held.window, NSEventTypeLeftMouseUp, end, held.modifiers) atStart:NO];
    if (held.tracking) held.releaseAction = current;
    else pump_mouse();
    return nil;
}

static NSString *keyboard(NSString *op, json_t *p, ScryTarget *target) {
    NSWindow *window = current.window;
    NSView *view = target.view;
    if ([op isEqual:@"type"]) {
        NSString *text = string_param(p, "text");
        if (!text) return @"type requires text";
        if (view && ![window makeFirstResponder:view]) return @"target cannot accept text";
        id<NSObject, NSTextInputClient> client = (id)window.firstResponder;
        if (![client respondsToSelector:@selector(insertText:replacementRange:)]) return @"no text input client";
        NSRange range = NSMakeRange(NSNotFound, 0);
        if (json_is_true(json_object_get(p, "ime"))) {
            if (![client respondsToSelector:@selector(setMarkedText:selectedRange:replacementRange:)])
                return @"client cannot compose marked text";
            [client setMarkedText:text selectedRange:NSMakeRange(text.length, 0) replacementRange:range];
            json_object_set_new(current.result, "marked", json_boolean(client.hasMarkedText));
            if (!json_is_true(json_object_get(p, "commit"))) return nil;
        }
        [client insertText:text replacementRange:range];
        return nil;
    }
    NSString *key = string_param(p, "key");
    if (!key.length) return @"press requires key";
    if (view && ![window makeFirstResponder:view]) return @"target cannot become first responder";
    NSDictionary *keys = @{@"return": @[@"\r", @36], @"enter": @[@"\r", @36], @"tab": @[@"\t", @48],
                           @"space": @[@" ", @49], @"escape": @[@"\033", @53], @"delete": @[@"\177", @51],
                           @"left": @[@"\uf702", @123], @"right": @[@"\uf703", @124],
                           @"up": @[@"\uf700", @126], @"down": @[@"\uf701", @125]};
    NSDictionary *asciiCodes = @{
        @"a": @0, @"s": @1, @"d": @2, @"f": @3, @"h": @4, @"g": @5, @"z": @6, @"x": @7, @"c": @8, @"v": @9,
        @"b": @11, @"q": @12, @"w": @13, @"e": @14, @"r": @15, @"y": @16, @"t": @17, @"1": @18, @"2": @19,
        @"3": @20, @"4": @21, @"6": @22, @"5": @23, @"=": @24, @"9": @25, @"7": @26, @"-": @27, @"8": @28,
        @"0": @29, @"]": @30, @"o": @31, @"u": @32, @"[": @33, @"i": @34, @"p": @35, @"l": @37, @"j": @38,
        @"'": @39, @"k": @40, @";": @41, @"\\": @42, @",": @43, @"/": @44, @"n": @45, @"m": @46, @".": @47,
        @"`": @50
    };
    NSArray *mapped = keys[key.lowercaseString];
    if (!mapped && key.length != 1) return @"unsupported key";
    NSString *chars = mapped ? mapped[0] : key;
    json_t *explicitCode = json_object_get(p, "key_code");
    unsigned short keyCode = json_is_integer(explicitCode)
        ? (unsigned short)json_integer_value(explicitCode)
        : mapped ? [mapped[1] unsignedShortValue] : [asciiCodes[key.lowercaseString] unsignedShortValue];
    for (NSNumber *type in @[@(NSEventTypeKeyDown), @(NSEventTypeKeyUp)]) {
        NSEvent *event = [NSEvent keyEventWithType:type.unsignedIntegerValue location:NSZeroPoint modifierFlags:modifiers(p)
            timestamp:NSProcessInfo.processInfo.systemUptime windowNumber:window.windowNumber context:nil characters:chars
            charactersIgnoringModifiers:chars isARepeat:NO keyCode:keyCode];
        [NSApp sendEvent:event];
    }
    return nil;
}

static NSString *scroll(json_t *p, NSPoint point) {
    NSWindow *window = current.window;
    double dy = number_param(p, "dy"), dx = number_param(p, "dx");
    if ((!dx && !dy) || fabs(dx) > INT32_MAX || fabs(dy) > INT32_MAX) return @"invalid scroll delta";
    CGEventRef event = CGEventCreateScrollWheelEvent(NULL, kCGScrollEventUnitPixel, 2, (int32_t)dy, (int32_t)dx);
    if (!event) return @"cannot create scroll event";
    NSPoint screen = [window convertPointToScreen:point];
    CGEventSetLocation(event, CGPointMake(screen.x, NSMaxY(NSScreen.screens.firstObject.frame) - screen.y));
    CGEventSetIntegerValueField(event, kCGMouseEventWindowUnderMousePointer, window.windowNumber);
    CGEventSetIntegerValueField(event, kCGMouseEventWindowUnderMousePointerThatCanHandleThisEvent, window.windowNumber);
    if (json_is_true(json_object_get(p, "momentum")))
        CGEventSetIntegerValueField(event, kCGScrollWheelEventMomentumPhase, kCGMomentumScrollPhaseContinue);
    NSEvent *wheel = [NSEvent eventWithCGEvent:event];
    CFRelease(event);
    if (!wheel) return @"cannot convert scroll event";
    if (wheel.window == window) [NSApp sendEvent:wheel];
    else {
        NSView *hit = [window.contentView.superview hitTest:point];
        if (!hit) return @"no scroll recipient";
        scry_ring_push_event(current.action, current.start, "scroll_wheel", object_getClassName(hit), "direct responder", NULL);
        [hit scrollWheel:wheel];
    }
    return nil;
}

static void buttons(NSView *view, NSMutableArray *out) {
    if ([view isKindOfClass:NSButton.class] && !view.hidden && [(NSButton *)view isEnabled]) [out addObject:view];
    for (NSView *v in view.subviews) buttons(v, out);
}

static NSString *modal(json_t *p) {
    NSWindow *window = NSApp.modalWindow ?: pendingModal;
    if (!window) return @"no modal window";
    current.window = window;
    NSString *verb = string_param(p, "action") ?: string_param(p, "command");
    if ([verb isEqual:@"click"]) {
        ScryTarget *target;
        NSPoint point;
        NSString *error = resolve(p, &target, &point, YES);
        if (error) return error;
        if (window != current.window) return stale(nil, @"expected modal target");
        return mouse_input(@"click", p, point);
    }
    BOOL accept = [verb isEqual:@"accept"];
    if (!accept && ![verb isEqual:@"dismiss"]) return @"expected modal accept, dismiss or click";
    NSMutableArray<NSButton *> *choices = [NSMutableArray array];
    buttons(window.contentView, choices);
    NSButton *selected = nil;
    for (NSButton *button in choices) {
        if ([button.keyEquivalent isEqual:accept ? @"\r" : @"\033"] ||
            (!accept && [button.title isEqual:@"Cancel"])) { selected = button; break; }
    }
    if (accept && !selected) selected = (NSButton *)window.defaultButtonCell.controlView;
    if (selected) [selected performClick:nil];
    else if (!accept) [NSApp abortModal];
    else return @"modal has no default button";
    return nil;
}

static NSString *clock_op(json_t *p, json_t *result) {
    NSString *verb = string_param(p, "action") ?: string_param(p, "command") ?: @"status";
    if ([verb isEqual:@"freeze"]) {
        json_t *time = json_object_get(p, "time_ns");
        if (time && (!json_is_integer(time) || json_integer_value(time) < 0)) return @"invalid time_ns";
        scry_probe_clock_freeze(json_integer_value(time), time != NULL);
    } else if ([verb isEqual:@"resume"]) scry_probe_clock_resume();
    else if ([verb isEqual:@"step"]) {
        json_t *delta = json_object_get(p, "delta_ns");
        if (!json_is_integer(delta) || scry_probe_clock_step_ns(json_integer_value(delta))) return @"invalid delta_ns";
    } else if ([verb isEqual:@"fire-next-timer"]) {
        uint64_t fired;
        if (scry_probe_clock_fire_next_timer(&fired)) return @"no timer to fire";
        json_object_set_new(result, "fired_timer_id", json_integer(fired));
    } else if (![verb isEqual:@"status"]) return @"invalid clock action";
    json_object_set_new(result, "virtual_ns", json_integer(scry_clock_virtual_ns()));
    json_object_set_new(result, "frozen", json_boolean(scry_clock_is_frozen()));
    json_object_set_new(result, "timer_count", json_integer(scry_clock_timer_count()));
    uint64_t next;
    if (scry_clock_next_fire_ns(&next)) json_object_set_new(result, "next_fire_ns", json_integer(next));
    return nil;
}

static NSString *act(NSString *op, json_t *p) {
    if ([op isEqual:@"clock"]) return clock_op(p, current.result);
    if ([op isEqual:@"modal"]) return modal(p);
    if ([op isEqual:@"up"]) return release_mouse(p);
    BOOL key = [op isEqual:@"type"] || [op isEqual:@"press"];
    BOOL resize = [op isEqual:@"resize"];
    ScryTarget *target = nil;
    NSPoint location = NSZeroPoint;
    NSString *error = resolve(p, &target, &location, !key && !resize);
    if (error) return error;
    if (key) return keyboard(op, p, target);
    if ([op isEqual:@"scroll"]) return scroll(p, location);
    if (resize) {
        double w = number_param(p, "width"), h = number_param(p, "height");
        if (w <= 0 || h <= 0 || w > 16384 || h > 16384) return @"invalid window dimensions";
        [current.window setContentSize:NSMakeSize(w, h)];
        park(current.window);
        return nil;
    }
    if ([@[@"click", @"down", @"hover", @"drag"] containsObject:op]) return mouse_input(op, p, location);
    return @"unknown operation";
}

static void handle_ui(int64_t request, NSString *op, json_t *p) {
    if ([op isEqual:@"see"]) {
        scry_ipc_send_ok(request, describe());
    } else if ([op isEqual:@"look"]) {
        char error[SCRY_MAX_TEXT] = {0};
        json_t *image = scry_capture_perform(p, error, sizeof(error));
        if (image) scry_ipc_send_ok(request, image);
        else scry_ipc_send_error(request, error);
    } else if ([op isEqual:@"metrics"]) {
        json_t *metrics = scry_instrument_collect_metrics(json_is_true(json_object_get(p, "reset_deltas")));
        json_object_set_new(metrics, "fidelity", fidelity(scry_driver_backing_scale()));
        scry_ipc_send_ok(request, metrics);
    } else if ([op isEqual:@"quit"]) {
        scry_ipc_send_ok(request, json_pack("{s:s,s:o}", "status", "quitting", "fidelity", fidelity(scry_driver_backing_scale())));
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
            scry_probe_stop();
            [NSApp terminate:nil];
        });
    } else {
        ScryAction *prior = current;
        uint64_t previousID = scry_instrument_active_action();
        ScryAction *action = [ScryAction new];
        action.action = scry_ring_next_action_id();
        action.request = request;
        action.before = scry_instrument_snapshot_ivars();
        action.result = json_object();
        current = action;
        scry_instrument_set_active_action(action.action);
        action.start = scry_ring_push_event(action.action, 0, "action_start", "", op.UTF8String, NULL);
        ScryGesture *held = gesture;
        @try {
            NSString *error = act(op, p);
            if (!action.sent && held.releaseAction != action) {
                if (!error && action.window) commit_action(action.window);
                respond(action, error ? "rejected" : "completed", error);
            }
        } @catch (NSException *exception) {
            respond(action, "failed", exception.reason ?: exception.name);
        } @finally {
            current = prior;
            scry_instrument_set_active_action(held.releaseAction == action ? action.action : previousID);
        }
    }
}

@interface ScryParameters : NSObject
@property(nonatomic) json_t *json;
@end
@implementation ScryParameters
- (void)dealloc { json_decref(_json); }
@end

void scry_driver_handle_request(int64_t req_id, const char *op, json_t *params) {
    @autoreleasepool {
        ScryParameters *args = [ScryParameters new];
        args.json = params;
        NSString *operation = @(op);
        if ([operation isEqual:@"ping"]) {
            scry_ipc_send_ok(req_id, json_pack("{s:s,s:i,s:I}", "status", "pong", "pid", getpid(),
                                               "monotonic_ns", (json_int_t)scry_clock_monotonic_ns()));
            return;
        }
        enqueue(^{
            @try { handle_ui(req_id, operation, args.json); }
            @catch (NSException *exception) { scry_ipc_send_error(req_id, exception.reason.UTF8String ?: "AppKit exception"); }
        });
    }
}

void scry_driver_init(bool offscreen_windows) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        scry_exchange_method(NSWindow.class, @selector(constrainFrameRect:toScreen:), @selector(scry_constrainFrameRect:toScreen:));
        scry_exchange_method(NSWindow.class, @selector(orderFront:), @selector(scry_orderFront:));
        scry_exchange_method(NSWindow.class, @selector(makeKeyAndOrderFront:), @selector(scry_makeKeyAndOrderFront:));
        scry_exchange_method(NSWindow.class, @selector(orderWindow:relativeTo:), @selector(scry_orderWindow:relativeTo:));
    });
    offscreen = offscreen_windows;
    if (offscreen) for (NSWindow *w in NSApp.windows) if (w.visible) park(w);
    pthread_mutex_lock(&queueLock);
    if (!source) {
        queue = [NSMutableArray array];
        CFRunLoopSourceContext context = {.perform = perform};
        source = CFRunLoopSourceCreate(kCFAllocatorDefault, 0, &context);
        CFRunLoopRef main = CFRunLoopGetMain();
        CFRunLoopAddSource(main, source, kCFRunLoopCommonModes);
        CFRunLoopAddSource(main, source, (__bridge CFStringRef)NSEventTrackingRunLoopMode);
        CFRunLoopAddSource(main, source, (__bridge CFStringRef)NSModalPanelRunLoopMode);
    }
    pthread_mutex_unlock(&queueLock);
}

void scry_driver_stop(void) {
    offscreen = false;
    pthread_mutex_lock(&queueLock);
    if (source) {
        CFRunLoopSourceInvalidate(source);
        CFRelease(source);
        source = NULL;
    }
    queue = nil;
    pthread_mutex_unlock(&queueLock);
    refs = nil;
    pendingModal = nil;
    gesture = nil;
    trackingGesture = nil;
}
