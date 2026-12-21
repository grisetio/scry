#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#import <ImageIO/ImageIO.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#include "probe_internal.h"
#include <fcntl.h>
#include <unistd.h>

extern NSArray<NSWindow *> *scry_driver_windows(void);
extern uint64_t scry_instrument_image_revision(void);

static CGContextRef bitmap(size_t w, size_t h, CGBitmapInfo info) {
    if (!w || !h || w > 16384 || h > 16384 || w * h > 64000000) return NULL;
    CGColorSpaceRef colors = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef ctx = CGBitmapContextCreate(NULL, w, h, 8, w * 4, colors, info);
    CGColorSpaceRelease(colors);
    return ctx;
}

static void set_timing(CALayer *layer, float speed, double offset) {
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    layer.speed = speed;
    layer.timeOffset = offset;
    [CATransaction commit];
    [CATransaction flush];
}

static CGImageRef capture_layer(NSWindow *window, json_t *params, uint64_t *capture) {
    NSView *view = window.contentView;
    view.wantsLayer = YES;
    [view layoutSubtreeIfNeeded];
    [window displayIfNeeded];
    CALayer *layer = view.layer;
    if (!layer) return NULL;
    CGFloat scale = window.backingScaleFactor;
    CGRect rect = layer.bounds;
    CGContextRef ctx = bitmap(llround(rect.size.width * scale), llround(rect.size.height * scale),
                              kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    if (!ctx) return NULL;
    float speed = layer.speed;
    double offset = layer.timeOffset;
    json_t *time = json_object_get(params, "virtual_time_offset");
    bool adjust = time || json_is_true(json_object_get(params, "freeze_animations"));
    CGImageRef image = NULL;
    @try {
        if (adjust) set_timing(layer, 0, time ? json_number_value(time) : [layer convertTime:CACurrentMediaTime() fromLayer:nil]);
        else [CATransaction flush];
        CGContextScaleCTM(ctx, scale, scale);
        CGContextTranslateCTM(ctx, -rect.origin.x, -rect.origin.y);
        CALayer *target = layer.presentationLayer ?: layer;
        *capture = scry_clock_monotonic_ns();
        [target renderInContext:ctx];
        image = CGBitmapContextCreateImage(ctx);
    } @finally {
        CGContextRelease(ctx);
        if (adjust && (!image || !json_is_true(json_object_get(params, "keep_frozen"))))
            set_timing(layer, speed, offset);
    }
    return image;
}

static CGImageRef copy_pixels(CVPixelBufferRef buffer) {
    if (!buffer || CVPixelBufferGetPixelFormatType(buffer) != kCVPixelFormatType_32BGRA ||
        CVPixelBufferLockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) return NULL;
    size_t w = CVPixelBufferGetWidth(buffer), h = CVPixelBufferGetHeight(buffer);
    size_t stride = CVPixelBufferGetBytesPerRow(buffer);
    const uint8_t *pixels = CVPixelBufferGetBaseAddress(buffer);
    CGContextRef ctx = bitmap(w, h, kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
    CGImageRef image = NULL;
    if (ctx && pixels && stride >= w * 4) {
        uint8_t *out = CGBitmapContextGetData(ctx);
        for (size_t y = 0; y < h; ++y) memcpy(out + y * w * 4, pixels + y * stride, w * 4);
        image = CGBitmapContextCreateImage(ctx);
    }
    if (ctx) CGContextRelease(ctx);
    CVPixelBufferUnlockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly);
    return image;
}

@interface ScryStreamFrame : NSObject <SCStreamOutput, SCStreamDelegate>
@property (nonatomic) dispatch_semaphore_t ready;
@property (nonatomic) CGImageRef image;
@property (nonatomic) uint64_t capture;
@property (nonatomic) uint64_t display;
@property (nonatomic, copy) NSString *failure;
@end

@implementation ScryStreamFrame
- (void)dealloc {
    if (_image) CGImageRelease(_image);
}
- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error {
    (void)stream;
    @synchronized (self) {
        if (!_image) self.failure = error.localizedDescription;
        dispatch_semaphore_signal(_ready);
    }
}
- (void)stream:(SCStream *)stream didOutputSampleBuffer:(CMSampleBufferRef)sample ofType:(SCStreamOutputType)type {
    (void)stream;
    if (type != SCStreamOutputTypeScreen || !CMSampleBufferIsValid(sample)) return;
    NSArray *attachments = (__bridge NSArray *)CMSampleBufferGetSampleAttachmentsArray(sample, false);
    NSDictionary *frame = attachments.firstObject;
    NSNumber *status = frame[SCStreamFrameInfoStatus];
    if (!status || status.integerValue != SCFrameStatusComplete) return;
    @synchronized (self) {
        if (_image || _failure) return;
        _capture = scry_clock_monotonic_ns();
        _display = scry_clock_mach_ticks_to_ns([frame[SCStreamFrameInfoDisplayTime] unsignedLongLongValue]);
        _image = copy_pixels(CMSampleBufferGetImageBuffer(sample));
        if (!_image) self.failure = @"invalid BGRA pixel buffer";
        if (!_display) self.failure = @"missing SCStreamFrameInfoDisplayTime";
        dispatch_semaphore_signal(_ready);
    }
}
@end

static bool wait_for(dispatch_semaphore_t signal, uint64_t deadline) {
    while (dispatch_semaphore_wait(signal, DISPATCH_TIME_NOW)) {
        if (scry_clock_monotonic_ns() >= deadline) return false;
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.002, false);
    }
    return true;
}

static CGImageRef capture_stream(NSWindow *window, uint64_t *capture, uint64_t *display, NSString **failure) {
    uint64_t deadline = scry_clock_monotonic_ns() + 2 * NSEC_PER_SEC;
    CGWindowID number = (CGWindowID)window.windowNumber;
    __block SCWindow *match;
    __block NSError *lookupError;
    dispatch_semaphore_t listed = dispatch_semaphore_create(0);
    [SCShareableContent getCurrentProcessShareableContentWithCompletionHandler:^(SCShareableContent *content, NSError *error) {
        lookupError = error;
        for (SCWindow *item in content.windows) if (item.windowID == number) { match = item; break; }
        dispatch_semaphore_signal(listed);
    }];
    if (!wait_for(listed, deadline)) { *failure = @"self-window lookup timed out"; return NULL; }
    if (!match) { *failure = lookupError.localizedDescription ?: @"window not in current-process shareable content"; return NULL; }
    SCContentFilter *filter = [[SCContentFilter alloc] initWithDesktopIndependentWindow:match];
    SCStreamConfiguration *config = [SCStreamConfiguration new];
    config.width = llround(match.frame.size.width * window.backingScaleFactor);
    config.height = llround(match.frame.size.height * window.backingScaleFactor);
    config.pixelFormat = kCVPixelFormatType_32BGRA;
    config.showsCursor = NO;
    config.ignoreShadowsSingleWindow = YES;
    ScryStreamFrame *frame = [ScryStreamFrame new];
    frame.ready = dispatch_semaphore_create(0);
    SCStream *stream = [[SCStream alloc] initWithFilter:filter configuration:config delegate:frame];
    dispatch_queue_t queue = dispatch_queue_create("scry.capture", DISPATCH_QUEUE_SERIAL);
    NSError *error = nil;
    if (![stream addStreamOutput:frame type:SCStreamOutputTypeScreen sampleHandlerQueue:queue error:&error]) {
        *failure = error.localizedDescription ?: @"cannot register SCStream output";
        return NULL;
    }
    dispatch_semaphore_t started = dispatch_semaphore_create(0);
    __block NSError *startError;
    [stream startCaptureWithCompletionHandler:^(NSError *err) {
        startError = err;
        dispatch_semaphore_signal(started);
    }];
    if (!wait_for(started, deadline)) *failure = @"start timed out";
    else if (startError) *failure = startError.localizedDescription;
    else if (!wait_for(frame.ready, deadline)) *failure = @"no complete SCStream frame within 2 seconds";
    dispatch_semaphore_t stopped = dispatch_semaphore_create(0);
    __block NSError *stopError;
    [stream stopCaptureWithCompletionHandler:^(NSError *err) {
        stopError = err;
        dispatch_semaphore_signal(stopped);
    }];
    bool clean = wait_for(stopped, scry_clock_monotonic_ns() + NSEC_PER_SEC);
    if (!*failure && !clean) *failure = @"stop timed out";
    if (!*failure && stopError) *failure = stopError.localizedDescription;
    if (![stream removeStreamOutput:frame type:SCStreamOutputTypeScreen error:&error] && !*failure)
        *failure = error.localizedDescription ?: @"cannot remove SCStream output";
    @synchronized (frame) {
        if (!*failure) *failure = frame.failure;
        if (*failure || !frame.image) return NULL;
        *capture = frame.capture;
        *display = frame.display;
        return CGImageRetain(frame.image);
    }
}

static bool write_png(NSData *png, const char *path, char *err, size_t cap) {
    NSString *name = @(path);
    int dir = open(name.stringByDeletingLastPathComponent.fileSystemRepresentation,
                   O_RDONLY | O_DIRECTORY | O_NOFOLLOW_ANY | O_CLOEXEC);
    if (dir < 0) { snprintf(err, cap, "out_path: %s", strerror(errno)); return false; }
    NSString *temp = NSUUID.UUID.UUIDString;
    const char *file = temp.fileSystemRepresentation;
    int fd = openat(dir, file, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    int saved = fd < 0 ? errno : 0;
    if (fd >= 0) {
        for (size_t n = 0; n < png.length;) {
            ssize_t count = write(fd, (const uint8_t *)png.bytes + n, png.length - n);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) { saved = count ? errno : EIO; break; }
            n += count;
        }
        if (close(fd) && !saved) saved = errno;
        if (!saved && renameat(dir, file, dir, name.lastPathComponent.fileSystemRepresentation)) saved = errno;
        if (saved) unlinkat(dir, file, 0);
    }
    close(dir);
    if (saved) snprintf(err, cap, "out_path: %s", strerror(saved));
    return !saved;
}

json_t *scry_capture_perform(json_t *params, char *err, size_t cap) {
    if (![NSThread isMainThread]) { snprintf(err, cap, "capture requires main thread"); return NULL; }
    json_t *modeParam = json_object_get(params, "mode");
    const char *mode = modeParam ? json_string_value(modeParam) : "layer";
    if (!mode || (strcmp(mode, "layer") && strcmp(mode, "scstream"))) {
        snprintf(err, cap, "expected mode layer or scstream");
        return NULL;
    }
    bool stream = !strcmp(mode, "scstream");
    json_t *out = json_object_get(params, "out_path");
    char path[SCRY_MAX_PATH];
    if (out) {
        if (!json_is_string(out) || json_string_length(out) != strlen(json_string_value(out))) {
            snprintf(err, cap, "invalid out_path");
            return NULL;
        }
        if (!scry_sandbox_global_validate_out_path(json_string_value(out), path, sizeof(path), err, cap)) return NULL;
    }
    json_t *number = json_object_get(params, "window_number");
    json_t *index = json_object_get(params, "window_index");
    NSArray<NSWindow *> *windows = scry_driver_windows();
    NSWindow *window = nil;
    if (json_is_integer(number) && !index) {
        for (NSWindow *w in windows) if (w.windowNumber == json_integer_value(number)) { window = w; break; }
    } else if (!number && (!index || json_is_integer(index)) && (NSUInteger)json_integer_value(index) < windows.count)
        window = windows[json_integer_value(index)];
    if (!window) { snprintf(err, cap, "unknown or invalid capture window"); return NULL; }
    json_t *alpha = json_object_get(params, "capture_alpha");
    json_t *offset = json_object_get(params, "virtual_time_offset");
    if ((alpha && (!json_is_number(alpha) || json_number_value(alpha) < 0 || json_number_value(alpha) > 1)) ||
        (offset && !json_is_number(offset)) || (stream && (offset || json_is_true(json_object_get(params, "freeze_animations"))))) {
        snprintf(err, cap, "invalid capture options for %s", mode);
        return NULL;
    }
    uint64_t start = scry_clock_monotonic_ns(), capture = 0, display = 0;
    CGFloat oldAlpha = window.alphaValue, usedAlpha = oldAlpha;
    CGImageRef image = NULL;
    NSString *failure = nil;
    if (stream) {
        if (alpha) usedAlpha = json_number_value(alpha);
        else if (NSMinX(window.frame) <= -10000 && !json_is_true(json_object_get(params, "preserve_zero_alpha"))) usedAlpha = 1;
        @try {
            window.alphaValue = usedAlpha;
            [window displayIfNeeded];
            [CATransaction flush];
            image = capture_stream(window, &capture, &display, &failure);
        } @finally {
            window.alphaValue = oldAlpha;
            [CATransaction flush];
        }
    } else image = capture_layer(window, params, &capture);
    if (!image) {
        snprintf(err, cap, "%s capture failed: %s", mode, failure.UTF8String ?: "no image");
        return NULL;
    }
    size_t width = CGImageGetWidth(image), height = CGImageGetHeight(image);
    NSMutableData *png = [NSMutableData data];
    CGImageDestinationRef dest = CGImageDestinationCreateWithData((__bridge CFMutableDataRef)png, CFSTR("public.png"), 1, NULL);
    if (dest) CGImageDestinationAddImage(dest, image, NULL);
    CGImageRelease(image);
    bool encoded = dest && CGImageDestinationFinalize(dest);
    if (dest) CFRelease(dest);
    if (!encoded) { snprintf(err, cap, "PNG encoding failed"); return NULL; }
    if (png.length > (SCRY_PROBE_MAX_FRAME_BYTES - 4096) * 3 / 4) {
        snprintf(err, cap, "PNG exceeds IPC frame limit");
        return NULL;
    }
    if (out && !write_png(png, path, err, cap)) return NULL;
    NSString *base64 = [png base64EncodedStringWithOptions:0];
    ScryFidelityLedger ledger = scry_probe_fidelity_ledger(stream ? SCRY_CAPTURE_SCSTREAM_SELF : SCRY_CAPTURE_LAYER,
                                                          true, window.backingScaleFactor);
    json_t *result = json_pack("{s:s,s:I,s:I,s:f,s:I,s:I,s:s,s:o,s:I,s:I}",
        "mode", mode, "width", (json_int_t)width, "height", (json_int_t)height, "backing_scale", (double)window.backingScaleFactor,
        "latency_us", (json_int_t)((scry_clock_monotonic_ns() - start) / 1000), "capture_ns", (json_int_t)capture,
        "png_base64", base64.UTF8String, "fidelity", scry_json_from_fidelity(&ledger),
        "image_revision", (json_int_t)scry_instrument_image_revision(), "window_number", (json_int_t)window.windowNumber);
    if (stream) {
        json_object_set_new(result, "display_time_ns", json_integer(display));
        json_object_set_new(result, "capture_alpha", json_real(usedAlpha));
    }
    if (out) json_object_set_new(result, "path", json_string(path));
    return result;
}
