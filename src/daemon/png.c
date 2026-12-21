#include "daemon.h"

#include <arpa/inet.h>

static const uint8_t signature[] = {137, 80, 78, 71, 13, 10, 26, 10};

static uint32_t load32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return ntohl(v);
}

static void store32(uint8_t *p, uint32_t v) {
    v = htonl(v);
    memcpy(p, &v, 4);
}

static uint32_t checksum(const uint8_t *p, size_t n) {
    uint32_t table[256];
    for (unsigned i = 0; i < 256; i++) {
        uint32_t v = i;
        for (int j = 0; j < 8; j++) v = (v >> 1) ^ ((v & 1) ? 0xedb88320u : 0);
        table[i] = v;
    }
    uint32_t crc = UINT32_MAX;
    for (size_t i = 0; i < n; i++) crc = (crc >> 8) ^ table[(crc ^ p[i]) & 255];
    return ~crc;
}

static uint32_t adler(const uint8_t *p, size_t n) {
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < n; i++) {
        a = (a + p[i]) % 65521;
        b = (b + a) % 65521;
    }
    return (b << 16) | a;
}

typedef struct {
    const uint8_t *data;
    size_t bit, limit;
    bool invalid;
} Bits;

typedef struct {
    int count[16], symbols[288];
} Codes;

static unsigned take(Bits *b, unsigned n) {
    if (b->invalid || b->bit + n > b->limit) {
        b->invalid = true;
        return 0;
    }
    unsigned v = 0;
    for (unsigned i = 0; i < n; i++) {
        size_t k = b->bit++;
        v |= ((b->data[k / 8] >> (k % 8)) & 1u) << i;
    }
    return v;
}

static bool alphabet(Codes *c, const uint8_t *width, int n) {
    *c = (Codes){0};
    for (int i = 0; i < n; i++) c->count[width[i]]++;
    int remaining = 1, index = 0;
    for (int k = 1; k <= 15; k++) {
        remaining = remaining * 2 - c->count[k];
        if (remaining < 0) return false;
        for (int i = 0; i < n; i++) if (width[i] == k) c->symbols[index++] = i;
    }
    return true;
}

static int symbol(Bits *b, const Codes *c) {
    int index = 0, code = 0;
    for (int k = 1; k <= 15; k++) {
        code = code * 2 + (int)take(b, 1);
        if (b->invalid) return -1;
        if (code < c->count[k]) return c->symbols[index + code];
        code -= c->count[k];
        index += c->count[k];
    }
    return -1;
}

static bool tables(Bits *b, unsigned mode, Codes *lit, Codes *dist) {
    uint8_t widths[320];
    int nl = 288, nd = 32;
    if (mode == 1) {
        for (int i = 0; i < nl; i++) widths[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
        memset(widths + nl, 5, nd);
    } else {
        static const int order[] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
        nl = 257 + (int)take(b, 5);
        nd = 1 + (int)take(b, 5);
        int nc = 4 + (int)take(b, 4);
        uint8_t sizes[19] = {0};
        for (int i = 0; i < nc; i++) sizes[order[i]] = (uint8_t)take(b, 3);
        Codes sizes_table;
        if (b->invalid || nl > 286 || !alphabet(&sizes_table, sizes, 19)) return false;
        for (int i = 0; i < nl + nd;) {
            int v = symbol(b, &sizes_table);
            if (v < 0 || (v == 16 && !i)) return false;
            if (v <= 15) widths[i++] = (uint8_t)v;
            else {
                int repeat = v == 18 ? 11 + (int)take(b, 7) : 3 + (int)take(b, v == 16 ? 2 : 3);
                if (i + repeat > nl + nd) return false;
                memset(widths + i, v == 16 ? widths[i - 1] : 0, repeat);
                i += repeat;
            }
        }
    }
    return widths[256] && alphabet(lit, widths, nl) && alphabet(dist, widths + nl, nd);
}

static bool expand(const uint8_t *data, size_t n, uint8_t *raw, size_t size) {
    if (n < 6 || (data[0] & 15) != 8 || data[0] > 120 || (data[1] & 32) ||
        (data[0] * 256 + data[1]) % 31) return false;
    Bits b = {.data = data + 2, .limit = (n - 6) * 8};
    size_t used = 0;
    bool last;
    do {
        last = take(&b, 1);
        unsigned mode = take(&b, 2);
        if (b.invalid || mode == 3) return false;
        if (!mode) {
            b.bit = (b.bit + 7) & ~(size_t)7;
            unsigned len = take(&b, 16);
            if (take(&b, 16) != (len ^ 65535) || b.invalid || len > size - used ||
                b.bit + len * 8 > b.limit) return false;
            memcpy(raw + used, b.data + b.bit / 8, len);
            used += len;
            b.bit += len * 8;
            continue;
        }
        Codes lit, dist;
        if (!tables(&b, mode, &lit, &dist)) return false;
        for (;;) {
            int value = symbol(&b, &lit);
            if (value == 256) break;
            if (value < 0 || value > 285 || used >= size) return false;
            if (value < 256) raw[used++] = (uint8_t)value;
            else {
                static const unsigned base[] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,
                                                 43,51,59,67,83,99,115,131,163,195,227,258};
                unsigned k = (unsigned)value - 257;
                unsigned length = base[k] + take(&b, k < 8 || k == 28 ? 0 : k / 4 - 1);
                int d = symbol(&b, &dist);
                if (d < 0 || d > 29) return false;
                unsigned extra = d < 4 ? 0 : (unsigned)d / 2 - 1;
                size_t back = d < 4 ? (unsigned)d + 1 : ((2u + (d & 1)) << extra) + 1 + take(&b, extra);
                if (b.invalid || back > used || length > size - used) return false;
                for (unsigned i = 0; i < length; i++, used++) raw[used] = raw[used - back];
            }
        }
    } while (!last);
    return (b.bit + 7) / 8 == n - 6 && used == size && adler(raw, size) == load32(data + n - 4);
}

static int paeth(int a, int b, int c) {
    int x = abs(b - c), y = abs(a - c), z = abs(a + b - 2 * c);
    return x <= y && x <= z ? a : y <= z ? b : c;
}

uint8_t *decode_png(const uint8_t *bytes, size_t length, ScryFrameView *frame) {
    if (length < 45 || memcmp(bytes, signature, 8) || load32(bytes + 8) != 13 ||
        memcmp(bytes + 12, "IHDR", 4) || checksum(bytes + 12, 17) != load32(bytes + 29) ||
        bytes[24] != 8 || bytes[26] || bytes[27] || bytes[28]) return NULL;
    uint32_t w = load32(bytes + 16), h = load32(bytes + 20);
    unsigned type = bytes[25];
    unsigned channels = type == 6 ? 4 : type == 2 ? 3 : type == 4 ? 2 : type == 0 ? 1 : 0;
    if (!channels || !w || !h || (uint64_t)w * h > FRAME_LIMIT / 4) return NULL;
    size_t stride = w * channels + 1, size = h * stride, used = 0;
    uint8_t *data = malloc(length), *raw = malloc(size), *pixels = NULL;
    if (!raw || !data) goto finish;
    size_t offset = 33;
    while (offset + 12 <= length) {
        size_t n = load32(bytes + offset);
        const uint8_t *chunk = bytes + offset + 4;
        if (n > length - offset - 12 || checksum(chunk, n + 4) != load32(chunk + n + 4)) goto finish;
        offset += n + 12;
        if (!memcmp(chunk, "IDAT", 4)) {
            memcpy(data + used, chunk + 4, n);
            used += n;
        } else if (!memcmp(chunk, "IEND", 4)) {
            if (n || offset != length || !expand(data, used, raw, size)) goto finish;
            pixels = malloc(w * h * 4);
            break;
        } else if (!(chunk[0] & 32) || !memcmp(chunk, "tRNS", 4)) goto finish;
    }
    if (!pixels) goto finish;
    for (uint32_t y = 0; y < h; y++) {
        uint8_t *row = raw + y * stride + 1;
        unsigned filter = row[-1];
        if (filter > 4) {
            free(pixels);
            pixels = NULL;
            goto finish;
        }
        for (size_t i = 0; filter && i < stride - 1; i++) {
            int left = i >= channels ? row[i - channels] : 0;
            int up = y ? (row - stride)[i] : 0;
            int diag = y && i >= channels ? (row - stride)[i - channels] : 0;
            row[i] += filter == 1 ? left : filter == 2 ? up : filter == 3 ? (left + up) / 2 : paeth(left, up, diag);
        }
        for (uint32_t x = 0; x < w; x++) {
            uint8_t *dst = pixels + (y * w + x) * 4, *src = row + x * channels;
            if (channels >= 3) memcpy(dst, src, 3);
            else memset(dst, *src, 3);
            dst[3] = type & 4 ? src[channels - 1] : 255;
        }
    }
    frame->width = w;
    frame->height = h;
    frame->stride_bytes = w * 4;
    frame->rgba = pixels;
finish:
    free(raw);
    free(data);
    return pixels;
}

static void chunk(uint8_t *p, const char *name, uint32_t n) {
    store32(p, n);
    memcpy(p + 4, name, 4);
    store32(p + 8 + n, checksum(p + 4, 4 + n));
}

bool write_png(const char *path, const ScryFrameView *frame) {
    size_t stride = frame->width * 4 + 1, size = frame->height * stride;
    size_t compressed = size + 5 * ((size + 65534) / 65535) + 6;
    size_t length = compressed + 57;
    uint8_t *out = calloc(1, length), *raw = malloc(size);
    bool ok = false;
    if (!out || !raw) goto finish;
    memcpy(out, signature, 8);
    store32(out + 16, frame->width);
    store32(out + 20, frame->height);
    out[24] = 8;
    out[25] = 6;
    chunk(out + 8, "IHDR", 13);
    for (uint32_t y = 0; y < frame->height; y++) {
        raw[y * stride] = 0;
        memcpy(raw + y * stride + 1, frame->rgba + y * frame->stride_bytes, stride - 1);
    }
    uint8_t *p = out + 41;
    *p++ = 120;
    *p++ = 1;
    for (size_t i = 0; i < size;) {
        size_t n = size - i > 65535 ? 65535 : size - i;
        *p++ = i + n == size;
        *p++ = (uint8_t)n;
        *p++ = (uint8_t)(n >> 8);
        *p++ = (uint8_t)~n;
        *p++ = (uint8_t)(~n >> 8);
        memcpy(p, raw + i, n);
        p += n;
        i += n;
    }
    store32(p, adler(raw, size));
    chunk(out + 33, "IDAT", (uint32_t)compressed);
    chunk(out + length - 12, "IEND", 0);
    ok = write_artifact(path, out, length);
finish:
    free(raw);
    free(out);
    return ok;
}
