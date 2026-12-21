#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include "probe_internal.h"
#include <pthread.h>
#include <stdatomic.h>

extern bool scry_user_class(Class cls);
extern void scry_note_evidence(uint32_t observed);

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

BOOL scry_driver_status_window(NSWindow *window) {
    return [window isKindOfClass:NSClassFromString(@"NSStatusBarWindow")] ||
           [NSStringFromClass(object_getClass(window)) containsString:@"StatusBarWindow"];
}

static void park(NSWindow *window) {
    if (!offscreen || !window || scry_driver_status_window(window)) return;
    NSPoint origin = NSMakePoint(-20000, -20000);
    if (window.alphaValue != 0) window.alphaValue = 0;
    if (!NSEqualPoints(window.frame.origin, origin)) [window setFrameOrigin:origin];
}

@implementation NSWindow (ScryPlacement)
- (NSRect)scry_constrainFrameRect:(NSRect)rect toScreen:(NSScreen *)screen {
    if (offscreen && !scry_driver_status_window(self) && rect.origin.x <= -10000) return rect;
    return [self scry_constrainFrameRect:rect toScreen:screen];
}
- (void)scry_orderFront:(id)sender {
    park(self);
    [self scry_orderFront:sender];
}
- (void)scry_makeKeyAndOrderFront:(id)sender {
    if (offscreen && !scry_driver_status_window(self)) [self orderFront:sender];
    else [self scry_makeKeyAndOrderFront:sender];
}
- (void)scry_orderWindow:(NSWindowOrderingMode)place relativeTo:(NSInteger)number {
    if (place != NSWindowOut) park(self);
    [self scry_orderWindow:place relativeTo:number];
}
@end

@implementation NSPopover (ScryPlacement)
- (void)scry_setBehavior:(NSPopoverBehavior)behavior {
    [self scry_setBehavior:offscreen ? NSPopoverBehaviorApplicationDefined : behavior];
}
- (void)scry_showRelativeToRect:(NSRect)rect ofView:(NSView *)view preferredEdge:(NSRectEdge)edge {
    if (offscreen) {
        self.behavior = NSPopoverBehaviorApplicationDefined;
        self.animates = NO;
    }
    [self scry_showRelativeToRect:rect ofView:view preferredEdge:edge];
    if (offscreen) park(self.contentViewController.view.window);
}
@end

static BOOL has_replicant(NSView *view) {
    if ([view isKindOfClass:NSClassFromString(@"NSStatusItemReplicantView")]) return YES;
    for (NSView *child in view.subviews) if (has_replicant(child)) return YES;
    return NO;
}

NSArray<NSWindow *> *scry_driver_windows(void) {
    NSMutableArray *result = [NSMutableArray array], *small = [NSMutableArray array], *status = [NSMutableArray array];
    NSWindow *modal = NSApp.modalWindow ?: pendingModal;
    if (modal) [result addObject:modal];
    NSMutableOrderedSet *windows = [NSMutableOrderedSet orderedSetWithArray:NSApp.orderedWindows];
    [windows addObjectsFromArray:NSApp.windows];
    for (NSWindow *w in windows) {
        if (w == modal || !w.isVisible || !w.contentView) continue;
        NSSize size = w.contentView.bounds.size;
        if (scry_driver_status_window(w)) {
            if (size.width > 0 && size.height > 0 && !has_replicant(w.contentView)) [status addObject:w];
        }
        else if (size.width > 64 && size.height > 64) [result addObject:w];
        else [small addObject:w];
    }
    [result addObjectsFromArray:small];
    [result addObjectsFromArray:status];
    return result;
}

double scry_driver_backing_scale(void) {
    return scry_driver_windows().firstObject.backingScaleFactor ?: NSScreen.mainScreen.backingScaleFactor ?: 2.;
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
@property(nonatomic, copy) NSString *role, *title, *identifier, *locator, *path, *owner, *parent, *value, *className;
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

static NSRect content_rect(NSWindow *window, NSRect windowRect) {
    NSView *root = window.contentView;
    NSRect rect = [root convertRect:windowRect fromView:nil];
    rect.origin.x -= NSMinX(root.bounds);
    rect.origin.y = root.isFlipped ? NSMinY(rect) - NSMinY(root.bounds) : NSMaxY(root.bounds) - NSMaxY(rect);
    return rect;
}

static NSPoint window_point(NSWindow *window, CGFloat x, CGFloat y) {
    NSView *root = window.contentView;
    NSPoint point = NSMakePoint(NSMinX(root.bounds) + x, root.isFlipped ? NSMinY(root.bounds) + y : NSMaxY(root.bounds) - y);
    return [root convertPoint:point toView:nil];
}

static NSRect view_frame(NSView *view) {
    return content_rect(view.window, [view convertRect:view.bounds toView:nil]);
}

static NSRect ax_frame(id obj, NSWindow *window) {
    if (![obj respondsToSelector:@selector(accessibilityFrame)]) return NSZeroRect;
    NSRect rect = [obj accessibilityFrame];
    return content_rect(window, [window convertRectFromScreen:rect]);
}

static NSString *add_node(NSMutableDictionary *nodes, NSView *view, id obj, NSString *parent,
                          NSString *path, NSRect frame, NSInteger segment) {
    ScryTarget *node = [ScryTarget new];
    node.view = view;
    node.path = path;
    node.window = view.window;
    node.className = NSStringFromClass([obj class]);
    node.segment = segment;
    node.parent = parent ?: @"";
    node.frame = frame;
    node.owner = ivar_owner(view);
    node.enabled = ![view isKindOfClass:NSControl.class] || [(NSControl *)view isEnabled];
    if (([view isKindOfClass:NSControl.class] || obj != view) &&
        [obj respondsToSelector:@selector(isAccessibilityEnabled)]) node.enabled &= [obj isAccessibilityEnabled];
    node.role = text_value(ax(obj, @selector(accessibilityRole))) ?: @"AXUnknown";
    node.title = text_value(ax(obj, @selector(accessibilityTitle)));
    if (!node.title.length) node.title = text_value(ax(obj, @selector(accessibilityLabel))) ?: @"";
    node.value = text_value(ax(obj, @selector(accessibilityValue))) ?: @"";
    node.identifier = text_value(ax(obj, @selector(accessibilityIdentifier)));
    if (!node.identifier.length) node.identifier = (obj == view) ? (view.accessibilityIdentifier ?: view.identifier ?: @"") : @"";
    if ([view isKindOfClass:NSButton.class]) {
        NSButton *button = (NSButton *)view;
        NSString *cellRole = text_value(ax(button.cell, @selector(accessibilityRole)));
        node.role = cellRole.length ? cellRole : @"AXButton";
        NSString *title = text_value(ax(button.cell, @selector(accessibilityTitle)));
        if (button.title.length) node.title = button.title;
        else if (title.length) node.title = title;
        if (!node.value.length && ([node.role isEqual:@"AXCheckBox"] || [node.role isEqual:@"AXRadioButton"])) {
            NSString *cellValue = text_value(ax(button.cell, @selector(accessibilityValue)));
            node.value = cellValue.length ? cellValue : (button.state == NSControlStateValueOn ? @"1" : @"0");
        }
    } else if ([view isKindOfClass:NSTextField.class]) {
        NSTextField *field = (NSTextField *)view;
        if ([node.role isEqual:@"AXUnknown"]) node.role = field.editable ? @"AXTextField" : @"AXStaticText";
        if (!node.value.length) node.value = field.stringValue;
    } else if (segment >= 0) {
        NSSegmentedControl *control = (NSSegmentedControl *)view;
        BOOL selectable = control.trackingMode == NSSegmentSwitchTrackingSelectOne ||
                          control.trackingMode == NSSegmentSwitchTrackingSelectAny;
        node.enabled &= [control isEnabledForSegment:segment];
        node.role = @"AXButton";
        node.title = [control labelForSegment:segment] ?: @"";
        node.value = selectable ? ([control isSelectedForSegment:segment] ? @"1" : @"0") : @"";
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
    scry_instrument_identify(view);
    NSRect frame = view_frame(view);
    NSString *ref = add_node(nodes, view, view, parent, path, frame, -1);
    if (hosting) {
        walk_ax(nodes, view, view, ref, path, [NSHashTable hashTableWithOptions:NSPointerFunctionsObjectPointerPersonality], 0);
        return;
    }
    if ([view isKindOfClass:NSSegmentedControl.class]) {
        NSSegmentedControl *control = (NSSegmentedControl *)view;
        id cell = control.cell;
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
            add_node(nodes, view, child ?: cell, ref, [path stringByAppendingFormat:@"/segment%ld", (long)i], r, i);
        }
        return;
    }
    if ([view isKindOfClass:NSControl.class]) return;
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

static json_t *rect_json(NSRect rect) {
    return json_pack("{s:f,s:f,s:f,s:f}", "x", NSMinX(rect), "y", NSMinY(rect), "w", NSWidth(rect), "h", NSHeight(rect));
}

static json_t *describe_node(NSString *ref, ScryTarget *n) {
    NSView *view = n.view;
    NSWindow *window = n.window;
    NSControl *control = [view isKindOfClass:NSControl.class] ? (NSControl *)view : nil;
    NSTextField *field = [view isKindOfClass:NSTextField.class] ? (NSTextField *)view : nil;
    NSTextView *editor = [view isKindOfClass:NSTextView.class] ? (NSTextView *)view : nil;
    BOOL isText = (field && !field.editable) || [n.role isEqual:@"AXStaticText"];
    BOOL isContainer = view.subviews.count && !control && !isText && ![view isKindOfClass:NSImageView.class];
    BOOL clipped = NO;
    NSRect clip = view_frame(window.contentView);
    for (NSView *ancestor = n.segment >= 0 ? view : view.superview; ancestor; ancestor = ancestor.superview) {
        if (ancestor == window.contentView.superview) break;
        if (ancestor.clipsToBounds || ancestor.layer.masksToBounds) {
            clipped = YES;
            clip = NSIntersectionRect(clip, view_frame(ancestor));
        }
    }
    NSRect frame = n.frame;
    BOOL single = field && (field.cell.usesSingleLineMode || !field.cell.wraps || field.maximumNumberOfLines == 1);
    NSSize extent = field ? field.cell.cellSize : editor.attributedString.size;
    BOOL selected = n.segment >= 0
        ? (([(NSSegmentedControl *)view trackingMode] == NSSegmentSwitchTrackingSelectOne ||
            [(NSSegmentedControl *)view trackingMode] == NSSegmentSwitchTrackingSelectAny) &&
           [(NSSegmentedControl *)view isSelectedForSegment:n.segment])
        : [view isKindOfClass:NSButton.class] && ([n.role isEqual:@"AXCheckBox"] || [n.role isEqual:@"AXRadioButton"]) &&
          [(NSButton *)view state] == NSControlStateValueOn;
    BOOL focused = window.firstResponder == view || (control.currentEditor && window.firstResponder == control.currentEditor);
    BOOL visible = window.visible && !view.hiddenOrHasHiddenAncestor && view.alphaValue > 0 && NSIntersectsRect(frame, clip);
    BOOL occluded = NO;
    if (visible && control) {
        NSPoint point = window_point(window, NSMidX(frame), NSMidY(frame));
        NSView *hit = [window.contentView.superview hitTest:point];
        occluded = hit && hit != view && ![hit isDescendantOf:view] && ![view isDescendantOf:hit];
    }
    char objectID[2 + 2 * sizeof(uintptr_t) + 1];
    snprintf(objectID, sizeof(objectID), "0x%lx", (unsigned long)(uintptr_t)(__bridge void *)view);
    json_t *node = json_pack("{s:s,s:s,s:I,s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:o,s:o}",
        "ref", ref.UTF8String, "parent_ref", n.parent.UTF8String, "window_number", (json_int_t)window.windowNumber,
        "object_id", objectID, "role", n.role.UTF8String, "class_name", n.className.UTF8String,
        "title", n.title.UTF8String, "identifier", n.identifier.UTF8String, "value", n.value.UTF8String,
        "tooltip", view.toolTip.UTF8String ?: "", "owning_ivar", n.owner.UTF8String, "source_loc", "",
        "path", n.path.UTF8String, "frame", rect_json(frame), "clip_frame", rect_json(clip));
    json_object_set_new(node, "clips_to_bounds", json_boolean(clipped));
    json_object_set_new(node, "is_text", json_boolean(isText));
    json_object_set_new(node, "is_truncated", json_boolean(single && extent.width > NSWidth(frame) + 1.0));
    json_object_set_new(node, "is_hairline", json_boolean(!NSIsEmptyRect(frame) && MIN(NSWidth(frame), NSHeight(frame)) <= 2.5));
    json_object_set_new(node, "is_container", json_boolean(isContainer));
    json_object_set_new(node, "is_selected", json_boolean(selected));
    json_object_set_new(node, "font_size_pt", json_real((control.font ?: editor.font).pointSize));
    json_object_set_new(node, "corner_radius_pt", json_real(view.layer.cornerRadius));
    json_object_set_new(node, "layer_rasterizes", json_boolean(view.layer.shouldRasterize));
    json_object_set_new(node, "rasterization_scale", json_real(view.layer.rasterizationScale));
    json_object_set_new(node, "text_extent_h_pt", json_real(extent.height));
    json_object_set_new(node, "visible", json_boolean(visible));
    json_object_set_new(node, "enabled", json_boolean(n.enabled));
    json_object_set_new(node, "focused", json_boolean(focused));
    json_object_set_new(node, "occluded", json_boolean(occluded));
    if (n.segment >= 0) json_object_set_new(node, "segment", json_integer(n.segment));
    return node;
}

static json_t *describe(void) {
    scry_instrument_watchdog_pause();
    @try {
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
            json_array_append_new(elements, describe_node(ref, refs[ref]));
        }
        if (refs.count) scry_instrument_first_tree();
        double scale = scry_driver_backing_scale();
        json_t *result = json_pack("{s:I,s:I,s:f,s:s,s:o,s:o,s:b,s:o}", "generation", (json_int_t)generation,
            "image_rev", (json_int_t)scry_instrument_image_revision(), "backing_scale", scale,
            "coordinate_origin", "content_top_left", "windows", list, "elements", elements, "ax_warmed", warmed,
            "fidelity", fidelity(scale));
        if (warmed) json_object_set_new(result, "ax_warmup_result", json_integer(warmupError));
        return result;
    } @finally {
        scry_instrument_watchdog_resume();
    }
}

@interface ScryAction : NSObject
@property(nonatomic) int64_t request;
@property(nonatomic) uint64_t action, start;
@property(nonatomic) BOOL sent;
@property(nonatomic, copy) NSString *errorCode, *filmDirectory, *filmError;
@property(nonatomic) BOOL filmReady;
@property(nonatomic, weak) NSControl *observedControl;
@property(nonatomic) BOOL fired;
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
@property(nonatomic) BOOL tracking, cancelled, fired;
@property(nonatomic, weak) NSControl *control;
@property(nonatomic, strong) ScryAction *releaseAction;
@end
@implementation ScryGesture
@end

static ScryAction *current;
static ScryGesture *gesture;
static ScryGesture *trackingGesture;

void scry_driver_note_sender(id sender, id target) {
    if (gesture && sender) {
        if (gesture.control == sender) gesture.fired = YES;
        if ([sender isKindOfClass:NSGestureRecognizer.class]) {
            NSGestureRecognizer *recognizer = sender;
            if (recognizer.state == NSGestureRecognizerStateCancelled && gesture.control &&
                (target == gesture.control || recognizer.view == gesture.control)) gesture.cancelled = YES;
        }
    }
    if (sender && current.observedControl == sender) {
        current.fired = YES;
        if (current.filmDirectory && json_array_size(json_object_get(current.result, "frames")) == 1) current.filmReady = YES;
    }
}

void scry_driver_commit(void) {
    ScryAction *action = current;
    if (!action.filmReady || action.sent) return;
    action.filmReady = NO;
    @try {
        action.filmError = scry_capture_film_frame(action.window, action.filmDirectory,
                                                    json_object_get(action.result, "frames"), YES);
    } @catch (NSException *exception) {
        action.filmError = exception.reason ?: exception.name;
    }
}

static void respond(ScryAction *action, const char *status, NSString *error) {
    if (!action || action.sent) return;
    action.sent = YES;
    uint64_t end = scry_ring_push_event(action.action, action.start, "action.end", "", status, NULL);
    json_t *after = scry_instrument_snapshot_ivars();
    json_t *receipt = action.result;
    json_object_set_new(receipt, "action_id", json_integer(action.action));
    json_object_set_new(receipt, "status", json_string(status));
    json_object_set_new(receipt, "start_seq", json_integer(action.start));
    json_object_set_new(receipt, "end_seq", json_integer(end));
    json_object_set_new(receipt, "generation", json_integer(scry_ring_generation()));
    json_object_set_new(receipt, "image_rev", json_integer(scry_instrument_image_revision()));
    json_object_set_new(receipt, "dropped_events", json_integer(scry_ring_dropped_events()));
    json_object_set_new(receipt, "dropped_findings", json_integer(scry_ring_dropped_findings()));
    json_object_set_new(receipt, "dropped_ipc_frames", json_integer(scry_ipc_dropped_frames()));
    json_object_set_new(receipt, "findings", scry_ring_findings_json_range(action.start, end, action.action));
    json_object_set_new(receipt, "ivar_diffs", scry_instrument_diff_ivars(action.before, after));
    json_object_set_new(receipt, "fidelity", fidelity(action.window.backingScaleFactor ?: scry_driver_backing_scale()));
    json_decref(after);
    const char *code = error ? (action.errorCode.UTF8String ?: "PROBE_ERROR") : NULL;
    scry_ipc_send_reply(action.request, action.action, code, error.UTF8String, json_incref(receipt));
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
        respond(pending, "modal_pending", pending.filmDirectory ? @"modal entered before the film settled" : nil);
        scry_instrument_set_active_action(0);
    }
    busy = false;
    wake_queue();
}

void scry_driver_notify_modal_exited(void *ptr) {
    if (pendingModal == (__bridge NSWindow *)ptr) pendingModal = nil;
}

static NSString *stale(NSString *ref, NSString *reason) {
    current.errorCode = @"STALE_TARGET";
    NSString *message = [NSString stringWithFormat:@"STALE %@: %@", ref ?: @"coordinate", reason];
    ScryFinding finding = {.code = SCRY_DEFECT_STALE_TARGET, .severity = SCRY_SEVERITY_FAIL, .action_id = current.action};
    scry_utf8_copy(finding.summary, sizeof(finding.summary), message.UTF8String);
    scry_utf8_copy(finding.target_id, sizeof(finding.target_id), ref.UTF8String);
    finding.start_seq = finding.end_seq = scry_ring_push_event(current.action, current.start, "input.stale_target",
                                                               finding.target_id, finding.summary, NULL);
    scry_ring_push_finding(&finding);
    return message;
}

static NSString *no_target(NSString *reason) {
    current.errorCode = @"NO_TARGET";
    return reason;
}

static NSString *resolve(json_t *p, ScryTarget **target, NSPoint *location, BOOL requirePoint, BOOL requireEnabled) {
    NSString *ref = string_param(p, "ref") ?: string_param(p, "target");
    json_t *expected = json_object_get(p, "expected_generation");
    if (expected && (!json_is_integer(expected) || json_integer_value(expected) != scry_ring_generation()))
        return stale(ref, @"generation changed");
    expected = json_object_get(p, "expected_image_rev") ?: json_object_get(p, "expected_image_revision");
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
    if (!window) return ref || number || index ? stale(ref, @"window no longer available") : no_target(@"no window");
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
        *location = window_point(window, NSMidX(node.frame), NSMidY(node.frame));
        if (requirePoint && NSIsEmptyRect(node.frame)) return stale(ref, @"empty target frame");
        json_t *x = json_object_get(p, "x"), *y = json_object_get(p, "y");
        if (x && y && json_is_number(x) && json_is_number(y)) {
            NSPoint point = NSMakePoint(json_number_value(x), json_number_value(y));
            if (!NSPointInRect(point, view_frame(window.contentView)))
                return stale(ref, @"coordinate outside window");
            *location = window_point(window, point.x, point.y);
        }
    } else {
        json_t *x = json_object_get(p, "x"), *y = json_object_get(p, "y");
        if (requirePoint || x || y) {
            if (!json_is_number(x) || !json_is_number(y)) return no_target(@"expected ref or numeric x and y");
            NSPoint point = NSMakePoint(json_number_value(x), json_number_value(y));
            *location = window_point(window, point.x, point.y);
            if (!NSPointInRect(point, view_frame(window.contentView)))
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
    if (NSApp.modalWindow && NSApp.modalWindow != window) {
        current.errorCode = @"MODAL_ACTIVE";
        return @"target is behind modal window";
    }
    if (requireEnabled && node && !node.enabled) return no_target(@"target is disabled");
    if (requireEnabled && requirePoint) {
        NSView *hit = [window.contentView.superview hitTest:*location];
        for (NSView *v = hit; v; v = v.superview)
            if ([v isKindOfClass:NSControl.class] && ![(NSControl *)v isEnabled]) return no_target(@"target is disabled");
    }
    current.window = window;
    *target = node;
    return nil;
}

static NSEventModifierFlags modifiers(json_t *p) {
    json_t *value = json_object_get(p, "modifiers");
    if (json_is_integer(value)) return json_integer_value(value);
    NSMutableArray *names = [NSMutableArray array];
    if (json_is_array(value)) {
        size_t i;
        json_t *item;
        json_array_foreach(value, i, item) if (json_is_string(item)) [names addObject:@(json_string_value(item))];
    } else if (json_is_string(value)) {
        [names addObjectsFromArray:[string_param(p, "modifiers") componentsSeparatedByString:@","]];
    }
    NSEventModifierFlags flags = 0;
    for (NSString *raw in names) {
        NSString *name = [raw.lowercaseString stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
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

static NSControl *control_at(NSWindow *window, NSPoint point) {
    for (NSView *hit = [window.contentView.superview hitTest:point]; hit; hit = hit.superview)
        if ([hit isKindOfClass:NSControl.class]) return (NSControl *)hit;
    return nil;
}

static NSString *mouse_input(NSString *op, json_t *p, NSPoint point, ScryTarget *target) {
    NSWindow *window = current.window;
    NSEventModifierFlags flags = modifiers(p);
    NSControl *control = [target.view isKindOfClass:NSControl.class] ? (NSControl *)target.view : control_at(window, point);
    if ([op isEqual:@"hover"]) {
        NSView *view = target.view ?: [window.contentView.superview hitTest:point];
        [NSApp sendEvent:mouse(window, NSEventTypeMouseMoved, point, flags)];
        BOOL until = [string_param(p, "until") isEqual:@"tooltip"];
        double ms = MIN(2000., MAX(0., number_param(p, "hold_ms")));
        if (until && !ms) ms = 1000;
        if (view.toolTip.length) ms = MIN(ms, 200.);
        uint64_t deadline = scry_clock_monotonic_ns() + (uint64_t)(ms * NSEC_PER_MSEC);
        while (scry_clock_monotonic_ns() < deadline && !(until && view.toolTip.length))
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false);
        json_object_set_new(current.result, "tooltip", json_string(view.toolTip.UTF8String ?: ""));
        return nil;
    }
    current.observedControl = control;
    if (gesture) {
        if (![op isEqual:@"click"] || !control || control == gesture.control) return @"mouse already down";
        if (target && target.segment >= 0 && [control isKindOfClass:NSSegmentedControl.class])
            [(NSSegmentedControl *)control setSelectedSegment:target.segment];
        if ([control isKindOfClass:NSButton.class]) [control performClick:nil];
        else if (!control.action || ![NSApp sendAction:control.action to:control.target from:control])
            return no_target(@"control has no action");
        return nil;
    }
    NSEvent *down = mouse(window, NSEventTypeLeftMouseDown, point, flags);
    if ([op isEqual:@"down"]) {
        ScryGesture *held = [ScryGesture new];
        held.window = window;
        held.control = control;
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
        else if (json_object_get(p, "to_ref") || json_object_get(p, "to")) {
            NSString *ref = string_param(p, "to_ref") ?: string_param(p, "to");
            if (!ref) return @"drag requires a destination ref";
            json_t *dst = json_pack("{s:s,s:I}", "ref", ref.UTF8String, "window_number", (json_int_t)window.windowNumber);
            ScryTarget *target;
            NSString *error = resolve(dst, &target, &end, YES, YES);
            json_decref(dst);
            if (error) return error;
        } else {
            json_t *by = json_object_get(p, "by") ?: p;
            if (!json_is_object(by)) return @"invalid drag delta";
            NSRect start = content_rect(window, NSMakeRect(point.x, point.y, 0, 0));
            end = window_point(window, start.origin.x + number_param(by, "dx"), start.origin.y + number_param(by, "dy"));
        }
        [NSApp postEvent:mouse(window, NSEventTypeLeftMouseDragged, end, flags) atStart:NO];
    }
    [NSApp postEvent:mouse(window, NSEventTypeLeftMouseUp, end, flags) atStart:NO];
    [NSApp sendEvent:down];
    pump_mouse();
    if (offscreen && [op isEqual:@"click"] && !current.fired && [control isKindOfClass:NSButton.class] &&
        (scry_driver_status_window(window) || [control isKindOfClass:NSStatusBarButton.class]))
        [control performClick:nil];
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
        end = window_point(held.window, number_param(p, "x"), number_param(p, "y"));
    }
    current.window = held.window;
    current.observedControl = held.control;
    json_object_set_new(current.result, "gesture_id", json_integer(held.action));
    gesture = nil;
    [NSApp postEvent:mouse(held.window, NSEventTypeLeftMouseUp, end, held.modifiers) atStart:NO];
    if (held.tracking) held.releaseAction = current;
    else {
        pump_mouse();
        NSControl *button = held.control;
        if (offscreen && held.cancelled && !held.fired && !current.fired && NSEqualPoints(end, held.location) &&
            [button isKindOfClass:NSButton.class] && button.enabled && button == control_at(held.window, end) &&
            (!NSApp.modalWindow || NSApp.modalWindow == held.window)) {
            json_object_set_new(current.result, "dispatch", json_string("perform_click_after_tracking_cancel"));
            [button performClick:nil];
        }
    }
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
        scry_ring_push_event(current.action, current.start, "input.scroll_wheel", object_getClassName(hit), "direct responder", NULL);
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
        NSString *error = resolve(p, &target, &point, YES, YES);
        if (error) return error;
        if (window != current.window) return stale(nil, @"expected modal target");
        return mouse_input(@"click", p, point, target);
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
    if (selected) {
        if (selected.action) [selected sendAction:selected.action to:selected.target];
        else [selected performClick:nil];
    }
    else if (!accept) [NSApp abortModal];
    else return @"modal has no default button";
    return nil;
}

static void clock_event(const char *kind, uint64_t value) {
    char detail[32];
    snprintf(detail, sizeof(detail), "%llu", (unsigned long long)value);
    scry_ring_push_event(current.action, current.start, kind, "", detail, NULL);
}

static NSString *fire_due(BOOL next, json_t *result) {
    uint64_t timerID, deadline;
    ScryProbeTimerFn callback;
    void *context;
    BOOL fired = NO;
    if (next && scry_clock_timer_pop_next(&timerID, NULL, &callback, &context)) {
        json_object_set_new(result, "fired_timer_id", json_integer(timerID));
        clock_event("timer.fire", timerID);
        callback(context);
        fired = YES;
    }
    deadline = scry_clock_virtual_ns();
    for (unsigned count = 0; count < 4096; ++count) {
        if (!scry_clock_timer_pop_due(deadline, &timerID, &callback, &context)) break;
        clock_event("timer.fire", timerID);
        callback(context);
        fired = YES;
    }
    CFStringRef panel = (__bridge CFStringRef)NSModalPanelRunLoopMode;
    uint64_t end = scry_clock_monotonic_ns() + 10 * NSEC_PER_MSEC;
    do {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.001, false);
        CFRunLoopRunInMode(panel, 0.001, false);
    } while (scry_clock_monotonic_ns() < end);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0, true);
    CFRunLoopRunInMode(panel, 0, true);
    uint64_t remaining;
    if (scry_clock_next_fire_ns(&remaining) && remaining <= deadline) return @"due timer budget exceeded";
    return next && !fired ? @"no virtual timer to fire" : nil;
}

static NSString *clock_op(json_t *p, json_t *result) {
    NSString *verb = string_param(p, "action") ?: string_param(p, "command") ?: @"status";
    if ([verb isEqual:@"freeze"]) {
        json_t *time = json_object_get(p, "time_ns");
        if (time && (!json_is_integer(time) || json_integer_value(time) < 0)) return @"invalid time_ns";
        scry_probe_clock_freeze(json_integer_value(time), time != NULL);
        clock_event("clock.freeze", scry_clock_virtual_ns());
    } else if ([verb isEqual:@"resume"]) {
        scry_probe_clock_resume();
        clock_event("clock.resume", scry_clock_virtual_ns());
    } else if ([verb isEqual:@"step"]) {
        json_t *delta = json_object_get(p, "delta_ns");
        if (!json_is_integer(delta) || scry_probe_clock_step_ns(json_integer_value(delta))) return @"invalid delta_ns";
        clock_event("clock.step", json_integer_value(delta));
        NSString *error = fire_due(NO, result);
        if (error) return error;
    } else if ([verb isEqual:@"fire-next-timer"] || [verb isEqual:@"fire_next_timer"]) {
        NSString *error = fire_due(YES, result);
        if (error) return error;
    } else if (![verb isEqual:@"status"]) return @"invalid clock action";
    uint64_t now = scry_clock_virtual_ns();
    json_object_set_new(result, "time_ns", json_integer(now));
    json_object_set_new(result, "virtual_ns", json_integer(now));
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
    NSString *error = resolve(p, &target, &location, !key && !resize, ![op isEqual:@"hover"]);
    if (error) return error;
    if (key) return keyboard(op, p, target);
    if ([op isEqual:@"scroll"]) return scroll(p, location);
    if (resize) {
        double w = number_param(p, "width"), h = number_param(p, "height");
        if (w <= 0 || h <= 0 || w > 16384 || h > 16384) return @"invalid window dimensions";
        if (scry_driver_status_window(current.window)) return @"cannot resize a status bar window";
        [current.window setContentSize:NSMakeSize(w, h)];
        park(current.window);
        return nil;
    }
    if ([op isEqual:@"click"] && json_is_true(json_object_get(p, "film"))) {
        current.filmDirectory = string_param(p, "out_dir");
        if (!current.filmDirectory.length) return @"film requires out_dir";
        json_t *frames = json_array();
        json_object_set_new(current.result, "frames", frames);
        NSString *failure = scry_capture_film_frame(current.window, current.filmDirectory, frames, NO);
        if (failure) return failure;
    }
    if ([@[@"click", @"down", @"hover", @"drag"] containsObject:op]) {
        NSString *failure = mouse_input(op, p, location, target);
        if (!failure && current.filmDirectory && !current.filmError &&
            json_array_size(json_object_get(current.result, "frames")) == 1) current.filmReady = YES;
        return failure;
    }
    return @"unknown operation";
}

static void handle_ui(int64_t request, uint64_t actionID, NSString *op, json_t *p) {
    if ([op isEqual:@"see"]) {
        scry_ipc_send_ok(request, actionID, describe());
    } else if ([op isEqual:@"look"]) {
        char error[SCRY_MAX_TEXT] = {0};
        json_t *image = NULL;
        scry_instrument_watchdog_pause();
        @try {
            image = scry_capture_perform(p, error, sizeof(error));
        } @finally {
            scry_instrument_watchdog_resume();
        }
        if (image) scry_ipc_send_ok(request, actionID, image);
        else scry_ipc_send_error(request, actionID, error);
    } else if ([op isEqual:@"metrics"]) {
        json_t *metrics = NULL;
        scry_instrument_watchdog_pause();
        @try {
            metrics = scry_instrument_collect_metrics(json_is_true(json_object_get(p, "reset_deltas")));
            json_t *axis = json_object_get(p, "axis");
            const char *axisName = json_is_string(axis) ? json_string_value(axis) : NULL;
            if (axisName) json_object_set(metrics, "axis", axis);
            bool measured = !axisName || !strcmp(axisName, "leaks") || !strcmp(axisName, "sanitizers");
            json_object_set_new(metrics, "checked", json_boolean(measured));
            if (!measured)
                json_object_set_new(metrics, "note", json_string("axis requires active exercise; not measured by metrics snapshot"));
            json_object_set_new(metrics, "fidelity", fidelity(scry_driver_backing_scale()));
        } @finally {
            scry_instrument_watchdog_resume();
        }
        scry_ipc_send_ok(request, actionID, metrics);
    } else if ([op isEqual:@"quit"]) {
        scry_ipc_send_ok(request, actionID, json_pack("{s:s,s:o}", "status", "quitting", "fidelity", fidelity(scry_driver_backing_scale())));
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
            scry_probe_stop();
            [NSApp terminate:nil];
        });
    } else {
        ScryAction *prior = current;
        ScryAction *action = [ScryAction new];
        action.action = actionID;
        action.request = request;
        action.before = scry_instrument_snapshot_ivars();
        action.result = json_object();
        current = action;
        scry_instrument_begin_action(action.action);
        action.start = scry_ring_push_event(action.action, 0, "action.start", "", op.UTF8String, NULL);
        ScryGesture *held = gesture;
        @try {
            NSString *error = act(op, p);
            if (!action.sent && held.releaseAction != action) {
                if (!error && action.window) commit_action(action.window);
                if (!error && action.filmDirectory) {
                    if (action.filmReady) error = @"no post-action commit observed";
                    else if (action.filmError) error = action.filmError;
                    else {
                        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.060, false);
                        error = scry_capture_film_frame(action.window, action.filmDirectory,
                                                        json_object_get(action.result, "frames"), NO);
                    }
                }
                respond(action, error ? "rejected" : "completed", error);
            }
        } @catch (NSException *exception) {
            respond(action, "failed", exception.reason ?: exception.name);
        } @finally {
            current = prior;
        }
    }
}

@interface ScryParameters : NSObject
@property(nonatomic) json_t *json;
@end
@implementation ScryParameters
- (void)dealloc { json_decref(_json); }
@end

void scry_driver_handle_request(int64_t req_id, uint64_t action_id, const char *op, json_t *params) {
    @autoreleasepool {
        ScryParameters *args = [ScryParameters new];
        args.json = params;
        NSString *operation = @(op);
        uint64_t identifier = action_id ?: scry_probe_next_action_id();
        if ([operation isEqual:@"ping"]) {
            scry_ipc_send_ok(req_id, identifier, json_pack("{s:s,s:i,s:I}", "status", "pong", "pid", getpid(),
                                               "monotonic_ns", (json_int_t)scry_clock_monotonic_ns()));
            return;
        }
        enqueue(^{
            uint64_t prior = scry_instrument_active_action();
            scry_instrument_set_active_action(identifier);
            @try { handle_ui(req_id, identifier, operation, args.json); }
            @catch (NSException *exception) {
                scry_ipc_send_error(req_id, identifier, exception.reason.UTF8String ?: "AppKit exception");
            } @finally {
                ScryAction *release = trackingGesture.releaseAction;
                scry_instrument_set_active_action(release && !release.sent ? release.action : prior);
            }
        });
    }
}

void scry_driver_init(bool offscreen_windows) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        scry_exchange_method(NSPopover.class, @selector(setBehavior:), @selector(scry_setBehavior:));
        scry_exchange_method(NSPopover.class, @selector(showRelativeToRect:ofView:preferredEdge:),
                             @selector(scry_showRelativeToRect:ofView:preferredEdge:));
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
    warmed = false;
    pendingModal = nil;
    gesture = nil;
    trackingGesture = nil;
}
