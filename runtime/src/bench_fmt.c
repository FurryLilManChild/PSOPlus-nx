/* Pure parts of the graphics benchmark's recording format (bench_fmt.h): no platform calls, tested on the host by
 * tools/tests/bench_fmt_test.c. */
#include "bench_fmt.h"

#include <stdlib.h>
#include <string.h>

int bench_buf_put(BenchBuf* b, const void* p, size_t n) {
    if (b->len + n > b->cap) {
        size_t cap = b->cap ? b->cap : 65536;
        while (cap < b->len + n) cap *= 2;
        uint8_t* q = (uint8_t*)realloc(b->p, cap);
        if (!q) return -1;
        b->p = q;
        b->cap = cap;
    }
    if (n) memcpy(b->p + b->len, p, n);
    b->len += n;
    return 0;
}

void bench_buf_free(BenchBuf* b) {
    free(b->p);
    b->p = NULL;
    b->len = b->cap = 0;
}

_Static_assert(sizeof(BenchHeader) <= BENCH_HEADER_BYTES, "the header fits its space");

int bench_write_header(FILE* f, const BenchHeader* h) {
    uint8_t raw[BENCH_HEADER_BYTES];
    memset(raw, 0, sizeof raw);
    memcpy(raw, h, sizeof *h);
    return fwrite(raw, 1, sizeof raw, f) == sizeof raw ? 0 : -1;
}

int bench_read_header(FILE* f, BenchHeader* h) {
    uint8_t raw[BENCH_HEADER_BYTES];
    if (fread(raw, 1, sizeof raw, f) != sizeof raw) return -1;
    memcpy(h, raw, sizeof *h);
    if (memcmp(h->magic, BENCH_MAGIC, 8)) return -2;
    if (h->version != BENCH_VERSION || h->header_bytes != BENCH_HEADER_BYTES) return -3;
    h->build[sizeof h->build - 1] = 0;
    return 0;
}

int bench_write_record(FILE* f, int type, const void* p, uint32_t n) {
    uint8_t head[8] = {(uint8_t)type, 0, 0, 0, (uint8_t)n, (uint8_t)(n >> 8), (uint8_t)(n >> 16), (uint8_t)(n >> 24)};
    static const uint8_t zero[4] = {0, 0, 0, 0};
    if (fwrite(head, 1, 8, f) != 8) return -1;
    if (n && fwrite(p, 1, n, f) != n) return -1;
    if ((n & 3) && fwrite(zero, 1, 4 - (n & 3), f) != 4 - (n & 3)) return -1;
    return 0;
}

static uint32_t le32(const uint8_t* p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

int bench_parse_record(const uint8_t* p, size_t avail, int* type, const uint8_t** payload, uint32_t* n, size_t* whole) {
    if (avail < 8) return -1;
    uint32_t len = le32(p + 4);
    size_t all = 8 + (size_t)len + ((4 - (len & 3)) & 3);
    if (all > avail) return -1;
    *type = p[0];
    *payload = p + 8;
    *n = len;
    *whole = all;
    return 0;
}

int bench_read_record(FILE* f, int* type, BenchBuf* buf, uint32_t* n) {
    uint8_t head[8];
    size_t got = fread(head, 1, 8, f);
    if (got == 0) return 1;
    if (got != 8) return -1;
    uint32_t len = le32(head + 4);
    size_t all = (size_t)len + ((4 - (len & 3)) & 3);
    buf->len = 0;
    if (all > buf->cap) {
        uint8_t* q = (uint8_t*)realloc(buf->p, all);
        if (!q) return -1;
        buf->p = q;
        buf->cap = all;
    }
    if (all && fread(buf->p, 1, all, f) != all) return -1;
    buf->len = len;
    *type = head[0];
    *n = len;
    return 0;
}

static int put_run(BenchBuf* out, const uint8_t* shadow, size_t start, size_t end) {
    uint32_t a = (uint32_t)start, n = (uint32_t)(end - start);
    uint8_t h[8] = {(uint8_t)a, (uint8_t)(a >> 8), (uint8_t)(a >> 16), (uint8_t)(a >> 24),
                    (uint8_t)n, (uint8_t)(n >> 8), (uint8_t)(n >> 16), (uint8_t)(n >> 24)};
    static const uint8_t zero[4] = {0, 0, 0, 0};
    if (bench_buf_put(out, h, 8) || bench_buf_put(out, shadow + start, n)) return -1;
    if ((n & 3) && bench_buf_put(out, zero, 4 - (n & 3))) return -1;
    return 0;
}

long bench_ram_diff(const uint8_t* cur, uint8_t* shadow, size_t size, size_t gap, BenchBuf* out) {
    long runs = 0;
    size_t run_start = 0, run_end = 0;  /* the open run [run_start, run_end); none when run_end == 0 */
    int open = 0;
    const size_t block = 256;
    for (size_t o = 0; o < size;) {
        size_t bl = size - o < block ? size - o : block;
        /* whole equal blocks are skipped with one compare (most of RAM is unchanged between frames) */
        if (!memcmp(cur + o, shadow + o, bl)) {
            o += bl;
            continue;
        }
        for (size_t w = o; w < o + bl; w += 8) {
            uint64_t a, b;
            memcpy(&a, cur + w, 8);
            memcpy(&b, shadow + w, 8);
            if (a == b) continue;
            if (open && w - run_end < gap) {
                run_end = w + 8;
                continue;
            }
            if (open) {
                memcpy(shadow + run_start, cur + run_start, run_end - run_start);
                if (put_run(out, shadow, run_start, run_end)) return -1;
                runs++;
            }
            open = 1;
            run_start = w;
            run_end = w + 8;
        }
        o += bl;
    }
    if (open) {
        memcpy(shadow + run_start, cur + run_start, run_end - run_start);
        if (put_run(out, shadow, run_start, run_end)) return -1;
        runs++;
    }
    return runs;
}

int bench_ram_apply(uint8_t* ram, size_t size, const uint8_t* payload, uint32_t n) {
    size_t i = 0;
    while (i < n) {
        if (n - i < 8) return -1;
        uint32_t a = le32(payload + i), len = le32(payload + i + 4);
        size_t all = 8 + (size_t)len + ((4 - (len & 3)) & 3);
        if (all > n - i || (size_t)a > size || len > size - a) return -1;
        memcpy(ram + a, payload + i + 8, len);
        i += all;
    }
    return 0;
}

int bench_mem_block(BenchBuf* out, uint32_t addr, const void* data, uint32_t n) {
    uint8_t h[GX_HOST_MEM_HEAD] = {GX_HOST_MEM, (uint8_t)(addr >> 24), (uint8_t)(addr >> 16), (uint8_t)(addr >> 8), (uint8_t)addr,
                                   (uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n};
    if (bench_buf_put(out, h, sizeof h)) return -1;
    return bench_buf_put(out, data, n);
}
