#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#import <ImageIO/ImageIO.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#include "probe_internal.h"
#include <fcntl.h>
#include <unistd.h>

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

static void fill_window_background(CGContextRef ctx, NSWindow *window, CGRect rect) {
    __block CGFloat r = 0.925, g = 0.925, b = 0.925, a = 1.0;
    __block BOOL fill = NO;
    NSAppearance *app = window.effectiveAppearance ?: NSApp.effectiveAppearance;
    void (^resolveColor)(void) = ^{
        NSColor *srgb = [window.backgroundColor colorUsingColorSpace:NSColorSpace.sRGBColorSpace];
        if (!srgb || srgb.alphaComponent < 0.01) {
            if ([window.contentView isKindOfClass:NSVisualEffectView.class] || window.isOpaque)
                srgb = [NSColor.windowBackgroundColor colorUsingColorSpace:NSColorSpace.sRGBColorSpace];
            else return;
        }
        if (srgb && srgb.alphaComponent > 0.01) {
            [srgb getRed:&r green:&g blue:&b alpha:&a];
            fill = YES;
        }
    };
    if (app) [app performAsCurrentDrawingAppearance:resolveColor];
    else resolveColor();
    if (fill) {
        CGContextSetRGBFillColor(ctx, r, g, b, a);
        CGContextFillRect(ctx, rect);
    }
}

static CGImageRef capture_layer(NSWindow *window, json_t *params, CGFloat scale, bool model, uint64_t *capture) {
    scry_instrument_watchdog_pause();
    CGContextRef ctx = NULL;
    CALayer *layer = nil;
    float speed = 1;
    double offset = 0;
    bool adjust = false;
    CGImageRef image = NULL;
    @try {
        NSView *view = window.contentView;
        if (!view.layer && !scry_driver_status_window(window)) view.wantsLayer = YES;
        [view layoutSubtreeIfNeeded];
        [window displayIfNeeded];
        layer = view.layer;
        if (!layer) return NULL;
        CGRect rect = layer.bounds;
        ctx = bitmap(llround(rect.size.width * scale), llround(rect.size.height * scale),
                     kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
        if (!ctx) return NULL;
        speed = layer.speed;
        offset = layer.timeOffset;
        json_t *time = json_object_get(params, "virtual_time_offset");
        adjust = time || json_is_true(json_object_get(params, "freeze_animations"));
        if (adjust) set_timing(layer, 0, time ? json_number_value(time) : [layer convertTime:CACurrentMediaTime() fromLayer:nil]);
        else [CATransaction flush];
        CALayer *target = model ? layer : (layer.presentationLayer ?: layer);
        CGContextScaleCTM(ctx, scale, scale);
        if (target.geometryFlipped) {
            CGContextTranslateCTM(ctx, 0, rect.size.height);
            CGContextScaleCTM(ctx, 1, -1);
        }
        CGContextTranslateCTM(ctx, -rect.origin.x, -rect.origin.y);
        fill_window_background(ctx, window, rect);
        *capture = scry_clock_monotonic_ns();
        [target renderInContext:ctx];
        image = CGBitmapContextCreateImage(ctx);
    } @finally {
        if (ctx) CGContextRelease(ctx);
        if (layer && adjust && (!image || !json_is_true(json_object_get(params, "keep_frozen"))))
            set_timing(layer, speed, offset);
        scry_instrument_watchdog_resume();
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

static json_t *encode_frame(CGImageRef image, CGFloat scale, uint64_t capture, uint64_t display,
                            const char *path, json_t *result, char *err, size_t cap) {
    size_t width = CGImageGetWidth(image), height = CGImageGetHeight(image);
    NSMutableData *png = [NSMutableData data];
    CGImageDestinationRef dest = CGImageDestinationCreateWithData((__bridge CFMutableDataRef)png, CFSTR("public.png"), 1, NULL);
    if (dest) CGImageDestinationAddImage(dest, image, NULL);
    bool encoded = dest && CGImageDestinationFinalize(dest);
    if (dest) CFRelease(dest);
    if (!encoded) { snprintf(err, cap, "PNG encoding failed"); return NULL; }
    if (path) {
        if (!write_png(png, path, err, cap)) return NULL;
    } else {
        if (png.length > (SCRY_PROBE_MAX_FRAME_BYTES - 4096) * 3 / 4) {
            snprintf(err, cap, "PNG exceeds IPC frame limit; supply out_path");
            return NULL;
        }
        json_object_set_new(result, "png_base64", json_string([png base64EncodedStringWithOptions:0].UTF8String));
    }
    return json_pack("{s:s,s:s,s:I,s:I,s:I,s:f,s:I,s:I,s:I}",
        "path", path ?: "", "format", "png", "width", (json_int_t)width, "height", (json_int_t)height,
        "stride_bytes", (json_int_t)CGImageGetBytesPerRow(image), "backing_scale", (double)scale,
        "image_rev", (json_int_t)scry_instrument_image_revision(), "capture_ns", (json_int_t)capture,
        "display_time_ns", (json_int_t)display);
}

static _Thread_local int contrastOverride;

@implementation NSWorkspace (ScryContrast)
- (BOOL)scry_accessibilityDisplayShouldIncreaseContrast {
    return contrastOverride ? contrastOverride > 0 : [self scry_accessibilityDisplayShouldIncreaseContrast];
}
@end

static void set_contrast(int contrast) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        scry_exchange_method(NSWorkspace.class, @selector(accessibilityDisplayShouldIncreaseContrast),
                             @selector(scry_accessibilityDisplayShouldIncreaseContrast));
    });
    contrastOverride = contrast;
}

static void refresh_window(NSWindow *window) {
    NSView *view = window.contentView;
    view.needsLayout = YES;
    view.needsDisplay = YES;
    [view layoutSubtreeIfNeeded];
    [window displayIfNeeded];
    [CATransaction flush];
}

static void pause_animations(CALayer *layer, NSMutableArray *timings) {
    CAAnimation *selected = nil;
    for (NSString *key in layer.animationKeys) {
        CAAnimation *animation = [layer animationForKey:key];
        if (animation.duration > 0 && isfinite(animation.duration) &&
            (!selected || animation.duration < selected.duration)) selected = animation;
    }
    if (selected) {
        [timings addObject:@[layer, @(layer.speed), @(layer.timeOffset)]];
        CFTimeInterval start = selected.beginTime ?: [layer convertTime:CACurrentMediaTime() fromLayer:nil];
        layer.speed = 0;
        layer.timeOffset = start + selected.duration * 0.5;
    }
    for (CALayer *child in layer.sublayers) pause_animations(child, timings);
}

static CGImageRef capture_midpoint(NSWindow *window, CGFloat scale, uint64_t *capture, BOOL *animated) {
    NSMutableArray *timings = [NSMutableArray array];
    CGImageRef image = NULL;
    @try {
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        @try { pause_animations(window.contentView.layer, timings); }
        @finally { [CATransaction commit]; }
        *animated = timings.count > 0;
        if (*animated) image = capture_layer(window, NULL, scale, false, capture);
    } @finally {
        if (timings.count) {
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            for (NSArray *saved in timings) {
                CALayer *layer = saved[0];
                layer.speed = [saved[1] floatValue];
                layer.timeOffset = [saved[2] doubleValue];
            }
            [CATransaction commit];
            [CATransaction flush];
        }
    }
    return image;
}

NSString *scry_capture_film_frame(NSWindow *window, NSString *directory, json_t *frames, BOOL mid) {
    scry_instrument_watchdog_pause();
    CGFloat scale = window.backingScaleFactor;
    CGImageRef images[2] = {NULL, NULL};
    uint64_t captures[2] = {0, 0};
    BOOL animated = NO;
    @try {
        images[0] = capture_layer(window, NULL, scale, mid, &captures[0]);
        if (mid) images[1] = capture_midpoint(window, scale, &captures[1], &animated);
        for (int i = 0; i <= (int)animated; ++i) {
            if (!images[i]) return @"film capture failed";
            NSString *file = [NSString stringWithFormat:@"film_%zu.png", json_array_size(frames)];
            NSString *output = [directory stringByAppendingPathComponent:file];
            char path[SCRY_MAX_PATH], err[SCRY_MAX_TEXT] = "film encoding failed";
            if (!scry_sandbox_global_validate_out_path(output.fileSystemRepresentation, path, sizeof(path), err, sizeof(err)))
                return @(err);
            json_t *frame = encode_frame(images[i], scale, captures[i], 0, path, NULL, err, sizeof(err));
            if (!frame) return @(err);
            if (json_array_append_new(frames, frame)) return @"cannot append film frame";
        }
    } @finally {
        for (int i = 0; i < 2; ++i) if (images[i]) CGImageRelease(images[i]);
        scry_instrument_watchdog_resume();
    }
    return nil;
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
    json_t *matrix = json_object_get(params, "matrix");
    const char *axisString = json_string_value(json_object_get(matrix, "axis"));
    const char *presetString = json_string_value(json_object_get(matrix, "preset"));
    NSString *axis = axisString ? @(axisString) : nil, *preset = presetString ? [@(presetString) lowercaseString] : nil;
    NSAppearance *original = window.appearance;
    NSAppearanceName appearance = nil, matched = nil;
    int contrast = 0, priorContrast = contrastOverride;
    NSUserInterfaceLayoutDirection direction = window.contentView.userInterfaceLayoutDirection;
    BOOL rtl = [axis isEqual:@"rtl"];
    CGFloat scale = window.backingScaleFactor;
    if (matrix) {
        if (!axis.length || !preset.length) { snprintf(err, cap, "matrix requires axis and preset"); return NULL; }
        if ([axis isEqual:@"scale"]) {
            if (stream || ![@[@"1x", @"2x"] containsObject:preset]) {
                snprintf(err, cap, "scale requires a 1x or 2x layer capture");
                return NULL;
            }
            scale = [preset isEqual:@"1x"] ? 1.0 : 2.0;
        } else if ([axis isEqual:@"appearance"]) {
            if (![@[@"light", @"dark", @"aqua", @"darkaqua"] containsObject:preset]) {
                snprintf(err, cap, "unknown appearance preset");
                return NULL;
            }
            appearance = [preset hasPrefix:@"dark"] ? NSAppearanceNameDarkAqua : NSAppearanceNameAqua;
        } else if ([axis isEqual:@"contrast"]) {
            BOOL dark = [preset containsString:@"dark"] ||
                (![preset containsString:@"light"] && [[window.effectiveAppearance
                 bestMatchFromAppearancesWithNames:@[NSAppearanceNameAqua, NSAppearanceNameDarkAqua]]
                 isEqual:NSAppearanceNameDarkAqua]);
            contrast = [@[@"normal", @"standard", @"off", @"default"] containsObject:preset] ? -1 : 1;
            if (contrast < 0) appearance = dark ? NSAppearanceNameDarkAqua : NSAppearanceNameAqua;
            else appearance = dark ? NSAppearanceNameAccessibilityHighContrastDarkAqua : NSAppearanceNameAccessibilityHighContrastAqua;
        } else if (!rtl && ![axis isEqual:@"motion"]) {
            snprintf(err, cap, "unsupported matrix axis");
            return NULL;
        }
    }
    if ((appearance || rtl || alpha) && scry_driver_status_window(window)) {
        snprintf(err, cap, "cannot modify a status bar window for capture");
        return NULL;
    }
    uint64_t start = scry_clock_monotonic_ns(), capture = 0, display = 0;
    CGFloat oldAlpha = window.alphaValue, usedAlpha = oldAlpha;
    CGImageRef image = NULL;
    NSString *failure = nil;
    @try {
        scry_instrument_watchdog_pause();
        if (contrast) set_contrast(contrast);
        if (appearance) window.appearance = [NSAppearance appearanceNamed:appearance];
        if (appearance) {
            matched = [window.effectiveAppearance bestMatchFromAppearancesWithNames:@[
                NSAppearanceNameAqua, NSAppearanceNameDarkAqua, NSAppearanceNameAccessibilityHighContrastAqua,
                NSAppearanceNameAccessibilityHighContrastDarkAqua]];
        }
        if (rtl) window.contentView.userInterfaceLayoutDirection =
            [@[@"ltr", @"off", @"false"] containsObject:preset] ? NSUserInterfaceLayoutDirectionLeftToRight :
                                                                  NSUserInterfaceLayoutDirectionRightToLeft;
        if (appearance || rtl) refresh_window(window);
        if (stream) {
            if (!scry_driver_status_window(window)) {
                if (alpha) usedAlpha = json_number_value(alpha);
                else if (NSMinX(window.frame) <= -10000 && !json_is_true(json_object_get(params, "preserve_zero_alpha"))) usedAlpha = 1;
                if (usedAlpha != oldAlpha) window.alphaValue = usedAlpha;
            }
            [window displayIfNeeded];
            [CATransaction flush];
            image = capture_stream(window, &capture, &display, &failure);
        } else image = capture_layer(window, params, scale, false, &capture);
    } @finally {
        if (usedAlpha != oldAlpha) {
            window.alphaValue = oldAlpha;
            [CATransaction flush];
        }
        if (contrast) set_contrast(priorContrast);
        if (appearance) window.appearance = original;
        if (rtl) window.contentView.userInterfaceLayoutDirection = direction;
        if (appearance || rtl) {
            refresh_window(window);
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0, false);
            [CATransaction flush];
        }
        scry_instrument_watchdog_resume();
    }
    if (!image) {
        snprintf(err, cap, "%s capture failed: %s", mode, failure.UTF8String ?: "no image");
        return NULL;
    }
    json_t *result = json_object();
    json_t *frame = encode_frame(image, scale, capture, display, out ? path : NULL, result, err, cap);
    CGImageRelease(image);
    if (!frame) { json_decref(result); return NULL; }
    ScryFidelityLedger ledger = scry_probe_fidelity_ledger(stream ? SCRY_CAPTURE_SCSTREAM_SELF : SCRY_CAPTURE_LAYER, true, scale);
    json_object_set_new(result, "frame", frame);
    json_object_set_new(result, "mode", json_string(mode));
    json_object_set_new(result, "latency_us", json_integer((scry_clock_monotonic_ns() - start) / 1000));
    json_object_set_new(result, "window_number", json_integer(window.windowNumber));
    json_object_set_new(result, "fidelity", scry_json_from_fidelity(&ledger));
    if (stream) json_object_set_new(result, "capture_alpha", json_real(usedAlpha));
    if (matrix) {
        json_object_set(result, "matrix", matrix);
        BOOL applied = ![axis isEqual:@"motion"] && (!appearance || [matched isEqual:appearance]);
        json_object_set_new(result, "matrix_applied", json_boolean(applied));
        if (appearance) {
            json_object_set_new(result, "effective_appearance", json_string(matched.UTF8String ?: ""));
            if (!applied) json_object_set_new(result, "note", json_string(contrast ?
                "AppKit did not resolve the requested native contrast appearance. Only the in-process contrast query was overridden." :
                "AppKit did not resolve the requested native appearance."));
        }
    }
    if ([axis isEqual:@"motion"])
        json_object_set_new(result, "note", json_string("Reduce motion is not overridden; captured current system setting."));
    return result;
}
