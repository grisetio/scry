#import <AppKit/AppKit.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <ImageIO/ImageIO.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

#include "glass_internal.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define FRAME_MEMORY_BUDGET (1024ULL * 1024ULL * 1024ULL)
#define MAX_DIMENSION 16384u
#define LOOK_DEADLINE_MS 2000ULL

typedef struct {
    uint8_t *pixels;
    size_t width;
    size_t height;
    size_t stride;
    uint64_t capture_ns;
    uint64_t display_ns;
} ScryCapturedFrame;

@interface ScryGlassCollector : NSObject <SCStreamOutput, SCStreamDelegate>
@property(nonatomic) dispatch_semaphore_t done;
@property(nonatomic) NSUInteger maxFrames;
@property(nonatomic) NSUInteger complete;
@property(nonatomic) NSUInteger idle;
@property(nonatomic) NSUInteger dropped;
@property(nonatomic) NSUInteger blank;
@property(nonatomic) NSUInteger suspended;
@property(nonatomic) uint64_t bytes;
@property(nonatomic) uint64_t firstSampleNs;
@property(nonatomic) uint64_t lastSampleNs;
@property(nonatomic) double maxSampleGapMs;
@property(nonatomic, copy) NSString *failure;
@property(nonatomic, copy) NSString *stopFailure;
@property(nonatomic) BOOL finished;
- (instancetype)initWithMax:(NSUInteger)max;
- (ScryCapturedFrame *)frames;
- (void)finishLocked;
@end

@implementation ScryGlassCollector {
    ScryCapturedFrame *_frames;
}

- (instancetype)initWithMax:(NSUInteger)max {
    if ((self = [super init])) {
        _maxFrames = max;
        _frames = calloc(max ? max : 1, sizeof(ScryCapturedFrame));
        _done = dispatch_semaphore_create(0);
    }
    return self;
}

- (void)dealloc {
    for (NSUInteger i = 0; i < _complete; i++) free(_frames[i].pixels);
    free(_frames);
}

- (ScryCapturedFrame *)frames {
    return _frames;
}

- (void)finishLocked {
    if (_finished) return;
    _finished = YES;
    dispatch_semaphore_signal(_done);
}

- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error {
    (void)stream;
    @synchronized(self) {
        if (!_failure) self.failure = error.localizedDescription ?: @"SCStream stopped";
        [self finishLocked];
    }
}

- (void)stream:(SCStream *)stream didOutputSampleBuffer:(CMSampleBufferRef)sample ofType:(SCStreamOutputType)type {
    (void)stream;
    if (type != SCStreamOutputTypeScreen || !CMSampleBufferIsValid(sample)) return;
    NSArray *attachments = (__bridge NSArray *)CMSampleBufferGetSampleAttachmentsArray(sample, false);
    NSDictionary *info = attachments.firstObject;
    NSNumber *status = info[SCStreamFrameInfoStatus];
    uint64_t capture = scry_glass_now_uptime_ns();
    @synchronized(self) {
        if (_finished) return;
        NSNumber *display = info[SCStreamFrameInfoDisplayTime];
        uint64_t display_ns = display ? scry_glass_mach_ticks_to_ns(display.unsignedLongLongValue) : 0;
        uint64_t sample_ns = display_ns > 0 ? display_ns : capture;
        if (!status || status.integerValue != SCFrameStatusComplete) {
            if (status.integerValue == SCFrameStatusBlank) _blank++;
            if (status.integerValue == SCFrameStatusSuspended) _suspended++;
            if (status.integerValue == SCFrameStatusIdle) {
                _idle++;
                if (_firstSampleNs == 0) _firstSampleNs = sample_ns;
                if (_lastSampleNs > 0 && sample_ns > _lastSampleNs) {
                    double gap = (double)(sample_ns - _lastSampleNs) / 1e6;
                    if (gap > _maxSampleGapMs) _maxSampleGapMs = gap;
                }
                if (sample_ns > _lastSampleNs) _lastSampleNs = sample_ns;
            }
            return;
        }
        CVPixelBufferRef buffer = CMSampleBufferGetImageBuffer(sample);
        if (!display || !buffer || CVPixelBufferGetPixelFormatType(buffer) != kCVPixelFormatType_32BGRA) {
            _dropped++;
            return;
        }
        size_t w = CVPixelBufferGetWidth(buffer), h = CVPixelBufferGetHeight(buffer);
        if (!w || !h || w > MAX_DIMENSION || h > MAX_DIMENSION || _bytes + (uint64_t)w * h * 4 > FRAME_MEMORY_BUDGET ||
            CVPixelBufferLockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
            _dropped++;
            return;
        }
        const uint8_t *base = CVPixelBufferGetBaseAddress(buffer);
        size_t stride = CVPixelBufferGetBytesPerRow(buffer);
        uint8_t *copy = base && stride >= w * 4 ? malloc(w * h * 4) : NULL;
        if (copy) {
            for (size_t y = 0; y < h; y++) memcpy(copy + y * w * 4, base + y * stride, w * 4);
        }
        CVPixelBufferUnlockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly);
        if (!copy) {
            _dropped++;
            return;
        }
        if (_firstSampleNs == 0) _firstSampleNs = display_ns;
        if (_lastSampleNs > 0 && display_ns > _lastSampleNs) {
            double gap = (double)(display_ns - _lastSampleNs) / 1e6;
            if (gap > _maxSampleGapMs) _maxSampleGapMs = gap;
        }
        if (display_ns > _lastSampleNs) _lastSampleNs = display_ns;
        _frames[_complete] = (ScryCapturedFrame){.pixels = copy, .width = w, .height = h, .stride = w * 4, .capture_ns = capture,
                                                 .display_ns = display_ns};
        _bytes += (uint64_t)w * h * 4;
        _complete++;
        if (_complete >= _maxFrames) [self finishLocked];
    }
}
@end

static bool wait_for(ScryGlassDaemon *d, dispatch_semaphore_t sem, uint64_t deadline, bool *cancelled) {
    if (cancelled) *cancelled = false;
    for (;;) {
        if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 10 * (int64_t)NSEC_PER_MSEC)) == 0) return true;
        if (d && atomic_load(&d->cancelled)) {
            if (cancelled) *cancelled = true;
            return false;
        }
        if (scry_glass_now_monotonic_ns() >= deadline) return false;
    }
}

static CGDirectDisplayID display_for_rect(CGRect r) {
    CGDirectDisplayID ids[16];
    uint32_t count = 0;
    if (CGGetDisplaysWithRect(r, 16, ids, &count) != kCGErrorSuccess || count == 0) return CGMainDisplayID();
    CGDirectDisplayID best = ids[0];
    double area = -1;
    for (uint32_t i = 0; i < count; i++) {
        CGRect x = CGRectIntersection(r, CGDisplayBounds(ids[i]));
        double a = CGRectIsNull(x) ? 0 : x.size.width * x.size.height;
        if (a > area) {
            area = a;
            best = ids[i];
        }
    }
    return best;
}

static NSScreen *screen_for(CGDirectDisplayID did) {
    if (!NSThread.isMainThread) return nil;
    for (NSScreen *s in NSScreen.screens) {
        NSNumber *n = s.deviceDescription[@"NSScreenNumber"];
        if (n && n.unsignedIntValue == did) return s;
    }
    return nil;
}

static void display_metrics(CGDirectDisplayID did, double *scale_out, double *refresh_out, uint32_t *hz_out, NSInteger *max_fps_out) {
    double scale = 0, refresh = 0;
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(did);
    if (mode) {
        refresh = CGDisplayModeGetRefreshRate(mode);
        size_t pw = CGDisplayModeGetPixelWidth(mode), w = CGDisplayModeGetWidth(mode);
        if (w > 0 && pw > 0) scale = (double)pw / (double)w;
        CGDisplayModeRelease(mode);
    }
    NSInteger max_fps = 0;
    NSScreen *screen = screen_for(did);
    if (screen) {
        if (screen.backingScaleFactor > 0) scale = screen.backingScaleFactor;
        max_fps = screen.maximumFramesPerSecond;
    }
    uint32_t hz = max_fps > 0 ? (uint32_t)max_fps : (refresh > 0 ? (uint32_t)lround(refresh) : 0);
    *scale_out = scale > 0 && isfinite(scale) ? scale : 1.0;
    *refresh_out = refresh;
    *hz_out = hz > 0 ? hz : 60u;
    if (max_fps_out) *max_fps_out = max_fps;
}

void scry_glass_display_query(ScryGlassDaemon *d) {
    CGDirectDisplayID did = d->display_id ? d->display_id : CGMainDisplayID();
    d->display_id = did;
    display_metrics(did, &d->backing_scale, &d->refresh_hz, &d->nominal_hz, NULL);
}

json_t *scry_glass_display_json(const ScryGlassDaemon *d) {
    CGDirectDisplayID did = d->display_id ? d->display_id : CGMainDisplayID();
    CGRect b = CGDisplayBounds(did);
    NSScreen *screen = screen_for(did);
    return json_pack("{s:I,s:f,s:I,s:f,s:I,s:b,s:{s:f,s:f,s:f,s:f},s:b,s:b,s:b}", "display_id", (json_int_t)did, "refresh_hz",
                     d->refresh_hz, "maximum_fps", (json_int_t)(screen ? screen.maximumFramesPerSecond : 0), "backing_scale",
                     d->backing_scale, "nominal_hz", (json_int_t)d->nominal_hz, "nominal_hz_from_screen", screen != nil,
                     "bounds", "x", b.origin.x, "y", b.origin.y, "w", b.size.width, "h", b.size.height, "asleep",
                     CGDisplayIsAsleep(did) != 0, "online", CGDisplayIsOnline(did) != 0, "active", CGDisplayIsActive(did) != 0);
}

static bool dict_bool(CFDictionaryRef dict, CFStringRef key, int *tri) {
    CFTypeRef v = CFDictionaryGetValue(dict, key);
    if (!v) {
        if (tri) *tri = -1;
        return false;
    }
    bool out = false;
    if (CFGetTypeID(v) == CFBooleanGetTypeID()) out = CFBooleanGetValue((CFBooleanRef)v);
    else if (CFGetTypeID(v) == CFNumberGetTypeID()) {
        long long n = 0;
        CFNumberGetValue((CFNumberRef)v, kCFNumberLongLongType, &n);
        out = n != 0;
    } else {
        if (tri) *tri = -1;
        return false;
    }
    if (tri) *tri = out ? 1 : 0;
    return out;
}

void scry_glass_readiness_query(ScryGlassHostReadiness *out, uint32_t display_id) {
    memset(out, 0, sizeof(*out));
    out->screen_locked = -1;
    ScryGlassTccState tcc;
    scry_glass_tcc_preflight(&tcc);
    out->accessibility = tcc.accessibility;
    out->screen_recording = tcc.screen_recording;
    out->post_event = tcc.post_event;
    out->listen_event = tcc.listen_event;
    out->probed = tcc.probed;
    CGDirectDisplayID did = display_id ? display_id : CGMainDisplayID();
    out->display_id = did;
    out->display_online = did != kCGNullDirectDisplay && CGDisplayIsOnline(did) != 0;
    out->display_active = did != kCGNullDirectDisplay && CGDisplayIsActive(did) != 0;
    out->display_asleep = did != kCGNullDirectDisplay && CGDisplayIsAsleep(did) != 0;
    if (did != kCGNullDirectDisplay) display_metrics(did, &out->backing_scale, &out->refresh_hz, &out->nominal_hz, NULL);
    CFDictionaryRef session = CGSessionCopyCurrentDictionary();
    if (session) {
        out->gui_available = true;
        out->on_console = dict_bool(session, kCGSessionOnConsoleKey, NULL);
        out->login_done = dict_bool(session, kCGSessionLoginDoneKey, NULL);
        CFTypeRef uid = CFDictionaryGetValue(session, kCGSessionUserIDKey);
        long long n = -1;
        if (uid && CFGetTypeID(uid) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)uid, kCFNumberLongLongType, &n);
        out->uid_matches = n >= 0 && (uid_t)n == getuid();
        int locked = -1;
        dict_bool(session, CFSTR("CGSSessionScreenIsLocked"), &locked);
        out->screen_locked = locked;
        CFRelease(session);
    }
}

json_t *scry_glass_readiness_json(const ScryGlassHostReadiness *r) {
    ScryGlassReadinessVerdict v;
    scry_glass_readiness_classify(r, &v);
    json_t *blockers = json_array();
    for (size_t i = 0; i < v.blocker_count; i++) {
        json_array_append_new(blockers, json_pack("{s:I,s:s,s:s,s:s}", "bit", (json_int_t)v.blockers[i].bit, "code", v.blockers[i].code,
                                                  "dimension", v.blockers[i].dimension, "message", v.blockers[i].message));
    }
    json_t *gaps = json_array();
    for (size_t i = 0; i < v.gap_count; i++) json_array_append_new(gaps, json_string(v.gaps[i]));
    return json_pack("{s:{s:b,s:b,s:b,s:b,s:b},s:{s:I,s:b,s:b,s:b,s:I,s:f,s:f},s:{s:b,s:b,s:b,s:b,s:s,s:b},s:b,s:b,s:b,s:o,s:o}",
                     "tcc", "accessibility", r->accessibility, "screen_recording", r->screen_recording, "post_event", r->post_event,
                     "listen_event", r->listen_event, "probed", r->probed, "display", "display_id", (json_int_t)r->display_id, "online",
                     r->display_online, "active", r->display_active, "asleep", r->display_asleep, "nominal_hz", (json_int_t)r->nominal_hz,
                     "refresh_hz", r->refresh_hz, "backing_scale", r->backing_scale, "gui_session", "available", r->gui_available,
                     "on_console", r->on_console, "login_done", r->login_done, "uid_matches", r->uid_matches, "screen_locked",
                     v.screen_locked, "lock_state_verified", v.lock_state_verified, "permissions_ready", v.permissions_ready,
                     "availability_ready", v.availability_ready, "ready", v.ready, "blockers", blockers, "unverified_gaps", gaps);
}

bool scry_glass_availability_gate(ScryGlassDaemon *d, char *code, size_t code_cap, char *msg, size_t msg_cap) {
    ScryGlassHostReadiness r;
    scry_glass_readiness_query(&r, d->display_id);
    ScryGlassReadinessVerdict v;
    scry_glass_readiness_classify(&r, &v);
    if (v.availability_ready) return true;
    scry_glass_set_error(code, code_cap, msg, msg_cap, v.availability_code, "%s; live WindowServer actuation and capture are refused",
                         v.availability_message);
    return false;
}

int scry_glass_resolve_capture_rect(ScryGlassDaemon *d) {
    pid_t pid = scry_glass_resolve_target(d);
    if (pid <= 0) return -1;
    CFArrayRef list = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID);
    if (!list) return -1;
    CGRect u = CGRectNull, largest = CGRectNull;
    double largest_area = 0;
    for (NSDictionary *w in (__bridge NSArray *)list) {
        if ([w[(__bridge NSString *)kCGWindowOwnerPID] intValue] != pid) continue;
        if ([w[(__bridge NSString *)kCGWindowAlpha] doubleValue] <= 0) continue;
        CGRect r;
        if (!CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)w[(__bridge NSString *)kCGWindowBounds], &r)) continue;
        if (r.size.width < 2 || r.size.height < 2) continue;
        u = CGRectUnion(u, r);
        if (r.size.width * r.size.height > largest_area) {
            largest_area = r.size.width * r.size.height;
            largest = r;
        }
    }
    CFRelease(list);
    if (CGRectIsNull(u)) {
        d->capture_rect_valid = false;
        return -1;
    }
    CGDirectDisplayID did = display_for_rect(largest);
    CGRect clipped = CGRectIntegral(CGRectIntersection(u, CGDisplayBounds(did)));
    if (CGRectIsNull(clipped) || clipped.size.width < 1 || clipped.size.height < 1) {
        d->capture_rect_valid = false;
        return -1;
    }
    d->display_id = did;
    d->capture_rect = (ScryRect){clipped.origin.x, clipped.origin.y, clipped.size.width, clipped.size.height};
    d->capture_rect_valid = true;
    scry_glass_display_query(d);
    return 0;
}

static NSData *encode_png(const ScryCapturedFrame *f) {
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CFDataRef bytes = CFDataCreateWithBytesNoCopy(kCFAllocatorDefault, f->pixels, (CFIndex)(f->stride * f->height), kCFAllocatorNull);
    CGDataProviderRef provider = bytes ? CGDataProviderCreateWithCFData(bytes) : NULL;
    CGImageRef image = provider ? CGImageCreate(f->width, f->height, 8, 32, f->stride, cs,
                                                kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little, provider, NULL, false,
                                                kCGRenderingIntentDefault)
                                : NULL;
    NSMutableData *png = [NSMutableData data];
    CGImageDestinationRef dest = image ? CGImageDestinationCreateWithData((__bridge CFMutableDataRef)png, CFSTR("public.png"), 1, NULL) : NULL;
    bool ok = false;
    if (dest) {
        NSDictionary *props = @{(__bridge NSString *)kCGImagePropertyPNGDictionary : @{(__bridge NSString *)kCGImagePropertyPNGInterlaceType : @0}};
        CGImageDestinationAddImage(dest, image, (__bridge CFDictionaryRef)props);
        ok = CGImageDestinationFinalize(dest);
        CFRelease(dest);
    }
    if (image) CGImageRelease(image);
    if (provider) CGDataProviderRelease(provider);
    if (bytes) CFRelease(bytes);
    CGColorSpaceRelease(cs);
    return ok ? png : nil;
}

static bool evidence_dir(ScryGlassDaemon *d, char *code, size_t code_cap, char *msg, size_t msg_cap) {
    if (d->evidence_dir_fd >= 0) return true;
    if (d->embedded_host) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_CAPTURE_FAILED, "embedded session has no verified evidence directory");
        return false;
    }
    int rc = scry_glass_ensure_dir(d->evidence_dir);
    char err[SCRY_MAX_TEXT] = "";
    if (rc == 0) {
        int fd = scry_glass_open_evidence_dir(d->evidence_dir, err, sizeof(err));
        if (fd >= 0) d->evidence_dir_fd = fd;
        else rc = fd;
    }
    if (rc) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_CAPTURE_FAILED, "evidence dir %s: %s", d->evidence_dir,
                             err[0] ? err : strerror(-rc));
    }
    return rc == 0;
}

static void cancel_error(ScryGlassDaemon *d, char *code, size_t code_cap, char *msg, size_t msg_cap) {
    if (!scry_glass_session_gate(d, code, code_cap, msg, msg_cap)) return;
    scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_CANCELLED, "capture cancelled");
}

static ScryGlassCollector *run_stream(ScryGlassDaemon *d, NSUInteger max_frames, uint64_t duration_ms, bool *target_listed,
                                      char *code, size_t code_cap, char *msg, size_t msg_cap) {
    uint64_t deadline = scry_glass_now_monotonic_ns() + 3ULL * NSEC_PER_SEC;
    uint64_t window_ms = max_frames == 1 ? LOOK_DEADLINE_MS : duration_ms;
    __block SCShareableContent *content = nil;
    __block NSError *lookup = nil;
    dispatch_semaphore_t listed = dispatch_semaphore_create(0);
    [SCShareableContent getShareableContentExcludingDesktopWindows:NO
                                               onScreenWindowsOnly:YES
                                                 completionHandler:^(SCShareableContent *c, NSError *e) {
                                                   content = c;
                                                   lookup = e;
                                                   dispatch_semaphore_signal(listed);
                                                 }];
    bool cancelled = false;
    if (!wait_for(d, listed, deadline, &cancelled) || !content) {
        if (cancelled) {
            cancel_error(d, code, code_cap, msg, msg_cap);
            return nil;
        }
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_CAPTURE_FAILED, "SCShareableContent unavailable: %s",
                             lookup.localizedDescription.UTF8String ?: "timed out");
        return nil;
    }
    SCDisplay *display = nil;
    for (SCDisplay *item in content.displays) {
        if (item.displayID == d->display_id) display = item;
    }
    *target_listed = false;
    for (SCWindow *w in content.windows) {
        if (w.owningApplication.processID == d->target_pid && w.onScreen) *target_listed = true;
    }
    if (!display) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_CAPTURE_FAILED, "display %u not in shareable content", d->display_id);
        return nil;
    }
    CGRect bounds = CGDisplayBounds(d->display_id);
    CGRect source = CGRectMake(d->capture_rect.x - bounds.origin.x, d->capture_rect.y - bounds.origin.y, d->capture_rect.w, d->capture_rect.h);
    size_t width = (size_t)llround(source.size.width * d->backing_scale), height = (size_t)llround(source.size.height * d->backing_scale);
    if (!width || !height || width > MAX_DIMENSION || height > MAX_DIMENSION) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_CAPTURE_FAILED, "capture region %zux%zu px out of range", width, height);
        return nil;
    }
    SCContentFilter *filter = [[SCContentFilter alloc] initWithDisplay:display excludingWindows:@[]];
    SCStreamConfiguration *config = [SCStreamConfiguration new];
    config.sourceRect = source;
    config.width = width;
    config.height = height;
    config.scalesToFit = NO;
    config.pixelFormat = kCVPixelFormatType_32BGRA;
    config.colorSpaceName = kCGColorSpaceSRGB;
    config.showsCursor = NO;
    config.queueDepth = max_frames > 1 ? 8 : 3;
    config.captureResolution = SCCaptureResolutionBest;
    config.minimumFrameInterval = CMTimeMake(1, d->nominal_hz >= 120u ? 120 : 60);
    ScryGlassCollector *collector = [[ScryGlassCollector alloc] initWithMax:max_frames];
    SCStream *stream = [[SCStream alloc] initWithFilter:filter configuration:config delegate:collector];
    dispatch_queue_t queue = dispatch_queue_create("scry.glass.capture", DISPATCH_QUEUE_SERIAL);
    NSError *error = nil;
    if (![stream addStreamOutput:collector type:SCStreamOutputTypeScreen sampleHandlerQueue:queue error:&error]) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_CAPTURE_FAILED, "addStreamOutput: %s",
                             error.localizedDescription.UTF8String ?: "failed");
        return nil;
    }
    dispatch_semaphore_t started = dispatch_semaphore_create(0);
    __block NSError *start_error = nil;
    [stream startCaptureWithCompletionHandler:^(NSError *e) {
      start_error = e;
      dispatch_semaphore_signal(started);
    }];
    NSString *failure = nil;
    if (!wait_for(d, started, deadline, &cancelled)) failure = cancelled ? @"cancelled" : @"SCStream start timed out";
    else if (start_error) failure = start_error.localizedDescription;
    else {
        uint64_t end = scry_glass_now_monotonic_ns() + window_ms * 1000000ULL;
        if (!wait_for(d, collector.done, end, &cancelled) && (max_frames == 1 || cancelled)) {
            failure = cancelled ? @"cancelled" : @"no complete SCStream frame within the deadline";
        }
    }
    @synchronized(collector) {
        [collector finishLocked];
    }
    dispatch_semaphore_t stopped = dispatch_semaphore_create(0);
    __block NSError *stop_error = nil;
    [stream stopCaptureWithCompletionHandler:^(NSError *e) {
      stop_error = e;
      dispatch_semaphore_signal(stopped);
    }];
    if (!wait_for(NULL, stopped, scry_glass_now_monotonic_ns() + NSEC_PER_SEC, NULL)) collector.stopFailure = @"SCStream stop timed out";
    else if (stop_error) collector.stopFailure = stop_error.localizedDescription ?: @"SCStream stop failed";
    [stream removeStreamOutput:collector type:SCStreamOutputTypeScreen error:nil];
    dispatch_sync(queue, ^{
    });
    NSString *stream_failure = nil;
    @synchronized(collector) {
        stream_failure = collector.failure;
    }
    if (!failure && stream_failure) {
        failure = [NSString stringWithFormat:@"SCStream stopped with error after %lu frames: %@", (unsigned long)collector.complete,
                                             stream_failure];
    }
    if (!failure && collector.complete == 0) {
        failure = [NSString stringWithFormat:@"SCStream produced no complete frame (blank=%lu suspended=%lu idle=%lu)", (unsigned long)collector.blank,
                                             (unsigned long)collector.suspended, (unsigned long)collector.idle];
    }
    if (failure && [failure isEqualToString:@"cancelled"]) {
        cancel_error(d, code, code_cap, msg, msg_cap);
        return nil;
    }
    if (failure) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_CAPTURE_FAILED, "%s", failure.UTF8String);
        return nil;
    }
    return collector;
}

static bool prepare(ScryGlassDaemon *d, json_t *params, char *code, size_t code_cap, char *msg, size_t msg_cap) {
    if (json_object_get(params, "matrix")) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_UNSUPPORTED,
                             "appearance matrix variants cannot be applied to a black-box target; capture is unmodified");
        return false;
    }
    if (!scry_glass_session_gate(d, code, code_cap, msg, msg_cap)) return false;
    int rect_rc = scry_glass_resolve_capture_rect(d);
    if (!scry_glass_availability_gate(d, code, code_cap, msg, msg_cap)) return false;
    if (rect_rc != 0) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_TARGET_MISSING, "target pid %d has no on-screen window",
                             (int)d->target_pid);
        return false;
    }
    return evidence_dir(d, code, code_cap, msg, msg_cap);
}

static void note_capture_evidence(ScryGlassDaemon *d, bool target_window_listed, bool popover_in_rect, bool statusbar_in_rect) {
    d->evidence.layer_pixels_observed = true;
    if (target_window_listed) {
        d->evidence.composited_glass_observed = true;
        d->evidence.live_backdrop_observed = true;
    }
    if (popover_in_rect) d->evidence.real_popover_observed = true;
    if (statusbar_in_rect) d->evidence.statusbar_observed = true;
}

static json_t *surfaces_json(bool popover_in_rect, bool statusbar_in_rect) {
    return json_pack("{s:b,s:b,s:s}", "popover_in_rect", popover_in_rect, "statusbar_in_rect", statusbar_in_rect, "checked_at",
                     "after_capture");
}

bool scry_glass_emit_artifact_chunks(ScryGlassDaemon *d, const uint8_t *bytes, size_t len, char *artifact_id_out, size_t id_cap) {
    if (!d || d->client_fd < 0 || !bytes || len == 0 || len > SCRY_GLASS_MAX_ARTIFACT_BYTES || !artifact_id_out || id_cap == 0) return false;
    char id[48];
    snprintf(id, sizeof(id), "art-%llu", (unsigned long long)(atomic_fetch_add(&d->artifact_seq, 1) + 1));
    if (strlen(id) >= id_cap) return false;
    size_t total = (len + SCRY_GLASS_ARTIFACT_CHUNK_BYTES - 1) / SCRY_GLASS_ARTIFACT_CHUNK_BYTES;
    for (size_t seq = 0; seq < total; seq++) {
        @autoreleasepool {
            size_t off = seq * SCRY_GLASS_ARTIFACT_CHUNK_BYTES;
            size_t n = len - off < SCRY_GLASS_ARTIFACT_CHUNK_BYTES ? len - off : SCRY_GLASS_ARTIFACT_CHUNK_BYTES;
            NSData *slice = [NSData dataWithBytesNoCopy:(void *)(bytes + off) length:n freeWhenDone:NO];
            NSData *b64 = [slice base64EncodedDataWithOptions:0];
            char head[256];
            int hn = snprintf(head, sizeof(head),
                              "{\"v\":%d,\"type\":\"artifact_chunk\",\"artifact_id\":\"%s\",\"seq\":%zu,\"total_chunks\":%zu,"
                              "\"total_bytes\":%zu,\"data_base64\":\"",
                              SCRY_IPC_VERSION, id, seq, total, len);
            if (!b64 || hn < 0 || (size_t)hn >= sizeof(head)) return false;
            size_t line_len = (size_t)hn + b64.length + 3;
            if (line_len > SCRY_MAX_LINE_BYTES) return false;
            char *line = malloc(line_len);
            if (!line) return false;
            memcpy(line, head, (size_t)hn);
            memcpy(line + hn, b64.bytes, b64.length);
            memcpy(line + hn + b64.length, "\"}\n", 3);
            int rc = scry_glass_write_all(d->client_fd, line, line_len, SCRY_GLASS_IO_TIMEOUT_MS);
            free(line);
            if (rc != 0) return false;
        }
    }
    snprintf(artifact_id_out, id_cap, "%s", id);
    return true;
}

static json_t *frame_json(ScryGlassDaemon *d, const ScryCapturedFrame *f, const char *path, uint64_t rev) {
    return json_pack("{s:s,s:s,s:I,s:I,s:I,s:f,s:I,s:I,s:I,s:I,s:s,s:{s:f,s:f,s:f,s:f},s:s}", "path", path, "format", "png",
                     "width", (json_int_t)f->width, "height", (json_int_t)f->height, "stride_bytes", (json_int_t)f->stride,
                     "backing_scale", d->backing_scale, "capture_ns", (json_int_t)f->capture_ns, "display_time_ns",
                     (json_int_t)f->display_ns, "image_rev", (json_int_t)rev, "nominal_hz", (json_int_t)d->nominal_hz,
                     "capture", d->nominal_hz >= 120u ? "display@120" : "display@60", "region_screen_pt", "x",
                     d->capture_rect.x, "y", d->capture_rect.y, "w", d->capture_rect.w, "h", d->capture_rect.h,
                     "coordinate_origin", "capture_top_left");
}

json_t *scry_glass_look(ScryGlassDaemon *d, json_t *params, char *code, size_t code_cap, char *msg, size_t msg_cap) {
    if (!prepare(d, params, code, code_cap, msg, msg_cap)) return NULL;
    bool listed = false;
    ScryGlassCollector *c = run_stream(d, 1, 0, &listed, code, code_cap, msg, msg_cap);
    if (!c) return NULL;
    const ScryCapturedFrame *f = &c.frames[0];
    NSData *png = encode_png(f);
    if (!png) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_CAPTURE_FAILED, "PNG encoding failed");
        return NULL;
    }
    if (png.length > SCRY_GLASS_MAX_ARTIFACT_BYTES) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_CAPTURE_FAILED, "PNG exceeds %u bytes", SCRY_GLASS_MAX_ARTIFACT_BYTES);
        return NULL;
    }
    uint64_t rev = ++d->image_rev;
    char name[96], path[SCRY_MAX_PATH];
    snprintf(name, sizeof(name), "look-%llu-%llu.png", (unsigned long long)d->active_action_id, (unsigned long long)rev);
    if (snprintf(path, sizeof(path), "%s/%s", d->evidence_dir, name) >= (int)sizeof(path)) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_CAPTURE_FAILED, "evidence path too long");
        return NULL;
    }
    int rc = scry_glass_write_file_atomic_at(d->evidence_dir_fd, name, png.bytes, png.length);
    if (rc) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_CAPTURE_FAILED, "write %s: %s", path, strerror(-rc));
        return NULL;
    }
    bool popover = false, statusbar = false;
    scry_glass_check_capture_surfaces(d, &popover, &statusbar);
    json_t *frame = frame_json(d, f, path, rev);
    json_object_set_new(frame, "png_bytes", json_integer((json_int_t)png.length));
    bool want64 = d->include_base64 || d->mode == SCRY_GLASS_MODE_VM_GUEST || json_is_true(json_object_get(params, "include_base64"));
    if (want64 && png.length <= SCRY_GLASS_BASE64_PNG_LIMIT) {
        json_object_set_new(frame, "png_base64", json_string([png base64EncodedStringWithOptions:0].UTF8String));
    } else if (want64) {
        char art_id[64];
        if (!scry_glass_emit_artifact_chunks(d, png.bytes, png.length, art_id, sizeof(art_id))) {
            json_decref(frame);
            scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_CAPTURE_FAILED,
                                 "PNG of %lu bytes exceeds the inline line budget and artifact_chunk transfer failed",
                                 (unsigned long)png.length);
            return NULL;
        }
        json_object_set_new(frame, "artifact_id", json_string(art_id));
    }
    note_capture_evidence(d, listed, popover, statusbar);
    json_t *out = json_pack("{s:o,s:b,s:I,s:I,s:I,s:o}", "frame", frame, "target_window_listed", listed, "idle_frames", (json_int_t)c.idle,
                            "blank_frames", (json_int_t)c.blank, "suspended_frames", (json_int_t)c.suspended, "surfaces",
                            surfaces_json(popover, statusbar));
    if (out && c.stopFailure) json_object_set_new(out, "stream_stop_error", json_string(c.stopFailure.UTF8String ?: ""));
    return out;
}

json_t *scry_glass_film(ScryGlassDaemon *d, json_t *params, char *code, size_t code_cap, char *msg, size_t msg_cap) {
    if (!prepare(d, params, code, code_cap, msg, msg_cap)) return NULL;
    json_int_t duration = json_integer_value(json_object_get(params, "duration_ms"));
    json_int_t max_frames = json_integer_value(json_object_get(params, "max_frames"));
    if (duration <= 0) duration = 1000;
    if (duration > 10000) duration = 10000;
    if (max_frames <= 0 || max_frames > SCRY_GLASS_MAX_BURST_FRAMES) max_frames = SCRY_GLASS_MAX_BURST_FRAMES;
    bool listed = false;
    ScryGlassCollector *c = run_stream(d, (NSUInteger)max_frames, (uint64_t)duration, &listed, code, code_cap, msg, msg_cap);
    if (!c) return NULL;
    bool popover = false, statusbar = false;
    scry_glass_check_capture_surfaces(d, &popover, &statusbar);
    bool want_transfer = d->include_base64 || d->mode == SCRY_GLASS_MODE_VM_GUEST || json_is_true(json_object_get(params, "include_base64"));
    char dir_name[96], dir[SCRY_MAX_PATH], manifest_path[SCRY_MAX_PATH];
    snprintf(dir_name, sizeof(dir_name), "film-%llu-%llu", (unsigned long long)d->active_action_id, (unsigned long long)scry_glass_now_uptime_ns());
    int film_fd = -1;
    if (snprintf(dir, sizeof(dir), "%s/%s", d->evidence_dir, dir_name) >= (int)sizeof(dir) - 32 ||
        (film_fd = scry_glass_open_private_dir_at(d->evidence_dir_fd, dir_name, true)) < 0) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_CAPTURE_FAILED, "cannot create film directory");
        return NULL;
    }
    snprintf(manifest_path, sizeof(manifest_path), "%s/manifest.json", dir);
    NSUInteger n = c.complete;
    ScryGlassFrameRecord *records = calloc(n, sizeof(*records));
    uint64_t *times = calloc(n, sizeof(uint64_t));
    json_t *frames = json_array();
    uint32_t dropped = (uint32_t)c.dropped, written = 0;
    bool transfer_failed = false;
    bool cancelled = false;
    for (NSUInteger i = 0; records && times && !transfer_failed && i < n; i++) {
        if (atomic_load(&d->cancelled)) {
            cancelled = true;
            scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_CANCELLED,
                                 "film encoding cancelled after %lu of %lu frames", (unsigned long)written, (unsigned long)n);
            break;
        }
        const ScryCapturedFrame *f = &c.frames[i];
        NSData *png = encode_png(f);
        ScryGlassFrameRecord *r = &records[written];
        char frame_name[64];
        snprintf(frame_name, sizeof(frame_name), "frame-%04lu.png", (unsigned long)i);
        snprintf(r->path, sizeof(r->path), "%s/%s", dir, frame_name);
        if (!png || png.length > SCRY_GLASS_MAX_ARTIFACT_BYTES || scry_glass_write_file_atomic_at(film_fd, frame_name, png.bytes, png.length)) {
            dropped++;
            continue;
        }
        uint64_t rev = ++d->image_rev;
        *r = (ScryGlassFrameRecord){.frame_index = (uint32_t)i, .width = (uint32_t)f->width, .height = (uint32_t)f->height,
                                    .stride_bytes = (uint32_t)f->stride, .backing_scale = d->backing_scale, .nominal_hz = d->nominal_hz,
                                    .capture_ns = f->capture_ns, .display_time_ns = f->display_ns, .image_rev = rev};
        snprintf(r->path, sizeof(r->path), "%s/frame-%04lu.png", dir, (unsigned long)i);
        times[written] = f->display_ns;
        json_t *fj = frame_json(d, f, r->path, rev);
        json_object_set_new(fj, "png_bytes", json_integer((json_int_t)png.length));
        if (want_transfer) {
            char art_id[64];
            if (!scry_glass_emit_artifact_chunks(d, png.bytes, png.length, art_id, sizeof(art_id))) {
                json_decref(fj);
                transfer_failed = true;
                scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_CAPTURE_FAILED,
                                     "artifact_chunk transfer failed for film frame %lu", (unsigned long)i);
                break;
            }
            json_object_set_new(fj, "artifact_id", json_string(art_id));
        }
        json_array_append_new(frames, fj);
        written++;
    }
    if (transfer_failed || cancelled) {
        close(film_fd);
        free(records);
        free(times);
        json_decref(frames);
        return NULL;
    }
    double median = 0;
    bool promoted = scry_glass_measure_promotion_120hz(times, written, d->nominal_hz, &median);
    double hz = d->nominal_hz > 0 ? (double)d->nominal_hz : 60.0;
    double gap_limit_ms = fmax(3.0 * (1000.0 / hz), 100.0);
    double max_gap_ms = c.maxSampleGapMs;
    double span_ms = c.lastSampleNs > c.firstSampleNs ? (double)(c.lastSampleNs - c.firstSampleNs) / 1e6 : 0;
    bool gap_detected = written >= 2 &&
                        (max_gap_ms > gap_limit_ms || (written < (uint32_t)max_frames && span_ms < 0.5 * (double)duration));
    bool continuous = dropped == 0 && written >= 2 && c.failure == nil && c.stopFailure == nil && !gap_detected;
    ScryGlassFilmManifest m = {.action_id = d->active_action_id, .nominal_hz = d->nominal_hz, .backing_scale = d->backing_scale,
                               .frame_count = written, .dropped_frames = dropped, .continuous = continuous,
                               .promotion_120hz_measured = promoted, .median_interval_ms = median, .frames = records};
    int rc = (records && times) ? scry_glass_manifest_write_at(&m, film_fd, "manifest.json") : -1;
    close(film_fd);
    free(records);
    free(times);
    if (rc) {
        json_decref(frames);
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_CAPTURE_FAILED, "cannot write film manifest");
        return NULL;
    }
    if (written > 0) note_capture_evidence(d, listed, popover, statusbar);
    if (promoted) d->evidence.promotion_120hz_measured = true;
    json_t *out = json_pack("{s:s,s:s,s:I,s:I,s:I,s:I,s:b,s:b,s:f,s:I,s:b,s:o,s:s}", "manifest_path", manifest_path, "dir", dir,
                            "action_id", (json_int_t)d->active_action_id, "frame_count", (json_int_t)written, "dropped_frames",
                            (json_int_t)dropped, "idle_frames", (json_int_t)c.idle, "continuous", m.continuous,
                            "promotion_120hz_measured", promoted, "median_interval_ms", median, "nominal_hz",
                            (json_int_t)d->nominal_hz, "target_window_listed", listed, "frames", frames, "cadence_note",
                            "only content-changing (complete) frames are recorded; idle frames mean unchanged pixels");
    if (!out) return NULL;
    json_object_set_new(out, "gap_detected", json_boolean(gap_detected));
    json_object_set_new(out, "max_gap_ms", json_real(max_gap_ms));
    json_object_set_new(out, "gap_limit_ms", json_real(gap_limit_ms));
    json_object_set_new(out, "span_ms", json_real(span_ms));
    json_object_set_new(out, "duration_ms", json_integer(duration));
    json_object_set_new(out, "artifact_transfer", json_boolean(want_transfer));
    json_object_set_new(out, "blank_frames", json_integer((json_int_t)c.blank));
    json_object_set_new(out, "suspended_frames", json_integer((json_int_t)c.suspended));
    json_object_set_new(out, "surfaces", surfaces_json(popover, statusbar));
    if (c.stopFailure) json_object_set_new(out, "stream_stop_error", json_string(c.stopFailure.UTF8String ?: ""));
    return out;
}
