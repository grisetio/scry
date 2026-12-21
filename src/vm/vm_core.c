#include "vm_internal.h"

#include <CommonCrypto/CommonDigest.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/clonefile.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static void set_err(char *buf, size_t cap, const char *fmt, ...) {
    if (!buf || cap == 0) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, cap, fmt, ap);
    va_end(ap);
}

uint64_t scry_vm_monotonic_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

const char *scry_vm_state_name(ScryVmState state) {
    switch (state) {
        case SCRY_VM_STOPPED:
            return "stopped";
        case SCRY_VM_BOOTING:
            return "booting";
        case SCRY_VM_RESTORING:
            return "restoring";
        case SCRY_VM_RUNNING:
            return "running";
        case SCRY_VM_PAUSING:
            return "pausing";
        case SCRY_VM_PAUSED:
            return "paused";
        case SCRY_VM_SAVING:
            return "saving";
        case SCRY_VM_STOPPING:
            return "stopping";
        case SCRY_VM_CRASHED:
            return "crashed";
    }
    return "unknown";
}

bool scry_vm_is_safe_session_id(const char *session_id) {
    if (!session_id || session_id[0] == '\0' || session_id[0] == '.') {
        return false;
    }
    size_t len = strlen(session_id);
    if (len == 0 || len >= SCRY_MAX_ID) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)session_id[i];
        bool ok = isalnum(c) || c == '-' || c == '_' || c == '.';
        if (!ok) {
            return false;
        }
        if (c == '.' && i + 1 < len && session_id[i + 1] == '.') {
            return false;
        }
    }
    return true;
}

int scry_vm_mkdir_p(const char *path, mode_t mode) {
    if (!path || path[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    char tmp[SCRY_MAX_PATH];
    size_t len = strlen(path);
    if (len >= sizeof(tmp)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(tmp, path, len + 1);
    while (len > 1 && tmp[len - 1] == '/') {
        tmp[len - 1] = '\0';
        len--;
    }
    for (char *p = tmp + 1; *p != '\0'; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
                return -1;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
        return -1;
    }
    struct stat st;
    if (stat(tmp, &st) != 0 || !S_ISDIR(st.st_mode)) {
        errno = ENOTDIR;
        return -1;
    }
    return 0;
}

int scry_vm_sha256_bytes_hex(const void *data, size_t len, char out_hex[65]) {
    if (!out_hex || (!data && len > 0)) {
        errno = EINVAL;
        return -1;
    }
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    const uint8_t *ptr = (const uint8_t *)data;
    size_t rem = len;
    while (rem > 0) {
        CC_LONG chunk = rem > (size_t)UINT32_MAX ? UINT32_MAX : (CC_LONG)rem;
        CC_SHA256_Update(&ctx, ptr, chunk);
        ptr += chunk;
        rem -= (size_t)chunk;
    }
    CC_SHA256_Final(digest, &ctx);
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) {
        out_hex[i * 2] = hex[(digest[i] >> 4) & 0x0Fu];
        out_hex[i * 2 + 1] = hex[digest[i] & 0x0Fu];
    }
    out_hex[64] = '\0';
    return 0;
}

int scry_vm_sha256_file_hex(const char *path, char out_hex[65]) {
    if (!path || !out_hex) {
        errno = EINVAL;
        return -1;
    }
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        int saved = (errno != 0) ? errno : EINVAL;
        close(fd);
        errno = saved;
        return -1;
    }
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    uint8_t buf[16384];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            int saved = errno;
            close(fd);
            errno = saved;
            return -1;
        }
        if (n == 0) {
            break;
        }
        CC_SHA256_Update(&ctx, buf, (CC_LONG)n);
    }
    close(fd);
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(digest, &ctx);
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) {
        out_hex[i * 2] = hex[(digest[i] >> 4) & 0x0Fu];
        out_hex[i * 2 + 1] = hex[digest[i] & 0x0Fu];
    }
    out_hex[64] = '\0';
    return 0;
}

int scry_vm_atomic_write_file(const char *path, const void *data, size_t len, mode_t mode) {
    if (!path || path[0] == '\0' || (!data && len > 0)) {
        errno = EINVAL;
        return -1;
    }
    char dir[SCRY_MAX_PATH];
    size_t plen = strlen(path);
    if (plen >= sizeof(dir)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(dir, path, plen + 1);
    char *slash = strrchr(dir, '/');
    if (slash && slash != dir) {
        *slash = '\0';
        if (scry_vm_mkdir_p(dir, 0700) != 0) {
            return -1;
        }
    }
    char tmp_path[SCRY_MAX_PATH];
    int tn = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.XXXXXX", path);
    if (tn < 0 || (size_t)tn >= sizeof(tmp_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    int fd = mkstemp(tmp_path);
    if (fd < 0) {
        return -1;
    }
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (fchmod(fd, mode) != 0) {
        int saved = errno;
        close(fd);
        unlink(tmp_path);
        errno = saved;
        return -1;
    }
    const uint8_t *bytes = (const uint8_t *)data;
    size_t written = 0;
    while (written < len) {
        ssize_t n = write(fd, bytes + written, len - written);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            int saved = errno;
            close(fd);
            unlink(tmp_path);
            errno = saved;
            return -1;
        }
        written += (size_t)n;
    }
    if (fsync(fd) != 0) {
        int saved = errno;
        close(fd);
        unlink(tmp_path);
        errno = saved;
        return -1;
    }
    if (close(fd) != 0) {
        int saved = errno;
        unlink(tmp_path);
        errno = saved;
        return -1;
    }
    if (rename(tmp_path, path) != 0) {
        int saved = errno;
        unlink(tmp_path);
        errno = saved;
        return -1;
    }
    return 0;
}

int scry_vm_validate_config(
    const ScryVmConfig *cfg,
    uint32_t host_min_cpus,
    uint32_t host_max_cpus,
    uint64_t host_min_mem,
    uint64_t host_max_mem,
    char *err_out,
    size_t err_cap
) {
    if (!cfg) {
        set_err(err_out, err_cap, "config is null");
        return -1;
    }
    if (!scry_vm_is_safe_session_id(cfg->session_id)) {
        set_err(err_out, err_cap, "invalid session_id: must be non-empty, use [A-Za-z0-9._-], no leading dot or '..'");
        return -1;
    }
    if (cfg->golden_dir[0] == '\0') {
        set_err(err_out, err_cap, "golden_dir must not be empty");
        return -1;
    }
    if (cfg->session_dir[0] == '\0') {
        set_err(err_out, err_cap, "session_dir must not be empty");
        return -1;
    }
    uint32_t min_cpus = host_min_cpus > SCRY_VM_MIN_CPUS ? host_min_cpus : SCRY_VM_MIN_CPUS;
    if (host_max_cpus < min_cpus) {
        set_err(err_out, err_cap, "host CPU bounds invalid: max=%u < min=%u", host_max_cpus, min_cpus);
        return -1;
    }
    if (cfg->cpu_count < min_cpus || cfg->cpu_count > host_max_cpus) {
        set_err(err_out, err_cap, "cpu_count=%u out of range [%u, %u]", cfg->cpu_count, min_cpus, host_max_cpus);
        return -1;
    }
    uint64_t min_mem = host_min_mem > SCRY_VM_MIN_MEMORY_BYTES ? host_min_mem : SCRY_VM_MIN_MEMORY_BYTES;
    if (host_max_mem < min_mem) {
        set_err(
            err_out,
            err_cap,
            "host memory bounds invalid: max=%llu < min=%llu",
            (unsigned long long)host_max_mem,
            (unsigned long long)min_mem
        );
        return -1;
    }
    if (cfg->memory_bytes < min_mem || cfg->memory_bytes > host_max_mem) {
        set_err(
            err_out,
            err_cap,
            "memory_bytes=%llu out of range [%llu, %llu]",
            (unsigned long long)cfg->memory_bytes,
            (unsigned long long)min_mem,
            (unsigned long long)host_max_mem
        );
        return -1;
    }
    if ((cfg->memory_bytes % SCRY_VM_MEMORY_ALIGN_BYTES) != 0) {
        set_err(
            err_out,
            err_cap,
            "memory_bytes=%llu must be aligned to %llu bytes (1 MiB)",
            (unsigned long long)cfg->memory_bytes,
            (unsigned long long)SCRY_VM_MEMORY_ALIGN_BYTES
        );
        return -1;
    }
    if (cfg->display_width_px < SCRY_VM_DISPLAY_MIN_W || cfg->display_width_px > SCRY_VM_DISPLAY_MAX_W) {
        set_err(
            err_out,
            err_cap,
            "display_width_px=%u out of range [%u, %u]",
            cfg->display_width_px,
            SCRY_VM_DISPLAY_MIN_W,
            SCRY_VM_DISPLAY_MAX_W
        );
        return -1;
    }
    if (cfg->display_height_px < SCRY_VM_DISPLAY_MIN_H || cfg->display_height_px > SCRY_VM_DISPLAY_MAX_H) {
        set_err(
            err_out,
            err_cap,
            "display_height_px=%u out of range [%u, %u]",
            cfg->display_height_px,
            SCRY_VM_DISPLAY_MIN_H,
            SCRY_VM_DISPLAY_MAX_H
        );
        return -1;
    }
    if (cfg->display_ppi < SCRY_VM_DISPLAY_MIN_PPI || cfg->display_ppi > SCRY_VM_DISPLAY_MAX_PPI) {
        set_err(
            err_out,
            err_cap,
            "display_ppi=%u out of range [%u, %u]",
            cfg->display_ppi,
            SCRY_VM_DISPLAY_MIN_PPI,
            SCRY_VM_DISPLAY_MAX_PPI
        );
        return -1;
    }
    if (cfg->vsock_port == 0) {
        set_err(err_out, err_cap, "vsock_port must be > 0");
        return -1;
    }
    if (err_out && err_cap > 0) {
        err_out[0] = '\0';
    }
    return 0;
}

static int format_slot_lock_path(const char *state_dir, uint32_t slot_index, char *out, size_t out_cap) {
    int n = snprintf(out, out_cap, "%s/slots/slot-%u.lock", state_dir, slot_index);
    if (n < 0 || (size_t)n >= out_cap) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

int scry_vm_slots_init(ScryVmSlotTable *table, const char *state_dir) {
    if (!table || !state_dir || state_dir[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    memset(table, 0, sizeof(*table));
    for (uint32_t i = 0; i < SCRY_VM_MAX_CONCURRENT_MACOS; i++) {
        table->slot_fds[i] = -1;
        table->slot_held[i] = false;
    }
    int sn = snprintf(table->state_dir, sizeof(table->state_dir), "%s", state_dir);
    if (sn < 0 || (size_t)sn >= sizeof(table->state_dir)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    char slots_dir[SCRY_MAX_PATH];
    int dn = snprintf(slots_dir, sizeof(slots_dir), "%s/slots", table->state_dir);
    if (dn < 0 || (size_t)dn >= sizeof(slots_dir)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return scry_vm_mkdir_p(slots_dir, 0700);
}

void scry_vm_slots_destroy(ScryVmSlotTable *table) {
    if (!table) {
        return;
    }
    for (uint32_t i = 0; i < SCRY_VM_MAX_CONCURRENT_MACOS; i++) {
        if (table->slot_held[i] && table->slot_fds[i] >= 0) {
            (void)ftruncate(table->slot_fds[i], 0);
            (void)flock(table->slot_fds[i], LOCK_UN);
            close(table->slot_fds[i]);
        }
        table->slot_fds[i] = -1;
        table->slot_held[i] = false;
        table->slot_sessions[i][0] = '\0';
    }
}

int scry_vm_slots_acquire(
    ScryVmSlotTable *table,
    const char *session_id,
    uint32_t *slot_index_out,
    char *err_out,
    size_t err_cap
) {
    if (!table || table->state_dir[0] == '\0') {
        set_err(err_out, err_cap, "slot table is not initialized");
        return -1;
    }
    if (!scry_vm_is_safe_session_id(session_id)) {
        set_err(err_out, err_cap, "invalid session_id for slot acquisition");
        return -1;
    }
    for (uint32_t i = 0; i < SCRY_VM_MAX_CONCURRENT_MACOS; i++) {
        if (table->slot_held[i] && strcmp(table->slot_sessions[i], session_id) == 0) {
            set_err(err_out, err_cap, "session_id '%s' already holds VM slot %u", session_id, i);
            return -1;
        }
    }
    for (uint32_t i = 0; i < SCRY_VM_MAX_CONCURRENT_MACOS; i++) {
        if (table->slot_held[i]) {
            continue;
        }
        char lock_path[SCRY_MAX_PATH];
        if (format_slot_lock_path(table->state_dir, i, lock_path, sizeof(lock_path)) != 0) {
            set_err(err_out, err_cap, "slot lock path too long");
            return -1;
        }
        int fd = open(lock_path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0) {
            set_err(err_out, err_cap, "failed to open slot lock %s: %s", lock_path, strerror(errno));
            return -1;
        }
        struct stat st;
        if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
            close(fd);
            set_err(err_out, err_cap, "slot lock %s is not a regular file", lock_path);
            return -1;
        }
        if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
            int saved = errno;
            close(fd);
            if (saved == EWOULDBLOCK || saved == EAGAIN) {
                continue;
            }
            set_err(err_out, err_cap, "flock failed on %s: %s", lock_path, strerror(saved));
            return -1;
        }
        char meta[256];
        int mn = snprintf(meta, sizeof(meta), "pid=%ld\nsession_id=%s\n", (long)getpid(), session_id);
        if (mn > 0 && (size_t)mn < sizeof(meta)) {
            if (ftruncate(fd, 0) == 0 && lseek(fd, 0, SEEK_SET) == 0) {
                size_t off = 0;
                while (off < (size_t)mn) {
                    ssize_t wn = write(fd, meta + off, (size_t)mn - off);
                    if (wn <= 0) {
                        if (wn < 0 && errno == EINTR) {
                            continue;
                        }
                        break;
                    }
                    off += (size_t)wn;
                }
            }
        }
        table->slot_fds[i] = fd;
        table->slot_held[i] = true;
        snprintf(table->slot_sessions[i], sizeof(table->slot_sessions[i]), "%s", session_id);
        if (slot_index_out) {
            *slot_index_out = i;
        }
        if (err_out && err_cap > 0) {
            err_out[0] = '\0';
        }
        return 0;
    }
    set_err(
        err_out,
        err_cap,
        "%s: Apple Silicon allows at most 2 concurrent macOS VMs",
        SCRY_VM_ERR_CONCURRENCY_LIMIT
    );
    return -1;
}

int scry_vm_slots_release(ScryVmSlotTable *table, const char *session_id) {
    if (!table || !session_id || session_id[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    for (uint32_t i = 0; i < SCRY_VM_MAX_CONCURRENT_MACOS; i++) {
        if (table->slot_held[i] && strcmp(table->slot_sessions[i], session_id) == 0) {
            int fd = table->slot_fds[i];
            if (fd >= 0) {
                (void)ftruncate(fd, 0);
                (void)flock(fd, LOCK_UN);
                close(fd);
            }
            table->slot_fds[i] = -1;
            table->slot_held[i] = false;
            table->slot_sessions[i][0] = '\0';
            return 0;
        }
    }
    errno = ENOENT;
    return -1;
}

uint32_t scry_vm_slots_active_count(const ScryVmSlotTable *table) {
    if (!table) {
        return 0;
    }
    uint32_t count = 0;
    for (uint32_t i = 0; i < SCRY_VM_MAX_CONCURRENT_MACOS; i++) {
        if (table->slot_held[i]) {
            count++;
        }
    }
    return count;
}

uint32_t scry_vm_slots_probe_occupied_count(const char *state_dir) {
    if (!state_dir || state_dir[0] == '\0') {
        return 0;
    }
    uint32_t occupied = 0;
    for (uint32_t i = 0; i < SCRY_VM_MAX_CONCURRENT_MACOS; i++) {
        char lock_path[SCRY_MAX_PATH];
        if (format_slot_lock_path(state_dir, i, lock_path, sizeof(lock_path)) != 0) {
            continue;
        }
        int fd = open(lock_path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) {
            continue;
        }
        struct stat st;
        if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
            close(fd);
            continue;
        }
        if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
            (void)flock(fd, LOCK_UN);
        } else if (errno == EWOULDBLOCK || errno == EAGAIN) {
            occupied++;
        }
        close(fd);
    }
    return occupied;
}

int scry_vm_remove_tree_unchecked(const char *path) {
    if (!path || path[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    struct stat st;
    if (lstat(path, &st) != 0) {
        return errno == ENOENT ? 0 : -1;
    }
    if (!S_ISDIR(st.st_mode)) {
        return unlink(path);
    }
    DIR *dir = opendir(path);
    if (!dir) {
        return -1;
    }
    int rc = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        char child[SCRY_MAX_PATH];
        int n = snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
        if (n < 0 || (size_t)n >= sizeof(child)) {
            rc = -1;
            errno = ENAMETOOLONG;
            break;
        }
        if (scry_vm_remove_tree_unchecked(child) != 0) {
            rc = -1;
            break;
        }
    }
    closedir(dir);
    if (rc != 0) {
        return -1;
    }
    return rmdir(path);
}

int scry_vm_clone_single_regular_file(
    const char *src_path,
    const char *dst_dir,
    const char *dst_name,
    char *err_out,
    size_t err_cap
) {
    if (!src_path || !dst_dir || !dst_name || dst_name[0] == '\0') {
        set_err(err_out, err_cap, "%s: invalid clone arguments", SCRY_VM_ERR_CLONE_FAILED);
        return -1;
    }
    int src_fd = open(src_path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (src_fd < 0) {
        int saved = errno;
        if (saved == ELOOP) {
            set_err(
                err_out,
                err_cap,
                "%s: refusing to clone symlink source %s",
                SCRY_VM_ERR_CLONE_FAILED,
                src_path
            );
        } else {
            set_err(
                err_out,
                err_cap,
                "%s: failed to open source %s: %s",
                SCRY_VM_ERR_CLONE_FAILED,
                src_path,
                strerror(saved)
            );
        }
        errno = saved;
        return -1;
    }
    struct stat st;
    if (fstat(src_fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(src_fd);
        set_err(
            err_out,
            err_cap,
            "%s: source %s is not a regular file",
            SCRY_VM_ERR_CLONE_FAILED,
            src_path
        );
        errno = EINVAL;
        return -1;
    }
    int dst_dir_fd = open(dst_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dst_dir_fd < 0) {
        int saved = errno;
        close(src_fd);
        set_err(
            err_out,
            err_cap,
            "%s: failed to open destination dir %s: %s",
            SCRY_VM_ERR_CLONE_FAILED,
            dst_dir,
            strerror(saved)
        );
        errno = saved;
        return -1;
    }
    if (fclonefileat(src_fd, dst_dir_fd, dst_name, 0) != 0) {
        int saved = errno;
        close(dst_dir_fd);
        close(src_fd);
        if (saved == EXDEV || saved == ENOTSUP || saved == EOPNOTSUPP) {
            set_err(
                err_out,
                err_cap,
                "%s: APFS copy-on-write clone unavailable for %s (%s); refusing multi-GB full copy",
                SCRY_VM_ERR_CLONE_FAILED,
                src_path,
                strerror(saved)
            );
        } else {
            set_err(
                err_out,
                err_cap,
                "%s: fclonefileat failed for %s -> %s/%s: %s",
                SCRY_VM_ERR_CLONE_FAILED,
                src_path,
                dst_dir,
                dst_name,
                strerror(saved)
            );
        }
        errno = saved;
        return -1;
    }
    close(dst_dir_fd);
    close(src_fd);
    return 0;
}

int scry_vm_clone_session_storage(
    const char *golden_dir,
    const char *session_parent_dir,
    const char *session_id,
    bool include_warm_files,
    char *created_dir_out,
    size_t created_dir_cap,
    char *err_out,
    size_t err_cap
) {
    if (created_dir_out && created_dir_cap > 0) {
        created_dir_out[0] = '\0';
    }
    if (!golden_dir || golden_dir[0] == '\0' || !session_parent_dir || session_parent_dir[0] == '\0' ||
        !created_dir_out || created_dir_cap == 0) {
        set_err(err_out, err_cap, "%s: invalid storage clone parameters", SCRY_VM_ERR_CLONE_FAILED);
        return -1;
    }
    if (!scry_vm_is_safe_session_id(session_id)) {
        set_err(err_out, err_cap, "%s: unsafe session_id", SCRY_VM_ERR_CLONE_FAILED);
        return -1;
    }
    if (scry_vm_mkdir_p(session_parent_dir, 0700) != 0) {
        set_err(
            err_out,
            err_cap,
            "%s: cannot create session parent dir %s: %s",
            SCRY_VM_ERR_CLONE_FAILED,
            session_parent_dir,
            strerror(errno)
        );
        return -1;
    }
    char tmpl[SCRY_MAX_PATH];
    int tn = snprintf(tmpl, sizeof(tmpl), "%s/%s-XXXXXX", session_parent_dir, session_id);
    if (tn < 0 || (size_t)tn >= sizeof(tmpl)) {
        set_err(err_out, err_cap, "%s: session directory path too long", SCRY_VM_ERR_CLONE_FAILED);
        return -1;
    }
    if (!mkdtemp(tmpl)) {
        set_err(
            err_out,
            err_cap,
            "%s: mkdtemp failed under %s: %s",
            SCRY_VM_ERR_CLONE_FAILED,
            session_parent_dir,
            strerror(errno)
        );
        return -1;
    }
    char marker_path[SCRY_MAX_PATH];
    int mn = snprintf(marker_path, sizeof(marker_path), "%s/%s", tmpl, SCRY_VM_OWNED_MARKER);
    if (mn < 0 || (size_t)mn >= sizeof(marker_path)) {
        (void)scry_vm_remove_tree_unchecked(tmpl);
        set_err(err_out, err_cap, "%s: marker path too long", SCRY_VM_ERR_CLONE_FAILED);
        return -1;
    }
    int mfd = open(marker_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (mfd < 0) {
        int saved = errno;
        (void)scry_vm_remove_tree_unchecked(tmpl);
        set_err(
            err_out,
            err_cap,
            "%s: failed to create ownership marker: %s",
            SCRY_VM_ERR_CLONE_FAILED,
            strerror(saved)
        );
        return -1;
    }
    size_t sid_len = strlen(session_id);
    ssize_t wn = write(mfd, session_id, sid_len);
    (void)write(mfd, "\n", 1);
    close(mfd);
    if (wn != (ssize_t)sid_len) {
        (void)scry_vm_remove_tree_unchecked(tmpl);
        set_err(err_out, err_cap, "%s: failed to write ownership marker", SCRY_VM_ERR_CLONE_FAILED);
        return -1;
    }

    static const char *const k_cold_files[] = {
        SCRY_VM_FILE_DISK,
        SCRY_VM_FILE_AUX,
        SCRY_VM_FILE_HW_MODEL,
    };
    static const char *const k_warm_files[] = {
        SCRY_VM_FILE_MACHINE_ID,
        SCRY_VM_FILE_WARM_STATE,
        SCRY_VM_FILE_WARM_META,
    };

    for (size_t i = 0; i < sizeof(k_cold_files) / sizeof(k_cold_files[0]); i++) {
        char src_path[SCRY_MAX_PATH];
        int sn = snprintf(src_path, sizeof(src_path), "%s/%s", golden_dir, k_cold_files[i]);
        if (sn < 0 || (size_t)sn >= sizeof(src_path)) {
            (void)scry_vm_cleanup_session_storage(tmpl);
            set_err(err_out, err_cap, "%s: source file path too long", SCRY_VM_ERR_CLONE_FAILED);
            return -1;
        }
        if (scry_vm_clone_single_regular_file(src_path, tmpl, k_cold_files[i], err_out, err_cap) != 0) {
            (void)scry_vm_cleanup_session_storage(tmpl);
            return -1;
        }
    }

    if (include_warm_files) {
        for (size_t i = 0; i < sizeof(k_warm_files) / sizeof(k_warm_files[0]); i++) {
            char src_path[SCRY_MAX_PATH];
            int sn = snprintf(src_path, sizeof(src_path), "%s/%s", golden_dir, k_warm_files[i]);
            if (sn < 0 || (size_t)sn >= sizeof(src_path)) {
                (void)scry_vm_cleanup_session_storage(tmpl);
                set_err(err_out, err_cap, "%s: warm source file path too long", SCRY_VM_ERR_CLONE_FAILED);
                return -1;
            }
            if (scry_vm_clone_single_regular_file(src_path, tmpl, k_warm_files[i], err_out, err_cap) != 0) {
                (void)scry_vm_cleanup_session_storage(tmpl);
                return -1;
            }
        }
    }

    size_t out_len = strlen(tmpl);
    if (out_len + 1 > created_dir_cap) {
        (void)scry_vm_cleanup_session_storage(tmpl);
        set_err(err_out, err_cap, "%s: created_dir_out buffer too small", SCRY_VM_ERR_CLONE_FAILED);
        return -1;
    }
    memcpy(created_dir_out, tmpl, out_len + 1);
    if (err_out && err_cap > 0) {
        err_out[0] = '\0';
    }
    return 0;
}

int scry_vm_cleanup_session_storage(const char *session_dir) {
    if (!session_dir || session_dir[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    struct stat dir_st;
    if (lstat(session_dir, &dir_st) != 0) {
        return -1;
    }
    if (!S_ISDIR(dir_st.st_mode)) {
        errno = ENOTDIR;
        return -1;
    }
    char marker_path[SCRY_MAX_PATH];
    int mn = snprintf(marker_path, sizeof(marker_path), "%s/%s", session_dir, SCRY_VM_OWNED_MARKER);
    if (mn < 0 || (size_t)mn >= sizeof(marker_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    struct stat marker_st;
    if (lstat(marker_path, &marker_st) != 0 || !S_ISREG(marker_st.st_mode)) {
        errno = EPERM;
        return -1;
    }
    return scry_vm_remove_tree_unchecked(session_dir);
}

int scry_vm_probe_apfs_clone(
    const char *state_dir,
    bool *supported_out,
    char *detail_out,
    size_t detail_cap
) {
    if (supported_out) {
        *supported_out = false;
    }
    if (!state_dir || state_dir[0] == '\0') {
        set_err(detail_out, detail_cap, "state_dir is empty");
        return -1;
    }
    if (scry_vm_mkdir_p(state_dir, 0700) != 0) {
        set_err(detail_out, detail_cap, "cannot create state_dir: %s", strerror(errno));
        return -1;
    }
    char tmpl[SCRY_MAX_PATH];
    int tn = snprintf(tmpl, sizeof(tmpl), "%s/.clone-probe-XXXXXX", state_dir);
    if (tn < 0 || (size_t)tn >= sizeof(tmpl)) {
        set_err(detail_out, detail_cap, "probe path too long");
        return -1;
    }
    if (!mkdtemp(tmpl)) {
        set_err(detail_out, detail_cap, "mkdtemp failed: %s", strerror(errno));
        return -1;
    }
    char src_path[SCRY_MAX_PATH];
    snprintf(src_path, sizeof(src_path), "%s/src.bin", tmpl);
    int fd = open(src_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        int saved = errno;
        (void)scry_vm_remove_tree_unchecked(tmpl);
        set_err(detail_out, detail_cap, "probe file create failed: %s", strerror(saved));
        return -1;
    }
    const char payload[] = "scry-apfs-clone-probe";
    ssize_t wn = write(fd, payload, sizeof(payload) - 1);
    close(fd);
    if (wn != (ssize_t)(sizeof(payload) - 1)) {
        (void)scry_vm_remove_tree_unchecked(tmpl);
        set_err(detail_out, detail_cap, "probe file write failed");
        return -1;
    }
    char err_buf[256];
    err_buf[0] = '\0';
    int rc = scry_vm_clone_single_regular_file(src_path, tmpl, "dst.bin", err_buf, sizeof(err_buf));
    (void)scry_vm_remove_tree_unchecked(tmpl);
    if (rc == 0) {
        if (supported_out) {
            *supported_out = true;
        }
        set_err(detail_out, detail_cap, "fclonefileat succeeded in state_dir");
        return 0;
    }
    set_err(detail_out, detail_cap, "%s", err_buf[0] ? err_buf : "fclonefileat failed");
    return 0;
}

int scry_vm_warm_meta_write(const ScryVmWarmMeta *meta, const char *path) {
    if (!meta || !path || path[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    json_t *obj = json_pack(
        "{s:s, s:s, s:s, s:s, s:I, s:I, s:I, s:I, s:I, s:I}",
        "host_uuid",
        meta->host_uuid,
        "macos_build",
        meta->macos_build,
        "hardware_model_sha256",
        meta->hardware_model_sha256,
        "machine_id_sha256",
        meta->machine_id_sha256,
        "cpu_count",
        (json_int_t)meta->cpu_count,
        "memory_bytes",
        (json_int_t)meta->memory_bytes,
        "display_width_px",
        (json_int_t)meta->display_width_px,
        "display_height_px",
        (json_int_t)meta->display_height_px,
        "display_ppi",
        (json_int_t)meta->display_ppi,
        "saved_unix_s",
        (json_int_t)meta->saved_unix_s
    );
    if (!obj) {
        errno = ENOMEM;
        return -1;
    }
    char *encoded = json_dumps(obj, JSON_INDENT(2) | JSON_SORT_KEYS);
    json_decref(obj);
    if (!encoded) {
        errno = ENOMEM;
        return -1;
    }
    size_t len = strlen(encoded);
    char *with_nl = (char *)malloc(len + 2);
    if (!with_nl) {
        free(encoded);
        errno = ENOMEM;
        return -1;
    }
    memcpy(with_nl, encoded, len);
    with_nl[len] = '\n';
    with_nl[len + 1] = '\0';
    free(encoded);
    int rc = scry_vm_atomic_write_file(path, with_nl, len + 1, 0600);
    free(with_nl);
    return rc;
}

static int copy_json_str(json_t *obj, const char *key, char *dst, size_t dst_cap) {
    json_t *v = json_object_get(obj, key);
    if (!json_is_string(v)) {
        return -1;
    }
    const char *s = json_string_value(v);
    size_t len = strlen(s);
    if (len == 0 || len >= dst_cap) {
        return -1;
    }
    memcpy(dst, s, len + 1);
    return 0;
}

static int copy_json_u64(json_t *obj, const char *key, uint64_t *out) {
    json_t *v = json_object_get(obj, key);
    if (!json_is_integer(v)) {
        return -1;
    }
    json_int_t iv = json_integer_value(v);
    if (iv < 0) {
        return -1;
    }
    *out = (uint64_t)iv;
    return 0;
}

static int copy_json_u32(json_t *obj, const char *key, uint32_t *out) {
    uint64_t tmp = 0;
    if (copy_json_u64(obj, key, &tmp) != 0 || tmp > UINT32_MAX) {
        return -1;
    }
    *out = (uint32_t)tmp;
    return 0;
}

int scry_vm_warm_meta_read(const char *path, ScryVmWarmMeta *meta_out) {
    if (!path || path[0] == '\0' || !meta_out) {
        errno = EINVAL;
        return -1;
    }
    memset(meta_out, 0, sizeof(*meta_out));
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > 65536) {
        close(fd);
        errno = EINVAL;
        return -1;
    }
    size_t size = (size_t)st.st_size;
    char *buf = (char *)malloc(size + 1);
    if (!buf) {
        close(fd);
        errno = ENOMEM;
        return -1;
    }
    size_t got = 0;
    while (got < size) {
        ssize_t n = read(fd, buf + got, size - got);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            free(buf);
            close(fd);
            return -1;
        }
        if (n == 0) {
            break;
        }
        got += (size_t)n;
    }
    close(fd);
    buf[got] = '\0';
    json_error_t jerr;
    json_t *obj = json_loadb(buf, got, JSON_REJECT_DUPLICATES, &jerr);
    free(buf);
    if (!obj || !json_is_object(obj)) {
        if (obj) {
            json_decref(obj);
        }
        errno = EINVAL;
        return -1;
    }
    ScryVmWarmMeta parsed;
    memset(&parsed, 0, sizeof(parsed));
    int rc = 0;
    rc |= copy_json_str(obj, "host_uuid", parsed.host_uuid, sizeof(parsed.host_uuid));
    rc |= copy_json_str(obj, "macos_build", parsed.macos_build, sizeof(parsed.macos_build));
    rc |= copy_json_str(
        obj,
        "hardware_model_sha256",
        parsed.hardware_model_sha256,
        sizeof(parsed.hardware_model_sha256)
    );
    rc |= copy_json_str(obj, "machine_id_sha256", parsed.machine_id_sha256, sizeof(parsed.machine_id_sha256));
    rc |= copy_json_u32(obj, "cpu_count", &parsed.cpu_count);
    rc |= copy_json_u64(obj, "memory_bytes", &parsed.memory_bytes);
    rc |= copy_json_u32(obj, "display_width_px", &parsed.display_width_px);
    rc |= copy_json_u32(obj, "display_height_px", &parsed.display_height_px);
    rc |= copy_json_u32(obj, "display_ppi", &parsed.display_ppi);
    rc |= copy_json_u64(obj, "saved_unix_s", &parsed.saved_unix_s);
    json_decref(obj);
    if (rc != 0) {
        errno = EINVAL;
        return -1;
    }
    *meta_out = parsed;
    return 0;
}

bool scry_vm_warm_meta_is_compatible(
    const ScryVmWarmMeta *saved,
    const ScryVmWarmMeta *current,
    char *reason_out,
    size_t reason_cap
) {
    if (!saved || !current) {
        set_err(reason_out, reason_cap, "warm metadata missing");
        return false;
    }
    if (saved->host_uuid[0] == '\0' || strcmp(saved->host_uuid, current->host_uuid) != 0) {
        set_err(
            reason_out,
            reason_cap,
            "host_uuid mismatch: saved='%s' current='%s'",
            saved->host_uuid,
            current->host_uuid
        );
        return false;
    }
    if (saved->macos_build[0] == '\0' || strcmp(saved->macos_build, current->macos_build) != 0) {
        set_err(
            reason_out,
            reason_cap,
            "macos_build mismatch: saved='%s' current='%s'",
            saved->macos_build,
            current->macos_build
        );
        return false;
    }
    if (saved->hardware_model_sha256[0] == '\0' ||
        strcmp(saved->hardware_model_sha256, current->hardware_model_sha256) != 0) {
        set_err(
            reason_out,
            reason_cap,
            "hardware_model_sha256 mismatch: saved='%s' current='%s'",
            saved->hardware_model_sha256,
            current->hardware_model_sha256
        );
        return false;
    }
    if (saved->machine_id_sha256[0] == '\0' ||
        strcmp(saved->machine_id_sha256, current->machine_id_sha256) != 0) {
        set_err(
            reason_out,
            reason_cap,
            "machine_id_sha256 mismatch: saved='%s' current='%s'",
            saved->machine_id_sha256,
            current->machine_id_sha256
        );
        return false;
    }
    if (saved->cpu_count != current->cpu_count) {
        set_err(
            reason_out,
            reason_cap,
            "cpu_count mismatch: saved=%u current=%u",
            saved->cpu_count,
            current->cpu_count
        );
        return false;
    }
    if (saved->memory_bytes != current->memory_bytes) {
        set_err(
            reason_out,
            reason_cap,
            "memory_bytes mismatch: saved=%llu current=%llu",
            (unsigned long long)saved->memory_bytes,
            (unsigned long long)current->memory_bytes
        );
        return false;
    }
    if (saved->display_width_px != current->display_width_px) {
        set_err(
            reason_out,
            reason_cap,
            "display_width_px mismatch: saved=%u current=%u",
            saved->display_width_px,
            current->display_width_px
        );
        return false;
    }
    if (saved->display_height_px != current->display_height_px) {
        set_err(
            reason_out,
            reason_cap,
            "display_height_px mismatch: saved=%u current=%u",
            saved->display_height_px,
            current->display_height_px
        );
        return false;
    }
    if (saved->display_ppi != current->display_ppi) {
        set_err(
            reason_out,
            reason_cap,
            "display_ppi mismatch: saved=%u current=%u",
            saved->display_ppi,
            current->display_ppi
        );
        return false;
    }
    if (reason_out && reason_cap > 0) {
        reason_out[0] = '\0';
    }
    return true;
}
