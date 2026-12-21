#include "daemon.h"

#include <fcntl.h>
#include <sys/stat.h>

uint8_t *read_artifact(const char *path, size_t limit, size_t *length) {
    if (!path || !*path) return NULL;
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct stat st;
    uint8_t *bytes = NULL;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > 0 && (uint64_t)st.st_size <= limit) {
        size_t used = 0, size = (size_t)st.st_size;
        bytes = malloc(size);
        while (bytes && used < size) {
            ssize_t n = read(fd, bytes + used, size - used);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) {
                free(bytes);
                bytes = NULL;
                break;
            }
            used += (size_t)n;
        }
        *length = used;
    }
    close(fd);
    return bytes;
}

bool write_artifact(const char *path, const void *bytes, size_t length) {
    char tmp[SCRY_MAX_PATH];
    if (!bytes || !length || !ensure_parent(path) ||
        snprintf(tmp, sizeof(tmp), "%s.XXXXXX", path) >= (int)sizeof(tmp)) return false;
    int fd = mkstemp(tmp);
    if (fd < 0) return false;
    size_t off = 0;
    while (off < length) {
        ssize_t n = write(fd, (const uint8_t *)bytes + off, length - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        off += (size_t)n;
    }
    if (!close(fd) && off == length && !rename(tmp, path)) return true;
    unlink(tmp);
    return false;
}
