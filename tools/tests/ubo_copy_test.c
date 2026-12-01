/* Host test of runtime/src/ubo_copy.h, the register blocks and chunk tables copy's three methods (render_deko.c; the
 * graphics benchmark picks one per measured pass): every byte of every block lands the same with all three, at the
 * Switch's sizes (GxUniforms 1568 bytes at a 1792-byte stride, GxXTab 128 at 256) and others; over a slot that held
 * zeros the whole span is the same too (method 2 writes zeros into the padding, the others leave it). Prints
 * RESULT: PASS or RESULT: FAIL. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ubo_copy.h"

static int g_fail, g_checks;
#define CHECK(cond, ...) do { g_checks++; if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static unsigned g_rng = 777;
static unsigned rnd(void) { g_rng = g_rng * 1103515245u + 12345u; return g_rng >> 8; }

static void run(uint32_t nu, size_t ub, size_t us, uint32_t nx, size_t xb, size_t xs, UboStaging* st) {
    uint8_t* u = malloc(nu * ub + 1);
    uint8_t* x = malloc(nx * xb + 1);
    for (size_t i = 0; i < nu * ub; i++) u[i] = (uint8_t)rnd();
    for (size_t i = 0; i < nx * xb; i++) x[i] = (uint8_t)rnd();
    size_t span = (size_t)nu * us + (size_t)nx * xs;
    uint8_t* d[UBO_COPY_METHODS];
    /* over zeros: the whole span identical */
    for (int m = 0; m < UBO_COPY_METHODS; m++) {
        d[m] = calloc(1, span + 64);
        CHECK(ubo_copy_blocks(m, d[m] + 16, u, nu, ub, us, x, nx, xb, xs, st) == 0, "method %d copies", m);
    }
    for (int m = 1; m < UBO_COPY_METHODS; m++)
        CHECK(!memcmp(d[0], d[m], span + 64), "zeroed slot: method %d byte-identical to method 0 (%u x %zu/%zu, %u x %zu/%zu)", m,
              nu, ub, us, nx, xb, xs);
    /* over old contents: every block's bytes identical, nothing outside the span touched */
    for (int m = 0; m < UBO_COPY_METHODS; m++) {
        memset(d[m], 0xA5, span + 64);
        ubo_copy_blocks(m, d[m] + 16, u, nu, ub, us, x, nx, xb, xs, st);
    }
    for (int m = 1; m < UBO_COPY_METHODS; m++) {
        int same = 1;
        for (uint32_t i = 0; i < nu; i++) same &= !memcmp(d[0] + 16 + i * us, d[m] + 16 + i * us, ub);
        for (uint32_t i = 0; i < nx; i++) same &= !memcmp(d[0] + 16 + nu * us + i * xs, d[m] + 16 + nu * us + i * xs, xb);
        CHECK(same, "old slot: method %d blocks identical", m);
        int outside = 1;
        for (int k = 0; k < 16; k++) outside &= d[m][k] == 0xA5 && d[m][16 + span + k] == 0xA5;
        CHECK(outside, "method %d writes only its span", m);
    }
    for (uint32_t i = 0; i < nu; i++) CHECK(!memcmp(d[0] + 16 + i * us, u + i * ub, ub), "block %u is the source", i);
    for (int m = 0; m < UBO_COPY_METHODS; m++) free(d[m]);
    free(u);
    free(x);
}

int main(void) {
    UboStaging st = {0};
    run(1, 1568, 1792, 1, 128, 256, &st);
    run(37, 1568, 1792, 211, 128, 256, &st);
    run(0, 1568, 1792, 5, 128, 256, &st);
    run(9, 1568, 1792, 0, 128, 256, &st);
    run(400, 1568, 1792, 50, 128, 256, &st);  /* a large frame after smaller ones: the staging buffer grows */
    run(3, 1568, 1792, 600, 128, 256, &st);   /* the reused staging buffer's old blocks are not left in the padding */
    run(5, 48, 64, 7, 16, 32, &st);
    run(0, 1568, 1792, 0, 128, 256, &st);
    free(st.p);
    printf("%d checks, %d failed\nRESULT: %s\n", g_checks, g_fail, g_fail ? "FAIL" : "PASS");
    return g_fail != 0;
}
