#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#import <ApplicationServices/ApplicationServices.h>
#include "scry/probe.h"
#include <arpa/inet.h>
#include <errno.h>
#include <spawn.h>
#include <sys/un.h>
#include <unistd.h>

static int connect_unix(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return errno;
    struct sockaddr_un addr = {.sun_family = AF_UNIX, .sun_len = sizeof(addr)};
    strlcpy(addr.sun_path, path, sizeof(addr.sun_path));
    int result = connect(fd, (struct sockaddr *)&addr, sizeof(addr)) ? errno : 0;
    close(fd);
    return result;
}

@interface ProbeCanvas : NSView
@end
@implementation ProbeCanvas {
    NSInteger scrolls;
}
- (void)drawRect:(NSRect)dirty {
    [super drawRect:dirty];
    NSAppearanceName name = [self.effectiveAppearance bestMatchFromAppearancesWithNames:@[
        NSAppearanceNameAqua, NSAppearanceNameDarkAqua, NSAppearanceNameAccessibilityHighContrastAqua,
        NSAppearanceNameAccessibilityHighContrastDarkAqua]];
    BOOL high = [name isEqual:NSAppearanceNameAccessibilityHighContrastAqua] ||
                [name isEqual:NSAppearanceNameAccessibilityHighContrastDarkAqua];
    NSColor *color = high ? NSColor.greenColor : [name isEqual:NSAppearanceNameDarkAqua] ? NSColor.redColor : NSColor.blueColor;
    [color setFill];
    NSRectFill(NSMakeRect(464, 12, 12, 12));
    [(self.userInterfaceLayoutDirection == NSUserInterfaceLayoutDirectionRightToLeft ?
        NSColor.greenColor : NSColor.redColor) setFill];
    NSRectFill(NSMakeRect(464, 36, 12, 12));
    [(NSWorkspace.sharedWorkspace.accessibilityDisplayShouldIncreaseContrast ?
        NSColor.greenColor : NSColor.redColor) setFill];
    NSRectFill(NSMakeRect(464, 60, 12, 12));
}
- (void)scrollWheel:(NSEvent *)event {
    if (event.scrollingDeltaY != 0) scrolls++;
}
@end

@interface ProbeTrackingButton : NSButton
@end
@implementation ProbeTrackingButton
- (void)mouseDown:(NSEvent *)event {
    (void)event;
    NSEvent *up = [NSApp nextEventMatchingMask:NSEventMaskLeftMouseUp untilDate:[NSDate dateWithTimeIntervalSinceNow:4]
                                        inMode:NSEventTrackingRunLoopMode dequeue:YES];
    if (up && NSPointInRect([self convertPoint:up.locationInWindow fromView:nil], self.bounds))
        [self sendAction:self.action to:self.target];
}
@end

@interface ProbeHost : NSObject <NSApplicationDelegate, NSWindowDelegate>
@end
@implementation ProbeHost {
    NSWindow *window;
    NSTextField *label, *field;
    NSButton *increment;
    NSStatusItem *statusItem;
    NSPopover *popover;
    NSView *retainedView;
    NSWindow *noiseWindow;
    CALayer *pulse;
    NSInteger modalTimerCount;
    NSEventModifierFlags flags;
    NSInteger counter, selected, response, timerCount, effects, stars, flagged;
    double dateSeconds, referenceSeconds;
}
- (NSButton *)button:(NSString *)title x:(CGFloat)x y:(CGFloat)y selector:(SEL)action {
    NSButton *button = [NSButton buttonWithTitle:title target:self action:action];
    button.frame = NSMakeRect(x, y, 132, 32);
    button.accessibilityIdentifier = title.lowercaseString;
    [window.contentView addSubview:button];
    return button;
}
- (void)toggle:(NSButton *)button {
    if (popover.shown) [popover performClose:nil];
    else [popover showRelativeToRect:button.bounds ofView:button preferredEdge:NSRectEdgeMinY];
}
- (void)popupTest {
    statusItem = [NSStatusBar.systemStatusBar statusItemWithLength:NSSquareStatusItemLength];
    statusItem.button.title = @"T";
    statusItem.button.accessibilityIdentifier = @"toggle";
    statusItem.button.target = self;
    statusItem.button.action = @selector(toggle:);
    popover = [NSPopover new];
    popover.behavior = NSPopoverBehaviorTransient;
    NSViewController *controller = [NSViewController new];
    controller.view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 220, 140)];
    NSTextField *popupLabel = [NSTextField labelWithString:@"Inside"];
    popupLabel.accessibilityIdentifier = @"popup-label";
    popupLabel.frame = NSMakeRect(30, 30, 160, 40);
    [controller.view addSubview:popupLabel];
    popover.contentViewController = controller;
}
- (void)flash:(id)sender {
    (void)sender;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    pulse.backgroundColor = NSColor.redColor.CGColor;
    [CATransaction commit];
    CFRunLoopObserverRef restore = CFRunLoopObserverCreateWithHandler(NULL, kCFRunLoopBeforeWaiting, false, 2000002,
        ^(CFRunLoopObserverRef observer, CFRunLoopActivity activity) {
            (void)observer;
            (void)activity;
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            self->pulse.backgroundColor = NSColor.greenColor.CGColor;
            [CATransaction commit];
            [CATransaction flush];
        });
    CFRunLoopAddObserver(CFRunLoopGetMain(), restore, kCFRunLoopCommonModes);
    CFRelease(restore);
}
- (void)noise:(id)sender {
    (void)sender;
    const size_t size = 1280;
    CGFloat points = size / window.backingScaleFactor;
    NSRect rect = NSMakeRect(0, 0, points, points);
    noiseWindow = [[NSWindow alloc] initWithContentRect:rect styleMask:NSWindowStyleMaskBorderless
                                               backing:NSBackingStoreBuffered defer:NO];
    noiseWindow.title = @"Large capture";
    CGColorSpaceRef colors = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef ctx = CGBitmapContextCreate(NULL, size, size, 8, size * 4, colors, kCGImageAlphaNoneSkipLast);
    CGColorSpaceRelease(colors);
    arc4random_buf(CGBitmapContextGetData(ctx), size * size * 4);
    CGImageRef image = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    noiseWindow.contentView.wantsLayer = YES;
    CALayer *layer = [CALayer layer];
    layer.frame = rect;
    layer.contents = (__bridge id)image;
    CGImageRelease(image);
    [noiseWindow.contentView.layer addSublayer:layer];
    [noiseWindow orderFront:nil];
}
- (void)retainDetached:(id)sender {
    (void)sender;
    retainedView = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 5, 5)];
    retainedView.wantsLayer = YES;
    [window.contentView setNeedsDisplay:YES];
}
- (void)increment:(id)sender {
    (void)sender;
    flags = NSApp.currentEvent.modifierFlags;
    label.stringValue = [NSString stringWithFormat:@"Count %ld", (long)++counter];
}
- (void)select:(NSSegmentedControl *)sender {
    selected = sender.selectedSegment;
    label.stringValue = [sender labelForSegment:selected];
}
- (void)modal:(id)sender {
    (void)sender;
    NSAlert *alert = [NSAlert new];
    alert.messageText = @"Probe dialog";
    [alert addButtonWithTitle:@"Accept"];
    [alert addButtonWithTitle:@"Cancel"];
    response = [alert runModal];
    label.stringValue = [NSString stringWithFormat:@"Dialog %ld", (long)response];
}
- (void)effects:(id)sender {
    (void)sender;
    if (connect_unix("/tmp/scry-unmapped.sock") == EACCES) effects |= 1;
    if (connect_unix("/tmp/scry-mapped.sock") == 0) effects |= 2;
    NSTask *task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:@"/usr/bin/true"];
    NSError *error;
    if (![task launchAndReturnError:&error] && error.code == EACCES) effects |= 4;
    if (![NSPasteboard.generalPasteboard setString:@"scry fixture" forType:NSPasteboardTypeString]) effects |= 8;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in local = {.sin_len = sizeof(local), .sin_family = AF_INET, .sin_port = htons(1),
                                .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    if (connect(fd, (struct sockaddr *)&local, sizeof(local)) < 0 && errno == EACCES) effects |= 16;
    close(fd);
    fd = socket(AF_INET, SOCK_STREAM, 0);
    local.sin_port = htons(atoi(getenv("SCRY_TEST_PORT")));
    if (connect(fd, (struct sockaddr *)&local, sizeof(local)) == 0) effects |= 8192;
    close(fd);
    pid_t pid;
    char *args[] = {"/usr/bin/true", NULL};
    char *variables[] = {NULL};
    if (posix_spawn(&pid, args[0], NULL, NULL, args, variables) == EACCES) effects |= 32;
    if (posix_spawnp(&pid, args[0], NULL, NULL, args, variables) == EACCES) effects |= 64;
    if (execve("/scry/absent", args, variables) < 0 && errno == EACCES) effects |= 128;
    if (![NSWorkspace.sharedWorkspace openURL:[NSURL URLWithString:@"scry-test-missing:fixture"]]) effects |= 256;
    if ([NSPasteboard.generalPasteboard clearContents] == 0) effects |= 512;
    if ([NSPasteboard.generalPasteboard declareTypes:@[NSPasteboardTypeString] owner:nil] == 0) effects |= 1024;
    if (![NSPasteboard.generalPasteboard setPropertyList:@"scry" forType:NSPasteboardTypeString]) effects |= 2048;
    __block BOOL modernDenied = NO;
    __block BOOL modernDone = NO;
    [NSWorkspace.sharedWorkspace openURL:[NSURL URLWithString:@"scry-test-missing:modern"]
                           configuration:[NSWorkspaceOpenConfiguration configuration]
                       completionHandler:^(NSRunningApplication *app, NSError *err) {
        modernDenied = !app && [err.domain isEqualToString:NSPOSIXErrorDomain] && err.code == EACCES;
        modernDone = YES;
    }];
    NSDate *until = [NSDate dateWithTimeIntervalSinceNow:1.0];
    while (!modernDone && [until timeIntervalSinceNow] > 0)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.002, false);
    if (modernDenied) effects |= 4096;
}
- (void)conflict:(id)sender {
    (void)sender;
    NSView *box = [[NSView alloc] initWithFrame:NSZeroRect];
    box.translatesAutoresizingMaskIntoConstraints = NO;
    [window.contentView addSubview:box];
    [NSLayoutConstraint activateConstraints:@[
        [box.widthAnchor constraintEqualToConstant:100],
        [box.widthAnchor constraintEqualToConstant:200]
    ]];
    [window.contentView layoutSubtreeIfNeeded];
}
- (void)fired:(NSTimer *)timer {
    (void)timer;
    timerCount++;
    label.stringValue = @"Timer fired";
}
- (void)schedule:(id)sender {
    (void)sender;
    NSTimer *modalOnly = [NSTimer timerWithTimeInterval:0.001 repeats:NO block:^(NSTimer *timer) {
        (void)timer;
        self->modalTimerCount++;
    }];
    [NSRunLoop.mainRunLoop addTimer:modalOnly forMode:NSModalPanelRunLoopMode];
    dateSeconds = NSDate.date.timeIntervalSince1970;
    referenceSeconds = NSDate.timeIntervalSinceReferenceDate;
    NSTimer *cancel = [NSTimer scheduledTimerWithTimeInterval:0.0001 repeats:NO block:^(NSTimer *timer) {
        (void)timer;
        self->timerCount += 100;
    }];
    [cancel invalidate];
    [NSTimer scheduledTimerWithTimeInterval:0.001 target:self selector:@selector(fired:) userInfo:nil repeats:NO];
    [NSTimer scheduledTimerWithTimeInterval:0.002 repeats:NO block:^(NSTimer *timer) {
        (void)timer;
        self->timerCount += 10;
    }];
}
- (void)violation:(id)sender {
    (void)sender;
    NSView *detached = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 1, 1)];
    detached.accessibilityIdentifier = @"detached";
    NSTextField *workerLabel = [NSTextField labelWithString:@"Initial"];
    workerLabel.accessibilityIdentifier = @"worker-label";
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        [detached setNeedsDisplay:YES];
        [detached setNeedsLayout:YES];
        [detached setFrame:NSMakeRect(0, 0, 8, 8)];
        [workerLabel setStringValue:@"Updated"];
        dispatch_semaphore_signal(done);
    });
    dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC));
    usleep(65000);
}
- (void)submitted:(id)sender {
    (void)sender;
    stars++;
    label.stringValue = field.stringValue;
}
- (void)toggleFlag:(NSButton *)sender {
    flagged = sender.state == NSControlStateValueOn ? 1 : 0;
}
- (void)applicationDidFinishLaunching:(NSNotification *)note {
    (void)note;
    if (getenv("SCRY_TEST_POPOVER")) {
        [self popupTest];
        return;
    }
    NSRect rect = NSMakeRect(0, 0, 480, 340);
    window = [[NSWindow alloc] initWithContentRect:rect styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskResizable
                                         backing:NSBackingStoreBuffered defer:NO];
    window.delegate = self;
    window.title = @"Probe AppKit";
    window.contentView = [[ProbeCanvas alloc] initWithFrame:rect];
    window.contentView.wantsLayer = YES;
    window.contentView.accessibilityIdentifier = @"canvas";
    pulse = [CALayer layer];
    pulse.frame = CGRectMake(4, 8, 12, 72);
    pulse.backgroundColor = NSColor.greenColor.CGColor;
    [window.contentView.layer addSublayer:pulse];
    increment = [self button:@"Increment" x:12 y:286 selector:@selector(increment:)];
    increment.toolTip = @"Add one";
    [self button:@"Film" x:228 y:50 selector:@selector(flash:)].frame = NSMakeRect(228, 50, 90, 32);
    [self button:@"Retain" x:228 y:10 selector:@selector(retainDetached:)].frame = NSMakeRect(228, 10, 90, 32);
    [self button:@"Noise" x:340 y:186 selector:@selector(noise:)].frame = NSMakeRect(340, 186, 90, 32);
    NSView *box = [[NSView alloc] initWithFrame:NSMakeRect(335, 145, 84, 18)];
    box.clipsToBounds = YES;
    box.accessibilityIdentifier = @"box";
    [window.contentView addSubview:box];
    NSTextField *cropped = [NSTextField labelWithString:@"Not enough width for this label"];
    cropped.frame = NSMakeRect(20, -3, 70, 21);
    cropped.cell.usesSingleLineMode = YES;
    cropped.accessibilityIdentifier = @"short";
    [box addSubview:cropped];
    NSView *rule = [[NSView alloc] initWithFrame:NSMakeRect(4, 0, 60, 1)];
    rule.accessibilityIdentifier = @"hairline";
    rule.wantsLayer = YES;
    rule.layer.shouldRasterize = YES;
    rule.layer.rasterizationScale = 1.5;
    rule.layer.cornerRadius = 0.5;
    [box addSubview:rule];
    [self button:@"Disabled" x:160 y:286 selector:@selector(increment:)].enabled = NO;
    [self button:@"Dialog" x:308 y:286 selector:@selector(modal:)];
    [self button:@"Effects" x:12 y:240 selector:@selector(effects:)];
    [self button:@"Timer" x:160 y:240 selector:@selector(schedule:)];
    [self button:@"Violation" x:308 y:240 selector:@selector(violation:)];
    ProbeTrackingButton *tracking = [[ProbeTrackingButton alloc] initWithFrame:NSMakeRect(330, 100, 120, 32)];
    tracking.title = @"Tracking";
    tracking.target = self;
    tracking.action = @selector(increment:);
    [window.contentView addSubview:tracking];
    ProbeTrackingButton *modalTrack = [[ProbeTrackingButton alloc] initWithFrame:NSMakeRect(330, 56, 120, 32)];
    modalTrack.title = @"ModalTrack";
    modalTrack.target = self;
    modalTrack.action = @selector(modal:);
    [window.contentView addSubview:modalTrack];
    [self button:@"Conflict" x:330 y:12 selector:@selector(conflict:)];
    NSSegmentedControl *segments = [NSSegmentedControl segmentedControlWithLabels:@[@"Red", @"Green", @"Blue"]
        trackingMode:NSSegmentSwitchTrackingSelectOne target:self action:@selector(select:)];
    segments.frame = NSMakeRect(20, 190, 300, 30);
    segments.selectedSegment = 0;
    [window.contentView addSubview:segments];
    label = [NSTextField labelWithString:@"Count 0"];
    label.frame = NSMakeRect(20, 150, 170, 24);
    [window.contentView addSubview:label];
    NSButton *flag = [NSButton checkboxWithTitle:@"Flag" target:self action:@selector(toggleFlag:)];
    [flag sizeToFit];
    flag.frame = NSMakeRect(200, 152, NSWidth(flag.frame), NSHeight(flag.frame));
    flag.accessibilityIdentifier = @"flag";
    [window.contentView addSubview:flag];
    field = [[NSTextField alloc] initWithFrame:NSMakeRect(20, 104, 264, 28)];
    field.accessibilityIdentifier = @"editor";
    field.target = self;
    field.action = @selector(submitted:);
    [window.contentView addSubview:field];
    CALayer *swatch = [CALayer layer];
    swatch.frame = CGRectMake(20, 8, 200, 80);
    swatch.backgroundColor = NSColor.redColor.CGColor;
    [window.contentView.layer addSublayer:swatch];
    CABasicAnimation *animation = [CABasicAnimation animationWithKeyPath:@"backgroundColor"];
    animation.fromValue = (__bridge id)NSColor.redColor.CGColor;
    animation.toValue = (__bridge id)NSColor.blueColor.CGColor;
    animation.beginTime = 0.000001;
    animation.duration = 1;
    animation.repeatCount = HUGE_VALF;
    [swatch addAnimation:animation forKey:@"probeColor"];
    [window makeKeyAndOrderFront:nil];
}
@end

int main(void) {
    @autoreleasepool {
        printf("preflight accessibility=%d screen_capture=%d\n", AXIsProcessTrusted(), CGPreflightScreenCaptureAccess());
        fflush(stdout);
        const char *inserted = getenv("DYLD_INSERT_LIBRARIES");
        if (getenv("SCRY_PROBE_SOCKET") || (inserted && strstr(inserted, "libscry_probe.dylib"))) return 25;
        NSApplication *app = NSApplication.sharedApplication;
        [app setActivationPolicy:NSApplicationActivationPolicyAccessory];
#ifdef SCRY_STATIC
        ScryProbeConfig cfg;
        scry_probe_config_default(&cfg);
        if (scry_probe_start(&cfg) != -ENOTSUP || scry_probe_is_active() || scry_probe_has_posix_interpose()) return 21;
        cfg.sandbox_flags = SCRY_SANDBOX_FLAG_ALLOW_OBJC_ONLY;
        char path[SCRY_PROBE_MAX_SUN_PATH];
        strlcpy(path, getenv("SCRY_TEST_SOCKET"), sizeof(path));
        cfg.socket_path = path;
        cfg.evidence_dir = getenv("SCRY_PROBE_EVIDENCE_DIR");
        if (scry_probe_start(&cfg) || !scry_probe_is_active()) return 22;
        path[0] = 0;
        cfg.socket_path = getenv("SCRY_TEST_SOCKET");
        if (scry_probe_start(&cfg)) return 23;
        cfg.disable_offscreen = true;
        if (scry_probe_start(&cfg) != -EALREADY) return 24;
        puts("static deny=-ENOTSUP opt-in=ok owned-config=ok conflict=-EALREADY");
        fflush(stdout);
#endif
        __attribute__((objc_precise_lifetime)) ProbeHost *delegate = [ProbeHost new];
        app.delegate = delegate;
        [app run];
    }
    return 0;
}
