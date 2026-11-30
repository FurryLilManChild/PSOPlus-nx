/* Host test of runtime/src/gx_vdec.h: the fast decoder writing the compact vertex (gx_render.h GxVertex, common
 * and full layouts) must expand to exactly the reference decoder's values (decode_planned), bit for bit, and read
 * the same stream bytes; a common-layout vertex must stay within its 64 bytes; the recent plans table must reuse a
 * plan only when every register it depends on is the same. Formats: the five hot ones measured on the console
 * (VR Spaceship), a full-layout one, every colour format, and a few thousand random valid formats. Indexed data
 * comes from a fake guest RAM. Prints RESULT: PASS or RESULT: FAIL. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gx_vdec.h"

uint8_t* ppc_mem_base_var;  /* mem_phys (runtime.h) */

static int g_fail, g_checks;
#define CHECK(cond, ...) do { g_checks++; if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

#define RAM_SIZE (8u << 20)
#define ARR_BASE(a) (0x100000u + (uint32_t)(a) * 0x40000u)

static uint32_t g_rng = 12345;
static uint32_t rnd(void) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 17; g_rng ^= g_rng << 5; return g_rng; }
static void put_be32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static uint32_t finite_bits(void) {  /* a finite float, -1000..1000 */
    float f = ((float)(rnd() % 2000001) - 1000000.0f) / 1000.0f;
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}

/* guest RAM: every 4-byte word a finite big-endian float, so float reads at 4-byte steps are finite and any other
 * read gets some bytes */
static void fill_ram(void) {
    for (uint32_t o = 0; o + 4 <= RAM_SIZE; o += 4) put_be32(ppc_mem_base_var + o, finite_bits());
}

static uint32_t g_cp[256];
static void set_arrays(void) {
    for (int a = 0; a < 12; a++) {
        g_cp[0xA0 + a] = ARR_BASE(a);
        g_cp[0xB0 + a] = 4 + 4 * (rnd() % 60);  /* multiples of 4: float reads stay on the float words */
    }
}

/* one attribute's bytes in the stream: direct data (floats finite) or an index (and the NBT extra indices) */
static uint8_t* emit_attr(uint8_t* p, const DAttr* d, int ncomp, int csize_bytes) {
    if (d->type == 1) {
        if (d->fmt >= 4) for (int k = 0; k < ncomp; k++, p += 4) put_be32(p, finite_bits());
        else for (int k = 0; k < csize_bytes; k++) *p++ = (uint8_t)rnd();
    } else if (d->type == 2) {
        *p++ = (uint8_t)rnd();
    } else if (d->type == 3) {
        uint32_t i = rnd() % 1000;
        *p++ = (uint8_t)(i >> 8);
        *p++ = (uint8_t)i;
    }
    return p;
}

/* count vertices of the plan's format into s; returns the bytes */
static size_t make_stream(const DecodePlan* pl, uint8_t* s, uint32_t count) {
    uint8_t* p = s;
    for (uint32_t v = 0; v < count; v++) {
        if (pl->pnmtx_direct) *p++ = (uint8_t)(rnd() % 64);
        for (int i = 0; i < 8; i++)
            if (pl->tmtx_direct[i]) *p++ = (uint8_t)rnd();  /* any byte (the hardware reads it as an index) */
        if (pl->pos.type) p = emit_attr(p, &pl->pos, pl->pos.n, pl->pos.n * k_csize[pl->pos.fmt]);
        if (pl->nrm.type == 1) {
            int n = pl->nrm_direct_size / (k_csize[pl->nrm.fmt] ? k_csize[pl->nrm.fmt] : 1);
            p = emit_attr(p, &pl->nrm, n, pl->nrm_direct_size);
        } else if (pl->nrm.type) {
            p = emit_attr(p, &pl->nrm, 3, 0);
            for (int k = 0; k < pl->nrm_idx_extra; k++) *p++ = (uint8_t)(pl->nrm.type == 3 && (k & 1) == 0 ? rnd() % 3 : rnd());
        }
        for (int c = 0; c < 2; c++)
            if (pl->col[c].type == 1) for (int k = 0; k < k_colsize[pl->col[c].fmt]; k++) *p++ = (uint8_t)rnd();
            else if (pl->col[c].type) p = emit_attr(p, &pl->col[c], 0, 0);
        for (int i = 0; i < 8; i++)
            if (pl->tex[i].type) p = emit_attr(p, &pl->tex[i], pl->tex[i].n, pl->tex[i].n * k_csize[pl->tex[i].fmt]);
    }
    return (size_t)(p - s);
}

static uint8_t g_stream[1 << 20];
static uint8_t g_out[(512 + 1) * GX_VSTRIDE_FULL];

/* decodes count vertices of the format in g_cp (vat 0) both ways; returns the mismatches */
static int run_format(const char* name, uint32_t count, int want_layout) {
    PlanCache* pc = calloc(1, sizeof *pc);
    int hit;
    PlanEntry* e = plan_get(pc, g_cp, 0, &hit);
    size_t bytes = make_stream(&e->pl, g_stream, count);
    uint32_t st = e->fp.stride;
    memset(g_out, 0xA5, sizeof g_out);
    const uint8_t* end = decode_run(g_stream, &e->fp, g_out, count);
    int bad = 0;
    if (want_layout >= 0) CHECK(e->fp.layout == want_layout, "%s: layout %d, wanted %d", name, e->fp.layout, want_layout);
    CHECK(st == gx_vstride(e->fp.layout), "%s: stride %u", name, st);
    CHECK(end == g_stream + bytes, "%s: fast decoder read %d bytes, the stream has %zu", name, (int)(end - g_stream), bytes);
    /* nothing written past the last vertex (a common vertex is 64 bytes) */
    int canary = 1;
    for (size_t k = (size_t)count * st; k < (size_t)count * st + GX_VSTRIDE_FULL; k++) canary &= g_out[k] == 0xA5;
    CHECK(canary, "%s: bytes after the last vertex were written", name);
    const uint8_t* q = g_stream;
    for (uint32_t i = 0; i < count; i++) {
        GxVtxRef ref, got;
        decode_planned(&q, &e->pl, &ref);
        gx_vtx_expand((const GxVertex*)(g_out + (size_t)i * st), e->fp.layout, &got);
        if (memcmp(&ref, &got, sizeof ref)) {
            if (bad++ < 3) {
                const float* a = (const float*)&ref;
                const float* b = (const float*)&got;
                for (unsigned k = 0; k < sizeof ref / 4; k++)
                    if (memcmp(&a[k], &b[k], 4)) { printf("  %s vertex %u: float %u reference %g got %g\n", name, i, k, a[k], b[k]); break; }
            }
        }
    }
    CHECK(q == end, "%s: the reference read %d bytes, the fast decoder %d", name, (int)(q - g_stream), (int)(end - g_stream));
    CHECK(!bad, "%s: %d of %u vertices differ from the reference", name, bad, count);
    free(pc);
    return bad;
}

static void set_fmt(uint32_t lo, uint32_t hi, uint32_t a, uint32_t b, uint32_t c) {
    g_cp[0x50] = lo; g_cp[0x60] = hi; g_cp[0x70] = a; g_cp[0x80] = b; g_cp[0x90] = c;
}

static void test_hot(void) {
    g_cp[0x30] = 0x12345678u & 0x3FFFFFFF;  /* MATINDEX defaults: some position and texture matrices */
    g_cp[0x40] = 0x00ABCDEFu;
    set_arrays();
    set_fmt(0x4400, 0x2, 0x50E17009, 0x80000000, 0); run_format("VCD 00004400/00000002 VAT 50E17009", 512, GX_VL_COMMON);
    set_fmt(0x0A00, 0x1, 0x50E17009, 0x80000000, 0); run_format("VCD 00000A00/00000001 VAT 50E17009", 512, GX_VL_COMMON);
    set_fmt(0x4400, 0x0, 0x50E17009, 0x80000000, 0); run_format("VCD 00004400/00000000 VAT 50E17009", 512, GX_VL_COMMON);
    set_fmt(0x1400, 0x2, 0x50E17009, 0x80000000, 0); run_format("VCD 00001400/00000002 VAT 50E17009", 512, GX_VL_COMMON);
    set_fmt(0x2200, 0x1, 0x41216009, 0x80000000, 0); run_format("VCD 00002200/00000001 VAT 41216009", 512, GX_VL_COMMON);
    /* full layout: texture coordinates 0, 2 and 7, with matrix indices in the stream */
    set_fmt(0x4400 | 0x1FF, 0x2 | (1u << 4) | (3u << 14), 0x50E17009 | (1u << 21), 0x80000000 | (1u << 9) | (3u << 10),
            (1u << 23) | (4u << 24) | 5u);
    run_format("full layout (t0, t2, t7, matrix indices direct)", 512, GX_VL_FULL);
    /* texture coordinate 1 only: still the common layout */
    set_fmt(0x0200, 0x4, 0x00000001, 0x00000003 | (3u << 1), 0); run_format("t1 only", 100, GX_VL_COMMON);
}

static void test_colours(void) {
    set_arrays();
    for (int type = 1; type <= 3; type++)
        for (uint32_t fmt = 0; fmt < 6; fmt++) {
            char name[64];
            snprintf(name, sizeof name, "colour format %u, %s, both channels", fmt, type == 1 ? "direct" : "indexed");
            set_fmt(0x0200 | (uint32_t)type << 13 | (uint32_t)type << 15, 0, 1u | fmt << 14 | fmt << 18, 0, 0);
            run_format(name, 200, GX_VL_COMMON);
        }
    set_fmt(0x0200, 0, 1, 0, 0);
    run_format("no colours (white)", 50, GX_VL_COMMON);
}

/* random valid formats: component formats 0-4, colour formats 0-5, any attribute modes, NBT normals */
static void test_random(void) {
    int bad_formats = 0;
    for (int n = 0; n < 4000; n++) {
        set_arrays();
        g_cp[0x30] = rnd() & 0x3FFFFFFF;
        g_cp[0x40] = rnd() & 0x00FFFFFF;
        uint32_t lo = rnd() & 0x1FFFF, hi = rnd() & 0xFFFF;
        uint32_t a = rnd(), b = rnd(), c = rnd();
        /* keep the component formats valid (0-4) and the colour formats 0-5 */
        a = (a & ~(7u << 1)) | (rnd() % 5) << 1;
        a = (a & ~(7u << 10)) | (rnd() % 5) << 10;
        a = (a & ~(7u << 14)) | (rnd() % 6) << 14;
        a = (a & ~(7u << 18)) | (rnd() % 6) << 18;
        a = (a & ~(7u << 22)) | (rnd() % 5) << 22;
        b = (b & ~(7u << 1)) | (rnd() % 5) << 1;
        b = (b & ~(7u << 10)) | (rnd() % 5) << 10;
        b = (b & ~(7u << 19)) | (rnd() % 5) << 19;
        b = (b & ~(7u << 28)) | (rnd() % 5) << 28;
        c = (c & ~(7u << 6)) | (rnd() % 5) << 6;
        c = (c & ~(7u << 15)) | (rnd() % 5) << 15;
        c = (c & ~(7u << 24)) | (rnd() % 5) << 24;
        set_fmt(lo, hi, a, b, c);
        char name[96];
        snprintf(name, sizeof name, "random VCD %08X %08X VAT %08X %08X %08X", lo, hi, a, b, c);
        int fails = g_fail;
        run_format(name, 40, gx_vlayout_for(hi));
        bad_formats += g_fail != fails;
        if (bad_formats > 5) break;
    }
    CHECK(!bad_formats, "random formats: %d failed", bad_formats);
}

static void test_cache(void) {
    PlanCache* pc = calloc(1, sizeof *pc);
    int hit;
    set_arrays();
    g_cp[0x30] = 5; g_cp[0x40] = 0;
    set_fmt(0x4400, 0x2, 0x50E17009, 0x80000000, 0);  /* pos, colour 0, tex 0 indexed: arrays 0, 2, 4 */
    PlanEntry* e1 = plan_get(pc, g_cp, 0, &hit);
    CHECK(!hit, "first: made");
    PlanEntry* e2 = plan_get(pc, g_cp, 0, &hit);
    CHECK(hit && e2 == e1, "same registers: reused");
    g_cp[0xA1] += 0x100;  /* the normal array: not used by this format */
    plan_get(pc, g_cp, 0, &hit);
    CHECK(hit, "an array the plan does not index changed: reused");
    g_cp[0xA0] += 0x100;  /* the position array */
    PlanEntry* e3 = plan_get(pc, g_cp, 0, &hit);
    CHECK(!hit && e3->pl.pos.base == (g_cp[0xA0] & 0x03FFFFFF), "the position array moved: made again");
    g_cp[0xB4] += 4;  /* texture 0's stride */
    PlanEntry* e4 = plan_get(pc, g_cp, 0, &hit);
    CHECK(!hit && e4->fp.tex[0].stride == (g_cp[0xB4] & 0xFF), "texture 0's stride changed: made again");
    g_cp[0x30] = 6;  /* MATINDEX A: the default position matrix */
    PlanEntry* e5 = plan_get(pc, g_cp, 0, &hit);
    CHECK(!hit && e5->fp.pnmtx == 6.0f, "MATINDEX changed: made again");
    g_cp[0x30] = 5;
    g_cp[0xA0] -= 0x100;
    g_cp[0xB4] -= 4;
    PlanEntry* e6 = plan_get(pc, g_cp, 0, &hit);
    CHECK(hit && e6 == e1, "back to the first registers: the first plan again");
    /* another VAT with the same registers shares the plan; different VAT registers do not */
    g_cp[0x71] = g_cp[0x70]; g_cp[0x81] = g_cp[0x80]; g_cp[0x91] = g_cp[0x90];
    plan_get(pc, g_cp, 1, &hit);
    CHECK(hit, "vat 1 with vat 0's registers: reused");
    g_cp[0x71] ^= 1;  /* position xy instead of xyz */
    PlanEntry* e7 = plan_get(pc, g_cp, 1, &hit);
    CHECK(!hit && e7->pl.pos.n != e1->pl.pos.n, "vat 1 different: made");
    /* more formats than the table holds: the oldest made goes first, and every plan returned is right */
    for (int i = 0; i < 2 * PLAN_CACHE; i++) {
        g_cp[0xA0] = ARR_BASE(0) + 0x10u * (uint32_t)(i + 1);
        PlanEntry* e = plan_get(pc, g_cp, 0, &hit);
        CHECK(!hit && e->pl.pos.base == g_cp[0xA0], "fill %d", i);
    }
    g_cp[0xA0] = ARR_BASE(0) + 0x10u * (2 * PLAN_CACHE);
    plan_get(pc, g_cp, 0, &hit);
    CHECK(hit, "the newest is still there");
    g_cp[0xA0] = ARR_BASE(0) + 0x10u;
    plan_get(pc, g_cp, 0, &hit);
    CHECK(!hit, "the oldest was replaced");
    CHECK(pc->hits + pc->misses > 0, "counted");
    free(pc);
}

static void test_layouts(void) {
    CHECK(sizeof(GxVertex) == GX_VSTRIDE_FULL, "GxVertex %zu bytes", sizeof(GxVertex));
    CHECK(offsetof(GxVertex, pos) == 0 && offsetof(GxVertex, nrm) == 16 && offsetof(GxVertex, col) == 32 &&
              offsetof(GxVertex, tmtx) == 40 && offsetof(GxVertex, tex) == 48 && offsetof(GxVertex, tex[2]) == GX_VSTRIDE_COMMON,
          "offsets");
    CHECK(gx_vlayout_for(0x00000003) == GX_VL_COMMON && gx_vlayout_for(0x0000000C) == GX_VL_COMMON &&
              gx_vlayout_for(0x00000010) == GX_VL_FULL && gx_vlayout_for(0x0000C000) == GX_VL_FULL &&
              gx_vlayout_for(0x00010000) == GX_VL_COMMON,
          "layout from the VCD");
}

int main(void) {
    ppc_mem_base_var = malloc(RAM_SIZE);
    if (!ppc_mem_base_var) return 2;
    fill_ram();
    test_layouts();
    test_hot();
    test_colours();
    test_random();
    test_cache();
    printf("%d checks, %d failed\nRESULT: %s\n", g_checks, g_fail, g_fail ? "FAIL" : "PASS");
    return g_fail != 0;
}
