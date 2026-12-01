/* The register blocks and chunk tables copy (render_deko.c, the "tc4..tc5" part of a frame's recording): each
 * frame's GxUniforms and GxXTab arrays copied into the frame's GPU memory slot at the uniform buffer alignment.
 * Three ways of doing it (bench.c g_ubo_copy_method). Method 1 is the default everywhere since speed test 4 (speed
 * test 3's replay on the console: 1.32 ms a frame against 6.44 for method 0); the replay can still pick another:
 *   0  memcpy per block into the slot (as before)
 *   1  a 16-byte vector copy loop per block (NEON on the Switch, two 64-bit words elsewhere)
 *   2  the strided layout built in a cached staging buffer, then one memcpy of the whole span into the slot
 * Every byte a block occupies (sizeof GxUniforms / GxXTab at its stride) is the same with all three. The padding
 * between blocks is never read by the GPU: methods 0 and 1 leave it as it was, method 2 writes zeros there (from
 * the staging buffer), so over a slot that held zeros the whole span is the same too (tools/tests/ubo_copy_test.c).
 * Plain C, header only, so the host test runs the same code. */
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

enum { UBO_COPY_MEMCPY, UBO_COPY_VEC16, UBO_COPY_STAGED, UBO_COPY_METHODS };

/* n bytes (a multiple of 16) from src to dst, 16 at a time; no alignment needed */
static inline void ubo_copy16(uint8_t* dst, const uint8_t* src, size_t n) {
#if defined(__aarch64__)
    for (size_t k = 0; k < n; k += 16) vst1q_u8(dst + k, vld1q_u8(src + k));
#else
    for (size_t k = 0; k < n; k += 16) {
        uint64_t a, b;
        memcpy(&a, src + k, 8);
        memcpy(&b, src + k + 8, 8);
        memcpy(dst + k, &a, 8);
        memcpy(dst + k + 8, &b, 8);
    }
#endif
}

/* A cached staging buffer, grown as needed (method 2); one per caller thread (the render thread). */
typedef struct UboStaging {
    uint8_t* p;
    size_t cap;
} UboStaging;

/* Copy nu blocks of ubytes each (at ustride) and then nx blocks of xbytes each (at xstride, starting right after
 * the last of the first kind: nu * ustride) to dst. ubytes and xbytes must be multiples of 16 for method 1. Returns
 * 0, or -1 when method 2 could not get its staging buffer (nothing copied then; the caller falls back to 0). */
static inline int ubo_copy_blocks(int method, uint8_t* dst, const void* u, uint32_t nu, size_t ubytes, size_t ustride,
                                  const void* x, uint32_t nx, size_t xbytes, size_t xstride, UboStaging* st) {
    const uint8_t* us = (const uint8_t*)u;
    const uint8_t* xs = (const uint8_t*)x;
    uint8_t* xdst = dst + (size_t)nu * ustride;
    if (method == UBO_COPY_VEC16 && !(ubytes & 15) && !(xbytes & 15)) {
        for (uint32_t i = 0; i < nu; i++) ubo_copy16(dst + (size_t)i * ustride, us + (size_t)i * ubytes, ubytes);
        for (uint32_t i = 0; i < nx; i++) ubo_copy16(xdst + (size_t)i * xstride, xs + (size_t)i * xbytes, xbytes);
        return 0;
    }
    if (method == UBO_COPY_STAGED) {
        size_t span = (size_t)nu * ustride + (size_t)nx * xstride;
        if (!span) return 0;
        if (span > st->cap) {
            size_t cap = span + span / 4;
            uint8_t* p = (uint8_t*)realloc(st->p, cap);
            if (!p) return -1;
            st->p = p;
            st->cap = cap;
        }
        uint8_t* sx = st->p + (size_t)nu * ustride;
        /* each block with its padding zeroed (the staging buffer is reused frame after frame with other layouts) */
        for (uint32_t i = 0; i < nu; i++) {
            memcpy(st->p + (size_t)i * ustride, us + (size_t)i * ubytes, ubytes);
            memset(st->p + (size_t)i * ustride + ubytes, 0, ustride - ubytes);
        }
        for (uint32_t i = 0; i < nx; i++) {
            memcpy(sx + (size_t)i * xstride, xs + (size_t)i * xbytes, xbytes);
            memset(sx + (size_t)i * xstride + xbytes, 0, xstride - xbytes);
        }
        memcpy(dst, st->p, span);
        return 0;
    }
    for (uint32_t i = 0; i < nu; i++) memcpy(dst + (size_t)i * ustride, us + (size_t)i * ubytes, ubytes);
    for (uint32_t i = 0; i < nx; i++) memcpy(xdst + (size_t)i * xstride, xs + (size_t)i * xbytes, xbytes);
    return 0;
}
