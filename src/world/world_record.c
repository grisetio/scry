#define _DARWIN_C_SOURCE

#include "world_internal.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define WORLD_RECORD_MAX_FRAMES 100000u
#define WORLD_RECORD_MAX_BYTES (64u * 1024u * 1024u)

static void absorb_frame(json_t *truth, json_t *endpoints, const json_t *frame) {
    if (!json_is_object(frame)) {
        return;
    }
    json_t *type = json_object_get(frame, "type");
    json_t *key = json_object_get(frame, "key");
    if (json_is_string(type) && strcmp(json_string_value(type), "observation") == 0 && json_is_string(key)) {
        json_t *val = json_object_get(frame, "value");
        world_json_set_path(truth, json_string_value(key), val ? json_deep_copy(val) : json_null());
        return;
    }
    const char *state_keys[] = {"ground_truth", "state"};
    bool absorbed = false;
    for (size_t i = 0; i < 2; i++) {
        json_t *s = json_object_get(frame, state_keys[i]);
        if (json_is_object(s)) {
            world_json_deep_merge(truth, s);
            absorbed = true;
        }
    }
    json_t *result = json_object_get(frame, "result");
    if (result && !json_is_false(json_object_get(frame, "ok"))) {
        const char *method_keys[] = {"method", "op", "cmd"};
        for (size_t i = 0; i < 3; i++) {
            json_t *m = json_object_get(frame, method_keys[i]);
            if (json_is_string(m)) {
                json_object_set_new(endpoints, json_string_value(m), json_deep_copy(result));
                break;
            }
        }
        if (json_is_object(result)) {
            world_json_deep_merge(truth, result);
        }
        absorbed = true;
    }
    if (!absorbed && !json_object_get(frame, "id") && !json_object_get(frame, "type") &&
        !json_object_get(frame, "ok")) {
        world_json_deep_merge(truth, frame);
    }
}

static uint64_t realtime_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int write_atomic(const char *path, const char *text, char *err_buf, size_t err_size) {
    char tmp[PATH_MAX];
    int n = snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid());
    if (n < 0 || (size_t)n >= sizeof(tmp)) {
        world_set_err(err_buf, err_size, "output path too long");
        return -1;
    }
    FILE *f = fopen(tmp, "wb");
    if (!f) {
        world_set_err(err_buf, err_size, "cannot write %s: %s", tmp, strerror(errno));
        return -1;
    }
    size_t len = strlen(text);
    bool ok = fwrite(text, 1, len, f) == len && fwrite("\n", 1, 1, f) == 1;
    ok = (fflush(f) == 0) && ok;
    ok = (fsync(fileno(f)) == 0) && ok;
    ok = (fclose(f) == 0) && ok;
    if (!ok || rename(tmp, path) != 0) {
        int saved = errno;
        unlink(tmp);
        world_set_err(err_buf, err_size, "cannot write %s: %s", path, strerror(saved));
        return -1;
    }
    return 0;
}

static void take_line(json_t *frames, size_t *skipped, const char *line, size_t len) {
    while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == ' ' || line[len - 1] == '\t')) {
        len--;
    }
    if (len == 0) {
        return;
    }
    json_error_t jerr;
    json_t *v = json_loadb(line, len, JSON_DECODE_ANY, &jerr);
    if (!v || json_array_size(frames) >= WORLD_RECORD_MAX_FRAMES) {
        json_decref(v);
        (*skipped)++;
        return;
    }
    json_array_append_new(frames, v);
}

int scry_world_record_socket(
    const char *socket_path,
    const char *out_preset_path,
    int timeout_ms,
    size_t *out_frames,
    char *err_buf,
    size_t err_size) {
    if (err_buf && err_size) {
        err_buf[0] = '\0';
    }
    if (out_frames) {
        *out_frames = 0;
    }
    if (!socket_path || !*socket_path || !out_preset_path || !*out_preset_path) {
        world_set_err(err_buf, err_size, "socket path and output preset path required");
        return -1;
    }
    if (timeout_ms < 0) {
        timeout_ms = 0;
    }
    int fd = scry_ipc_connect_unix(socket_path, timeout_ms > 0 ? timeout_ms : 1000);
    if (fd < 0) {
        world_set_err(err_buf, err_size, "cannot connect to %s: %s", socket_path, strerror(errno));
        return -1;
    }
    json_t *frames = json_array();
    size_t skipped = 0;
    size_t total = 0;
    bool eof = false;
    bool truncated = false;
    char *pending = NULL;
    size_t plen = 0;
    uint64_t deadline = scry_monotonic_ns() + (uint64_t)timeout_ms * 1000000ULL;
    char chunk[16384];
    for (;;) {
        uint64_t now = scry_monotonic_ns();
        if (now >= deadline) {
            break;
        }
        uint64_t rem_ms = (deadline - now + 999999ULL) / 1000000ULL;
        struct pollfd pfd = {.fd = fd, .events = POLLIN, .revents = 0};
        int pr = poll(&pfd, 1, rem_ms > (uint64_t)INT_MAX ? INT_MAX : (int)rem_ms);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (pr == 0) {
            break;
        }
        ssize_t n = recv(fd, chunk, sizeof(chunk), 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) {
                continue;
            }
            break;
        }
        if (n == 0) {
            eof = true;
            break;
        }
        total += (size_t)n;
        if (total > WORLD_RECORD_MAX_BYTES) {
            truncated = true;
            break;
        }
        char *grown = realloc(pending, plen + (size_t)n + 1);
        if (!grown) {
            truncated = true;
            break;
        }
        pending = grown;
        memcpy(pending + plen, chunk, (size_t)n);
        plen += (size_t)n;
        size_t start = 0;
        for (size_t i = 0; i < plen; i++) {
            if (pending[i] == '\n') {
                take_line(frames, &skipped, pending + start, i - start);
                start = i + 1;
            }
        }
        if (start > 0) {
            memmove(pending, pending + start, plen - start);
            plen -= start;
        }
    }
    close(fd);
    if (eof && plen > 0) {
        take_line(frames, &skipped, pending, plen);
        plen = 0;
    }
    size_t partial_bytes = plen;
    free(pending);
    json_t *truth = json_object();
    json_t *endpoints = json_object();
    size_t i;
    json_t *frame;
    json_array_foreach(frames, i, frame) {
        absorb_frame(truth, endpoints, frame);
    }
    size_t count = json_array_size(frames);
    json_t *doc = json_pack(
        "{s:s, s:i, s:b, s:s, s:I, s:s, s:I, s:I, s:b, s:b, s:o, s:o, s:o, s:o}",
        "format",
        "scry-world-preset",
        "v",
        1,
        "read_only",
        1,
        "source_socket",
        socket_path,
        "recorded_at_ns",
        (json_int_t)realtime_ns(),
        "preset",
        "empty",
        "skipped_lines",
        (json_int_t)skipped,
        "partial_trailing_bytes",
        (json_int_t)partial_bytes,
        "ended_by_eof",
        eof,
        "truncated",
        truncated,
        "frames",
        frames,
        "ground_truth",
        truth,
        "endpoints",
        endpoints,
        "rules",
        json_array());
    if (!doc) {
        world_set_err(err_buf, err_size, "out of memory");
        return -1;
    }
    char *text = json_dumps(doc, JSON_INDENT(2));
    json_decref(doc);
    if (!text) {
        world_set_err(err_buf, err_size, "out of memory");
        return -1;
    }
    int rc = write_atomic(out_preset_path, text, err_buf, err_size);
    free(text);
    if (rc == 0 && out_frames) {
        *out_frames = count;
    }
    return rc;
}
