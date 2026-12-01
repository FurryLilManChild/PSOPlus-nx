/* Host test of the GP side's skip of off-screen display lists (runtime/src/gx_dlcull.h): the bounds walk for direct
 * and indexed positions in synthetic lists, the lists that are never cullable, the corner test (inside, outside each
 * plane, straddling, near an edge), the field of view factor, the key (a mismatch is another entry) and the refresh
 * after 30 frames. Synthetic data only. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gx_dlcull.h"

static int g_fail, g_checks;
#define CHECK(cond, ...)                                    \
    do {                                                    \
        g_checks++;                                         \
        if (!(cond)) {                                      \
            g_fail++;                                       \
            printf("FAIL line %d: ", __LINE__);             \
            printf(__VA_ARGS__);                            \
            printf("\n");                                   \
        }                                                   \
    } while (0)

static uint8_t* put16(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; return p + 2; }
static uint8_t* put32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; return p + 4; }
static uint8_t* putf(uint8_t* p, float f) { uint32_t u; memcpy(&u, &f, 4); return put32(p, u); }
static int near(float a, float b) { return fabsf(a - b) < 1e-4f; }

#define RAM_SIZE (1u << 20)
static uint8_t g_ram[RAM_SIZE];
static DlcTable g_t;

/* VCD: TEX0 matrix index byte (bit 1), position direct (bits 9-10 = 1), colour 0 direct (bits 13-14 = 1);
 * VAT 0: position xyz (bit 0) s16 (fmt 3, bits 1-3) frac 4 (bits 4-8), colour 0 rgba8 (fmt 5, bits 14-16) */
static void cp_direct(uint32_t* cp) {
    memset(cp, 0, 256 * 4);
    cp[0x50] = 1u << 1 | 1u << 9 | 1u << 13;
    cp[0x70] = 1u | 3u << 1 | 4u << 4 | 5u << 14;
}

static void test_direct(void) {
    uint32_t cp[256];
    cp_direct(cp);
    CHECK(gxv_vertex_size(cp, 0) == 1 + 6 + 4, "direct vertex size %d", gxv_vertex_size(cp, 0));
    uint8_t list[128], *p = list;
    *p++ = 0x00;  /* NOP */
    *p++ = 0x48;  /* vertex cache invalidate */
    *p++ = 0x90;  /* triangles, VAT 0 */
    p = put16(p, 3);
    const int16_t xyz[3][3] = {{16, -32, 48}, {-160, 320, 0}, {80, 0, -480}};  /* frac 4: /16 */
    for (int v = 0; v < 3; v++) {
        *p++ = 7;  /* TEX0 matrix index: not position */
        for (int k = 0; k < 3; k++) p = put16(p, (uint16_t)xyz[v][k]);
        p = put32(p, 0xFFFFFFFFu);
    }
    while ((p - list) % 32) *p++ = 0;
    uint32_t size = (uint32_t)(p - list);
    DlcEntry e;
    memset(&e, 0, sizeof e);
    int ok = dlc_scan(&e, 0x1000, list, size, cp, g_ram, RAM_SIZE, 5);
    CHECK(ok && e.cullable, "direct list cullable");
    CHECK(near(e.bb[0], -10) && near(e.bb[1], -2) && near(e.bb[2], -30), "direct min %f %f %f", e.bb[0], e.bb[1], e.bb[2]);
    CHECK(near(e.bb[3], 5) && near(e.bb[4], 20) && near(e.bb[5], 3), "direct max %f %f %f", e.bb[3], e.bb[4], e.bb[5]);
    CHECK(e.draws == 1 && e.verts == 3 && e.made == 5 && e.k.vat_mask == 1, "direct counts %u %u", e.draws, e.verts);

    /* never cullable: a CP load, a nested call, a line draw, a position matrix index, a cut-short draw */
    uint8_t bad[64];
    memset(bad, 0, sizeof bad);
    bad[0] = 0x08;
    CHECK(!dlc_scan(&e, 0x1000, bad, 32, cp, g_ram, RAM_SIZE, 0), "CP load not cullable");
    bad[0] = 0x40;
    CHECK(!dlc_scan(&e, 0x1000, bad, 32, cp, g_ram, RAM_SIZE, 0), "nested call not cullable");
    bad[0] = 0x10;
    CHECK(!dlc_scan(&e, 0x1000, bad, 32, cp, g_ram, RAM_SIZE, 0), "XF load not cullable");
    bad[0] = 0x61;
    CHECK(!dlc_scan(&e, 0x1000, bad, 32, cp, g_ram, RAM_SIZE, 0), "BP load not cullable");
    bad[0] = 0x20;
    CHECK(!dlc_scan(&e, 0x1000, bad, 32, cp, g_ram, RAM_SIZE, 0), "indexed XF load not cullable");
    memcpy(bad, list, size);
    bad[2] = 0xA8;  /* lines */
    CHECK(!dlc_scan(&e, 0x1000, bad, size, cp, g_ram, RAM_SIZE, 0), "line draw not cullable");
    CHECK(!dlc_scan(&e, 0x1000, list, 3 + 2 * 11, cp, g_ram, RAM_SIZE, 0), "cut-short draw not cullable");
    uint32_t cpm[256];
    memcpy(cpm, cp, sizeof cpm);
    cpm[0x50] |= 1;  /* PNMTXIDX */
    CHECK(!dlc_scan(&e, 0x1000, list, size, cpm, g_ram, RAM_SIZE, 0), "position matrix index not cullable");
    uint8_t nops[32] = {0};
    CHECK(!dlc_scan(&e, 0x1000, nops, 32, cp, g_ram, RAM_SIZE, 0), "a list without draws is not cullable");
}

static void test_indexed(void) {
    uint32_t cp[256];
    memset(cp, 0, sizeof cp);
    cp[0x50] = 3u << 9 | 2u << 13;  /* position 16-bit index, colour 0 8-bit index */
    cp[0x70] = 1u | 4u << 1;        /* xyz f32 */
    cp[0xA0] = 0x80010000u;         /* the position array (a virtual address: masked) */
    cp[0xB0] = 16;                  /* stride: 12 bytes of position + 4 of padding */
    CHECK(gxv_vertex_size(cp, 0) == 3, "indexed vertex size %d", gxv_vertex_size(cp, 0));
    memset(g_ram, 0, sizeof g_ram);
    const float pos[5][3] = {{1, 2, 3}, {-4, 5, -6}, {7, -8, 9}, {100, 100, 100}, {0.5f, 0.5f, 0.5f}};
    for (int i = 0; i < 5; i++)
        for (int k = 0; k < 3; k++) putf(g_ram + 0x10000 + 16 * i + 4 * k, pos[i][k]);
    uint8_t list[64], *p = list;
    *p++ = 0x98;  /* triangle strip, VAT 0 */
    p = put16(p, 4);
    const int used[4] = {0, 1, 2, 4};  /* element 3 is not used: not in the box */
    for (int v = 0; v < 4; v++) { p = put16(p, (uint16_t)used[v]); *p++ = 0; }
    while ((p - list) % 32) *p++ = 0;
    uint32_t size = (uint32_t)(p - list);
    DlcEntry e;
    memset(&e, 0, sizeof e);
    CHECK(dlc_scan(&e, 0x2000, list, size, cp, g_ram, RAM_SIZE, 0), "indexed list cullable");
    CHECK(near(e.bb[0], -4) && near(e.bb[1], -8) && near(e.bb[2], -6), "indexed min %f %f %f", e.bb[0], e.bb[1], e.bb[2]);
    CHECK(near(e.bb[3], 7) && near(e.bb[4], 5) && near(e.bb[5], 9), "indexed max %f %f %f", e.bb[3], e.bb[4], e.bb[5]);
    CHECK(e.verts == 4 && e.draws == 1, "indexed counts");
    CHECK(e.k.pos_base == 0x10000 && e.k.pos_stride == 16, "key holds the masked array base and stride");
    /* an index past the end of RAM: not cullable */
    cp[0xA0] = RAM_SIZE - 8;
    CHECK(!dlc_scan(&e, 0x2000, list, size, cp, g_ram, RAM_SIZE, 0), "index outside RAM not cullable");
    /* 8-bit indices, xy only (z = 0), u8 frac 1 */
    memset(cp, 0, sizeof cp);
    cp[0x50] = 2u << 9;
    cp[0x70] = 0u | 0u << 1 | 1u << 4;
    cp[0xA0] = 0x20000;
    cp[0xB0] = 2;
    g_ram[0x20000] = 10; g_ram[0x20001] = 4;
    g_ram[0x20002] = 2;  g_ram[0x20003] = 30;
    uint8_t l2[32] = {0x80, 0, 2, 0, 1};  /* quads (count 2 is fine for the walk) */
    CHECK(dlc_scan(&e, 0x3000, l2, 32, cp, g_ram, RAM_SIZE, 0), "8-bit indexed xy cullable");
    CHECK(near(e.bb[0], 1) && near(e.bb[1], 2) && near(e.bb[2], 0) && near(e.bb[3], 5) && near(e.bb[4], 15) && near(e.bb[5], 0),
          "8-bit xy box %f %f %f .. %f %f %f", e.bb[0], e.bb[1], e.bb[2], e.bb[3], e.bb[4], e.bb[5]);
}

static void test_corners(void) {
    const float I[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    const float P[4] = {1, 0, 1, 0};  /* 90 degrees: x and y visible while |x|, |y| <= -z */
    const float k = DLC_MARGIN;
    float b[6];
#define BOX(x0, y0, z0, x1, y1, z1) (b[0] = x0, b[1] = y0, b[2] = z0, b[3] = x1, b[4] = y1, b[5] = z1, b)
    CHECK(dlc_box_outside(BOX(-1, -1, -11, 1, 1, -9), I, P, k) == DLC_IN, "in front, in the middle: in");
    CHECK(dlc_box_outside(BOX(-30, -1, -11, -20, 1, -9), I, P, k) == DLC_OUT_LEFT, "left");
    CHECK(dlc_box_outside(BOX(20, -1, -11, 30, 1, -9), I, P, k) == DLC_OUT_RIGHT, "right");
    CHECK(dlc_box_outside(BOX(-1, -30, -11, 1, -20, -9), I, P, k) == DLC_OUT_BOTTOM, "bottom");
    CHECK(dlc_box_outside(BOX(-1, 20, -11, 1, 30, -9), I, P, k) == DLC_OUT_TOP, "top");
    CHECK(dlc_box_outside(BOX(-1, -1, 5, 1, 1, 9), I, P, k) == DLC_OUT_BEHIND, "behind the eye");
    CHECK(dlc_box_outside(BOX(-15, -1, -11, -5, 1, -9), I, P, k) == DLC_IN, "straddling the left edge: in");
    CHECK(dlc_box_outside(BOX(-1, -1, -5, 1, 1, 5), I, P, k) == DLC_IN, "around the eye: in");
    /* just outside the edge, inside the 5% margin: in; past the margin: out */
    CHECK(dlc_box_outside(BOX(10.2f, -1, -10, 11, 1, -10), I, P, k) == DLC_IN, "within the margin: in");
    CHECK(dlc_box_outside(BOX(10.6f, -1, -10, 11, 1, -10), I, P, k) == DLC_OUT_RIGHT, "past the margin: out");
    /* outside left with some corners, right with others: no single plane, in (conservative) */
    CHECK(dlc_box_outside(BOX(-30, -1, -11, 30, 1, -9), I, P, k) == DLC_IN, "wider than the view: in");
    /* a box partly behind the eye and wholly left of the left plane (the half-space holds through w = 0) */
    CHECK(dlc_box_outside(BOX(-30, -1, -2, -20, 1, 2), I, P, k) == DLC_OUT_LEFT, "left through w = 0");
    /* the position matrix moves it: a translation of +25 in x brings the left box into view */
    const float T[12] = {1, 0, 0, 25, 0, 1, 0, 0, 0, 0, 1, 0};
    CHECK(dlc_box_outside(BOX(-30, -1, -11, -20, 1, -9), T, P, k) == DLC_IN, "matrix moves it into view");
    float nan_box[6] = {NAN, 0, 0, 1, 1, 1};
    CHECK(dlc_box_outside(nan_box, I, P, k) == DLC_IN, "not finite: in");
    /* field of view: 100% keeps the margin; a wider view widens the test; a narrower one does not narrow it */
    CHECK(near(dlc_view_k(1.0f, 1.0f), DLC_MARGIN) && near(dlc_view_k(1.0f, 0.0f), DLC_MARGIN), "fov 100%%: margin only");
    float kw = dlc_view_k(1.0f, 1.3f);
    CHECK(kw > DLC_MARGIN, "wider fov widens the test (%f)", kw);
    CHECK(near(dlc_view_k(1.0f, 0.8f), DLC_MARGIN), "narrower fov keeps the margin");
    /* 130%: a box at 1.2 (outside at 100%) is in */
    CHECK(dlc_box_outside(BOX(12, -1, -10, 13, 1, -10), I, P, k) == DLC_OUT_RIGHT &&
          dlc_box_outside(BOX(12, -1, -10, 13, 1, -10), I, P, kw) == DLC_IN, "fov 130%%: the edge moves out");
}

static void test_key_refresh(void) {
    uint32_t cp[256];
    cp_direct(cp);
    uint8_t list[32] = {0x90, 0, 0};  /* a draw of 0 vertices is a draw: cullable with an empty box */
    memset(&g_t, 0, sizeof g_t);
    DlcEntry* make;
    CHECK(!dlc_get(&g_t, 0x4000, 32, cp, 100, &make) && make, "first sight: make the box");
    dlc_scan(make, 0x4000, list, 32, cp, g_ram, RAM_SIZE, 100);
    DlcEntry* e = dlc_get(&g_t, 0x4000, 32, cp, 129, &make);
    CHECK(e && !make, "29 frames later: the same entry, tested");
    CHECK(!dlc_get(&g_t, 0x4000, 32, cp, 130, &make) && make == e, "30 frames later: refreshed in place");
    dlc_scan(make, 0x4000, list, 32, cp, g_ram, RAM_SIZE, 130);
    CHECK(dlc_get(&g_t, 0x4000, 32, cp, 131, &make) == e, "after the refresh: tested again");
    /* key mismatches: another size, another position format, another colour format (vertex size), another array */
    CHECK(!dlc_get(&g_t, 0x4000, 64, cp, 131, &make) && make != e, "other size: another entry");
    uint32_t c2[256];
    memcpy(c2, cp, sizeof c2);
    c2[0x70] ^= 1u << 4;  /* frac */
    CHECK(!dlc_get(&g_t, 0x4000, 32, c2, 131, &make) && make != e, "other position frac: another entry");
    memcpy(c2, cp, sizeof c2);
    c2[0x70] ^= 1u << 14;  /* colour format: the vertex size changes */
    CHECK(!dlc_get(&g_t, 0x4000, 32, c2, 131, &make), "other colour format: another entry");
    memcpy(c2, cp, sizeof c2);
    c2[0xA0] = 0x1234;
    CHECK(!dlc_get(&g_t, 0x4000, 32, c2, 131, &make), "other position array: another entry");
    memcpy(c2, cp, sizeof c2);
    c2[0x71] = 0x55;  /* a VAT the list does not use */
    CHECK(dlc_get(&g_t, 0x4000, 32, c2, 131, &make) == e, "an unused VAT changed: the same entry");
    memcpy(c2, cp, sizeof c2);
    c2[0x30] = 9;  /* MATINDEX A: not in the key (read at the test) */
    CHECK(dlc_get(&g_t, 0x4000, 32, c2, 131, &make) == e, "another position matrix: the same entry");
    /* bounded: 20000 lists fill and evict without growing; the last one made is found */
    for (uint32_t i = 0; i < 20000; i++) {
        uint32_t a = 0x100000 + 32 * i;
        if (!dlc_get(&g_t, a, 32, cp, 200 + i, &make)) dlc_scan(make, a, list, 32, cp, g_ram, RAM_SIZE, 200 + i);
    }
    unsigned used = 0;
    for (unsigned i = 0; i < DLC_SLOTS; i++) used += g_t.e[i].used;
    CHECK(used <= DLC_SLOTS, "table bounded");
    CHECK(dlc_get(&g_t, 0x100000 + 32 * 19999, 32, cp, 20199, &make) != NULL, "the newest list is found");
}

int main(void) {
    test_direct();
    test_indexed();
    test_corners();
    test_key_refresh();
    printf("dlcull_test: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail != 0;
}
