#import "vm_internal.h"

#import <Foundation/Foundation.h>
#import <Security/SecTask.h>
#import <Security/Security.h>
#import <Virtualization/Virtualization.h>

#import <errno.h>
#import <fcntl.h>
#import <poll.h>
#import <pthread.h>
#import <stdio.h>
#import <stdlib.h>
#import <string.h>
#import <sys/socket.h>
#import <sys/stat.h>
#import <sys/sysctl.h>
#import <sys/ucred.h>
#import <sys/un.h>
#import <time.h>
#import <unistd.h>

static void set_str_err(char *buf, size_t cap, const char *fmt, ...) {
    if (!buf || cap == 0) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, cap, fmt, ap);
    va_end(ap);
}

static bool is_regular_file_path(const char *path) {
    struct stat st;
    return path && path[0] != '\0' && lstat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static bool is_dir_path(const char *path) {
    struct stat st;
    return path && path[0] != '\0' && lstat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static void read_sysctl_string(const char *name, char *out, size_t out_cap) {
    if (!out || out_cap == 0) {
        return;
    }
    out[0] = '\0';
    size_t len = out_cap - 1;
    if (sysctlbyname(name, out, &len, NULL, 0) == 0 && len > 0) {
        out[len < out_cap ? len : out_cap - 1] = '\0';
        size_t slen = strlen(out);
        while (slen > 0 && (out[slen - 1] == '\n' || out[slen - 1] == '\r')) {
            out[--slen] = '\0';
        }
    } else {
        snprintf(out, out_cap, "unknown");
    }
}

static const char *map_vz_error_code(NSError *error, const char *fallback_code) {
    if (error && [error.domain isEqualToString:VZErrorDomain]) {
        if (error.code == VZErrorVirtualMachineLimitExceeded) {
            return SCRY_VM_ERR_CONCURRENCY_LIMIT;
        }
        if (error.code == VZErrorNotSupported) {
            return SCRY_VM_ERR_UNSUPPORTED;
        }
        if (error.code == VZErrorInvalidVirtualMachineConfiguration) {
            return SCRY_VM_ERR_CONFIG_INVALID;
        }
        if (error.code == VZErrorInvalidVirtualMachineState ||
            error.code == VZErrorInvalidVirtualMachineStateTransition ||
            error.code == VZErrorSave ||
            error.code == VZErrorRestore) {
            return SCRY_VM_ERR_STATE_ERROR;
        }
    }
    return fallback_code;
}

static int listen_local_unix_socket(const char *sock_path, int backlog) {
    if (!sock_path || sock_path[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    if (strlen(sock_path) >= sizeof(addr.sun_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    struct stat st;
    if (lstat(sock_path, &st) == 0) {
        errno = EEXIST;
        return -1;
    }
    if (errno != ENOENT) {
        return -1;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    (void)chmod(sock_path, 0600);
    if (listen(fd, backlog) != 0) {
        int saved = errno;
        close(fd);
        (void)unlink(sock_path);
        errno = saved;
        return -1;
    }
    int flags = fcntl(fd, F_GETFL);
    if (flags >= 0) {
        (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
    return fd;
}

static bool verify_peer_same_uid(int client_fd) {
    struct xucred cred;
    socklen_t cred_len = sizeof(cred);
    memset(&cred, 0, sizeof(cred));
    if (getsockopt(client_fd, SOL_LOCAL, LOCAL_PEERCRED, &cred, &cred_len) != 0) {
        return false;
    }
    if (cred.cr_version != XUCRED_VERSION) {
        return false;
    }
    return cred.cr_uid == geteuid();
}

void scry_vm_probe_host(const char *state_dir, ScryVmHostInfo *out_info) {
    if (!out_info) {
        return;
    }
    memset(out_info, 0, sizeof(*out_info));
    @autoreleasepool {
        out_info->vz_supported = VZVirtualMachine.isSupported ? true : false;
        out_info->min_cpus = (uint32_t)VZVirtualMachineConfiguration.minimumAllowedCPUCount;
        out_info->max_cpus = (uint32_t)VZVirtualMachineConfiguration.maximumAllowedCPUCount;
        out_info->min_memory_bytes = VZVirtualMachineConfiguration.minimumAllowedMemorySize;
        out_info->max_memory_bytes = VZVirtualMachineConfiguration.maximumAllowedMemorySize;

        SecTaskRef task = SecTaskCreateFromSelf(NULL);
        if (task != NULL) {
            out_info->entitlement_checked = true;
            CFErrorRef cf_err = NULL;
            CFTypeRef val = SecTaskCopyValueForEntitlement(
                task,
                CFSTR("com.apple.security.virtualization"),
                &cf_err
            );
            if (val != NULL) {
                if (CFGetTypeID(val) == CFBooleanGetTypeID() && CFBooleanGetValue((CFBooleanRef)val)) {
                    out_info->entitlement_present = true;
                }
                CFRelease(val);
            }
            if (cf_err != NULL) {
                CFRelease(cf_err);
            }
            CFRelease(task);
        }

        read_sysctl_string("kern.uuid", out_info->host_uuid, sizeof(out_info->host_uuid));
        read_sysctl_string("kern.osversion", out_info->macos_build, sizeof(out_info->macos_build));

        if (state_dir && state_dir[0] != '\0') {
            (void)scry_vm_probe_apfs_clone(
                state_dir,
                &out_info->apfs_clone_supported,
                out_info->apfs_clone_detail,
                sizeof(out_info->apfs_clone_detail)
            );
            out_info->occupied_slots = scry_vm_slots_probe_occupied_count(state_dir);
        } else {
            snprintf(out_info->apfs_clone_detail, sizeof(out_info->apfs_clone_detail), "state_dir not set");
        }
    }
}

void scry_vm_probe_golden(
    const char *golden_dir,
    const ScryVmHostInfo *host,
    const ScryVmConfig *probe_cfg,
    ScryVmGoldenReport *out_report
) {
    if (!out_report) {
        return;
    }
    memset(out_report, 0, sizeof(*out_report));
    if (!golden_dir || golden_dir[0] == '\0') {
        snprintf(out_report->warm_reason, sizeof(out_report->warm_reason), "golden_dir not configured");
        return;
    }
    out_report->dir_exists = is_dir_path(golden_dir);
    if (!out_report->dir_exists) {
        snprintf(out_report->warm_reason, sizeof(out_report->warm_reason), "golden_dir does not exist");
        return;
    }

    char path_disk[SCRY_MAX_PATH];
    char path_aux[SCRY_MAX_PATH];
    char path_hw[SCRY_MAX_PATH];
    char path_mid[SCRY_MAX_PATH];
    char path_save[SCRY_MAX_PATH];
    char path_meta[SCRY_MAX_PATH];

    snprintf(path_disk, sizeof(path_disk), "%s/%s", golden_dir, SCRY_VM_FILE_DISK);
    snprintf(path_aux, sizeof(path_aux), "%s/%s", golden_dir, SCRY_VM_FILE_AUX);
    snprintf(path_hw, sizeof(path_hw), "%s/%s", golden_dir, SCRY_VM_FILE_HW_MODEL);
    snprintf(path_mid, sizeof(path_mid), "%s/%s", golden_dir, SCRY_VM_FILE_MACHINE_ID);
    snprintf(path_save, sizeof(path_save), "%s/%s", golden_dir, SCRY_VM_FILE_WARM_STATE);
    snprintf(path_meta, sizeof(path_meta), "%s/%s", golden_dir, SCRY_VM_FILE_WARM_META);

    out_report->has_disk = is_regular_file_path(path_disk);
    out_report->has_aux = is_regular_file_path(path_aux);
    out_report->has_hardware_model = is_regular_file_path(path_hw);
    out_report->has_machine_id = is_regular_file_path(path_mid);
    out_report->has_warm_state = is_regular_file_path(path_save);
    out_report->has_warm_meta = is_regular_file_path(path_meta);

    if (out_report->has_hardware_model) {
        (void)scry_vm_sha256_file_hex(path_hw, out_report->hardware_model_sha256);
#if defined(__arm64__)
        @autoreleasepool {
            NSData *hw_data = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:path_hw]];
            if (hw_data) {
                VZMacHardwareModel *hw_model = [[VZMacHardwareModel alloc] initWithDataRepresentation:hw_data];
                out_report->hardware_model_supported = (hw_model != nil && hw_model.isSupported) ? true : false;
            }
        }
#endif
    }

    if (out_report->has_machine_id) {
        (void)scry_vm_sha256_file_hex(path_mid, out_report->machine_id_sha256);
    }

    if (!out_report->has_warm_state || !out_report->has_warm_meta || !out_report->has_machine_id) {
        snprintf(
            out_report->warm_reason,
            sizeof(out_report->warm_reason),
            "warm snapshot files incomplete (requires warm_state.vzsave, warm_meta.json, machine_id.bin)"
        );
        return;
    }

    ScryVmWarmMeta saved_meta;
    if (scry_vm_warm_meta_read(path_meta, &saved_meta) != 0) {
        snprintf(out_report->warm_reason, sizeof(out_report->warm_reason), "warm_meta.json unreadable or invalid");
        return;
    }
    out_report->warm_meta_valid = true;

    if (host && probe_cfg) {
        ScryVmWarmMeta current_meta;
        memset(&current_meta, 0, sizeof(current_meta));
        snprintf(current_meta.host_uuid, sizeof(current_meta.host_uuid), "%s", host->host_uuid);
        snprintf(current_meta.macos_build, sizeof(current_meta.macos_build), "%s", host->macos_build);
        snprintf(
            current_meta.hardware_model_sha256,
            sizeof(current_meta.hardware_model_sha256),
            "%s",
            out_report->hardware_model_sha256
        );
        snprintf(
            current_meta.machine_id_sha256,
            sizeof(current_meta.machine_id_sha256),
            "%s",
            out_report->machine_id_sha256
        );
        current_meta.cpu_count = probe_cfg->cpu_count;
        current_meta.memory_bytes = probe_cfg->memory_bytes;
        current_meta.display_width_px = probe_cfg->display_width_px;
        current_meta.display_height_px = probe_cfg->display_height_px;
        current_meta.display_ppi = probe_cfg->display_ppi;
        out_report->warm_compatible = scry_vm_warm_meta_is_compatible(
            &saved_meta,
            &current_meta,
            out_report->warm_reason,
            sizeof(out_report->warm_reason)
        );
    }
}

@class ScryVmInstance;

@interface ScryVmDelegate : NSObject <VZVirtualMachineDelegate>
@property (nonatomic, weak) ScryVmInstance *owner;
@end

@interface ScryVmInstance : NSObject {
@public
    ScryVmConfig config;
    ScryVmState state;
    uint32_t slotIndex;
    bool slotAcquired;
    bool storageCloned;
    char clonedDir[SCRY_MAX_PATH];
    char glassSocketPath[SCRY_MAX_PATH];
    char glassSocketLinkPath[SCRY_MAX_PATH];
    bool ownsGlassSocket;
    bool ownsGlassLink;
    pid_t hostSessionPid;
    uint64_t createdNs;
    uint64_t lastActivityNs;
    bool stopInProgress;
    char evidenceDir[SCRY_MAX_PATH];
    char bootMode[32];
    char fallbackReason[256];
    char hardwareModelSha256[65];
    char machineIdSha256[65];
    char lastError[256];
    char vsockStatus[128];
    bool vsockConnected;
    uint32_t vsockConnectTimeoutMs;
    int bridgeListenFd;
    volatile int bridgeStop;
    bool bridgeThreadStarted;
    pthread_t bridgeThread;
    pthread_mutex_t statsLock;
    ScryVsockBridgeStats bridgeStats;
}
@property (nonatomic, strong) dispatch_queue_t vmQueue;
@property (nonatomic, strong) VZVirtualMachine *vm;
@property (nonatomic, strong) ScryVmDelegate *delegate;
@property (nonatomic, strong) dispatch_semaphore_t stopSem;
@property (nonatomic, strong) VZVirtioSocketConnection *activeVsockConn;
- (void)handleGuestDidStop:(NSError * _Nullable)error;
@end

@implementation ScryVmDelegate
- (void)guestDidStopVirtualMachine:(VZVirtualMachine *)virtualMachine {
    (void)virtualMachine;
    [self.owner handleGuestDidStop:nil];
}

- (void)virtualMachine:(VZVirtualMachine *)virtualMachine didStopWithError:(NSError *)error {
    (void)virtualMachine;
    [self.owner handleGuestDidStop:error];
}
@end

@implementation ScryVmInstance
- (instancetype)init {
    self = [super init];
    if (self) {
        uint64_t now_ns = scry_vm_monotonic_ns();
        self->state = SCRY_VM_STOPPED;
        self->bridgeListenFd = -1;
        self->vsockConnectTimeoutMs = 5000u;
        self->hostSessionPid = getpid();
        self->createdNs = now_ns;
        __atomic_store_n(&self->lastActivityNs, now_ns, __ATOMIC_RELAXED);
        pthread_mutex_init(&self->statsLock, NULL);
        self.stopSem = dispatch_semaphore_create(0);
    }
    return self;
}

- (void)dealloc {
    pthread_mutex_destroy(&self->statsLock);
}

- (void)handleGuestDidStop:(NSError * _Nullable)error {
    pthread_mutex_lock(&self->statsLock);
    if (error != nil) {
        self->state = SCRY_VM_CRASHED;
        snprintf(
            self->lastError,
            sizeof(self->lastError),
            "%s",
            error.localizedDescription.UTF8String ?: "VM stopped with error"
        );
    } else {
        self->state = SCRY_VM_STOPPED;
    }
    pthread_mutex_unlock(&self->statsLock);
    self->bridgeStop = 1;
    dispatch_semaphore_signal(self.stopSem);
}
@end

static VZVirtioSocketConnection *connect_guest_vsock_with_retry(
    ScryVmInstance *inst,
    uint32_t port,
    uint32_t timeout_ms,
    char *status_out,
    size_t status_cap
) {
    uint64_t deadline_ms = (uint64_t)time(NULL) * 1000ULL + (uint64_t)timeout_ms;
    if (timeout_ms == 0) {
        deadline_ms = (uint64_t)time(NULL) * 1000ULL + 5000ULL;
    }
    for (;;) {
        if (inst->bridgeStop) {
            set_str_err(status_out, status_cap, "bridge stopping");
            return nil;
        }
        __block VZVirtioSocketConnection *conn = nil;
        __block NSError *conn_err = nil;
        __block bool vm_running = false;
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        dispatch_async(inst.vmQueue, ^{
            if (inst.vm == nil || inst.vm.state != VZVirtualMachineStateRunning) {
                dispatch_semaphore_signal(sem);
                return;
            }
            vm_running = true;
            VZVirtioSocketDevice *sock_dev = nil;
            for (VZSocketDevice *dev in inst.vm.socketDevices) {
                if ([dev isKindOfClass:[VZVirtioSocketDevice class]]) {
                    sock_dev = (VZVirtioSocketDevice *)dev;
                    break;
                }
            }
            if (sock_dev == nil) {
                conn_err = [NSError errorWithDomain:@"scry.vm"
                                               code:1
                                           userInfo:@{NSLocalizedDescriptionKey: @"virtio socket device missing"}];
                dispatch_semaphore_signal(sem);
                return;
            }
            [sock_dev connectToPort:port
                  completionHandler:^(VZVirtioSocketConnection * _Nullable c, NSError * _Nullable err) {
                      conn = c;
                      conn_err = err;
                      dispatch_semaphore_signal(sem);
                  }];
        });
        dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)2 * NSEC_PER_SEC));
        if (conn != nil && conn.fileDescriptor >= 0) {
            set_str_err(status_out, status_cap, "connected");
            return conn;
        }
        if (!vm_running) {
            set_str_err(status_out, status_cap, "vm not running");
            return nil;
        }
        uint64_t now_ms = (uint64_t)time(NULL) * 1000ULL;
        if (now_ms >= deadline_ms) {
            set_str_err(
                status_out,
                status_cap,
                "vsock port %u connect timeout: %s",
                port,
                conn_err ? (conn_err.localizedDescription.UTF8String ?: "unavailable") : "guest not ready"
            );
            return nil;
        }
        usleep(100000);
    }
}

static void *vsock_bridge_thread_main(void *arg) {
    ScryVmInstance *inst = (__bridge_transfer ScryVmInstance *)arg;
    @autoreleasepool {
        while (!inst->bridgeStop) {
            struct pollfd pfd;
            pfd.fd = inst->bridgeListenFd;
            pfd.events = POLLIN;
            pfd.revents = 0;
            if (pfd.fd < 0) {
                break;
            }
            int pr = poll(&pfd, 1, 100);
            if (pr <= 0) {
                continue;
            }
            if (!(pfd.revents & POLLIN)) {
                if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                    break;
                }
                continue;
            }
            int client_fd = accept(inst->bridgeListenFd, NULL, NULL);
            if (client_fd < 0) {
                continue;
            }
            (void)fcntl(client_fd, F_SETFD, FD_CLOEXEC);
            if (!verify_peer_same_uid(client_fd)) {
                close(client_fd);
                continue;
            }

            char status_buf[128];
            status_buf[0] = '\0';
            VZVirtioSocketConnection *conn = connect_guest_vsock_with_retry(
                inst,
                inst->config.vsock_port,
                inst->vsockConnectTimeoutMs,
                status_buf,
                sizeof(status_buf)
            );
            if (conn == nil) {
                pthread_mutex_lock(&inst->statsLock);
                inst->vsockConnected = false;
                snprintf(inst->vsockStatus, sizeof(inst->vsockStatus), "%s", status_buf);
                pthread_mutex_unlock(&inst->statsLock);
                close(client_fd);
                continue;
            }

            inst.activeVsockConn = conn;
            __atomic_store_n(&inst->lastActivityNs, scry_vm_monotonic_ns(), __ATOMIC_RELAXED);
            pthread_mutex_lock(&inst->statsLock);
            inst->vsockConnected = true;
            snprintf(inst->vsockStatus, sizeof(inst->vsockStatus), "connected");
            pthread_mutex_unlock(&inst->statsLock);

            ScryVsockBridgeStats conn_stats;
            memset(&conn_stats, 0, sizeof(conn_stats));
            scry_vsock_bridge_set_activity_ptr(&inst->lastActivityNs);
            (void)scry_vsock_bridge_run_ex(
                client_fd,
                conn.fileDescriptor,
                inst->evidenceDir[0] ? inst->evidenceDir : NULL,
                inst->hostSessionPid,
                &inst->bridgeStop,
                &conn_stats
            );
            scry_vsock_bridge_set_activity_ptr(NULL);

            [conn close];
            inst.activeVsockConn = nil;
            close(client_fd);

            pthread_mutex_lock(&inst->statsLock);
            inst->vsockConnected = false;
            snprintf(inst->vsockStatus, sizeof(inst->vsockStatus), "idle");
            inst->bridgeStats.bytes_host_to_guest += conn_stats.bytes_host_to_guest;
            inst->bridgeStats.bytes_guest_to_host += conn_stats.bytes_guest_to_host;
            inst->bridgeStats.frames_host_to_guest += conn_stats.frames_host_to_guest;
            inst->bridgeStats.frames_guest_to_host += conn_stats.frames_guest_to_host;
            inst->bridgeStats.artifacts_materialized += conn_stats.artifacts_materialized;
            inst->bridgeStats.artifact_errors += conn_stats.artifact_errors;
            pthread_mutex_unlock(&inst->statsLock);
        }
    }
    return NULL;
}

static VZVirtualMachineConfiguration *build_vz_configuration(
    const ScryVmConfig *cfg,
    const char *cloned_dir,
    bool use_warm_restore,
    char hw_sha_out[65],
    char mid_sha_out[65],
    char *err_code,
    size_t code_cap,
    char *err_msg,
    size_t msg_cap
) {
#if !defined(__arm64__)
    (void)cfg;
    (void)cloned_dir;
    (void)use_warm_restore;
    (void)hw_sha_out;
    (void)mid_sha_out;
    set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_UNSUPPORTED);
    set_str_err(err_msg, msg_cap, "macOS Virtualization.framework guests require Apple Silicon (arm64)");
    return nil;
#else
    char disk_path[SCRY_MAX_PATH];
    char aux_path[SCRY_MAX_PATH];
    char hw_path[SCRY_MAX_PATH];
    char mid_path[SCRY_MAX_PATH];

    snprintf(disk_path, sizeof(disk_path), "%s/%s", cloned_dir, SCRY_VM_FILE_DISK);
    snprintf(aux_path, sizeof(aux_path), "%s/%s", cloned_dir, SCRY_VM_FILE_AUX);
    snprintf(hw_path, sizeof(hw_path), "%s/%s", cloned_dir, SCRY_VM_FILE_HW_MODEL);
    snprintf(mid_path, sizeof(mid_path), "%s/%s", cloned_dir, SCRY_VM_FILE_MACHINE_ID);

    NSData *hw_data = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:hw_path]];
    if (!hw_data || hw_data.length == 0) {
        set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_IMAGE_MISSING);
        set_str_err(err_msg, msg_cap, "failed to load hardware_model.bin");
        return nil;
    }
    VZMacHardwareModel *hw_model = [[VZMacHardwareModel alloc] initWithDataRepresentation:hw_data];
    if (!hw_model || !hw_model.isSupported) {
        set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_UNSUPPORTED);
        set_str_err(err_msg, msg_cap, "VZMacHardwareModel is unsupported on this host");
        return nil;
    }
    (void)scry_vm_sha256_bytes_hex(hw_data.bytes, hw_data.length, hw_sha_out);

    VZMacMachineIdentifier *machine_id = nil;
    if (use_warm_restore) {
        NSData *mid_data = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:mid_path]];
        if (!mid_data || mid_data.length == 0) {
            set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_IMAGE_MISSING);
            set_str_err(err_msg, msg_cap, "failed to load machine_id.bin for warm restore");
            return nil;
        }
        machine_id = [[VZMacMachineIdentifier alloc] initWithDataRepresentation:mid_data];
        if (!machine_id) {
            set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_CONFIG_INVALID);
            set_str_err(err_msg, msg_cap, "invalid machine_id.bin representation");
            return nil;
        }
        (void)scry_vm_sha256_bytes_hex(mid_data.bytes, mid_data.length, mid_sha_out);
    } else {
        machine_id = [[VZMacMachineIdentifier alloc] init];
        NSData *mid_data = machine_id.dataRepresentation;
        if (!mid_data || mid_data.length == 0) {
            set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_CONFIG_INVALID);
            set_str_err(err_msg, msg_cap, "failed to generate fresh VZMacMachineIdentifier");
            return nil;
        }
        if (scry_vm_atomic_write_file(mid_path, mid_data.bytes, mid_data.length, 0600) != 0) {
            set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_CLONE_FAILED);
            set_str_err(err_msg, msg_cap, "failed to persist fresh machine_id.bin");
            return nil;
        }
        (void)scry_vm_sha256_bytes_hex(mid_data.bytes, mid_data.length, mid_sha_out);
    }

    NSURL *aux_url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:aux_path]];
    VZMacAuxiliaryStorage *aux_storage = [[VZMacAuxiliaryStorage alloc] initWithURL:aux_url];
    if (!aux_storage) {
        set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_IMAGE_MISSING);
        set_str_err(err_msg, msg_cap, "failed to open cloned aux.img");
        return nil;
    }

    VZMacPlatformConfiguration *platform = [[VZMacPlatformConfiguration alloc] init];
    platform.hardwareModel = hw_model;
    platform.machineIdentifier = machine_id;
    platform.auxiliaryStorage = aux_storage;

    VZMacOSBootLoader *boot_loader = [[VZMacOSBootLoader alloc] init];

    VZMacGraphicsDeviceConfiguration *gfx = [[VZMacGraphicsDeviceConfiguration alloc] init];
    VZMacGraphicsDisplayConfiguration *disp =
        [[VZMacGraphicsDisplayConfiguration alloc] initWithWidthInPixels:(NSInteger)cfg->display_width_px
                                                          heightInPixels:(NSInteger)cfg->display_height_px
                                                           pixelsPerInch:(NSInteger)cfg->display_ppi];
    gfx.displays = @[disp];

    NSError *err = nil;
    NSURL *disk_url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:disk_path]];
    VZDiskImageStorageDeviceAttachment *disk_attach =
        [[VZDiskImageStorageDeviceAttachment alloc] initWithURL:disk_url readOnly:NO error:&err];
    if (!disk_attach) {
        set_str_err(err_code, code_cap, "%s", map_vz_error_code(err, SCRY_VM_ERR_IMAGE_MISSING));
        set_str_err(
            err_msg,
            msg_cap,
            "failed to attach disk.img: %s",
            err ? (err.localizedDescription.UTF8String ?: "unknown error") : "unknown error"
        );
        return nil;
    }
    VZVirtioBlockDeviceConfiguration *block_dev =
        [[VZVirtioBlockDeviceConfiguration alloc] initWithAttachment:disk_attach];

    VZVirtioSocketDeviceConfiguration *vsock_dev = [[VZVirtioSocketDeviceConfiguration alloc] init];
    VZMacKeyboardConfiguration *kbd = [[VZMacKeyboardConfiguration alloc] init];
    VZMacTrackpadConfiguration *trackpad = [[VZMacTrackpadConfiguration alloc] init];
    VZUSBScreenCoordinatePointingDeviceConfiguration *usb_ptr =
        [[VZUSBScreenCoordinatePointingDeviceConfiguration alloc] init];
    VZVirtioEntropyDeviceConfiguration *entropy = [[VZVirtioEntropyDeviceConfiguration alloc] init];

    VZVirtualMachineConfiguration *vz_cfg = [[VZVirtualMachineConfiguration alloc] init];
    vz_cfg.CPUCount = cfg->cpu_count;
    vz_cfg.memorySize = cfg->memory_bytes;
    vz_cfg.platform = platform;
    vz_cfg.bootLoader = boot_loader;
    vz_cfg.graphicsDevices = @[gfx];
    vz_cfg.storageDevices = @[block_dev];
    vz_cfg.socketDevices = @[vsock_dev];
    vz_cfg.keyboards = @[kbd];
    vz_cfg.pointingDevices = @[trackpad, usb_ptr];
    vz_cfg.entropyDevices = @[entropy];

    if (![vz_cfg validateWithError:&err]) {
        set_str_err(err_code, code_cap, "%s", map_vz_error_code(err, SCRY_VM_ERR_CONFIG_INVALID));
        set_str_err(
            err_msg,
            msg_cap,
            "VZVirtualMachineConfiguration validation failed: %s",
            err ? (err.localizedDescription.UTF8String ?: "invalid configuration") : "invalid configuration"
        );
        return nil;
    }

    if (use_warm_restore && ![vz_cfg validateSaveRestoreSupportWithError:&err]) {
        set_str_err(err_code, code_cap, "%s", map_vz_error_code(err, SCRY_VM_ERR_STATE_ERROR));
        set_str_err(
            err_msg,
            msg_cap,
            "save/restore validation failed: %s",
            err ? (err.localizedDescription.UTF8String ?: "unsupported") : "unsupported"
        );
        return nil;
    }

    return vz_cfg;
#endif
}

@interface ScryVmManagerObj : NSObject {
@public
    char stateDir[SCRY_MAX_PATH];
    char defaultGoldenDir[SCRY_MAX_PATH];
    ScryVmSlotTable slots;
    pthread_mutex_t lock;
}
@property (nonatomic, strong) NSMutableDictionary<NSString *, ScryVmInstance *> *sessions;
@end

@implementation ScryVmManagerObj
- (instancetype)initWithStateDir:(const char *)state_dir goldenDir:(const char *)golden_dir {
    self = [super init];
    if (self) {
        snprintf(self->stateDir, sizeof(self->stateDir), "%s", state_dir);
        snprintf(self->defaultGoldenDir, sizeof(self->defaultGoldenDir), "%s", golden_dir ?: "");
        pthread_mutex_init(&self->lock, NULL);
        self.sessions = [NSMutableDictionary dictionary];
        if (scry_vm_slots_init(&self->slots, self->stateDir) != 0) {
            pthread_mutex_destroy(&self->lock);
            return nil;
        }
    }
    return self;
}

- (void)dealloc {
    scry_vm_slots_destroy(&self->slots);
    pthread_mutex_destroy(&self->lock);
}
@end

static json_t *instance_to_json(ScryVmInstance *inst) {
    pthread_mutex_lock(&inst->statsLock);
    ScryVmState st = inst->state;
    ScryVsockBridgeStats bstats = inst->bridgeStats;
    bool vsock_conn = inst->vsockConnected;
    char vsock_status[128];
    char last_err[256];
    snprintf(vsock_status, sizeof(vsock_status), "%s", inst->vsockStatus);
    snprintf(last_err, sizeof(last_err), "%s", inst->lastError);
    pthread_mutex_unlock(&inst->statsLock);

    json_t *stats_obj = json_pack(
        "{s:I, s:I, s:I, s:I, s:I, s:I}",
        "bytes_host_to_guest",
        (json_int_t)bstats.bytes_host_to_guest,
        "bytes_guest_to_host",
        (json_int_t)bstats.bytes_guest_to_host,
        "frames_host_to_guest",
        (json_int_t)bstats.frames_host_to_guest,
        "frames_guest_to_host",
        (json_int_t)bstats.frames_guest_to_host,
        "artifacts_materialized",
        (json_int_t)bstats.artifacts_materialized,
        "artifact_errors",
        (json_int_t)bstats.artifact_errors
    );
    return json_pack(
        "{s:s, s:s, s:s, s:s, s:I, s:s, s:s, s:s, s:I, s:I, s:I, s:b, s:s, s:I, s:I, s:I, s:I, s:I, s:s, s:s, s:s, s:o}",
        "session_id",
        inst->config.session_id,
        "state",
        scry_vm_state_name(st),
        "boot_mode",
        inst->bootMode,
        "fallback_reason",
        inst->fallbackReason,
        "slot_index",
        (json_int_t)inst->slotIndex,
        "session_dir",
        inst->clonedDir,
        "glass_socket",
        inst->glassSocketLinkPath[0] ? inst->glassSocketLinkPath : inst->glassSocketPath,
        "evidence_dir",
        inst->evidenceDir,
        "vsock_port",
        (json_int_t)inst->config.vsock_port,
        "host_session_pid",
        (json_int_t)inst->hostSessionPid,
        "ttl_ms",
        (json_int_t)inst->config.ttl_ms,
        "vsock_connected",
        vsock_conn ? 1 : 0,
        "vsock_status",
        vsock_status[0] ? vsock_status : "idle",
        "cpu_count",
        (json_int_t)inst->config.cpu_count,
        "memory_bytes",
        (json_int_t)inst->config.memory_bytes,
        "display_width_px",
        (json_int_t)inst->config.display_width_px,
        "display_height_px",
        (json_int_t)inst->config.display_height_px,
        "display_ppi",
        (json_int_t)inst->config.display_ppi,
        "hardware_model_sha256",
        inst->hardwareModelSha256,
        "machine_id_sha256",
        inst->machineIdSha256,
        "last_error",
        last_err,
        "bridge_stats",
        stats_obj
    );
}

static bool stop_instance_locked_resources(
    ScryVmManagerObj *m,
    ScryVmInstance *inst,
    uint32_t graceful_ms,
    char *err_code,
    size_t code_cap,
    char *err_msg,
    size_t msg_cap
) {
    inst->bridgeStop = 1;
    if (inst->bridgeListenFd >= 0) {
        close(inst->bridgeListenFd);
        inst->bridgeListenFd = -1;
    }
    if (inst->bridgeThreadStarted) {
        pthread_join(inst->bridgeThread, NULL);
        inst->bridgeThreadStarted = false;
    }
    if (inst.activeVsockConn != nil) {
        [inst.activeVsockConn close];
        inst.activeVsockConn = nil;
    }
    if (inst->ownsGlassLink && inst->glassSocketLinkPath[0] != '\0') {
        (void)unlink(inst->glassSocketLinkPath);
        inst->ownsGlassLink = false;
    }
    inst->glassSocketLinkPath[0] = '\0';
    if (inst->ownsGlassSocket && inst->glassSocketPath[0] != '\0') {
        (void)unlink(inst->glassSocketPath);
        inst->ownsGlassSocket = false;
    }
    inst->glassSocketPath[0] = '\0';

    if (inst.vm != nil && inst.vmQueue != nil) {
        __block bool need_wait = false;
        __block bool force_needed = false;
        dispatch_semaphore_t req_sem = dispatch_semaphore_create(0);
        dispatch_async(inst.vmQueue, ^{
            VZVirtualMachineState cur = inst.vm.state;
            if (cur == VZVirtualMachineStateStopped || cur == VZVirtualMachineStateError) {
                dispatch_semaphore_signal(req_sem);
                return;
            }
            pthread_mutex_lock(&inst->statsLock);
            inst->state = SCRY_VM_STOPPING;
            pthread_mutex_unlock(&inst->statsLock);
            if (graceful_ms > 0 && inst.vm.canRequestStop) {
                NSError *req_err = nil;
                if ([inst.vm requestStopWithError:&req_err]) {
                    need_wait = true;
                } else {
                    force_needed = true;
                }
            } else {
                force_needed = true;
            }
            dispatch_semaphore_signal(req_sem);
        });
        if (dispatch_semaphore_wait(req_sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)5 * NSEC_PER_SEC)) != 0) {
            set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_STATE_ERROR);
            set_str_err(err_msg, msg_cap, "timed out querying VM stop state");
            return false;
        }

        if (need_wait) {
            int64_t wait_ns = (int64_t)graceful_ms * (int64_t)NSEC_PER_MSEC;
            if (dispatch_semaphore_wait(inst.stopSem, dispatch_time(DISPATCH_TIME_NOW, wait_ns)) != 0) {
                force_needed = true;
            }
        }
        if (force_needed) {
            __block NSError *stop_err = nil;
            dispatch_semaphore_t force_sem = dispatch_semaphore_create(0);
            dispatch_async(inst.vmQueue, ^{
                VZVirtualMachineState cur = inst.vm.state;
                if (cur == VZVirtualMachineStateStopped || cur == VZVirtualMachineStateError) {
                    dispatch_semaphore_signal(force_sem);
                    return;
                }
                if (inst.vm.canStop) {
                    [inst.vm stopWithCompletionHandler:^(NSError * _Nullable err) {
                        stop_err = err;
                        dispatch_semaphore_signal(force_sem);
                    }];
                } else {
                    stop_err = [NSError errorWithDomain:@"scry.vm"
                                                   code:2
                                               userInfo:@{NSLocalizedDescriptionKey: @"VM cannot be stopped in current state"}];
                    dispatch_semaphore_signal(force_sem);
                }
            });
            if (dispatch_semaphore_wait(force_sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)5 * NSEC_PER_SEC)) != 0) {
                set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_STATE_ERROR);
                set_str_err(err_msg, msg_cap, "timed out waiting for forced VM stop completion");
                return false;
            }
            if (stop_err != nil) {
                set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_STATE_ERROR);
                set_str_err(
                    err_msg,
                    msg_cap,
                    "forced VM stop failed: %s",
                    stop_err.localizedDescription.UTF8String ?: "unknown error"
                );
                return false;
            }
        }

        __block bool terminal_verified = false;
        __block VZVirtualMachineState final_vz_state = VZVirtualMachineStateStopped;
        dispatch_semaphore_t verify_sem = dispatch_semaphore_create(0);
        dispatch_async(inst.vmQueue, ^{
            final_vz_state = inst.vm.state;
            terminal_verified = (final_vz_state == VZVirtualMachineStateStopped ||
                                 final_vz_state == VZVirtualMachineStateError);
            dispatch_semaphore_signal(verify_sem);
        });
        if (dispatch_semaphore_wait(verify_sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)5 * NSEC_PER_SEC)) != 0 ||
            !terminal_verified) {
            set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_STATE_ERROR);
            set_str_err(
                err_msg,
                msg_cap,
                "VM did not reach terminal stopped/error state (vz_state=%ld)",
                (long)final_vz_state
            );
            return false;
        }

        inst.vm.delegate = nil;
        inst.vm = nil;
    }

    pthread_mutex_lock(&inst->statsLock);
    if (inst->state != SCRY_VM_CRASHED) {
        inst->state = SCRY_VM_STOPPED;
    }
    pthread_mutex_unlock(&inst->statsLock);

    if (inst->slotAcquired) {
        pthread_mutex_lock(&m->lock);
        (void)scry_vm_slots_release(&m->slots, inst->config.session_id);
        inst->slotAcquired = false;
        pthread_mutex_unlock(&m->lock);
    }
    if (inst->storageCloned && inst->clonedDir[0] != '\0') {
        (void)scry_vm_cleanup_session_storage(inst->clonedDir);
        inst->storageCloned = false;
    }
    return true;
}

ScryVmManager *scry_vm_manager_create(const char *state_dir, const char *default_golden_dir) {
    if (!state_dir || state_dir[0] == '\0') {
        return NULL;
    }
    @autoreleasepool {
        ScryVmManagerObj *obj = [[ScryVmManagerObj alloc] initWithStateDir:state_dir goldenDir:default_golden_dir];
        if (!obj) {
            return NULL;
        }
        return (__bridge_retained ScryVmManager *)obj;
    }
}

void scry_vm_manager_destroy(ScryVmManager *mgr) {
    if (!mgr) {
        return;
    }
    @autoreleasepool {
        scry_vm_manager_stop_all(mgr);
        ScryVmManagerObj *obj = (__bridge_transfer ScryVmManagerObj *)mgr;
        (void)obj;
    }
}

void scry_vm_manager_stop_all(ScryVmManager *mgr) {
    if (!mgr) {
        return;
    }
    @autoreleasepool {
        ScryVmManagerObj *m = (__bridge ScryVmManagerObj *)mgr;
        NSMutableArray<NSString *> *keys = [NSMutableArray array];
        NSMutableArray<ScryVmInstance *> *insts = [NSMutableArray array];
        pthread_mutex_lock(&m->lock);
        for (NSString *k in m.sessions) {
            ScryVmInstance *inst = m.sessions[k];
            if (!inst->stopInProgress) {
                inst->stopInProgress = true;
                [keys addObject:k];
                [insts addObject:inst];
            }
        }
        pthread_mutex_unlock(&m->lock);

        for (NSUInteger i = 0; i < insts.count; i++) {
            ScryVmInstance *inst = insts[i];
            NSString *k = keys[i];
            bool stopped = stop_instance_locked_resources(m, inst, 2000u, NULL, 0, NULL, 0);
            pthread_mutex_lock(&m->lock);
            inst->stopInProgress = false;
            if (stopped) {
                [m.sessions removeObjectForKey:k];
            }
            pthread_mutex_unlock(&m->lock);
        }
    }
}

size_t scry_vm_manager_reap(ScryVmManager *mgr) {
    if (!mgr) {
        return 0;
    }
    @autoreleasepool {
        ScryVmManagerObj *m = (__bridge ScryVmManagerObj *)mgr;
        uint64_t now_ns = scry_vm_monotonic_ns();
        NSMutableArray<NSString *> *cand_keys = [NSMutableArray array];
        NSMutableArray<ScryVmInstance *> *cand_insts = [NSMutableArray array];
        NSMutableArray<NSNumber *> *cand_expired = [NSMutableArray array];

        pthread_mutex_lock(&m->lock);
        for (NSString *k in m.sessions) {
            ScryVmInstance *inst = m.sessions[k];
            if (inst->stopInProgress) {
                continue;
            }
            pthread_mutex_lock(&inst->statsLock);
            ScryVmState st = inst->state;
            pthread_mutex_unlock(&inst->statsLock);

            bool expired = false;
            if (inst->config.ttl_ms > 0 && st != SCRY_VM_PAUSING && st != SCRY_VM_SAVING) {
                uint64_t last_ns = __atomic_load_n(&inst->lastActivityNs, __ATOMIC_RELAXED);
                uint64_t ttl_ns = (inst->config.ttl_ms > UINT64_MAX / 1000000ULL)
                    ? UINT64_MAX
                    : inst->config.ttl_ms * 1000000ULL;
                if (now_ns >= last_ns && (now_ns - last_ns) >= ttl_ns) {
                    expired = true;
                }
            }
            bool terminal_state = (st == SCRY_VM_STOPPED || st == SCRY_VM_CRASHED);
            if (expired || terminal_state) {
                inst->stopInProgress = true;
                [cand_keys addObject:k];
                [cand_insts addObject:inst];
                [cand_expired addObject:@(expired)];
            }
        }
        pthread_mutex_unlock(&m->lock);

        size_t reaped = 0;
        for (NSUInteger i = 0; i < cand_insts.count; i++) {
            NSString *k = cand_keys[i];
            ScryVmInstance *inst = cand_insts[i];
            bool is_expired = cand_expired[i].boolValue;

            if (!is_expired && inst.vm != nil && inst.vmQueue != nil) {
                __block bool vz_terminal = false;
                dispatch_semaphore_t sem = dispatch_semaphore_create(0);
                dispatch_async(inst.vmQueue, ^{
                    VZVirtualMachineState cur = inst.vm.state;
                    vz_terminal = (cur == VZVirtualMachineStateStopped || cur == VZVirtualMachineStateError);
                    dispatch_semaphore_signal(sem);
                });
                if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)2 * NSEC_PER_SEC)) != 0 ||
                    !vz_terminal) {
                    pthread_mutex_lock(&m->lock);
                    inst->stopInProgress = false;
                    pthread_mutex_unlock(&m->lock);
                    continue;
                }
            }

            bool stopped = stop_instance_locked_resources(
                m,
                inst,
                is_expired ? 2000u : 0u,
                NULL,
                0,
                NULL,
                0
            );
            pthread_mutex_lock(&m->lock);
            inst->stopInProgress = false;
            if (stopped) {
                [m.sessions removeObjectForKey:k];
                reaped++;
            }
            pthread_mutex_unlock(&m->lock);
        }
        return reaped;
    }
}

uint32_t scry_vm_manager_active_count(ScryVmManager *mgr) {
    if (!mgr) {
        return 0;
    }
    @autoreleasepool {
        ScryVmManagerObj *m = (__bridge ScryVmManagerObj *)mgr;
        pthread_mutex_lock(&m->lock);
        uint32_t count = (uint32_t)m.sessions.count;
        pthread_mutex_unlock(&m->lock);
        return count;
    }
}

const char *scry_vm_manager_state_dir(ScryVmManager *mgr) {
    if (!mgr) {
        return "";
    }
    ScryVmManagerObj *m = (__bridge ScryVmManagerObj *)mgr;
    return m->stateDir;
}

json_t *scry_vm_manager_doctor_json(ScryVmManager *mgr, const char *golden_dir_override) {
    @autoreleasepool {
        ScryVmManagerObj *m = mgr ? (__bridge ScryVmManagerObj *)mgr : nil;
        const char *state_dir = m ? m->stateDir : "";
        const char *golden_dir = (golden_dir_override && golden_dir_override[0] != '\0')
            ? golden_dir_override
            : (m ? m->defaultGoldenDir : "");

        ScryVmHostInfo host;
        scry_vm_probe_host(state_dir, &host);

        ScryVmConfig default_cfg;
        memset(&default_cfg, 0, sizeof(default_cfg));
        snprintf(default_cfg.session_id, sizeof(default_cfg.session_id), "doctor");
        snprintf(default_cfg.golden_dir, sizeof(default_cfg.golden_dir), "%s", golden_dir);
        snprintf(default_cfg.session_dir, sizeof(default_cfg.session_dir), "%s/sessions", state_dir);
        default_cfg.cpu_count = SCRY_VM_DEFAULT_CPUS;
        if (host.max_cpus > 0 && default_cfg.cpu_count > host.max_cpus) {
            default_cfg.cpu_count = host.max_cpus;
        }
        if (default_cfg.cpu_count < SCRY_VM_MIN_CPUS) {
            default_cfg.cpu_count = SCRY_VM_MIN_CPUS;
        }
        default_cfg.memory_bytes = SCRY_VM_DEFAULT_MEMORY_BYTES;
        if (host.max_memory_bytes > 0 && default_cfg.memory_bytes > host.max_memory_bytes) {
            default_cfg.memory_bytes = host.max_memory_bytes - (host.max_memory_bytes % SCRY_VM_MEMORY_ALIGN_BYTES);
        }
        if (default_cfg.memory_bytes < SCRY_VM_MIN_MEMORY_BYTES) {
            default_cfg.memory_bytes = SCRY_VM_MIN_MEMORY_BYTES;
        }
        default_cfg.display_width_px = SCRY_VM_DEFAULT_DISPLAY_W;
        default_cfg.display_height_px = SCRY_VM_DEFAULT_DISPLAY_H;
        default_cfg.display_ppi = SCRY_VM_DEFAULT_DISPLAY_PPI;
        default_cfg.vsock_port = SCRY_VM_DEFAULT_VSOCK_PORT;

        ScryVmGoldenReport golden;
        scry_vm_probe_golden(golden_dir, &host, &default_cfg, &golden);

        json_t *observed = json_array();
        json_t *gaps = json_array();

        json_array_append_new(
            observed,
            json_string(host.vz_supported ? "VZVirtualMachine.isSupported=true" : "VZVirtualMachine.isSupported=false")
        );
        json_array_append_new(
            observed,
            json_string(
                host.entitlement_present ? "com.apple.security.virtualization=true"
                                         : "com.apple.security.virtualization=false"
            )
        );
        json_array_append_new(
            observed,
            json_string(host.apfs_clone_supported ? "apfs_clonefile=supported" : "apfs_clonefile=unsupported")
        );

        if (!host.vz_supported) {
            json_array_append_new(gaps, json_string("host does not support Virtualization.framework"));
        }
        if (!host.entitlement_present) {
            json_array_append_new(
                gaps,
                json_string("binary lacks com.apple.security.virtualization entitlement; VM launch will fail")
            );
        }
        if (!host.apfs_clone_supported) {
            json_array_append_new(
                gaps,
                json_string("APFS fclonefileat probe failed in state_dir; ephemeral CoW cloning unavailable")
            );
        }
        if (!golden.dir_exists || !golden.has_disk || !golden.has_aux || !golden.has_hardware_model) {
            json_array_append_new(
                gaps,
                json_string("golden macOS VM image incomplete or absent (requires disk.img, aux.img, hardware_model.bin)")
            );
        } else if (!golden.hardware_model_supported) {
            json_array_append_new(
                gaps,
                json_string("golden hardware_model.bin is unsupported by this host VZMacHardwareModel")
            );
        }
        if (!golden.warm_compatible) {
            json_array_append_new(
                gaps,
                json_string("warm restore unavailable; VM boot will use cold boot until a compatible snapshot is saved")
            );
        }
        json_array_append_new(
            gaps,
            json_string("doctor performs read-only host/storage probes and does not boot a live macOS guest")
        );

        bool ready_cold = host.vz_supported && host.entitlement_present && host.apfs_clone_supported &&
            golden.has_disk && golden.has_aux && golden.has_hardware_model && golden.hardware_model_supported &&
            host.occupied_slots < SCRY_VM_MAX_CONCURRENT_MACOS;
        bool ready_warm = ready_cold && golden.warm_compatible;

        return json_pack(
            "{s:s, s:I, s:b, s:b, s:{s:b, s:b, s:b, s:b, s:s, s:I, s:I, s:I, s:I, s:s, s:s}, s:{s:I, s:I, s:I}, s:{s:s, s:b, s:b, s:b, s:b, s:b, s:b, s:b, s:b, s:b, s:b, s:s, s:s, s:s}, s:s, s:o, s:o}",
            "protocol",
            SCRY_VM_PROTOCOL_NAME,
            "version",
            (json_int_t)SCRY_GLASS_ABI_VERSION,
            "ready_cold_boot",
            ready_cold ? 1 : 0,
            "ready_warm_restore",
            ready_warm ? 1 : 0,
            "host",
            "vz_supported",
            host.vz_supported ? 1 : 0,
            "entitlement_checked",
            host.entitlement_checked ? 1 : 0,
            "entitlement_virtualization",
            host.entitlement_present ? 1 : 0,
            "apfs_clone_supported",
            host.apfs_clone_supported ? 1 : 0,
            "apfs_clone_detail",
            host.apfs_clone_detail,
            "min_cpus",
            (json_int_t)host.min_cpus,
            "max_cpus",
            (json_int_t)host.max_cpus,
            "min_memory_bytes",
            (json_int_t)host.min_memory_bytes,
            "max_memory_bytes",
            (json_int_t)host.max_memory_bytes,
            "host_uuid",
            host.host_uuid,
            "macos_build",
            host.macos_build,
            "slots",
            "max_concurrent_macos",
            (json_int_t)SCRY_VM_MAX_CONCURRENT_MACOS,
            "occupied",
            (json_int_t)host.occupied_slots,
            "available",
            (json_int_t)(host.occupied_slots < SCRY_VM_MAX_CONCURRENT_MACOS
                             ? SCRY_VM_MAX_CONCURRENT_MACOS - host.occupied_slots
                             : 0u),
            "golden",
            "dir",
            golden_dir,
            "dir_exists",
            golden.dir_exists ? 1 : 0,
            "has_disk",
            golden.has_disk ? 1 : 0,
            "has_aux",
            golden.has_aux ? 1 : 0,
            "has_hardware_model",
            golden.has_hardware_model ? 1 : 0,
            "hardware_model_supported",
            golden.hardware_model_supported ? 1 : 0,
            "has_machine_id",
            golden.has_machine_id ? 1 : 0,
            "has_warm_state",
            golden.has_warm_state ? 1 : 0,
            "has_warm_meta",
            golden.has_warm_meta ? 1 : 0,
            "warm_meta_valid",
            golden.warm_meta_valid ? 1 : 0,
            "warm_compatible",
            golden.warm_compatible ? 1 : 0,
            "warm_reason",
            golden.warm_reason,
            "hardware_model_sha256",
            golden.hardware_model_sha256,
            "machine_id_sha256",
            golden.machine_id_sha256,
            "state_dir",
            state_dir,
            "observed",
            observed,
            "unverified_gaps",
            gaps
        );
    }
}

json_t *scry_vm_manager_list_json(ScryVmManager *mgr) {
    @autoreleasepool {
        (void)scry_vm_manager_reap(mgr);
        ScryVmManagerObj *m = (__bridge ScryVmManagerObj *)mgr;
        json_t *arr = json_array();
        pthread_mutex_lock(&m->lock);
        for (NSString *key in m.sessions) {
            ScryVmInstance *inst = m.sessions[key];
            json_array_append_new(arr, instance_to_json(inst));
        }
        uint32_t local_active = (uint32_t)m.sessions.count;
        uint32_t total_occupied = scry_vm_slots_probe_occupied_count(m->stateDir);
        pthread_mutex_unlock(&m->lock);
        return json_pack(
            "{s:I, s:I, s:I, s:o}",
            "max_concurrent_macos",
            (json_int_t)SCRY_VM_MAX_CONCURRENT_MACOS,
            "active_local",
            (json_int_t)local_active,
            "occupied_slots",
            (json_int_t)total_occupied,
            "vms",
            arr
        );
    }
}

static const char *param_str(json_t *params, const char *key, const char *fallback) {
    if (!json_is_object(params)) {
        return fallback;
    }
    json_t *v = json_object_get(params, key);
    if (json_is_string(v)) {
        return json_string_value(v);
    }
    return fallback;
}

static uint64_t param_u64(json_t *params, const char *key, uint64_t fallback) {
    if (!json_is_object(params)) {
        return fallback;
    }
    json_t *v = json_object_get(params, key);
    if (json_is_integer(v) && json_integer_value(v) >= 0) {
        return (uint64_t)json_integer_value(v);
    }
    return fallback;
}

static bool param_bool(json_t *params, const char *key, bool fallback) {
    if (!json_is_object(params)) {
        return fallback;
    }
    json_t *v = json_object_get(params, key);
    if (json_is_boolean(v)) {
        return json_boolean_value(v) ? true : false;
    }
    return fallback;
}

static bool start_bridge_for_instance(ScryVmInstance *inst, const char *requested_sock, char *err_msg, size_t msg_cap) {
    inst->ownsGlassSocket = false;
    inst->ownsGlassLink = false;
    char target_sock[SCRY_MAX_PATH];
    if (requested_sock && requested_sock[0] != '\0') {
        snprintf(target_sock, sizeof(target_sock), "%s", requested_sock);
    } else {
        snprintf(target_sock, sizeof(target_sock), "%s/glass.sock", inst->clonedDir);
    }
    struct sockaddr_un probe_un;
    if (strlen(target_sock) < sizeof(probe_un.sun_path)) {
        snprintf(inst->glassSocketPath, sizeof(inst->glassSocketPath), "%s", target_sock);
        inst->glassSocketLinkPath[0] = '\0';
    } else {
        snprintf(
            inst->glassSocketPath,
            sizeof(inst->glassSocketPath),
            "/tmp/scry-vm-%ld-%u.sock",
            (long)getpid(),
            inst->slotIndex
        );
        snprintf(inst->glassSocketLinkPath, sizeof(inst->glassSocketLinkPath), "%s", target_sock);
    }
    inst->bridgeListenFd = listen_local_unix_socket(inst->glassSocketPath, 8);
    if (inst->bridgeListenFd < 0) {
        int saved = errno;
        inst->glassSocketPath[0] = '\0';
        inst->glassSocketLinkPath[0] = '\0';
        set_str_err(
            err_msg,
            msg_cap,
            "failed to bind glass bridge socket %s: %s",
            target_sock,
            strerror(saved)
        );
        return false;
    }
    inst->ownsGlassSocket = true;
    if (inst->glassSocketLinkPath[0] != '\0') {
        struct stat link_st;
        if (lstat(inst->glassSocketLinkPath, &link_st) == 0) {
            close(inst->bridgeListenFd);
            inst->bridgeListenFd = -1;
            (void)unlink(inst->glassSocketPath);
            inst->ownsGlassSocket = false;
            inst->glassSocketPath[0] = '\0';
            inst->glassSocketLinkPath[0] = '\0';
            errno = EEXIST;
            set_str_err(
                err_msg,
                msg_cap,
                "refusing to overwrite existing glass_socket path %s: %s",
                target_sock,
                strerror(EEXIST)
            );
            return false;
        }
        if (errno != ENOENT) {
            int saved = errno;
            close(inst->bridgeListenFd);
            inst->bridgeListenFd = -1;
            (void)unlink(inst->glassSocketPath);
            inst->ownsGlassSocket = false;
            inst->glassSocketPath[0] = '\0';
            inst->glassSocketLinkPath[0] = '\0';
            set_str_err(
                err_msg,
                msg_cap,
                "cannot inspect glass_socket link path %s: %s",
                target_sock,
                strerror(saved)
            );
            return false;
        }
        if (symlink(inst->glassSocketPath, inst->glassSocketLinkPath) != 0) {
            int saved = errno;
            close(inst->bridgeListenFd);
            inst->bridgeListenFd = -1;
            (void)unlink(inst->glassSocketPath);
            inst->ownsGlassSocket = false;
            inst->glassSocketPath[0] = '\0';
            inst->glassSocketLinkPath[0] = '\0';
            set_str_err(
                err_msg,
                msg_cap,
                "failed to create glass_socket symlink %s: %s",
                target_sock,
                strerror(saved)
            );
            return false;
        }
        inst->ownsGlassLink = true;
    }
    inst->bridgeStop = 0;
    snprintf(inst->vsockStatus, sizeof(inst->vsockStatus), "listening");
    void *retained = (__bridge_retained void *)inst;
    if (pthread_create(&inst->bridgeThread, NULL, vsock_bridge_thread_main, retained) != 0) {
        ScryVmInstance *released = (__bridge_transfer ScryVmInstance *)retained;
        (void)released;
        close(inst->bridgeListenFd);
        inst->bridgeListenFd = -1;
        if (inst->ownsGlassLink && inst->glassSocketLinkPath[0] != '\0') {
            (void)unlink(inst->glassSocketLinkPath);
            inst->ownsGlassLink = false;
        }
        inst->glassSocketLinkPath[0] = '\0';
        if (inst->ownsGlassSocket && inst->glassSocketPath[0] != '\0') {
            (void)unlink(inst->glassSocketPath);
            inst->ownsGlassSocket = false;
        }
        inst->glassSocketPath[0] = '\0';
        set_str_err(err_msg, msg_cap, "failed to start vsock bridge thread");
        return false;
    }
    inst->bridgeThreadStarted = true;
    return true;
}

static bool run_vm_start_sync(
    ScryVmInstance *inst,
    bool warm_restore,
    const char *save_file_path,
    char *err_code,
    size_t code_cap,
    char *err_msg,
    size_t msg_cap
) {
    NSString *save_path_str = save_file_path ? [NSString stringWithUTF8String:save_file_path] : nil;
    __block NSError *op_err = nil;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    dispatch_async(inst.vmQueue, ^{
        if (warm_restore) {
#if defined(__arm64__)
            pthread_mutex_lock(&inst->statsLock);
            inst->state = SCRY_VM_RESTORING;
            pthread_mutex_unlock(&inst->statsLock);
            NSURL *save_url = [NSURL fileURLWithPath:save_path_str];
            [inst.vm restoreMachineStateFromURL:save_url
                              completionHandler:^(NSError * _Nullable restore_err) {
                                  if (restore_err != nil) {
                                      op_err = restore_err;
                                      dispatch_semaphore_signal(sem);
                                      return;
                                  }
                                  [inst.vm resumeWithCompletionHandler:^(NSError * _Nullable resume_err) {
                                      op_err = resume_err;
                                      if (resume_err == nil) {
                                          pthread_mutex_lock(&inst->statsLock);
                                          inst->state = SCRY_VM_RUNNING;
                                          pthread_mutex_unlock(&inst->statsLock);
                                      }
                                      dispatch_semaphore_signal(sem);
                                  }];
                              }];
#else
            op_err = [NSError errorWithDomain:VZErrorDomain code:VZErrorNotSupported userInfo:nil];
            dispatch_semaphore_signal(sem);
#endif
        } else {
            pthread_mutex_lock(&inst->statsLock);
            inst->state = SCRY_VM_BOOTING;
            pthread_mutex_unlock(&inst->statsLock);
            [inst.vm startWithCompletionHandler:^(NSError * _Nullable start_err) {
                op_err = start_err;
                if (start_err == nil) {
                    pthread_mutex_lock(&inst->statsLock);
                    inst->state = SCRY_VM_RUNNING;
                    pthread_mutex_unlock(&inst->statsLock);
                }
                dispatch_semaphore_signal(sem);
            }];
        }
    });
    if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)60 * NSEC_PER_SEC)) != 0) {
        set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_STATE_ERROR);
        set_str_err(err_msg, msg_cap, "timed out waiting for VM start completion");
        return false;
    }
    if (op_err != nil) {
        set_str_err(err_code, code_cap, "%s", map_vz_error_code(op_err, SCRY_VM_ERR_STATE_ERROR));
        set_str_err(
            err_msg,
            msg_cap,
            "%s",
            op_err.localizedDescription.UTF8String ?: "VM start failed"
        );
        return false;
    }
    return true;
}

json_t *scry_vm_manager_start(
    ScryVmManager *mgr,
    json_t *params,
    char *err_code,
    size_t code_cap,
    char *err_msg,
    size_t msg_cap
) {
    @autoreleasepool {
        (void)scry_vm_manager_reap(mgr);
        ScryVmManagerObj *m = (__bridge ScryVmManagerObj *)mgr;
        ScryVmHostInfo host;
        scry_vm_probe_host(m->stateDir, &host);

        if (!host.vz_supported) {
            set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_UNSUPPORTED);
            set_str_err(err_msg, msg_cap, "Virtualization.framework is not supported on this host");
            return NULL;
        }
        if (!host.entitlement_present) {
            set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_ENTITLEMENT);
            set_str_err(err_msg, msg_cap, "scry-vmd lacks com.apple.security.virtualization entitlement");
            return NULL;
        }

        ScryVmConfig cfg;
        memset(&cfg, 0, sizeof(cfg));
        const char *sid = param_str(params, "session_id", "");
        const char *golden_dir = param_str(params, "golden_dir", m->defaultGoldenDir);
        const char *snapshot_dir = param_str(params, "snapshot_dir", "");
        const char *req_glass_sock = param_str(params, "glass_socket", "");
        const char *req_evidence_dir = param_str(params, "evidence_dir", "");

        snprintf(cfg.session_id, sizeof(cfg.session_id), "%s", sid);
        snprintf(cfg.golden_dir, sizeof(cfg.golden_dir), "%s", golden_dir);
        snprintf(cfg.session_dir, sizeof(cfg.session_dir), "%s/sessions", m->stateDir);
        snprintf(cfg.snapshot_dir, sizeof(cfg.snapshot_dir), "%s", snapshot_dir);
        cfg.cpu_count = (uint32_t)param_u64(params, "cpu_count", SCRY_VM_DEFAULT_CPUS);
        cfg.memory_bytes = param_u64(params, "memory_bytes", SCRY_VM_DEFAULT_MEMORY_BYTES);
        cfg.display_width_px = (uint32_t)param_u64(params, "display_width_px", SCRY_VM_DEFAULT_DISPLAY_W);
        cfg.display_height_px = (uint32_t)param_u64(params, "display_height_px", SCRY_VM_DEFAULT_DISPLAY_H);
        cfg.display_ppi = (uint32_t)param_u64(params, "display_ppi", SCRY_VM_DEFAULT_DISPLAY_PPI);
        cfg.vsock_port = (uint32_t)param_u64(params, "vsock_port", SCRY_VM_DEFAULT_VSOCK_PORT);
        cfg.ttl_ms = param_u64(params, "ttl_ms", SCRY_DEFAULT_SESSION_TTL_MS);
        cfg.prefer_warm_restore = param_bool(params, "prefer_warm_restore", true);
        uint32_t vsock_timeout_ms = (uint32_t)param_u64(params, "vsock_timeout_ms", 5000u);
        pid_t host_session_pid = getpid();
        if (json_is_object(params)) {
            json_t *hpid_val = json_object_get(params, "host_session_pid");
            if (hpid_val != NULL) {
                if (!json_is_integer(hpid_val) || json_integer_value(hpid_val) <= 0 ||
                    json_integer_value(hpid_val) > (json_int_t)INT_MAX) {
                    set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_CONFIG_INVALID);
                    set_str_err(err_msg, msg_cap, "host_session_pid must be a positive integer");
                    return NULL;
                }
                host_session_pid = (pid_t)json_integer_value(hpid_val);
            }
        }

        char val_err[256];
        val_err[0] = '\0';
        if (scry_vm_validate_config(
                &cfg,
                host.min_cpus,
                host.max_cpus,
                host.min_memory_bytes,
                host.max_memory_bytes,
                val_err,
                sizeof(val_err)
            ) != 0) {
            set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_CONFIG_INVALID);
            set_str_err(err_msg, msg_cap, "%s", val_err);
            return NULL;
        }

        ScryVmInstance *inst = [[ScryVmInstance alloc] init];
        inst->config = cfg;
        inst->vsockConnectTimeoutMs = vsock_timeout_ms;
        inst->hostSessionPid = host_session_pid;

        pthread_mutex_lock(&m->lock);
        NSString *ns_sid = [NSString stringWithUTF8String:cfg.session_id];
        if (m.sessions[ns_sid] != nil) {
            pthread_mutex_unlock(&m->lock);
            set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_STATE_ERROR);
            set_str_err(err_msg, msg_cap, "session_id '%s' is already active", cfg.session_id);
            return NULL;
        }
        char slot_err[256];
        slot_err[0] = '\0';
        if (scry_vm_slots_acquire(&m->slots, cfg.session_id, &inst->slotIndex, slot_err, sizeof(slot_err)) != 0) {
            pthread_mutex_unlock(&m->lock);
            set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_CONCURRENCY_LIMIT);
            set_str_err(err_msg, msg_cap, "%s", slot_err);
            return NULL;
        }
        inst->slotAcquired = true;

        const char *warm_src_dir = cfg.snapshot_dir[0] ? cfg.snapshot_dir : cfg.golden_dir;
        bool try_warm = false;
        if (cfg.prefer_warm_restore) {
            ScryVmGoldenReport warm_rep;
            scry_vm_probe_golden(warm_src_dir, &host, &cfg, &warm_rep);
            if (warm_rep.warm_compatible && warm_rep.has_disk && warm_rep.has_aux && warm_rep.has_hardware_model) {
                bool duplicate_mid = false;
                for (NSString *k in m.sessions) {
                    ScryVmInstance *other = m.sessions[k];
                    if (other->machineIdSha256[0] != '\0' &&
                        strcmp(other->machineIdSha256, warm_rep.machine_id_sha256) == 0) {
                        duplicate_mid = true;
                        break;
                    }
                }
                if (duplicate_mid) {
                    snprintf(
                        inst->fallbackReason,
                        sizeof(inst->fallbackReason),
                        "snapshot machine_id already active in another VM; falling back to cold boot"
                    );
                } else {
                    try_warm = true;
                }
            } else {
                snprintf(
                    inst->fallbackReason,
                    sizeof(inst->fallbackReason),
                    "%s",
                    warm_rep.warm_reason[0] ? warm_rep.warm_reason : "warm snapshot unavailable"
                );
            }
        } else {
            snprintf(inst->fallbackReason, sizeof(inst->fallbackReason), "prefer_warm_restore=false");
        }
        pthread_mutex_unlock(&m->lock);

        char clone_err[256];
        clone_err[0] = '\0';
        bool started = false;
        bool used_warm = false;

        if (try_warm) {
            if (scry_vm_clone_session_storage(
                    warm_src_dir,
                    cfg.session_dir,
                    cfg.session_id,
                    true,
                    inst->clonedDir,
                    sizeof(inst->clonedDir),
                    clone_err,
                    sizeof(clone_err)
                ) == 0) {
                inst->storageCloned = true;
                char vz_code[64] = {0};
                char vz_msg[256] = {0};
                VZVirtualMachineConfiguration *vz_cfg = build_vz_configuration(
                    &cfg,
                    inst->clonedDir,
                    true,
                    inst->hardwareModelSha256,
                    inst->machineIdSha256,
                    vz_code,
                    sizeof(vz_code),
                    vz_msg,
                    sizeof(vz_msg)
                );
                if (vz_cfg != nil) {
                    char qname[160];
                    snprintf(qname, sizeof(qname), "com.scry.vm.%s", cfg.session_id);
                    inst.vmQueue = dispatch_queue_create(qname, DISPATCH_QUEUE_SERIAL);
                    inst.delegate = [[ScryVmDelegate alloc] init];
                    inst.delegate.owner = inst;
                    inst.vm = [[VZVirtualMachine alloc] initWithConfiguration:vz_cfg queue:inst.vmQueue];
                    inst.vm.delegate = inst.delegate;

                    char save_path[SCRY_MAX_PATH];
                    snprintf(save_path, sizeof(save_path), "%s/%s", inst->clonedDir, SCRY_VM_FILE_WARM_STATE);
                    if (run_vm_start_sync(inst, true, save_path, vz_code, sizeof(vz_code), vz_msg, sizeof(vz_msg))) {
                        started = true;
                        used_warm = true;
                    } else {
                        __block bool warm_stopped = false;
                        if (inst.vm != nil && inst.vmQueue != nil) {
                            __block bool need_force = false;
                            dispatch_semaphore_t st_sem = dispatch_semaphore_create(0);
                            dispatch_async(inst.vmQueue, ^{
                                VZVirtualMachineState cur = inst.vm.state;
                                if (cur == VZVirtualMachineStateStopped || cur == VZVirtualMachineStateError) {
                                    warm_stopped = true;
                                } else {
                                    need_force = true;
                                }
                                dispatch_semaphore_signal(st_sem);
                            });
                            if (dispatch_semaphore_wait(st_sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)5 * NSEC_PER_SEC)) == 0 &&
                                need_force) {
                                dispatch_semaphore_t f_sem = dispatch_semaphore_create(0);
                                __block NSError *f_err = nil;
                                dispatch_async(inst.vmQueue, ^{
                                    if (inst.vm.canStop) {
                                        [inst.vm stopWithCompletionHandler:^(NSError * _Nullable err) {
                                            f_err = err;
                                            dispatch_semaphore_signal(f_sem);
                                        }];
                                    } else {
                                        dispatch_semaphore_signal(f_sem);
                                    }
                                });
                                if (dispatch_semaphore_wait(f_sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)5 * NSEC_PER_SEC)) == 0 &&
                                    f_err == nil) {
                                    dispatch_semaphore_t v_sem = dispatch_semaphore_create(0);
                                    dispatch_async(inst.vmQueue, ^{
                                        VZVirtualMachineState cur = inst.vm.state;
                                        warm_stopped = (cur == VZVirtualMachineStateStopped || cur == VZVirtualMachineStateError);
                                        dispatch_semaphore_signal(v_sem);
                                    });
                                    (void)dispatch_semaphore_wait(v_sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)5 * NSEC_PER_SEC));
                                }
                            }
                        }
                        if (!warm_stopped) {
                            pthread_mutex_lock(&inst->statsLock);
                            inst->state = SCRY_VM_CRASHED;
                            pthread_mutex_unlock(&inst->statsLock);
                            pthread_mutex_lock(&m->lock);
                            m.sessions[ns_sid] = inst;
                            pthread_mutex_unlock(&m->lock);
                            set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_STATE_ERROR);
                            set_str_err(
                                err_msg,
                                msg_cap,
                                "warm restore failed (%s) and VM did not reach terminal state; session retained for retry stop",
                                vz_msg
                            );
                            return NULL;
                        }
                        inst.vm.delegate = nil;
                        inst.vm = nil;
                        inst.delegate = nil;
                        inst.vmQueue = nil;
                        snprintf(
                            inst->fallbackReason,
                            sizeof(inst->fallbackReason),
                            "warm restore failed (%s); falling back to cold boot",
                            vz_msg
                        );
                    }
                } else {
                    snprintf(
                        inst->fallbackReason,
                        sizeof(inst->fallbackReason),
                        "warm config rejected (%s); falling back to cold boot",
                        vz_msg
                    );
                }
                if (!started) {
                    (void)scry_vm_cleanup_session_storage(inst->clonedDir);
                    inst->storageCloned = false;
                    inst->clonedDir[0] = '\0';
                }
            } else {
                snprintf(
                    inst->fallbackReason,
                    sizeof(inst->fallbackReason),
                    "warm clone failed (%s); falling back to cold boot",
                    clone_err
                );
            }
        }

        if (!started) {
            if (!is_dir_path(cfg.golden_dir)) {
                (void)scry_vm_slots_release(&m->slots, cfg.session_id);
                inst->slotAcquired = false;
                set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_IMAGE_MISSING);
                set_str_err(err_msg, msg_cap, "golden_dir '%s' does not exist", cfg.golden_dir);
                return NULL;
            }
            if (scry_vm_clone_session_storage(
                    cfg.golden_dir,
                    cfg.session_dir,
                    cfg.session_id,
                    false,
                    inst->clonedDir,
                    sizeof(inst->clonedDir),
                    clone_err,
                    sizeof(clone_err)
                ) != 0) {
                (void)scry_vm_slots_release(&m->slots, cfg.session_id);
                inst->slotAcquired = false;
                set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_CLONE_FAILED);
                set_str_err(err_msg, msg_cap, "%s", clone_err);
                return NULL;
            }
            inst->storageCloned = true;

            VZVirtualMachineConfiguration *vz_cfg = build_vz_configuration(
                &cfg,
                inst->clonedDir,
                false,
                inst->hardwareModelSha256,
                inst->machineIdSha256,
                err_code,
                code_cap,
                err_msg,
                msg_cap
            );
            if (vz_cfg == nil) {
                (void)stop_instance_locked_resources(m, inst, 0, NULL, 0, NULL, 0);
                return NULL;
            }

            char qname[160];
            snprintf(qname, sizeof(qname), "com.scry.vm.%s", cfg.session_id);
            inst.vmQueue = dispatch_queue_create(qname, DISPATCH_QUEUE_SERIAL);
            inst.delegate = [[ScryVmDelegate alloc] init];
            inst.delegate.owner = inst;
            inst.vm = [[VZVirtualMachine alloc] initWithConfiguration:vz_cfg queue:inst.vmQueue];
            inst.vm.delegate = inst.delegate;

            if (!run_vm_start_sync(inst, false, NULL, err_code, code_cap, err_msg, msg_cap)) {
                if (!stop_instance_locked_resources(m, inst, 0, NULL, 0, NULL, 0)) {
                    pthread_mutex_lock(&m->lock);
                    m.sessions[ns_sid] = inst;
                    pthread_mutex_unlock(&m->lock);
                }
                return NULL;
            }
        }

        snprintf(inst->bootMode, sizeof(inst->bootMode), "%s", used_warm ? "warm_restore" : "cold_boot");
        if (used_warm) {
            inst->fallbackReason[0] = '\0';
        }
        if (req_evidence_dir && req_evidence_dir[0] != '\0') {
            snprintf(inst->evidenceDir, sizeof(inst->evidenceDir), "%s", req_evidence_dir);
        } else {
            snprintf(inst->evidenceDir, sizeof(inst->evidenceDir), "%s/evidence", inst->clonedDir);
        }
        (void)scry_vm_mkdir_p(inst->evidenceDir, 0700);

        char bridge_err[256];
        bridge_err[0] = '\0';
        if (!start_bridge_for_instance(inst, req_glass_sock, bridge_err, sizeof(bridge_err))) {
            if (!stop_instance_locked_resources(m, inst, 1000u, NULL, 0, NULL, 0)) {
                pthread_mutex_lock(&m->lock);
                m.sessions[ns_sid] = inst;
                pthread_mutex_unlock(&m->lock);
            }
            set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_VSOCK_ERROR);
            set_str_err(err_msg, msg_cap, "%s", bridge_err);
            return NULL;
        }

        __atomic_store_n(&inst->lastActivityNs, scry_vm_monotonic_ns(), __ATOMIC_RELAXED);
        pthread_mutex_lock(&m->lock);
        m.sessions[ns_sid] = inst;
        pthread_mutex_unlock(&m->lock);

        return instance_to_json(inst);
    }
}

static bool check_snapshot_target_safe(
    const char *target_dir,
    bool *exists_out,
    char *err_code,
    size_t code_cap,
    char *err_msg,
    size_t msg_cap
) {
    if (exists_out) {
        *exists_out = false;
    }
    struct stat existing_st;
    if (lstat(target_dir, &existing_st) != 0) {
        if (errno == ENOENT) {
            return true;
        }
        set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_STATE_ERROR);
        set_str_err(err_msg, msg_cap, "cannot inspect snapshot destination %s: %s", target_dir, strerror(errno));
        return false;
    }
    if (exists_out) {
        *exists_out = true;
    }
    if (!S_ISDIR(existing_st.st_mode)) {
        set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_STATE_ERROR);
        set_str_err(err_msg, msg_cap, "refusing to overwrite unmanaged snapshot destination: %s", target_dir);
        return false;
    }
    char marker_path[SCRY_MAX_PATH];
    int mn = snprintf(marker_path, sizeof(marker_path), "%s/%s", target_dir, SCRY_VM_SNAPSHOT_MARKER);
    struct stat marker_st;
    if (mn < 0 || (size_t)mn >= sizeof(marker_path) ||
        lstat(marker_path, &marker_st) != 0 || !S_ISREG(marker_st.st_mode)) {
        set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_STATE_ERROR);
        set_str_err(err_msg, msg_cap, "refusing to overwrite unmanaged snapshot destination: %s", target_dir);
        return false;
    }
    return true;
}

json_t *scry_vm_manager_save_state(
    ScryVmManager *mgr,
    json_t *params,
    char *err_code,
    size_t code_cap,
    char *err_msg,
    size_t msg_cap
) {
    @autoreleasepool {
#if !defined(__arm64__)
        (void)mgr;
        (void)params;
        set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_UNSUPPORTED);
        set_str_err(err_msg, msg_cap, "saveMachineStateToURL requires Apple Silicon (arm64)");
        return NULL;
#else
        ScryVmManagerObj *m = (__bridge ScryVmManagerObj *)mgr;
        const char *sid = param_str(params, "session_id", "");
        if (!scry_vm_is_safe_session_id(sid)) {
            set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_CONFIG_INVALID);
            set_str_err(err_msg, msg_cap, "valid session_id is required");
            return NULL;
        }

        pthread_mutex_lock(&m->lock);
        ScryVmInstance *inst = m.sessions[[NSString stringWithUTF8String:sid]];
        pthread_mutex_unlock(&m->lock);
        if (inst == nil) {
            set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_NOT_FOUND);
            set_str_err(err_msg, msg_cap, "VM session '%s' not found", sid);
            return NULL;
        }
        __atomic_store_n(&inst->lastActivityNs, scry_vm_monotonic_ns(), __ATOMIC_RELAXED);

        pthread_mutex_lock(&inst->statsLock);
        ScryVmState cur_state = inst->state;
        pthread_mutex_unlock(&inst->statsLock);
        if (cur_state != SCRY_VM_RUNNING) {
            set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_STATE_ERROR);
            set_str_err(
                err_msg,
                msg_cap,
                "vm.save_state requires running VM, got state=%s",
                scry_vm_state_name(cur_state)
            );
            return NULL;
        }

        char target_dir[SCRY_MAX_PATH];
        const char *req_snap = param_str(params, "snapshot_dir", "");
        if (req_snap && req_snap[0] != '\0') {
            snprintf(target_dir, sizeof(target_dir), "%s", req_snap);
        } else if (inst->config.snapshot_dir[0] != '\0') {
            snprintf(target_dir, sizeof(target_dir), "%s", inst->config.snapshot_dir);
        } else {
            snprintf(target_dir, sizeof(target_dir), "%s/snapshots/%s", m->stateDir, sid);
        }
        size_t tlen = strlen(target_dir);
        while (tlen > 1 && target_dir[tlen - 1] == '/') {
            target_dir[--tlen] = '\0';
        }

        char snapshots_root[SCRY_MAX_PATH];
        snprintf(snapshots_root, sizeof(snapshots_root), "%s", target_dir);
        char *slash = strrchr(snapshots_root, '/');
        if (!slash || slash == snapshots_root) {
            set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_CONFIG_INVALID);
            set_str_err(err_msg, msg_cap, "snapshot_dir must have a parent directory");
            return NULL;
        }
        *slash = '\0';
        if (!check_snapshot_target_safe(target_dir, NULL, err_code, code_cap, err_msg, msg_cap)) {
            return NULL;
        }
        if (scry_vm_mkdir_p(snapshots_root, 0700) != 0) {
            set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_CLONE_FAILED);
            set_str_err(err_msg, msg_cap, "cannot create snapshot parent dir %s", snapshots_root);
            return NULL;
        }

        char staging_dir[SCRY_MAX_PATH];
        int sn = snprintf(staging_dir, sizeof(staging_dir), "%s/.staging-%s-XXXXXX", snapshots_root, sid);
        if (sn < 0 || (size_t)sn >= sizeof(staging_dir) || !mkdtemp(staging_dir)) {
            set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_CLONE_FAILED);
            set_str_err(err_msg, msg_cap, "failed to create staging snapshot directory");
            return NULL;
        }

        ScryVmHostInfo host;
        scry_vm_probe_host(m->stateDir, &host);

        NSString *staging_str = [NSString stringWithUTF8String:staging_dir];
        __block bool ok = true;
        __block NSString *step_code = nil;
        __block NSString *step_msg = nil;
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);

        dispatch_async(inst.vmQueue, ^{
            if (inst.vm == nil || inst.vm.state != VZVirtualMachineStateRunning) {
                ok = false;
                step_code = [NSString stringWithUTF8String:SCRY_VM_ERR_STATE_ERROR];
                step_msg = @"VM is not running";
                dispatch_semaphore_signal(sem);
                return;
            }
            pthread_mutex_lock(&inst->statsLock);
            inst->state = SCRY_VM_PAUSING;
            pthread_mutex_unlock(&inst->statsLock);

            [inst.vm pauseWithCompletionHandler:^(NSError * _Nullable pause_err) {
                if (pause_err != nil) {
                    ok = false;
                    step_code = [NSString stringWithUTF8String:map_vz_error_code(pause_err, SCRY_VM_ERR_STATE_ERROR)];
                    step_msg = [NSString stringWithFormat:@"pause failed: %@", pause_err.localizedDescription ?: @"unknown"];
                    pthread_mutex_lock(&inst->statsLock);
                    inst->state = SCRY_VM_RUNNING;
                    pthread_mutex_unlock(&inst->statsLock);
                    dispatch_semaphore_signal(sem);
                    return;
                }
                pthread_mutex_lock(&inst->statsLock);
                inst->state = SCRY_VM_SAVING;
                pthread_mutex_unlock(&inst->statsLock);

                const char *staging_c = staging_str.UTF8String;
                char save_path[SCRY_MAX_PATH];
                snprintf(save_path, sizeof(save_path), "%s/%s", staging_c, SCRY_VM_FILE_WARM_STATE);
                NSURL *save_url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:save_path]];

                [inst.vm saveMachineStateToURL:save_url
                             completionHandler:^(NSError * _Nullable save_err) {
                                 if (save_err != nil) {
                                     ok = false;
                                     step_code = [NSString stringWithUTF8String:map_vz_error_code(save_err, SCRY_VM_ERR_STATE_ERROR)];
                                     step_msg = [NSString
                                         stringWithFormat:@"saveMachineStateToURL failed: %@",
                                                          save_err.localizedDescription ?: @"unknown"];
                                 } else {
                                     static const char *const k_snap_files[] = {
                                         SCRY_VM_FILE_DISK,
                                         SCRY_VM_FILE_AUX,
                                         SCRY_VM_FILE_HW_MODEL,
                                         SCRY_VM_FILE_MACHINE_ID,
                                     };
                                     for (size_t i = 0; i < sizeof(k_snap_files) / sizeof(k_snap_files[0]); i++) {
                                         char src[SCRY_MAX_PATH];
                                         char cerr[256] = {0};
                                         snprintf(src, sizeof(src), "%s/%s", inst->clonedDir, k_snap_files[i]);
                                         if (scry_vm_clone_single_regular_file(
                                                 src,
                                                 staging_c,
                                                 k_snap_files[i],
                                                 cerr,
                                                 sizeof(cerr)
                                             ) != 0) {
                                             ok = false;
                                             step_code = [NSString stringWithUTF8String:SCRY_VM_ERR_CLONE_FAILED];
                                             step_msg = [NSString stringWithUTF8String:cerr];
                                             break;
                                         }
                                     }
                                 }

                                 if (ok) {
                                     ScryVmWarmMeta meta;
                                     memset(&meta, 0, sizeof(meta));
                                     snprintf(meta.host_uuid, sizeof(meta.host_uuid), "%s", host.host_uuid);
                                     snprintf(meta.macos_build, sizeof(meta.macos_build), "%s", host.macos_build);
                                     snprintf(
                                         meta.hardware_model_sha256,
                                         sizeof(meta.hardware_model_sha256),
                                         "%s",
                                         inst->hardwareModelSha256
                                     );
                                     snprintf(
                                         meta.machine_id_sha256,
                                         sizeof(meta.machine_id_sha256),
                                         "%s",
                                         inst->machineIdSha256
                                     );
                                     meta.cpu_count = inst->config.cpu_count;
                                     meta.memory_bytes = inst->config.memory_bytes;
                                     meta.display_width_px = inst->config.display_width_px;
                                     meta.display_height_px = inst->config.display_height_px;
                                     meta.display_ppi = inst->config.display_ppi;
                                     meta.saved_unix_s = (uint64_t)time(NULL);

                                     char meta_path[SCRY_MAX_PATH];
                                     snprintf(meta_path, sizeof(meta_path), "%s/%s", staging_c, SCRY_VM_FILE_WARM_META);
                                     if (scry_vm_warm_meta_write(&meta, meta_path) != 0) {
                                         ok = false;
                                         step_code = [NSString stringWithUTF8String:SCRY_VM_ERR_STATE_ERROR];
                                         step_msg = @"failed to write warm_meta.json";
                                     }
                                 }

                                 [inst.vm resumeWithCompletionHandler:^(NSError * _Nullable resume_err) {
                                     pthread_mutex_lock(&inst->statsLock);
                                     if (resume_err == nil) {
                                         inst->state = SCRY_VM_RUNNING;
                                     } else {
                                         inst->state = SCRY_VM_PAUSED;
                                         if (ok) {
                                             ok = false;
                                             step_code = [NSString
                                                 stringWithUTF8String:map_vz_error_code(resume_err, SCRY_VM_ERR_STATE_ERROR)];
                                             step_msg = [NSString
                                                 stringWithFormat:@"resume after save failed: %@",
                                                                  resume_err.localizedDescription ?: @"unknown"];
                                         }
                                     }
                                     pthread_mutex_unlock(&inst->statsLock);
                                     dispatch_semaphore_signal(sem);
                                 }];
                             }];
            }];
        });

        if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)120 * NSEC_PER_SEC)) != 0) {
            (void)scry_vm_remove_tree_unchecked(staging_dir);
            set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_STATE_ERROR);
            set_str_err(err_msg, msg_cap, "timed out saving VM state");
            return NULL;
        }

        if (!ok) {
            (void)scry_vm_remove_tree_unchecked(staging_dir);
            set_str_err(err_code, code_cap, "%s", step_code ? step_code.UTF8String : SCRY_VM_ERR_STATE_ERROR);
            set_str_err(err_msg, msg_cap, "%s", step_msg ? step_msg.UTF8String : "save state failed");
            return NULL;
        }

        char marker_path[SCRY_MAX_PATH];
        int mn = snprintf(marker_path, sizeof(marker_path), "%s/%s", staging_dir, SCRY_VM_SNAPSHOT_MARKER);
        static const char k_snap_marker_body[] = "scry-vm-snapshot\n";
        if (mn < 0 || (size_t)mn >= sizeof(marker_path) ||
            scry_vm_atomic_write_file(marker_path, k_snap_marker_body, sizeof(k_snap_marker_body) - 1u, 0600) != 0) {
            (void)scry_vm_remove_tree_unchecked(staging_dir);
            set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_STATE_ERROR);
            set_str_err(err_msg, msg_cap, "failed to write snapshot ownership marker");
            return NULL;
        }

        bool target_exists = false;
        if (!check_snapshot_target_safe(target_dir, &target_exists, err_code, code_cap, err_msg, msg_cap)) {
            (void)scry_vm_remove_tree_unchecked(staging_dir);
            return NULL;
        }

        if (target_exists) {
            if (renamex_np(staging_dir, target_dir, RENAME_SWAP) != 0) {
                int saved = errno;
                (void)scry_vm_remove_tree_unchecked(staging_dir);
                set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_STATE_ERROR);
                set_str_err(err_msg, msg_cap, "atomic snapshot swap failed: %s", strerror(saved));
                return NULL;
            }
            (void)scry_vm_remove_tree_unchecked(staging_dir);
        } else {
            if (renamex_np(staging_dir, target_dir, RENAME_EXCL) != 0) {
                int saved = errno;
                (void)scry_vm_remove_tree_unchecked(staging_dir);
                set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_STATE_ERROR);
                set_str_err(err_msg, msg_cap, "atomic snapshot install failed: %s", strerror(saved));
                return NULL;
            }
        }
        __atomic_store_n(&inst->lastActivityNs, scry_vm_monotonic_ns(), __ATOMIC_RELAXED);

        return json_pack(
            "{s:s, s:s, s:s, s:s, s:s}",
            "session_id",
            sid,
            "state",
            scry_vm_state_name(SCRY_VM_RUNNING),
            "snapshot_dir",
            target_dir,
            "hardware_model_sha256",
            inst->hardwareModelSha256,
            "machine_id_sha256",
            inst->machineIdSha256
        );
#endif
    }
}

json_t *scry_vm_manager_stop(
    ScryVmManager *mgr,
    json_t *params,
    char *err_code,
    size_t code_cap,
    char *err_msg,
    size_t msg_cap
) {
    @autoreleasepool {
        ScryVmManagerObj *m = (__bridge ScryVmManagerObj *)mgr;
        const char *sid = param_str(params, "session_id", "");
        if (!scry_vm_is_safe_session_id(sid)) {
            set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_CONFIG_INVALID);
            set_str_err(err_msg, msg_cap, "valid session_id is required");
            return NULL;
        }
        uint32_t graceful_ms = (uint32_t)param_u64(params, "graceful_timeout_ms", 3000u);

        NSString *ns_sid = [NSString stringWithUTF8String:sid];
        pthread_mutex_lock(&m->lock);
        ScryVmInstance *inst = m.sessions[ns_sid];
        if (inst == nil) {
            pthread_mutex_unlock(&m->lock);
            set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_NOT_FOUND);
            set_str_err(err_msg, msg_cap, "VM session '%s' not found", sid);
            return NULL;
        }
        if (inst->stopInProgress) {
            pthread_mutex_unlock(&m->lock);
            set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_STATE_ERROR);
            set_str_err(err_msg, msg_cap, "VM session '%s' stop already in progress", sid);
            return NULL;
        }
        pthread_mutex_lock(&inst->statsLock);
        ScryVmState prev_state = inst->state;
        inst->state = SCRY_VM_STOPPING;
        pthread_mutex_unlock(&inst->statsLock);
        inst->stopInProgress = true;
        pthread_mutex_unlock(&m->lock);

        bool stopped = stop_instance_locked_resources(
            m,
            inst,
            graceful_ms,
            err_code,
            code_cap,
            err_msg,
            msg_cap
        );
        pthread_mutex_lock(&m->lock);
        inst->stopInProgress = false;
        if (stopped) {
            [m.sessions removeObjectForKey:ns_sid];
            pthread_mutex_unlock(&m->lock);
            return instance_to_json(inst);
        }
        pthread_mutex_lock(&inst->statsLock);
        if (inst->state == SCRY_VM_STOPPING) {
            inst->state = prev_state;
        }
        pthread_mutex_unlock(&inst->statsLock);
        pthread_mutex_unlock(&m->lock);
        return NULL;
    }
}

json_t *scry_vm_manager_status(
    ScryVmManager *mgr,
    json_t *params,
    char *err_code,
    size_t code_cap,
    char *err_msg,
    size_t msg_cap
) {
    @autoreleasepool {
        (void)scry_vm_manager_reap(mgr);
        ScryVmManagerObj *m = (__bridge ScryVmManagerObj *)mgr;
        const char *sid = param_str(params, "session_id", "");
        if (!scry_vm_is_safe_session_id(sid)) {
            set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_CONFIG_INVALID);
            set_str_err(err_msg, msg_cap, "valid session_id is required");
            return NULL;
        }
        pthread_mutex_lock(&m->lock);
        ScryVmInstance *inst = m.sessions[[NSString stringWithUTF8String:sid]];
        pthread_mutex_unlock(&m->lock);
        if (inst == nil) {
            set_str_err(err_code, code_cap, "%s", SCRY_VM_ERR_NOT_FOUND);
            set_str_err(err_msg, msg_cap, "VM session '%s' not found", sid);
            return NULL;
        }
        __atomic_store_n(&inst->lastActivityNs, scry_vm_monotonic_ns(), __ATOMIC_RELAXED);
        return instance_to_json(inst);
    }
}
