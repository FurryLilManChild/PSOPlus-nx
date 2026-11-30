/* GX vertex decoding (included by gx_render.c, and by tools/tests/vdec_test.c on the host): everything derived
 * from the CP registers (VCD, VAT, array bases, matrix indices) is worked out once per draw, as it cannot change
 * inside one, and kept in a small table of recent plans (PlanCache) so a draw with the same registers as one
 * before it reuses that work. Attribute data is direct (in the stream) or indexed into an array in guest RAM.
 *
 * Two decoders give the same values:
 *   decode_planned: the reference, the per-component switches as the hardware describes them, into GxVtxRef
 *                   (every attribute as floats, the old 160-byte vertex)
 *   decode_fast:    the one used, readers chosen once per draw, into the compact GxVertex (gx_render.h) of the
 *                   plan's layout; gx_vtx_expand turns one back into a GxVtxRef. SR_DECODECHECK=1 compares the
 *                   two bit for bit on the console. */
#pragma once
#include <stdint.h>
#include <string.h>

#include "gx_render.h"
#include "runtime.h"

/* the reference decoder's vertex: every attribute as floats (colours 0..1, matrix indices as floats) */
typedef struct GxVtxRef {
    float pos[4], nrm[4], col[2][4], tex[8][2], tmtx[8];
} GxVtxRef;

static inline uint16_t vd_rd16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
static inline uint32_t vd_rd32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

static float vd_comp(const uint8_t** pp, int fmt, float scale) {
    const uint8_t* p = *pp;
    float v;
    switch (fmt) {
    case 0: v = p[0]; *pp += 1; break;
    case 1: v = (int8_t)p[0]; *pp += 1; break;
    case 2: v = vd_rd16(p); *pp += 2; break;
    case 3: v = (int16_t)vd_rd16(p); *pp += 2; break;
    default: { uint32_t u = vd_rd32(p); memcpy(&v, &u, 4); *pp += 4; return v; }
    }
    return v * scale;
}

static void vd_color(const uint8_t* p, int fmt, float* o) {
    uint32_t r, g, b, a = 255;
    switch (fmt) {
    case 0: { uint16_t v = vd_rd16(p); r = (v >> 11) * 255 / 31; g = ((v >> 5) & 63) * 255 / 63; b = (v & 31) * 255 / 31; break; }
    case 1: case 2: r = p[0]; g = p[1]; b = p[2]; break;
    case 3: { uint16_t v = vd_rd16(p); r = (v >> 12) * 17; g = ((v >> 8) & 15) * 17; b = ((v >> 4) & 15) * 17; a = (v & 15) * 17; break; }
    case 4: { uint32_t v = (uint32_t)p[0] << 16 | p[1] << 8 | p[2];
              r = ((v >> 18) & 63) * 255 / 63; g = ((v >> 12) & 63) * 255 / 63; b = ((v >> 6) & 63) * 255 / 63; a = (v & 63) * 255 / 63; break; }
    default: r = p[0]; g = p[1]; b = p[2]; a = p[3]; break;
    }
    o[0] = r / 255.0f; o[1] = g / 255.0f; o[2] = b / 255.0f; o[3] = a / 255.0f;
}

static const int k_csize[8] = {1, 1, 2, 2, 4, 0, 0, 0};
static const int k_colsize[8] = {2, 3, 4, 2, 3, 4, 0, 0};

typedef struct DAttr { int type, fmt, n; float scale; uint32_t base, stride; } DAttr;
typedef struct DecodePlan {
    float pnmtx, tmtx[8];       /* defaults from MATINDEX A/B */
    int pnmtx_direct, tmtx_direct[8];
    DAttr pos, nrm, col[2], tex[8];
    int nrm_direct_size, nrm_idx_extra;  /* NBT: the binormal/tangent bytes to skip */
} DecodePlan;

static void vd_dattr(DAttr* d, const uint32_t* cp, int type, int arr) {
    d->type = type;
    d->base = cp[0xA0 + arr] & 0x03FFFFFF;
    d->stride = cp[0xB0 + arr] & 0xFF;
}

/* cp: the CP registers (GxState.cp) */
static void plan_init(DecodePlan* pl, const uint32_t* cp, int vat) {
    uint32_t lo = cp[0x50], hi = cp[0x60];
    uint32_t a = cp[0x70 + vat], b = cp[0x80 + vat], cc = cp[0x90 + vat];
    uint32_t mia = cp[0x30], mib = cp[0x40];
    pl->pnmtx = (float)(mia & 63);
    pl->pnmtx_direct = lo & 1;
    for (int i = 0; i < 8; i++) {
        pl->tmtx[i] = (float)(i < 4 ? (mia >> (6 + 6 * i)) & 63 : (mib >> (6 * (i - 4))) & 63);
        pl->tmtx_direct[i] = (lo >> (1 + i)) & 1;
    }
    vd_dattr(&pl->pos, cp, (lo >> 9) & 3, 0);
    pl->pos.fmt = (a >> 1) & 7;
    pl->pos.n = (a & 1) ? 3 : 2;
    pl->pos.scale = 1.0f / (float)(1u << ((a >> 4) & 31));
    vd_dattr(&pl->nrm, cp, (lo >> 11) & 3, 1);
    pl->nrm.fmt = (a >> 10) & 7;
    pl->nrm.n = 3;
    pl->nrm.scale = pl->nrm.fmt == 1 ? 1.0f / 64 : pl->nrm.fmt == 3 ? 1.0f / 16384 : 1.0f;
    int nbt = (a >> 9) & 1, three_idx = nbt && ((a >> 31) & 1);
    pl->nrm_direct_size = (nbt ? 9 : 3) * k_csize[pl->nrm.fmt];
    pl->nrm_idx_extra = three_idx ? 2 * (pl->nrm.type == 2 ? 1 : 2) : 0;
    for (int c = 0; c < 2; c++) {
        vd_dattr(&pl->col[c], cp, (lo >> (13 + 2 * c)) & 3, 2 + c);
        pl->col[c].fmt = c == 0 ? (a >> 14) & 7 : (a >> 18) & 7;
    }
    static const struct { int word, cnt, fmt, shft; } tex[8] = {
        {0, 21, 22, 25}, {1, 0, 1, 4}, {1, 9, 10, 13}, {1, 18, 19, 22}, {1, 27, 28, -1}, {2, 5, 6, 9}, {2, 14, 15, 18}, {2, 23, 24, 27}};
    for (int i = 0; i < 8; i++) {
        vd_dattr(&pl->tex[i], cp, (hi >> (2 * i)) & 3, 4 + i);
        uint32_t w = tex[i].word == 0 ? a : tex[i].word == 1 ? b : cc;
        pl->tex[i].fmt = (w >> tex[i].fmt) & 7;
        pl->tex[i].n = ((w >> tex[i].cnt) & 1) ? 2 : 1;
        int shft = tex[i].shft >= 0 ? (int)((w >> tex[i].shft) & 31) : (int)(cc & 31);  /* TEX4SHFT is in VAT C */
        pl->tex[i].scale = 1.0f / (float)(1u << shft);
    }
}

static inline const uint8_t* pattr(const uint8_t** pp, const DAttr* d) {
    if (d->type == 1) return *pp;
    uint32_t idx = d->type == 2 ? (*pp)[0] : vd_rd16(*pp);
    *pp += d->type == 2 ? 1 : 2;
    return mem_phys(d->base + idx * d->stride);
}

static void decode_planned(const uint8_t** pp, const DecodePlan* pl, GxVtxRef* v) {
    const uint8_t* p = *pp;
    v->pos[3] = pl->pnmtx_direct ? (float)*p++ : pl->pnmtx;
    for (int i = 0; i < 8; i++) v->tmtx[i] = pl->tmtx_direct[i] ? (float)*p++ : pl->tmtx[i];
    v->pos[0] = v->pos[1] = v->pos[2] = 0.0f;
    if (pl->pos.type) {
        const uint8_t* q = pattr(&p, &pl->pos);
        for (int k = 0; k < pl->pos.n; k++) v->pos[k] = vd_comp(&q, pl->pos.fmt, pl->pos.scale);
        if (pl->pos.type == 1) p += pl->pos.n * k_csize[pl->pos.fmt];
    }
    v->nrm[0] = v->nrm[1] = v->nrm[2] = v->nrm[3] = 0.0f;
    if (pl->nrm.type) {
        const uint8_t* q = pattr(&p, &pl->nrm);
        for (int k = 0; k < 3; k++) v->nrm[k] = vd_comp(&q, pl->nrm.fmt, pl->nrm.scale);
        if (pl->nrm.type == 1) p += pl->nrm_direct_size;
        else p += pl->nrm_idx_extra;
    }
    for (int c = 0; c < 2; c++) {
        if (!pl->col[c].type) { v->col[c][0] = v->col[c][1] = v->col[c][2] = v->col[c][3] = 1.0f; continue; }
        const uint8_t* q = pattr(&p, &pl->col[c]);
        vd_color(q, pl->col[c].fmt, v->col[c]);
        if (pl->col[c].type == 1) p += k_colsize[pl->col[c].fmt];
    }
    for (int i = 0; i < 8; i++) {
        v->tex[i][0] = v->tex[i][1] = 0.0f;
        const DAttr* d = &pl->tex[i];
        if (!d->type) continue;
        const uint8_t* q = pattr(&p, d);
        for (int k = 0; k < d->n; k++) v->tex[i][k] = vd_comp(&q, d->fmt, d->scale);
        if (d->type == 1) p += d->n * k_csize[d->fmt];
    }
    *pp = p;
}

/* ---- fast vertex decoding ----
 * The same values as decode_planned (bit for bit once expanded), with the per-component format switches
 * resolved once per draw: each attribute gets a reader for its format and component count, colours convert
 * through tables to their 0..255 channel values, and only the texture coordinates a draw has are decoded. */
typedef void (*CompRd)(const uint8_t* q, float scale, float* o);
#define RD_FN(name, n, expr)                                                     \
    static void name(const uint8_t* q, float scale, float* o) {                 \
        (void)scale;                                                             \
        for (int k = 0; k < n; k++) o[k] = expr;                                 \
    }
RD_FN(rd_u8_1, 1, (float)q[k] * scale)
RD_FN(rd_u8_2, 2, (float)q[k] * scale)
RD_FN(rd_u8_3, 3, (float)q[k] * scale)
RD_FN(rd_s8_1, 1, (float)(int8_t)q[k] * scale)
RD_FN(rd_s8_2, 2, (float)(int8_t)q[k] * scale)
RD_FN(rd_s8_3, 3, (float)(int8_t)q[k] * scale)
RD_FN(rd_u16_1, 1, (float)vd_rd16(q + 2 * k) * scale)
RD_FN(rd_u16_2, 2, (float)vd_rd16(q + 2 * k) * scale)
RD_FN(rd_u16_3, 3, (float)vd_rd16(q + 2 * k) * scale)
RD_FN(rd_s16_1, 1, (float)(int16_t)vd_rd16(q + 2 * k) * scale)
RD_FN(rd_s16_2, 2, (float)(int16_t)vd_rd16(q + 2 * k) * scale)
RD_FN(rd_s16_3, 3, (float)(int16_t)vd_rd16(q + 2 * k) * scale)
static inline float vd_rdf(const uint8_t* q) { uint32_t u = vd_rd32(q); float f; memcpy(&f, &u, 4); return f; }
RD_FN(rd_f_1, 1, vd_rdf(q + 4 * k))
RD_FN(rd_f_2, 2, vd_rdf(q + 4 * k))
RD_FN(rd_f_3, 3, vd_rdf(q + 4 * k))
#undef RD_FN
static const CompRd k_rd[5][4] = {{NULL, rd_u8_1, rd_u8_2, rd_u8_3},     {NULL, rd_s8_1, rd_s8_2, rd_s8_3},
                                  {NULL, rd_u16_1, rd_u16_2, rd_u16_3},  {NULL, rd_s16_1, rd_s16_2, rd_s16_3},
                                  {NULL, rd_f_1, rd_f_2, rd_f_3}};  /* formats 4-7 read as float, as vd_comp() does */
static CompRd rd_for(int fmt, int n) { return k_rd[fmt > 4 ? 4 : fmt][n]; }

/* colour channel tables: exactly vd_color()'s integer expansion (the shader reads n / 255) */
static uint8_t g_cl4[16], g_cl5[32], g_cl6[64];
static void col_luts(void) {
    for (int i = 0; i < 16; i++) g_cl4[i] = (uint8_t)(i * 17);
    for (int i = 0; i < 32; i++) g_cl5[i] = (uint8_t)(i * 255 / 31);
    for (int i = 0; i < 64; i++) g_cl6[i] = (uint8_t)(i * 255 / 63);
}
typedef void (*ColRd)(const uint8_t* p, uint8_t* o);
static void col_565(const uint8_t* p, uint8_t* o) {
    uint16_t v = vd_rd16(p);
    o[0] = g_cl5[v >> 11]; o[1] = g_cl6[(v >> 5) & 63]; o[2] = g_cl5[v & 31]; o[3] = 255;
}
static void col_888(const uint8_t* p, uint8_t* o) { o[0] = p[0]; o[1] = p[1]; o[2] = p[2]; o[3] = 255; }
static void col_4444(const uint8_t* p, uint8_t* o) {
    uint16_t v = vd_rd16(p);
    o[0] = g_cl4[v >> 12]; o[1] = g_cl4[(v >> 8) & 15]; o[2] = g_cl4[(v >> 4) & 15]; o[3] = g_cl4[v & 15];
}
static void col_6666(const uint8_t* p, uint8_t* o) {
    uint32_t v = (uint32_t)p[0] << 16 | p[1] << 8 | p[2];
    o[0] = g_cl6[(v >> 18) & 63]; o[1] = g_cl6[(v >> 12) & 63]; o[2] = g_cl6[(v >> 6) & 63]; o[3] = g_cl6[v & 63];
}
static void col_8888(const uint8_t* p, uint8_t* o) { memcpy(o, p, 4); }
static const ColRd k_col[8] = {col_565, col_888, col_888, col_4444, col_6666, col_8888, col_8888, col_8888};

typedef struct FastAttr { int type, adv; float scale; uint32_t base, stride; CompRd rd; } FastAttr;
typedef struct FastPlan {
    float pnmtx;
    uint8_t tmtx[8];
    int pnmtx_direct, any_tmtx_direct, tmtx_direct[8];
    FastAttr pos, nrm, tex[8];
    int ntex, texi[8];  /* the texture coordinates present, in order */
    int col_type[2], col_adv[2];
    uint32_t col_base[2], col_stride[2];
    ColRd col[2];
    int nrm_skip;       /* bytes after the normal: NBT direct data or extra indices */
    int layout;         /* GX_VL_* (gx_render.h) */
    uint32_t stride;    /* gx_vstride(layout) */
    uint32_t tex_bytes; /* the texture coordinates the layout holds, cleared per vertex */
} FastPlan;

static void fast_attr(FastAttr* f, const DAttr* d, int n) {
    f->type = d->type; f->scale = d->scale; f->base = d->base; f->stride = d->stride;
    f->rd = rd_for(d->fmt, n);
    f->adv = d->type == 1 ? n * k_csize[d->fmt] : d->type == 2 ? 1 : 2;  /* direct data, or the index */
}

/* vcd_hi: CP 0x60 (the layout) */
static void fast_plan_init(FastPlan* fp, const DecodePlan* pl, uint32_t vcd_hi) {
    static int luts;
    if (!luts) { col_luts(); luts = 1; }
    fp->pnmtx = pl->pnmtx;
    fp->pnmtx_direct = pl->pnmtx_direct;
    fp->any_tmtx_direct = 0;
    for (int i = 0; i < 8; i++) {
        fp->tmtx[i] = (uint8_t)pl->tmtx[i];  /* 0..63 */
        fp->tmtx_direct[i] = pl->tmtx_direct[i];
        fp->any_tmtx_direct |= pl->tmtx_direct[i];
    }
    fast_attr(&fp->pos, &pl->pos, pl->pos.n);
    fast_attr(&fp->nrm, &pl->nrm, 3);
    if (pl->nrm.type == 1) fp->nrm.adv = pl->nrm_direct_size;
    fp->nrm_skip = pl->nrm.type >= 2 ? pl->nrm_idx_extra : 0;
    for (int c = 0; c < 2; c++) {
        fp->col_type[c] = pl->col[c].type;
        fp->col_base[c] = pl->col[c].base;
        fp->col_stride[c] = pl->col[c].stride;
        fp->col[c] = k_col[pl->col[c].fmt & 7];
        fp->col_adv[c] = pl->col[c].type == 1 ? k_colsize[pl->col[c].fmt] : pl->col[c].type == 2 ? 1 : 2;
    }
    fp->ntex = 0;
    for (int i = 0; i < 8; i++) {
        fast_attr(&fp->tex[i], &pl->tex[i], pl->tex[i].n);
        if (pl->tex[i].type) fp->texi[fp->ntex++] = i;
    }
    fp->layout = gx_vlayout_for(vcd_hi);
    fp->stride = gx_vstride(fp->layout);
    fp->tex_bytes = fp->layout == GX_VL_FULL ? 8 * 2 * 4 : 2 * 2 * 4;
}

/* the attribute's data: in the stream (direct) or in its array (indexed); p moves past it */
static inline const uint8_t* fattr(const uint8_t** pp, int type, int adv, uint32_t base, uint32_t stride) {
    const uint8_t* p = *pp;
    *pp = p + adv;
    if (type == 1) return p;
    uint32_t idx = type == 2 ? p[0] : vd_rd16(p);
    return mem_phys(base + idx * stride);
}

/* one vertex into the plan's layout (only its fields are written: a common vertex is 64 bytes) */
static inline void decode_fast(const uint8_t** pp, const FastPlan* fp, GxVertex* v) {
    const uint8_t* p = *pp;
    v->pos[3] = fp->pnmtx_direct ? (float)*p++ : fp->pnmtx;
    if (fp->any_tmtx_direct) {
        for (int i = 0; i < 8; i++) v->tmtx[i] = fp->tmtx_direct[i] ? *p++ : fp->tmtx[i];
    } else {
        memcpy(v->tmtx, fp->tmtx, sizeof v->tmtx);
    }
    v->pos[0] = v->pos[1] = v->pos[2] = 0.0f;
    if (fp->pos.type) fp->pos.rd(fattr(&p, fp->pos.type, fp->pos.adv, fp->pos.base, fp->pos.stride), fp->pos.scale, v->pos);
    v->nrm[0] = v->nrm[1] = v->nrm[2] = v->nrm[3] = 0.0f;
    if (fp->nrm.type) {
        fp->nrm.rd(fattr(&p, fp->nrm.type, fp->nrm.adv, fp->nrm.base, fp->nrm.stride), fp->nrm.scale, v->nrm);
        p += fp->nrm_skip;
    }
    for (int c = 0; c < 2; c++) {
        if (!fp->col_type[c]) { memset(v->col[c], 255, 4); continue; }
        fp->col[c](fattr(&p, fp->col_type[c], fp->col_adv[c], fp->col_base[c], fp->col_stride[c]), v->col[c]);
    }
    memset(v->tex, 0, fp->tex_bytes);
    for (int j = 0; j < fp->ntex; j++) {
        const FastAttr* d = &fp->tex[fp->texi[j]];
        d->rd(fattr(&p, d->type, d->adv, d->base, d->stride), d->scale, v->tex[fp->texi[j]]);
    }
    *pp = p;
}

/* count vertices from the stream at p into out (the plan's layout); returns the stream after them */
static const uint8_t* decode_run(const uint8_t* p, const FastPlan* fp, uint8_t* out, uint32_t count) {
    for (uint32_t k = 0; k < count; k++) decode_fast(&p, fp, (GxVertex*)(out + (size_t)k * fp->stride));
    return p;
}

/* a compact vertex back as the reference's floats (SR_DECODECHECK, tools/tests/vdec_test.c) */
static void gx_vtx_expand(const GxVertex* v, int layout, GxVtxRef* r) {
    memcpy(r->pos, v->pos, sizeof r->pos);
    memcpy(r->nrm, v->nrm, sizeof r->nrm);
    for (int c = 0; c < 2; c++)
        for (int k = 0; k < 4; k++) r->col[c][k] = (float)v->col[c][k] / 255.0f;
    memset(r->tex, 0, sizeof r->tex);
    memcpy(r->tex, v->tex, layout == GX_VL_FULL ? sizeof r->tex : 2 * sizeof r->tex[0]);
    for (int i = 0; i < 8; i++) r->tmtx[i] = (float)v->tmtx[i];
}

/* ---- recent plans ----
 * A plan depends on CP 0x50 / 0x60 (VCD), the draw's VAT A / B / C, MATINDEX A / B (0x30 / 0x40), and the base
 * and stride of every array it indexes; nothing else. A hit skips plan_init and fast_plan_init. */
#define PLAN_CACHE 16
typedef struct PlanEntry {
    uint32_t key[7];       /* VCD lo, hi, VAT A, B, C, MATINDEX A, B */
    uint32_t arr[12][2];   /* base and stride of each array the plan indexes (arr_mask); the others 0 */
    uint32_t arr_mask;
    int valid;
    uint32_t fmt;          /* gx_render.c: the vertex format slot (~0u: not looked up yet) */
    uint32_t pool, pool_epoch;  /* gx_render.c: this plan's copy for the decode helper (epoch 0: none) */
    DecodePlan pl;
    FastPlan fp;
} PlanEntry;
typedef struct PlanCache {
    PlanEntry e[PLAN_CACHE];
    unsigned mru, next;
    uint64_t hits, misses;
} PlanCache;

static inline int plan_match(const PlanEntry* e, const uint32_t* k, const uint32_t* cp) {
    if (!e->valid || memcmp(e->key, k, sizeof e->key)) return 0;
    for (uint32_t m = e->arr_mask; m; m &= m - 1) {
        int i = __builtin_ctz(m);
        if ((cp[0xA0 + i] & 0x03FFFFFF) != e->arr[i][0] || (cp[0xB0 + i] & 0xFF) != e->arr[i][1]) return 0;
    }
    return 1;
}

/* the plan for a draw with this vat under the CP registers cp; *hit: 1 when it was in the table */
static PlanEntry* plan_get(PlanCache* c, const uint32_t* cp, int vat, int* hit) {
    uint32_t k[7] = {cp[0x50], cp[0x60], cp[0x70 + vat], cp[0x80 + vat], cp[0x90 + vat], cp[0x30], cp[0x40]};
    if (plan_match(&c->e[c->mru], k, cp)) { c->hits++; *hit = 1; return &c->e[c->mru]; }
    for (unsigned i = 0; i < PLAN_CACHE; i++)
        if (i != c->mru && plan_match(&c->e[i], k, cp)) { c->mru = i; c->hits++; *hit = 1; return &c->e[i]; }
    unsigned i = c->next;
    c->next = (c->next + 1) % PLAN_CACHE;
    PlanEntry* e = &c->e[i];
    memcpy(e->key, k, sizeof k);
    plan_init(&e->pl, cp, vat);
    fast_plan_init(&e->fp, &e->pl, k[1]);
    memset(e->arr, 0, sizeof e->arr);
    e->arr_mask = 0;
    const DAttr* at[12] = {&e->pl.pos, &e->pl.nrm, &e->pl.col[0], &e->pl.col[1], &e->pl.tex[0], &e->pl.tex[1],
                           &e->pl.tex[2], &e->pl.tex[3], &e->pl.tex[4], &e->pl.tex[5], &e->pl.tex[6], &e->pl.tex[7]};
    for (int a = 0; a < 12; a++)
        if (at[a]->type >= 2) {
            e->arr_mask |= 1u << a;
            e->arr[a][0] = at[a]->base;
            e->arr[a][1] = at[a]->stride;
        }
    e->valid = 1;
    e->fmt = ~0u;
    e->pool_epoch = 0;
    c->mru = i;
    c->misses++;
    *hit = 0;
    return e;
}
