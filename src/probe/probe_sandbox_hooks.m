#import <AppKit/AppKit.h>
#import <objc/runtime.h>
#include "probe_internal.h"
#include <arpa/inet.h>
#include <errno.h>
#include <spawn.h>
#include <stdatomic.h>
#include <sys/un.h>
#include <unistd.h>

bool scry_sandbox_hooks_has_posix_interpose(void) {
    return SCRY_PROBE_DYLIB != 0;
}

static bool refused(ScryPolicyDecision decision, const char *category, const char *target) {
    if (decision.action == SCRY_POLICY_ALLOW) return false;
    bool deny = decision.action != SCRY_POLICY_RECORD;
    ScryFinding f = {
        .code = SCRY_DEFECT_DENIED_EFFECT,
        .severity = deny ? SCRY_SEVERITY_FAIL : SCRY_SEVERITY_WARN,
        .action_id = scry_instrument_active_action()
    };
    scry_utf8_copy(f.target_id, sizeof(f.target_id), category);
    snprintf(f.summary, sizeof(f.summary), "%s %s: %.240s (%.200s)",
             deny ? "denied" : "recorded", category, target ?: "", decision.reason);
    f.start_seq = f.end_seq = scry_ring_push_event(f.action_id, 0, "sandbox.denied", category, f.summary, NULL);
    scry_ring_push_finding(&f);
    return deny;
}

static bool effect(const char *category, const char *target) {
    if (!scry_probe_is_active()) return false;
    return refused(scry_sandbox_global_eval_effect(category, target ?: ""), category, target);
}

#if SCRY_PROBE_DYLIB
static int probe_connect(int fd, const struct sockaddr *addr, socklen_t len) {
    if (!scry_probe_is_active() || !addr || len < offsetof(struct sockaddr, sa_data))
        return connect(fd, addr, len);
    char target[sizeof(((struct sockaddr_un *)0)->sun_path) + 1] = {0};
    ScryPolicyDecision decision;
    if (addr->sa_family == AF_UNIX) {
        const struct sockaddr_un *un = (const struct sockaddr_un *)addr;
        size_t n = len - offsetof(struct sockaddr_un, sun_path);
        memcpy(target, un->sun_path, MIN(n, sizeof(un->sun_path)));
        decision = scry_sandbox_global_eval_unix_connect(target);
        if (decision.action == SCRY_POLICY_REDIRECT) {
            struct sockaddr_un proxy = {.sun_family = AF_UNIX};
            size_t bytes = strnlen(decision.redirect_path, sizeof(proxy.sun_path));
            if (!bytes || bytes >= sizeof(proxy.sun_path)) {
                errno = ENAMETOOLONG;
                return -1;
            }
            memcpy(proxy.sun_path, decision.redirect_path, bytes + 1);
            proxy.sun_len = (uint8_t)(offsetof(struct sockaddr_un, sun_path) + bytes + 1);
            scry_ring_push_event(scry_instrument_active_action(), 0, "sandbox.redirect", target, proxy.sun_path, NULL);
            return connect(fd, (const struct sockaddr *)&proxy, proxy.sun_len);
        }
    } else if (addr->sa_family == AF_INET || addr->sa_family == AF_INET6) {
        bool v6 = addr->sa_family == AF_INET6;
        if (len < (v6 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in))) {
            errno = EINVAL;
            return -1;
        }
        const struct sockaddr_in *a = (const struct sockaddr_in *)addr;
        const struct sockaddr_in6 *b = (const struct sockaddr_in6 *)addr;
        char ip[INET6_ADDRSTRLEN];
        if (!inet_ntop(addr->sa_family, v6 ? (const void *)&b->sin6_addr : (const void *)&a->sin_addr,
                       ip, sizeof(ip))) return -1;
        snprintf(target, sizeof(target), v6 ? "[%s]:%u" : "%s:%u", ip, ntohs(v6 ? b->sin6_port : a->sin_port));
        int type = 0;
        socklen_t size = sizeof(type);
        decision = getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &size) == 0 && type == SOCK_STREAM
            ? scry_sandbox_global_eval_inet_connect(target) : scry_sandbox_global_eval_effect("connect", target);
    } else return connect(fd, addr, len);
    if (!refused(decision, "connect", target)) return connect(fd, addr, len);
    errno = EACCES;
    return -1;
}

#define SPAWN_HOOK(name) \
    static int probe_##name(pid_t *pid, const char *path, const posix_spawn_file_actions_t *actions, \
                            const posix_spawnattr_t *attrs, char *const argv[], char *const envp[]) { \
        if (effect("process", path)) return EACCES; \
        return name(pid, path, actions, attrs, argv, envp); \
    }

SPAWN_HOOK(posix_spawn)
SPAWN_HOOK(posix_spawnp)

static int probe_execve(const char *path, char *const argv[], char *const envp[]) {
    if (!effect("process", path)) return execve(path, argv, envp);
    errno = EACCES;
    return -1;
}

#define INTERPOSE(name) {(const void *)probe_##name, (const void *)name}
__attribute__((used, section("__DATA,__interpose")))
static const struct { const void *replacement, *original; } interpositions[] = {
    INTERPOSE(connect), INTERPOSE(posix_spawn), INTERPOSE(posix_spawnp), INTERPOSE(execve)
};
#endif

static NSError *permission_error(void) {
    return [NSError errorWithDomain:NSPOSIXErrorDomain code:EACCES userInfo:nil];
}

typedef void (^LaunchCompletion)(NSRunningApplication *, NSError *);

static bool block_open(NSURL *url, LaunchCompletion done) {
    if (!effect("workspace", url.absoluteString.UTF8String)) return false;
    if (done) dispatch_async(dispatch_get_main_queue(), ^{ done(nil, permission_error()); });
    return true;
}

static bool block_write(NSPasteboard *pasteboard) {
    return scry_probe_is_active() && [pasteboard.name isEqualToString:NSPasteboardNameGeneral] &&
           effect("pasteboard", pasteboard.name.UTF8String);
}

#define HOOK(cls, sel, signature, ...) do { \
    Class owner = (cls); \
    SEL cmd = (sel); \
    Method method = class_getInstanceMethod(owner, cmd); \
    if (method) { \
        __typeof__((signature)0) original = (signature)method_getImplementation(method); \
        class_replaceMethod(owner, cmd, imp_implementationWithBlock(__VA_ARGS__), method_getTypeEncoding(method)); \
    } \
} while (0)

static void hook_effects(void) {
    HOOK(NSWorkspace.class, @selector(openURL:), BOOL (*)(id, SEL, NSURL *),
         ^BOOL(NSWorkspace *workspace, NSURL *url) {
        return !block_open(url, nil) && original(workspace, cmd, url);
    });
    HOOK(NSWorkspace.class, @selector(openURL:configuration:completionHandler:),
         void (*)(id, SEL, NSURL *, id, LaunchCompletion),
         ^(NSWorkspace *workspace, NSURL *url, id config, LaunchCompletion done) {
        if (!block_open(url, done)) original(workspace, cmd, url, config, done);
    });
    HOOK(NSWorkspace.class, @selector(openURLs:withApplicationAtURL:configuration:completionHandler:),
         void (*)(id, SEL, NSArray *, NSURL *, id, LaunchCompletion),
         ^(NSWorkspace *workspace, NSArray *urls, NSURL *app, id config, LaunchCompletion done) {
        if (!block_open(app, done)) original(workspace, cmd, urls, app, config, done);
    });
    HOOK(NSWorkspace.class, @selector(openApplicationAtURL:configuration:completionHandler:),
         void (*)(id, SEL, NSURL *, id, LaunchCompletion),
         ^(NSWorkspace *workspace, NSURL *url, id config, LaunchCompletion done) {
        if (!block_open(url, done)) original(workspace, cmd, url, config, done);
    });
    Class taskClass = object_getClass([NSTask new]);
    HOOK(taskClass, NSSelectorFromString(@"launch"), void (*)(id, SEL), ^(NSTask *task) {
        if (!effect("process", task.executableURL.path.UTF8String)) original(task, cmd);
    });
    HOOK(taskClass, @selector(launchAndReturnError:), BOOL (*)(id, SEL, NSError **),
         ^BOOL(NSTask *task, NSError **error) {
        if (!effect("process", task.executableURL.path.UTF8String)) return original(task, cmd, error);
        if (error) *error = permission_error();
        return NO;
    });
    HOOK(NSPasteboard.class, @selector(clearContents), NSInteger (*)(id, SEL),
         ^NSInteger(NSPasteboard *board) {
        return block_write(board) ? 0 : original(board, cmd);
    });
    HOOK(NSPasteboard.class, @selector(declareTypes:owner:), NSInteger (*)(id, SEL, id, id),
         ^NSInteger(NSPasteboard *board, NSArray *types, id owner) {
        return block_write(board) ? 0 : original(board, cmd, types, owner);
    });
    HOOK(NSPasteboard.class, @selector(setPropertyList:forType:), BOOL (*)(id, SEL, id, id),
         ^BOOL(NSPasteboard *board, id plist, NSString *type) {
        return !block_write(board) && original(board, cmd, plist, type);
    });
    HOOK(NSPasteboard.class, @selector(setString:forType:), BOOL (*)(id, SEL, id, id),
         ^BOOL(NSPasteboard *board, NSString *value, NSString *type) {
        return !block_write(board) && original(board, cmd, value, type);
    });
    HOOK(NSPasteboard.class, @selector(setData:forType:), BOOL (*)(id, SEL, id, id),
         ^BOOL(NSPasteboard *board, NSData *value, NSString *type) {
        return !block_write(board) && original(board, cmd, value, type);
    });
    HOOK(NSPasteboard.class, @selector(writeObjects:), BOOL (*)(id, SEL, id),
         ^BOOL(NSPasteboard *board, NSArray *items) {
        return !block_write(board) && original(board, cmd, items);
    });
}

static NSMutableDictionary<NSNumber *, NSTimer *> *virtualTimers;
static char timerKey;
static atomic_uintptr_t serial;

static void fire_virtual(void *context) {
    NSNumber *key = @((uintptr_t)context);
    NSTimer *timer;
    @synchronized (virtualTimers) {
        timer = virtualTimers[key];
        if (timer.timeInterval == 0) [virtualTimers removeObjectForKey:key];
    }
    if (timer.valid) [timer fire];
}

static NSTimer *register_timer(NSTimer *timer, NSTimeInterval seconds, BOOL repeats) {
    uintptr_t token = atomic_fetch_add(&serial, 1) + 1;
    uint64_t ns = seconds > 0 && seconds < (double)UINT64_MAX / 1e9 ? MAX(1, (uint64_t)(seconds * 1e9)) : 1;
    @synchronized (virtualTimers) {
        uint64_t tid = scry_clock_timer_add(ns, ns, repeats, fire_virtual, (void *)token);
        if (!tid) {
            [timer invalidate];
            return nil;
        }
        objc_setAssociatedObject(timer, &timerKey, @[@(token), @(tid)], OBJC_ASSOCIATION_RETAIN);
        virtualTimers[@(token)] = timer;
    }
    return timer;
}

void scry_sandbox_cancel_timers(void) {
    @synchronized (virtualTimers) {
        for (NSTimer *timer in virtualTimers.allValues) [timer invalidate];
        [virtualTimers removeAllObjects];
    }
}

static double reference_time(void) {
    return scry_clock_wall_ns() / 1e9 - 978307200.0;
}

static void hook_clock(void) {
    virtualTimers = [NSMutableDictionary dictionary];
    HOOK(object_getClass(NSDate.class), @selector(date), id (*)(id, SEL), ^id(Class cls) {
        if (!scry_probe_is_active() || !scry_clock_is_virtual_active()) return original(cls, cmd);
        return [NSDate dateWithTimeIntervalSinceReferenceDate:reference_time()];
    });
    HOOK(object_getClass(NSDate.class), @selector(timeIntervalSinceReferenceDate), double (*)(id, SEL),
         ^double(Class cls) {
        if (!scry_probe_is_active() || !scry_clock_is_virtual_active()) return original(cls, cmd);
        return reference_time();
    });
    typedef void (^TimerBlock)(NSTimer *);
    NSTimer *sample = [NSTimer timerWithTimeInterval:1 repeats:NO block:^(NSTimer *timer) { (void)timer; }];
    HOOK(object_getClass(sample), @selector(invalidate), void (*)(id, SEL), ^(NSTimer *timer) {
        NSArray<NSNumber *> *entry = objc_getAssociatedObject(timer, &timerKey);
        if (entry) {
            @synchronized (virtualTimers) {
                scry_clock_timer_cancel(entry[1].unsignedLongLongValue);
                [virtualTimers removeObjectForKey:entry[0]];
                objc_setAssociatedObject(timer, &timerKey, nil, OBJC_ASSOCIATION_RETAIN);
            }
        }
        original(timer, cmd);
    });
    HOOK(object_getClass(NSTimer.class), @selector(scheduledTimerWithTimeInterval:repeats:block:),
         id (*)(id, SEL, double, BOOL, TimerBlock), ^id(Class cls, double delay, BOOL repeats, TimerBlock block) {
        if (!scry_probe_is_active() || !scry_clock_is_frozen()) return original(cls, cmd, delay, repeats, block);
        return register_timer([NSTimer timerWithTimeInterval:delay repeats:repeats block:block], delay, repeats);
    });
    HOOK(object_getClass(NSTimer.class), @selector(scheduledTimerWithTimeInterval:target:selector:userInfo:repeats:),
         id (*)(id, SEL, double, id, SEL, id, BOOL),
         ^id(Class cls, double delay, id target, SEL action, id info, BOOL repeats) {
        if (!scry_probe_is_active() || !scry_clock_is_frozen())
            return original(cls, cmd, delay, target, action, info, repeats);
        NSTimer *timer = [NSTimer timerWithTimeInterval:delay target:target selector:action userInfo:info repeats:repeats];
        return register_timer(timer, delay, repeats);
    });
}

void scry_sandbox_hooks_install(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        hook_effects();
        hook_clock();
    });
}
