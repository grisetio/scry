#include "vm_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define SCRY_VSOCK_OUT_HIGH_WATER (8u * 1024u * 1024u)
#define SCRY_VSOCK_MAX_PENDING_ARTIFACTS 256u
#define SCRY_VSOCK_MAX_BUFFERED_BYTES (64u * 1024u * 1024u)
#define SCRY_VSOCK_ARTIFACT_LINE_CAP \
    (((SCRY_GLASS_MAX_ARTIFACT_BYTES / 3u) + 1u) * 4u + SCRY_MAX_LINE_BYTES)

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} VsockLineBuf;

typedef struct {
    char *data;
    size_t head;
    size_t tail;
    size_t cap;
} VsockOutQueue;

typedef struct {
    char artifact_id[SCRY_MAX_ID];
    uint8_t *data;
    char staged_path[SCRY_MAX_PATH];
    bool staged_on_disk;
    size_t total_bytes;
    size_t received_bytes;
    uint32_t total_chunks;
    uint32_t received_chunks;
} VsockArtifactEntry;

typedef struct {
    VsockArtifactEntry *entries;
    size_t count;
    size_t cap;
    size_t total_buffered_bytes;
} VsockArtifactTable;

static uint64_t g_vsock_artifact_seq = 0;
static _Thread_local uint64_t *g_bridge_activity_ns = NULL;

void scry_vsock_bridge_set_activity_ptr(uint64_t *activity_ns) {
    g_bridge_activity_ns = activity_ns;
}

static void note_bridge_activity(void) {
    if (g_bridge_activity_ns != NULL) {
        __atomic_store_n(g_bridge_activity_ns, scry_vm_monotonic_ns(), __ATOMIC_RELAXED);
    }
}

static void line_buf_free(VsockLineBuf *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static void out_queue_free(VsockOutQueue *q) {
    free(q->data);
    q->data = NULL;
    q->head = 0;
    q->tail = 0;
    q->cap = 0;
}

static void artifact_table_free(VsockArtifactTable *t) {
    if (!t) {
        return;
    }
    for (size_t i = 0; i < t->count; i++) {
        free(t->entries[i].data);
        if (t->entries[i].staged_on_disk && t->entries[i].staged_path[0] != '\0') {
            (void)unlink(t->entries[i].staged_path);
        }
    }
    free(t->entries);
    t->entries = NULL;
    t->count = 0;
    t->cap = 0;
    t->total_buffered_bytes = 0;
}

static ssize_t artifact_table_find(const VsockArtifactTable *t, const char *artifact_id) {
    if (!t || !artifact_id || artifact_id[0] == '\0') {
        return -1;
    }
    for (size_t i = 0; i < t->count; i++) {
        if (strcmp(t->entries[i].artifact_id, artifact_id) == 0) {
            return (ssize_t)i;
        }
    }
    return -1;
}

static void artifact_table_remove_at(VsockArtifactTable *t, size_t idx, bool free_data) {
    if (!t || idx >= t->count) {
        return;
    }
    if (!t->entries[idx].staged_on_disk) {
        if (t->total_buffered_bytes >= t->entries[idx].total_bytes) {
            t->total_buffered_bytes -= t->entries[idx].total_bytes;
        } else {
            t->total_buffered_bytes = 0;
        }
    }
    if (free_data) {
        free(t->entries[idx].data);
        if (t->entries[idx].staged_on_disk && t->entries[idx].staged_path[0] != '\0') {
            (void)unlink(t->entries[idx].staged_path);
        }
    }
    if (idx + 1u < t->count) {
        t->entries[idx] = t->entries[t->count - 1u];
    }
    t->count--;
}

static bool artifact_table_take(VsockArtifactTable *t, const char *artifact_id, VsockArtifactEntry *out_entry) {
    ssize_t idx = artifact_table_find(t, artifact_id);
    if (idx < 0) {
        return false;
    }
    if (out_entry) {
        *out_entry = t->entries[(size_t)idx];
        artifact_table_remove_at(t, (size_t)idx, false);
    } else {
        artifact_table_remove_at(t, (size_t)idx, true);
    }
    return true;
}

static size_t out_queue_pending(const VsockOutQueue *q) {
    return q->tail - q->head;
}

static int out_queue_push(VsockOutQueue *q, const char *bytes, size_t len) {
    if (len == 0) {
        return 0;
    }
    size_t pending = q->tail - q->head;
    if (q->head > 0 && pending == 0) {
        q->head = 0;
        q->tail = 0;
    } else if (q->head > 0 && q->cap - q->tail < len && q->cap - pending >= len) {
        memmove(q->data, q->data + q->head, pending);
        q->head = 0;
        q->tail = pending;
    }
    if (q->cap - q->tail < len) {
        if (pending > SIZE_MAX - len) {
            errno = ENOMEM;
            return -1;
        }
        size_t need = pending + len;
        size_t next_cap = q->cap ? q->cap : 8192u;
        while (next_cap < need) {
            if (next_cap > SIZE_MAX / 2u) {
                next_cap = need;
                break;
            }
            next_cap *= 2u;
        }
        char *nb = (char *)malloc(next_cap);
        if (!nb) {
            return -1;
        }
        if (pending > 0) {
            memcpy(nb, q->data + q->head, pending);
        }
        free(q->data);
        q->data = nb;
        q->head = 0;
        q->tail = pending;
        q->cap = next_cap;
    }
    memcpy(q->data + q->tail, bytes, len);
    q->tail += len;
    return 0;
}

static int line_buf_append(VsockLineBuf *b, const char *bytes, size_t len, size_t max_bytes) {
    if (len == 0) {
        return 0;
    }
    if (b->len > max_bytes || len > max_bytes - b->len) {
        errno = EMSGSIZE;
        return -1;
    }
    size_t need = b->len + len;
    if (need > b->cap) {
        size_t next_cap = b->cap ? b->cap : 8192u;
        while (next_cap < need) {
            if (next_cap > max_bytes / 2u) {
                next_cap = need;
                break;
            }
            next_cap *= 2u;
        }
        if (next_cap > max_bytes) {
            next_cap = max_bytes;
        }
        char *nb = (char *)realloc(b->data, next_cap);
        if (!nb) {
            return -1;
        }
        b->data = nb;
        b->cap = next_cap;
    }
    memcpy(b->data + b->len, bytes, len);
    b->len += len;
    return 0;
}

static int b64_char_value(unsigned char c) {
    if (c >= 'A' && c <= 'Z') {
        return (int)(c - 'A');
    }
    if (c >= 'a' && c <= 'z') {
        return (int)(c - 'a') + 26;
    }
    if (c >= '0' && c <= '9') {
        return (int)(c - '0') + 52;
    }
    if (c == '+') {
        return 62;
    }
    if (c == '/') {
        return 63;
    }
    return -1;
}

static int decode_base64_bounded(
    const char *src,
    size_t src_len,
    size_t max_decoded,
    uint8_t **out_bytes,
    size_t *out_len,
    const char **err_reason
) {
    *out_bytes = NULL;
    *out_len = 0;
    if (!src || src_len == 0 || (src_len % 4u) != 0) {
        *err_reason = "invalid base64 length";
        return -1;
    }
    size_t pad = 0;
    if (src[src_len - 1] == '=') {
        pad++;
    }
    if (src[src_len - 2] == '=') {
        pad++;
    }
    size_t groups = src_len / 4u;
    if (groups > (max_decoded + 2u) / 3u + 1u) {
        *err_reason = "artifact exceeds maximum allowed size";
        return -1;
    }
    size_t decoded_len = groups * 3u - pad;
    if (decoded_len == 0 || decoded_len > max_decoded) {
        *err_reason = "artifact exceeds maximum allowed size";
        return -1;
    }
    uint8_t *buf = (uint8_t *)malloc(decoded_len);
    if (!buf) {
        *err_reason = "out of memory decoding artifact";
        return -1;
    }
    size_t out_pos = 0;
    for (size_t i = 0; i < src_len; i += 4u) {
        bool last_group = (i + 4u == src_len);
        unsigned char c0 = (unsigned char)src[i];
        unsigned char c1 = (unsigned char)src[i + 1];
        unsigned char c2 = (unsigned char)src[i + 2];
        unsigned char c3 = (unsigned char)src[i + 3];
        int v0 = b64_char_value(c0);
        int v1 = b64_char_value(c1);
        if (v0 < 0 || v1 < 0) {
            free(buf);
            *err_reason = "invalid base64 character";
            return -1;
        }
        int v2 = 0;
        int v3 = 0;
        if (c2 == '=') {
            if (!last_group || c3 != '=') {
                free(buf);
                *err_reason = "invalid base64 padding";
                return -1;
            }
            if ((v1 & 0x0F) != 0) {
                free(buf);
                *err_reason = "non-canonical base64 padding bits";
                return -1;
            }
            buf[out_pos++] = (uint8_t)((v0 << 2) | (v1 >> 4));
            break;
        }
        v2 = b64_char_value(c2);
        if (v2 < 0) {
            free(buf);
            *err_reason = "invalid base64 character";
            return -1;
        }
        if (c3 == '=') {
            if (!last_group) {
                free(buf);
                *err_reason = "invalid base64 padding";
                return -1;
            }
            if ((v2 & 0x03) != 0) {
                free(buf);
                *err_reason = "non-canonical base64 padding bits";
                return -1;
            }
            buf[out_pos++] = (uint8_t)((v0 << 2) | (v1 >> 4));
            buf[out_pos++] = (uint8_t)(((v1 & 0x0F) << 4) | (v2 >> 2));
            break;
        }
        v3 = b64_char_value(c3);
        if (v3 < 0) {
            free(buf);
            *err_reason = "invalid base64 character";
            return -1;
        }
        buf[out_pos++] = (uint8_t)((v0 << 2) | (v1 >> 4));
        buf[out_pos++] = (uint8_t)(((v1 & 0x0F) << 4) | (v2 >> 2));
        buf[out_pos++] = (uint8_t)(((v2 & 0x03) << 6) | v3);
    }
    *out_bytes = buf;
    *out_len = out_pos;
    return 0;
}

static bool has_png_signature(const uint8_t *bytes, size_t len) {
    static const uint8_t k_png_sig[8] = {0x89u, 0x50u, 0x4Eu, 0x47u, 0x0Du, 0x0Au, 0x1Au, 0x0Au};
    return len >= sizeof(k_png_sig) && memcmp(bytes, k_png_sig, sizeof(k_png_sig)) == 0;
}

static int write_fd_all(int fd, const uint8_t *bytes, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, bytes + off, len - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            errno = EIO;
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

static int create_staged_png_file(
    const char *resolved_evidence_dir,
    const uint8_t *bytes,
    size_t len,
    char *path_out,
    size_t path_cap
) {
    int n = snprintf(path_out, path_cap, "%s/.stage-XXXXXX.png", resolved_evidence_dir);
    if (n < 0 || (size_t)n >= path_cap) {
        errno = ENAMETOOLONG;
        return -1;
    }
    int fd = mkstemps(path_out, 4);
    if (fd < 0) {
        path_out[0] = '\0';
        return -1;
    }
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    (void)fchmod(fd, 0600);
    if (write_fd_all(fd, bytes, len) != 0) {
        int saved = errno;
        close(fd);
        (void)unlink(path_out);
        path_out[0] = '\0';
        errno = saved;
        return -1;
    }
    if (close(fd) != 0) {
        int saved = errno;
        (void)unlink(path_out);
        path_out[0] = '\0';
        errno = saved;
        return -1;
    }
    return 0;
}

static int install_staged_unique_frame(
    const char *staged_path,
    const char *resolved_evidence_dir,
    char *final_path_out,
    size_t final_path_cap
) {
    for (unsigned attempt = 0; attempt < 10000u; attempt++) {
        uint64_t seq = __atomic_add_fetch(&g_vsock_artifact_seq, 1ULL, __ATOMIC_RELAXED);
        int pn = snprintf(
            final_path_out,
            final_path_cap,
            "%s/frame-%llu.png",
            resolved_evidence_dir,
            (unsigned long long)seq
        );
        if (pn < 0 || (size_t)pn >= final_path_cap) {
            final_path_out[0] = '\0';
            errno = ENAMETOOLONG;
            return -1;
        }
        if (renamex_np(staged_path, final_path_out, RENAME_EXCL) == 0) {
            return 0;
        }
        if (errno != EEXIST) {
            final_path_out[0] = '\0';
            return -1;
        }
    }
    final_path_out[0] = '\0';
    errno = EEXIST;
    return -1;
}

static int create_unique_film_dir(
    const char *resolved_evidence_dir,
    char *film_dir_out,
    size_t film_dir_cap
) {
    for (unsigned attempt = 0; attempt < 10000u; attempt++) {
        uint64_t seq = __atomic_add_fetch(&g_vsock_artifact_seq, 1ULL, __ATOMIC_RELAXED);
        int dn = snprintf(
            film_dir_out,
            film_dir_cap,
            "%s/film-%llu",
            resolved_evidence_dir,
            (unsigned long long)seq
        );
        if (dn < 0 || (size_t)dn >= film_dir_cap) {
            film_dir_out[0] = '\0';
            errno = ENAMETOOLONG;
            return -1;
        }
        if (mkdir(film_dir_out, 0700) == 0) {
            return 0;
        }
        if (errno != EEXIST) {
            film_dir_out[0] = '\0';
            return -1;
        }
    }
    film_dir_out[0] = '\0';
    errno = EEXIST;
    return -1;
}

static bool stage_completed_artifact_to_disk(
    VsockArtifactTable *artifacts,
    size_t idx,
    const char *resolved_evidence_dir
) {
    VsockArtifactEntry *e = &artifacts->entries[idx];
    if (!e->data || !has_png_signature(e->data, e->total_bytes)) {
        artifact_table_remove_at(artifacts, idx, true);
        return false;
    }
    char staged[SCRY_MAX_PATH];
    staged[0] = '\0';
    if (create_staged_png_file(resolved_evidence_dir, e->data, e->total_bytes, staged, sizeof(staged)) != 0) {
        artifact_table_remove_at(artifacts, idx, true);
        return false;
    }
    free(e->data);
    e->data = NULL;
    if (artifacts->total_buffered_bytes >= e->total_bytes) {
        artifacts->total_buffered_bytes -= e->total_bytes;
    } else {
        artifacts->total_buffered_bytes = 0;
    }
    snprintf(e->staged_path, sizeof(e->staged_path), "%s", staged);
    e->staged_on_disk = true;
    return true;
}

static void handle_artifact_chunk(
    json_t *root,
    const char *resolved_evidence_dir,
    VsockArtifactTable *artifacts,
    ScryVsockBridgeStats *stats
) {
    json_t *v_val = json_object_get(root, "v");
    json_t *id_val = json_object_get(root, "artifact_id");
    json_t *seq_val = json_object_get(root, "seq");
    json_t *chunks_val = json_object_get(root, "total_chunks");
    json_t *bytes_val = json_object_get(root, "total_bytes");
    json_t *b64_val = json_object_get(root, "data_base64");

    if (!json_is_integer(v_val) || json_integer_value(v_val) != (json_int_t)SCRY_IPC_VERSION ||
        !json_is_string(id_val) || !json_is_integer(seq_val) ||
        !json_is_integer(chunks_val) || !json_is_integer(bytes_val) || !json_is_string(b64_val)) {
        stats->artifact_errors++;
        return;
    }

    const char *artifact_id = json_string_value(id_val);
    size_t id_len = json_string_length(id_val);
    if (id_len == 0 || id_len >= SCRY_MAX_ID) {
        stats->artifact_errors++;
        return;
    }

    json_int_t seq_i = json_integer_value(seq_val);
    json_int_t total_chunks_i = json_integer_value(chunks_val);
    json_int_t total_bytes_i = json_integer_value(bytes_val);
    if (total_bytes_i <= 0 || total_bytes_i > (json_int_t)SCRY_GLASS_MAX_ARTIFACT_BYTES ||
        total_chunks_i < 1 || total_chunks_i > total_bytes_i ||
        seq_i < 0 || seq_i >= total_chunks_i) {
        ssize_t existing = artifact_table_find(artifacts, artifact_id);
        if (existing >= 0) {
            artifact_table_remove_at(artifacts, (size_t)existing, true);
        }
        stats->artifact_errors++;
        return;
    }

    size_t total_bytes = (size_t)total_bytes_i;
    uint32_t total_chunks = (uint32_t)total_chunks_i;
    uint32_t seq = (uint32_t)seq_i;

    ssize_t idx = artifact_table_find(artifacts, artifact_id);
    if (seq == 0) {
        if (idx >= 0) {
            artifact_table_remove_at(artifacts, (size_t)idx, true);
            stats->artifact_errors++;
            return;
        }
        if (artifacts->count >= SCRY_VSOCK_MAX_PENDING_ARTIFACTS ||
            total_bytes > SCRY_VSOCK_MAX_BUFFERED_BYTES - artifacts->total_buffered_bytes) {
            stats->artifact_errors++;
            return;
        }
        uint8_t *chunk_bytes = NULL;
        size_t chunk_len = 0;
        const char *err_reason = "artifact chunk decode failed";
        if (decode_base64_bounded(
                json_string_value(b64_val),
                json_string_length(b64_val),
                total_bytes,
                &chunk_bytes,
                &chunk_len,
                &err_reason
            ) != 0) {
            stats->artifact_errors++;
            return;
        }
        if (total_chunks == 1u && chunk_len != total_bytes) {
            free(chunk_bytes);
            stats->artifact_errors++;
            return;
        }
        if (artifacts->count == artifacts->cap) {
            size_t next_cap = artifacts->cap ? artifacts->cap * 2u : 16u;
            if (next_cap > SCRY_VSOCK_MAX_PENDING_ARTIFACTS) {
                next_cap = SCRY_VSOCK_MAX_PENDING_ARTIFACTS;
            }
            VsockArtifactEntry *ne = (VsockArtifactEntry *)realloc(
                artifacts->entries,
                next_cap * sizeof(*ne)
            );
            if (!ne) {
                free(chunk_bytes);
                stats->artifact_errors++;
                return;
            }
            artifacts->entries = ne;
            artifacts->cap = next_cap;
        }
        uint8_t *buf = (uint8_t *)malloc(total_bytes);
        if (!buf) {
            free(chunk_bytes);
            stats->artifact_errors++;
            return;
        }
        memcpy(buf, chunk_bytes, chunk_len);
        free(chunk_bytes);

        size_t new_idx = artifacts->count++;
        VsockArtifactEntry *e = &artifacts->entries[new_idx];
        memset(e, 0, sizeof(*e));
        memcpy(e->artifact_id, artifact_id, id_len + 1u);
        e->data = buf;
        e->total_bytes = total_bytes;
        e->received_bytes = chunk_len;
        e->total_chunks = total_chunks;
        e->received_chunks = 1u;
        artifacts->total_buffered_bytes += total_bytes;
        if (e->received_chunks == e->total_chunks) {
            if (!stage_completed_artifact_to_disk(artifacts, new_idx, resolved_evidence_dir)) {
                stats->artifact_errors++;
            }
        }
        return;
    }

    if (idx < 0) {
        stats->artifact_errors++;
        return;
    }
    VsockArtifactEntry *e = &artifacts->entries[(size_t)idx];
    if (e->staged_on_disk || e->received_chunks != seq || e->total_chunks != total_chunks || e->total_bytes != total_bytes) {
        artifact_table_remove_at(artifacts, (size_t)idx, true);
        stats->artifact_errors++;
        return;
    }
    size_t remaining = e->total_bytes - e->received_bytes;
    uint8_t *chunk_bytes = NULL;
    size_t chunk_len = 0;
    const char *err_reason = "artifact chunk decode failed";
    if (remaining == 0 ||
        decode_base64_bounded(
            json_string_value(b64_val),
            json_string_length(b64_val),
            remaining,
            &chunk_bytes,
            &chunk_len,
            &err_reason
        ) != 0) {
        artifact_table_remove_at(artifacts, (size_t)idx, true);
        stats->artifact_errors++;
        return;
    }
    memcpy(e->data + e->received_bytes, chunk_bytes, chunk_len);
    free(chunk_bytes);
    e->received_bytes += chunk_len;
    e->received_chunks++;
    if (e->received_chunks == e->total_chunks) {
        if (e->received_bytes != e->total_bytes ||
            !stage_completed_artifact_to_disk(artifacts, (size_t)idx, resolved_evidence_dir)) {
            if (artifact_table_find(artifacts, artifact_id) == idx) {
                artifact_table_remove_at(artifacts, (size_t)idx, true);
            }
            stats->artifact_errors++;
        }
    }
}

static bool materialize_frame_file(
    json_t *frame_obj,
    VsockArtifactTable *artifacts,
    const char *resolved_evidence_dir,
    const char *fixed_target_path,
    char *final_path_out,
    size_t final_path_cap,
    const char **err_reason
) {
    final_path_out[0] = '\0';
    *err_reason = "guest frame artifact unavailable or invalid on host";
    if (!json_is_object(frame_obj)) {
        *err_reason = "frame entry is not a JSON object";
        return false;
    }

    char staged[SCRY_MAX_PATH];
    staged[0] = '\0';

    json_t *aid_val = json_object_get(frame_obj, "artifact_id");
    if (aid_val != NULL) {
        if (!json_is_string(aid_val)) {
            *err_reason = "artifact_id is not a string";
            return false;
        }
        const char *artifact_id = json_string_value(aid_val);
        VsockArtifactEntry entry;
        if (!artifact_table_take(artifacts, artifact_id, &entry)) {
            *err_reason = "unknown or incomplete chunked artifact";
            return false;
        }
        if (entry.received_chunks != entry.total_chunks || entry.received_bytes != entry.total_bytes) {
            free(entry.data);
            if (entry.staged_on_disk && entry.staged_path[0] != '\0') {
                (void)unlink(entry.staged_path);
            }
            *err_reason = "incomplete chunked artifact";
            return false;
        }
        if (entry.staged_on_disk && entry.staged_path[0] != '\0') {
            snprintf(staged, sizeof(staged), "%s", entry.staged_path);
        } else {
            if (!entry.data || !has_png_signature(entry.data, entry.total_bytes)) {
                free(entry.data);
                *err_reason = "invalid PNG signature";
                return false;
            }
            if (create_staged_png_file(resolved_evidence_dir, entry.data, entry.total_bytes, staged, sizeof(staged)) != 0) {
                free(entry.data);
                *err_reason = "failed to stage PNG artifact";
                return false;
            }
            free(entry.data);
        }
    } else {
        json_t *b64_val = json_object_get(frame_obj, "png_base64");
        if (b64_val == NULL) {
            *err_reason = "guest frame artifact unavailable or invalid on host";
            return false;
        }
        if (!json_is_string(b64_val)) {
            *err_reason = "png_base64 is not a string";
            return false;
        }
        uint8_t *png_bytes = NULL;
        size_t png_len = 0;
        if (decode_base64_bounded(
                json_string_value(b64_val),
                json_string_length(b64_val),
                SCRY_GLASS_MAX_ARTIFACT_BYTES,
                &png_bytes,
                &png_len,
                err_reason
            ) != 0) {
            return false;
        }
        if (!has_png_signature(png_bytes, png_len)) {
            free(png_bytes);
            *err_reason = "invalid PNG signature";
            return false;
        }
        if (create_staged_png_file(resolved_evidence_dir, png_bytes, png_len, staged, sizeof(staged)) != 0) {
            free(png_bytes);
            *err_reason = "failed to write PNG artifact";
            return false;
        }
        free(png_bytes);
    }

    if (fixed_target_path != NULL && fixed_target_path[0] != '\0') {
        if (renamex_np(staged, fixed_target_path, RENAME_EXCL) != 0) {
            (void)unlink(staged);
            *err_reason = "failed to install PNG artifact";
            return false;
        }
        snprintf(final_path_out, final_path_cap, "%s", fixed_target_path);
        return true;
    }

    if (install_staged_unique_frame(staged, resolved_evidence_dir, final_path_out, final_path_cap) != 0) {
        (void)unlink(staged);
        *err_reason = "failed to install unique PNG artifact";
        return false;
    }
    return true;
}

static json_t *make_artifact_invalid_reply(json_t *orig_reply, const char *message) {
    json_t *err_reply = json_object();
    if (!err_reply) {
        return NULL;
    }
    json_t *id_val = json_object_get(orig_reply, "id");
    json_t *aid_val = json_object_get(orig_reply, "action_id");
    json_object_set_new(err_reply, "v", json_integer((json_int_t)SCRY_IPC_VERSION));
    json_object_set_new(err_reply, "type", json_string("reply"));
    if (id_val) {
        json_object_set(err_reply, "id", id_val);
    } else {
        json_object_set_new(err_reply, "id", json_integer(0));
    }
    if (aid_val) {
        json_object_set(err_reply, "action_id", aid_val);
    } else {
        json_object_set_new(err_reply, "action_id", json_integer(0));
    }
    json_object_set_new(err_reply, "ok", json_false());
    json_t *err_obj = json_pack(
        "{s:s, s:s}",
        "code",
        SCRY_VM_ERR_ARTIFACT_INVALID,
        "message",
        (message && message[0]) ? message : "guest frame artifact unavailable or invalid on host"
    );
    if (!err_obj) {
        json_decref(err_reply);
        return NULL;
    }
    json_object_set_new(err_reply, "error", err_obj);
    return err_reply;
}

static json_int_t json_obj_int_or(json_t *obj, const char *key, json_int_t fallback) {
    if (!json_is_object(obj)) {
        return fallback;
    }
    json_t *v = json_object_get(obj, key);
    return json_is_integer(v) ? json_integer_value(v) : fallback;
}

static double json_obj_num_or(json_t *obj, const char *key, double fallback) {
    if (!json_is_object(obj)) {
        return fallback;
    }
    json_t *v = json_object_get(obj, key);
    return json_is_number(v) ? json_number_value(v) : fallback;
}

static bool json_obj_bool_or(json_t *obj, const char *key, bool fallback) {
    if (!json_is_object(obj)) {
        return fallback;
    }
    json_t *v = json_object_get(obj, key);
    return json_is_boolean(v) ? (json_boolean_value(v) ? true : false) : fallback;
}

static int write_host_film_manifest(
    json_t *root,
    json_t *data,
    json_t *frames_arr,
    const char *manifest_path
) {
    size_t n = json_array_size(frames_arr);
    json_t *first_frame = n > 0 ? json_array_get(frames_arr, 0) : NULL;

    json_int_t action_id = json_obj_int_or(data, "action_id", json_obj_int_or(root, "action_id", 0));
    json_int_t nominal_hz = json_obj_int_or(data, "nominal_hz", json_obj_int_or(first_frame, "nominal_hz", 0));
    double backing_scale = json_obj_num_or(data, "backing_scale", json_obj_num_or(first_frame, "backing_scale", 1.0));
    json_int_t dropped_frames = json_obj_int_or(data, "dropped_frames", 0);
    bool continuous = json_obj_bool_or(data, "continuous", false);
    bool promotion_120hz = json_obj_bool_or(data, "promotion_120hz_measured", false);
    double median_interval_ms = json_obj_num_or(data, "median_interval_ms", 0.0);

    json_t *manifest = json_pack(
        "{s:i, s:I, s:I, s:f, s:I, s:I, s:b, s:b, s:f, s:O}",
        "v",
        SCRY_IPC_VERSION,
        "action_id",
        action_id,
        "nominal_hz",
        nominal_hz,
        "backing_scale",
        backing_scale,
        "frame_count",
        (json_int_t)n,
        "dropped_frames",
        dropped_frames,
        "continuous",
        continuous ? 1 : 0,
        "promotion_120hz_measured",
        promotion_120hz ? 1 : 0,
        "median_interval_ms",
        median_interval_ms,
        "frames",
        frames_arr
    );
    if (!manifest) {
        return -1;
    }
    char *text = json_dumps(manifest, JSON_COMPACT);
    json_decref(manifest);
    if (!text) {
        return -1;
    }
    size_t tlen = strlen(text);
    char *with_nl = (char *)realloc(text, tlen + 2u);
    if (!with_nl) {
        free(text);
        return -1;
    }
    with_nl[tlen] = '\n';
    with_nl[tlen + 1u] = '\0';
    int rc = scry_vm_atomic_write_file(manifest_path, with_nl, tlen + 1u, 0600);
    free(with_nl);
    return rc;
}

static void drain_remaining_frame_artifacts(json_t *frames_arr, size_t start_idx, VsockArtifactTable *artifacts) {
    size_t n = json_array_size(frames_arr);
    for (size_t i = start_idx; i < n; i++) {
        json_t *item = json_array_get(frames_arr, i);
        if (!json_is_object(item)) {
            continue;
        }
        json_t *aid_val = json_object_get(item, "artifact_id");
        if (json_is_string(aid_val)) {
            (void)artifact_table_take(artifacts, json_string_value(aid_val), NULL);
        }
    }
}

static int push_json_line(VsockOutQueue *host_out, json_t *obj) {
    char *encoded = json_dumps(obj, JSON_COMPACT);
    if (!encoded) {
        errno = ENOMEM;
        return -1;
    }
    size_t elen = strlen(encoded);
    if (elen > SCRY_MAX_LINE_BYTES) {
        free(encoded);
        errno = EMSGSIZE;
        return -1;
    }
    int rc = out_queue_push(host_out, encoded, elen);
    if (rc == 0) {
        rc = out_queue_push(host_out, "\n", 1);
    }
    free(encoded);
    return rc;
}

static int process_guest_line(
    const char *line,
    size_t line_len,
    const char *resolved_evidence_dir,
    pid_t remap_hello_pid,
    VsockArtifactTable *artifacts,
    ScryVsockBridgeStats *stats,
    VsockOutQueue *host_out
) {
    stats->frames_guest_to_host++;
    bool has_evidence = (resolved_evidence_dir && resolved_evidence_dir[0] != '\0');
    bool should_parse =
        memmem(line, line_len, "\"hello\"", 7) != NULL ||
        memmem(line, line_len, "\"artifact_chunk\"", 16) != NULL ||
        (has_evidence &&
         (memmem(line, line_len, "\"frame\"", 7) != NULL ||
          memmem(line, line_len, "\"frames\"", 8) != NULL));

    if (should_parse) {
        json_t *root = json_loadb(line, line_len, 0, NULL);
        if (root && json_is_object(root)) {
            json_t *type_val = json_object_get(root, "type");
            const char *type = json_is_string(type_val) ? json_string_value(type_val) : NULL;

            if (type && strcmp(type, "artifact_chunk") == 0) {
                if (has_evidence) {
                    handle_artifact_chunk(root, resolved_evidence_dir, artifacts, stats);
                }
                json_decref(root);
                return 0;
            }

            if (type && strcmp(type, "hello") == 0) {
                if (remap_hello_pid > 0) {
                    json_t *orig_pid = json_object_get(root, "pid");
                    if (json_is_integer(orig_pid) && json_integer_value(orig_pid) > 0) {
                        json_object_set(root, "guest_pid", orig_pid);
                        json_object_set_new(root, "pid", json_integer((json_int_t)remap_hello_pid));
                    } else {
                        json_object_set_new(root, "guest_pid", json_integer(0));
                        json_object_set_new(root, "pid", json_integer(0));
                        json_object_set_new(root, "guest_target_unresolved", json_true());
                    }
                }
                json_object_set_new(root, "stage", json_string("glass"));
                json_object_set_new(root, "host", json_string("vm"));
                json_object_set_new(root, "protocol", json_string(SCRY_PROBE_PROTOCOL_NAME));
                int rc = push_json_line(host_out, root);
                json_decref(root);
                return rc;
            }

            if (has_evidence && type && strcmp(type, "reply") == 0 &&
                json_is_true(json_object_get(root, "ok"))) {
                json_t *data = json_object_get(root, "data");
                if (json_is_object(data)) {
                    json_t *frame_val = json_object_get(data, "frame");
                    json_t *frames_val = json_object_get(data, "frames");
                    bool mutated = false;
                    bool failed = false;
                    const char *fail_msg = "guest frame artifact unavailable or invalid on host";
                    char single_frame_path[SCRY_MAX_PATH];
                    single_frame_path[0] = '\0';

                    if (frame_val != NULL) {
                        if (!materialize_frame_file(
                                frame_val,
                                artifacts,
                                resolved_evidence_dir,
                                NULL,
                                single_frame_path,
                                sizeof(single_frame_path),
                                &fail_msg
                            )) {
                            failed = true;
                        } else {
                            json_object_set_new(frame_val, "path", json_string(single_frame_path));
                            json_object_del(frame_val, "artifact_id");
                            json_object_del(frame_val, "png_base64");
                            json_object_del(frame_val, "png_base64_omitted");
                            mutated = true;
                        }
                    }

                    if (!failed && frames_val != NULL) {
                        if (!json_is_array(frames_val)) {
                            fail_msg = "frames is not an array";
                            failed = true;
                        } else {
                            char film_dir[SCRY_MAX_PATH];
                            char manifest_path[SCRY_MAX_PATH];
                            film_dir[0] = '\0';
                            manifest_path[0] = '\0';
                            if (create_unique_film_dir(resolved_evidence_dir, film_dir, sizeof(film_dir)) != 0) {
                                drain_remaining_frame_artifacts(frames_val, 0, artifacts);
                                fail_msg = "failed to create unique host film directory";
                                failed = true;
                            } else {
                                int mn = snprintf(manifest_path, sizeof(manifest_path), "%s/manifest.json", film_dir);
                                if (mn < 0 || (size_t)mn >= sizeof(manifest_path)) {
                                    drain_remaining_frame_artifacts(frames_val, 0, artifacts);
                                    fail_msg = "film manifest path too long";
                                    failed = true;
                                } else {
                                    size_t n = json_array_size(frames_val);
                                    uint64_t film_written = 0;
                                    for (size_t i = 0; i < n; i++) {
                                        json_t *item = json_array_get(frames_val, i);
                                        char frame_path[SCRY_MAX_PATH];
                                        char installed_path[SCRY_MAX_PATH];
                                        int fn = snprintf(
                                            frame_path,
                                            sizeof(frame_path),
                                            "%s/frame-%04zu.png",
                                            film_dir,
                                            i
                                        );
                                        if (fn < 0 || (size_t)fn >= sizeof(frame_path)) {
                                            drain_remaining_frame_artifacts(frames_val, i, artifacts);
                                            fail_msg = "film frame output path too long";
                                            failed = true;
                                            break;
                                        }
                                        if (!materialize_frame_file(
                                                item,
                                                artifacts,
                                                resolved_evidence_dir,
                                                frame_path,
                                                installed_path,
                                                sizeof(installed_path),
                                                &fail_msg
                                            )) {
                                            drain_remaining_frame_artifacts(frames_val, i + 1u, artifacts);
                                            failed = true;
                                            break;
                                        }
                                        json_object_set_new(item, "path", json_string(installed_path));
                                        json_object_del(item, "artifact_id");
                                        json_object_del(item, "png_base64");
                                        json_object_del(item, "png_base64_omitted");
                                        film_written++;
                                    }
                                    if (!failed) {
                                        if (write_host_film_manifest(root, data, frames_val, manifest_path) != 0) {
                                            fail_msg = "failed to write host film manifest";
                                            failed = true;
                                        } else {
                                            json_object_set_new(data, "manifest_path", json_string(manifest_path));
                                            json_object_set_new(data, "dir", json_string(film_dir));
                                            stats->artifacts_materialized += film_written;
                                            mutated = true;
                                        }
                                    }
                                }
                                if (failed) {
                                    (void)scry_vm_remove_tree_unchecked(film_dir);
                                }
                            }
                        }
                    } else if (failed && frames_val != NULL && json_is_array(frames_val)) {
                        drain_remaining_frame_artifacts(frames_val, 0, artifacts);
                    }

                    if (failed) {
                        if (single_frame_path[0] != '\0') {
                            (void)unlink(single_frame_path);
                        }
                        stats->artifact_errors++;
                        json_t *err_reply = make_artifact_invalid_reply(root, fail_msg);
                        json_decref(root);
                        if (!err_reply) {
                            errno = ENOMEM;
                            return -1;
                        }
                        int rc = push_json_line(host_out, err_reply);
                        json_decref(err_reply);
                        return rc;
                    }

                    if (single_frame_path[0] != '\0') {
                        stats->artifacts_materialized++;
                    }

                    if (mutated) {
                        int rc = push_json_line(host_out, root);
                        json_decref(root);
                        return rc;
                    }
                }
            }
        }
        if (root) {
            json_decref(root);
        }
    }

    if (line_len > SCRY_MAX_LINE_BYTES) {
        errno = EMSGSIZE;
        return -1;
    }
    if (out_queue_push(host_out, line, line_len) != 0) {
        return -1;
    }
    return out_queue_push(host_out, "\n", 1);
}

static int drain_lines(
    VsockLineBuf *in_buf,
    bool from_guest,
    const char *resolved_evidence_dir,
    pid_t remap_hello_pid,
    VsockArtifactTable *artifacts,
    ScryVsockBridgeStats *stats,
    VsockOutQueue *dst_out
) {
    size_t consumed = 0;
    while (consumed < in_buf->len) {
        char *nl = (char *)memchr(in_buf->data + consumed, '\n', in_buf->len - consumed);
        if (!nl) {
            break;
        }
        size_t line_len = (size_t)(nl - (in_buf->data + consumed));
        size_t trimmed_len = line_len;
        if (trimmed_len > 0 && in_buf->data[consumed + trimmed_len - 1] == '\r') {
            trimmed_len--;
        }
        note_bridge_activity();
        int rc = 0;
        if (from_guest) {
            rc = process_guest_line(
                in_buf->data + consumed,
                trimmed_len,
                resolved_evidence_dir,
                remap_hello_pid,
                artifacts,
                stats,
                dst_out
            );
        } else {
            stats->frames_host_to_guest++;
            if (trimmed_len > SCRY_MAX_LINE_BYTES) {
                errno = EMSGSIZE;
                return -1;
            }
            rc = out_queue_push(dst_out, in_buf->data + consumed, trimmed_len);
            if (rc == 0) {
                rc = out_queue_push(dst_out, "\n", 1);
            }
        }
        if (rc != 0) {
            return -1;
        }
        consumed += line_len + 1u;
    }
    if (consumed > 0) {
        size_t rem = in_buf->len - consumed;
        if (rem > 0) {
            memmove(in_buf->data, in_buf->data + consumed, rem);
        }
        in_buf->len = rem;
    }
    return 0;
}

static int flush_queue(int fd, VsockOutQueue *q, bool *write_broken) {
    while (q->head < q->tail) {
        ssize_t n = write(fd, q->data + q->head, q->tail - q->head);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return 0;
            }
            if (errno == EPIPE || errno == ECONNRESET || errno == ENOTCONN) {
                *write_broken = true;
                q->head = q->tail;
                return 0;
            }
            return -1;
        }
        if (n == 0) {
            return 0;
        }
        q->head += (size_t)n;
    }
    if (q->head == q->tail) {
        q->head = 0;
        q->tail = 0;
    }
    return 0;
}

static void configure_socket_nosigpipe(int fd) {
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
}

int scry_vsock_bridge_run_ex(
    int host_fd,
    int guest_fd,
    const char *evidence_dir,
    pid_t remap_hello_pid,
    volatile int *stop_flag,
    ScryVsockBridgeStats *stats_out
) {
    ScryVsockBridgeStats stats;
    memset(&stats, 0, sizeof(stats));
    if (stats_out) {
        *stats_out = stats;
    }
    if (host_fd < 0 || guest_fd < 0) {
        errno = EBADF;
        return -1;
    }

    char resolved_evidence_dir[SCRY_MAX_PATH];
    resolved_evidence_dir[0] = '\0';
    bool has_evidence_dir = (evidence_dir != NULL && evidence_dir[0] != '\0');
    if (has_evidence_dir) {
        if (scry_vm_mkdir_p(evidence_dir, 0700) != 0) {
            return -1;
        }
        char resolved[PATH_MAX];
        if (realpath(evidence_dir, resolved) != NULL && strlen(resolved) < sizeof(resolved_evidence_dir)) {
            snprintf(resolved_evidence_dir, sizeof(resolved_evidence_dir), "%s", resolved);
        } else if (strlen(evidence_dir) < sizeof(resolved_evidence_dir)) {
            snprintf(resolved_evidence_dir, sizeof(resolved_evidence_dir), "%s", evidence_dir);
        } else {
            errno = ENAMETOOLONG;
            return -1;
        }
    }

    int host_orig_flags = fcntl(host_fd, F_GETFL);
    int guest_orig_flags = fcntl(guest_fd, F_GETFL);
    if (host_orig_flags < 0 || guest_orig_flags < 0) {
        return -1;
    }
    if (fcntl(host_fd, F_SETFL, host_orig_flags | O_NONBLOCK) < 0 ||
        fcntl(guest_fd, F_SETFL, guest_orig_flags | O_NONBLOCK) < 0) {
        return -1;
    }
    configure_socket_nosigpipe(host_fd);
    configure_socket_nosigpipe(guest_fd);

    VsockLineBuf host_in = {0};
    VsockLineBuf guest_in = {0};
    VsockOutQueue host_out = {0};
    VsockOutQueue guest_out = {0};
    VsockArtifactTable artifacts = {0};

    bool host_eof = false;
    bool guest_eof = false;
    bool host_wr_closed = false;
    bool guest_wr_closed = false;
    int rc = 0;

    size_t host_in_cap = SCRY_MAX_LINE_BYTES + 2u;
    size_t guest_in_cap = has_evidence_dir ? (SCRY_VSOCK_ARTIFACT_LINE_CAP + 2u) : (SCRY_MAX_LINE_BYTES + 2u);

    char read_buf[16384];

    for (;;) {
        if (stop_flag && *stop_flag) {
            break;
        }
        if (host_eof && !guest_wr_closed && out_queue_pending(&guest_out) == 0) {
            (void)shutdown(guest_fd, SHUT_WR);
            guest_wr_closed = true;
        }
        if (guest_eof && !host_wr_closed && out_queue_pending(&host_out) == 0) {
            (void)shutdown(host_fd, SHUT_WR);
            host_wr_closed = true;
        }
        if (host_eof && guest_eof && out_queue_pending(&host_out) == 0 && out_queue_pending(&guest_out) == 0) {
            break;
        }
        if (host_wr_closed && guest_wr_closed) {
            break;
        }

        struct pollfd fds[2];
        fds[0].fd = host_fd;
        fds[0].events = 0;
        fds[0].revents = 0;
        if (!host_eof && !guest_wr_closed && out_queue_pending(&guest_out) < SCRY_VSOCK_OUT_HIGH_WATER) {
            fds[0].events |= POLLIN;
        }
        if (!host_wr_closed && out_queue_pending(&host_out) > 0) {
            fds[0].events |= POLLOUT;
        }
        if (fds[0].events == 0) {
            fds[0].fd = -1;
        }

        fds[1].fd = guest_fd;
        fds[1].events = 0;
        fds[1].revents = 0;
        if (!guest_eof && !host_wr_closed && out_queue_pending(&host_out) < SCRY_VSOCK_OUT_HIGH_WATER) {
            fds[1].events |= POLLIN;
        }
        if (!guest_wr_closed && out_queue_pending(&guest_out) > 0) {
            fds[1].events |= POLLOUT;
        }
        if (fds[1].events == 0) {
            fds[1].fd = -1;
        }

        if (fds[0].fd < 0 && fds[1].fd < 0) {
            break;
        }

        int pr = poll(fds, 2, 50);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            rc = -1;
            break;
        }
        if (pr == 0) {
            continue;
        }

        if (fds[0].fd >= 0 && (fds[0].revents & (POLLIN | POLLHUP | POLLERR))) {
            for (;;) {
                ssize_t n = read(host_fd, read_buf, sizeof(read_buf));
                if (n < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        break;
                    }
                    if (errno == ECONNRESET) {
                        host_eof = true;
                        break;
                    }
                    rc = -1;
                    break;
                }
                if (n == 0) {
                    host_eof = true;
                    break;
                }
                stats.bytes_host_to_guest += (uint64_t)n;
                if (line_buf_append(&host_in, read_buf, (size_t)n, host_in_cap) != 0 ||
                    drain_lines(
                        &host_in,
                        false,
                        resolved_evidence_dir,
                        remap_hello_pid,
                        &artifacts,
                        &stats,
                        &guest_out
                    ) != 0) {
                    rc = -1;
                    break;
                }
                if (out_queue_pending(&guest_out) >= SCRY_VSOCK_OUT_HIGH_WATER) {
                    break;
                }
            }
            if (rc != 0) {
                break;
            }
            if (host_eof && host_in.len > 0) {
                if (line_buf_append(&host_in, "\n", 1, host_in_cap) != 0 ||
                    drain_lines(
                        &host_in,
                        false,
                        resolved_evidence_dir,
                        remap_hello_pid,
                        &artifacts,
                        &stats,
                        &guest_out
                    ) != 0) {
                    rc = -1;
                    break;
                }
            }
        }

        if (fds[1].fd >= 0 && (fds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            for (;;) {
                ssize_t n = read(guest_fd, read_buf, sizeof(read_buf));
                if (n < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        break;
                    }
                    if (errno == ECONNRESET) {
                        guest_eof = true;
                        break;
                    }
                    rc = -1;
                    break;
                }
                if (n == 0) {
                    guest_eof = true;
                    break;
                }
                stats.bytes_guest_to_host += (uint64_t)n;
                if (line_buf_append(&guest_in, read_buf, (size_t)n, guest_in_cap) != 0 ||
                    drain_lines(
                        &guest_in,
                        true,
                        resolved_evidence_dir,
                        remap_hello_pid,
                        &artifacts,
                        &stats,
                        &host_out
                    ) != 0) {
                    rc = -1;
                    break;
                }
                if (out_queue_pending(&host_out) >= SCRY_VSOCK_OUT_HIGH_WATER) {
                    break;
                }
            }
            if (rc != 0) {
                break;
            }
            if (guest_eof && guest_in.len > 0) {
                if (line_buf_append(&guest_in, "\n", 1, guest_in_cap) != 0 ||
                    drain_lines(
                        &guest_in,
                        true,
                        resolved_evidence_dir,
                        remap_hello_pid,
                        &artifacts,
                        &stats,
                        &host_out
                    ) != 0) {
                    rc = -1;
                    break;
                }
            }
        }

        if (!guest_wr_closed && out_queue_pending(&guest_out) > 0) {
            if (flush_queue(guest_fd, &guest_out, &guest_wr_closed) != 0) {
                rc = -1;
                break;
            }
        }
        if (!host_wr_closed && out_queue_pending(&host_out) > 0) {
            if (flush_queue(host_fd, &host_out, &host_wr_closed) != 0) {
                rc = -1;
                break;
            }
        }
    }

    (void)fcntl(host_fd, F_SETFL, host_orig_flags);
    (void)fcntl(guest_fd, F_SETFL, guest_orig_flags);
    line_buf_free(&host_in);
    line_buf_free(&guest_in);
    out_queue_free(&host_out);
    out_queue_free(&guest_out);
    artifact_table_free(&artifacts);

    if (stats_out) {
        *stats_out = stats;
    }
    return rc;
}

int scry_vsock_bridge_run(
    int host_fd,
    int guest_fd,
    const char *evidence_dir,
    volatile int *stop_flag,
    ScryVsockBridgeStats *stats_out
) {
    return scry_vsock_bridge_run_ex(host_fd, guest_fd, evidence_dir, 0, stop_flag, stats_out);
}
