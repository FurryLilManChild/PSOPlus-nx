/* The GP side's skip of display lists wholly outside the view (speed test 4; gx_fifo.c call_display_list).
 *
 * A display list is cullable when it holds only triangle draws (quads, triangles, strips, fans; NOPs and vertex cache
 * invalidates allowed, as the parser does nothing for them) and none of its draws carries a position matrix index
 * (PNMTXIDX) in its vertices: then every vertex goes through the one position matrix MATINDEX A names, and the box
 * around its object-space positions, put through that matrix and the projection, tells whether anything of it can
 * reach the picture. Lists with CP, XF, BP or indexed XF loads, nested calls, lines or points, or anything the parser
 * does not know are never skipped.
 *
 * Table (GP thread only): power-of-two open addressing, DLC_PROBES slots probed from the list's hash, entries never
 * deleted (a full probe run evicts its oldest entry), so a lookup stops at the first empty slot. The key: the list's
 * address and size, the position array's base and stride (CP 0xA0 / 0xB0) and the vertex format of every VAT its
 * draws use (VCD low / high, VAT A / B / C of those VATs). That is more than the position format alone: the size of a
 * vertex, and so where each draw's positions sit, depends on every attribute. A different key is a different entry.
 * The box is made the first time a key is seen and again once it is DLC_REFRESH_FRAMES GP frames old; that call is
 * parsed normally (never skipped).
 *
 * Plain C, header only, so the host test (tools/tests/dlcull_test.c) runs the same code. */
#pragma once
#include <math.h>
#include <stdint.h>
#include <string.h>

#define DLC_SLOTS 4096           /* power of two; about 700 KB */
#define DLC_PROBES 16
#define DLC_REFRESH_FRAMES 30u   /* a box this many GP frames old is made again (the call is parsed normally) */
#define DLC_MARGIN 1.05f         /* the view is widened by 5% of w on each side: nothing near an edge is skipped */

/* bytes of one vertex for VAT `vat`, from the VCD / VAT CP registers (gx_fifo.c's parser uses the same function) */
static inline int gxv_vertex_size(const uint32_t* cp, int vat) {
    static const int comp_size[8] = {1, 1, 2, 2, 4, 0, 0, 0};
    static const int color_size[8] = {2, 3, 4, 2, 3, 4, 0, 0};
    static const int idx_size[4] = {0, 0, 1, 2};
    uint32_t lo = cp[0x50], hi = cp[0x60];
    uint32_t a = cp[0x70 + vat], b = cp[0x80 + vat], cc = cp[0x90 + vat];
    int size = 0;
    for (int i = 0; i < 9; i++) size += (lo >> i) & 1;  /* PNMTXIDX, TEX0..7 MTXIDX: one byte each */
    /* position */
    int t = (lo >> 9) & 3;
    if (t == 1) size += ((a & 1) ? 3 : 2) * comp_size[(a >> 1) & 7];
    else size += idx_size[t];
    /* normal */
    t = (lo >> 11) & 3;
    if (t == 1) size += ((a >> 9) & 1 ? 9 : 3) * comp_size[(a >> 10) & 7];
    else if (t >= 2) size += idx_size[t] * (((a >> 9) & 1) && ((a >> 31) & 1) ? 3 : 1);
    /* colours */
    for (int c = 0; c < 2; c++) {
        t = (lo >> (13 + 2 * c)) & 3;
        int fmt = c == 0 ? (a >> 14) & 7 : (a >> 18) & 7;
        if (t == 1) size += color_size[fmt];
        else size += idx_size[t];
    }
    /* texture coordinates */
    static const struct { int word, cnt, fmt; } tex[8] = {
        {0, 21, 22}, {1, 0, 1}, {1, 9, 10}, {1, 18, 19}, {1, 27, 28}, {2, 5, 6}, {2, 14, 15}, {2, 23, 24}};
    for (int i = 0; i < 8; i++) {
        t = (hi >> (2 * i)) & 3;
        uint32_t w = tex[i].word == 0 ? a : tex[i].word == 1 ? b : cc;
        if (t == 1) size += (((w >> tex[i].cnt) & 1) ? 2 : 1) * comp_size[(w >> tex[i].fmt) & 7];
        else size += idx_size[t];
    }
    return size;
}

typedef struct DlcKey {
    uint32_t addr, size;            /* the list (physical address) */
    uint32_t pos_base, pos_stride;  /* CP 0xA0 / 0xB0, masked as the vertex decoder masks them */
    uint32_t vcd_lo, vcd_hi;        /* CP 0x50 / 0x60 */
    uint32_t vat_mask;              /* the VATs the list's draws use (bit per VAT) */
    uint32_t vat[8][3];             /* VAT A / B / C of those VATs (0 for the others) */
} DlcKey;

typedef struct DlcEntry {
    DlcKey k;
    uint64_t made;         /* the GP frame its box was made */
    float bb[6];           /* min x y z, max x y z (object space) */
    uint32_t draws, verts; /* what a skip leaves out */
    uint8_t used, cullable;
} DlcEntry;

typedef struct DlcTable {
    DlcEntry e[DLC_SLOTS];
} DlcTable;

static inline uint32_t dlc_be16(const uint8_t* p) { return (uint32_t)p[0] << 8 | p[1]; }
static inline uint32_t dlc_be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

/* one position component, as gx_vdec.h vd_comp reads it (u8, s8, u16, s16 scaled by 1 / 2^frac; f32 as it is) */
static inline float dlc_comp(const uint8_t* p, int fmt, float scale) {
    switch (fmt) {
    case 0: return p[0] * scale;
    case 1: return (int8_t)p[0] * scale;
    case 2: return (float)dlc_be16(p) * scale;
    case 3: return (float)(int16_t)dlc_be16(p) * scale;
    default: { uint32_t u = dlc_be32(p); float v; memcpy(&v, &u, 4); return v; }
    }
}

static inline uint32_t dlc_hash(uint32_t addr, uint32_t size) { return (addr * 2654435761u) ^ (size * 0x9E3779B1u); }

static inline void dlc_key_now(DlcKey* k, uint32_t addr, uint32_t size, const uint32_t* cp, uint32_t vat_mask) {
    memset(k, 0, sizeof *k);
    k->addr = addr;
    k->size = size;
    k->pos_base = cp[0xA0] & 0x03FFFFFF;
    k->pos_stride = cp[0xB0] & 0xFF;
    k->vcd_lo = cp[0x50];
    k->vcd_hi = cp[0x60];
    k->vat_mask = vat_mask;
    for (int v = 0; v < 8; v++)
        if (vat_mask >> v & 1) { k->vat[v][0] = cp[0x70 + v]; k->vat[v][1] = cp[0x80 + v]; k->vat[v][2] = cp[0x90 + v]; }
}

/* the entry's key against the list and the CP registers now */
static inline int dlc_key_matches(const DlcEntry* e, uint32_t addr, uint32_t size, const uint32_t* cp) {
    const DlcKey* k = &e->k;
    if (k->addr != addr || k->size != size) return 0;
    if (k->pos_base != (cp[0xA0] & 0x03FFFFFF) || k->pos_stride != (cp[0xB0] & 0xFF)) return 0;
    if (k->vcd_lo != cp[0x50] || k->vcd_hi != cp[0x60]) return 0;
    for (int v = 0; v < 8; v++)
        if (k->vat_mask >> v & 1)
            if (k->vat[v][0] != cp[0x70 + v] || k->vat[v][1] != cp[0x80 + v] || k->vat[v][2] != cp[0x90 + v]) return 0;
    return 1;
}

/* the entry for (list, CP registers now), or NULL with *slot set to where a new one goes (an empty slot, or the
 * oldest of the probed ones) */
static inline DlcEntry* dlc_find(DlcTable* t, uint32_t addr, uint32_t size, const uint32_t* cp, DlcEntry** slot) {
    uint32_t h = dlc_hash(addr, size) >> (32 - 12);  /* 12 bits: DLC_SLOTS */
    DlcEntry* oldest = NULL;
    for (int i = 0; i < DLC_PROBES; i++) {
        DlcEntry* e = &t->e[(h + (uint32_t)i) & (DLC_SLOTS - 1)];
        if (!e->used) { *slot = e; return NULL; }
        if (dlc_key_matches(e, addr, size, cp)) return e;
        if (!oldest || e->made < oldest->made) oldest = e;
    }
    *slot = oldest;
    return NULL;
}

/* The lookup with the refresh rule: the entry to test now, or NULL. *make is set (and NULL returned) when the box has
 * to be made: the key was not seen, or its box is DLC_REFRESH_FRAMES or more GP frames old; the caller then runs
 * dlc_scan on *make and parses the list normally. */
static inline DlcEntry* dlc_get(DlcTable* t, uint32_t addr, uint32_t size, const uint32_t* cp, uint64_t now, DlcEntry** make) {
    DlcEntry* slot = NULL;
    DlcEntry* e = dlc_find(t, addr, size, cp, &slot);
    *make = NULL;
    if (!e) { *make = slot; return NULL; }
    if (now - e->made >= DLC_REFRESH_FRAMES) { *make = e; return NULL; }
    return e;
}

/* Walk the list's commands (p: its size bytes) and fill e: the key, cullable or not, and for a cullable list the box
 * around the positions its draws use and its draw and vertex counts. Only the positions are read: direct from the
 * stream, or indexed from the position array in ram (ram_size bytes from physical 0; an index outside it makes the
 * list not cullable). Returns e->cullable. */
static inline int dlc_scan(DlcEntry* e, uint32_t addr, const uint8_t* p, uint32_t size, const uint32_t* cp,
                           const uint8_t* ram, uint32_t ram_size, uint64_t frame) {
    static const int comp_size[8] = {1, 1, 2, 2, 4, 0, 0, 0};
    float bb[6] = {INFINITY, INFINITY, INFINITY, -INFINITY, -INFINITY, -INFINITY};
    uint32_t draws = 0, verts = 0, vat_mask = 0, i = 0;
    int ok = 1;
    const uint32_t lo = cp[0x50];
    const int ptype = (lo >> 9) & 3;
    const uint32_t base = cp[0xA0] & 0x03FFFFFF, stride = cp[0xB0] & 0xFF;
    if (lo & 1) ok = 0;  /* a position matrix index in the vertices: each vertex may use another matrix */
    if (!ptype) ok = 0;  /* no positions */
    const uint32_t pos_off = (uint32_t)__builtin_popcount(lo & 0x1FEu);  /* the texture matrix index bytes before it */
    while (ok && i < size) {
        uint8_t cmd = p[i];
        if (cmd == 0x00 || cmd == 0x44 || cmd == 0x48) { i++; continue; }  /* NOP, vertex cache invalidate */
        if ((cmd & 0xC0) != 0x80) { ok = 0; break; }                        /* not a draw: never skipped */
        int prim = (cmd >> 3) & 7, vat = cmd & 7;
        if (prim >= 5) { ok = 0; break; }  /* lines and points have a width: left alone */
        if (size - i < 3) { ok = 0; break; }
        uint32_t count = dlc_be16(p + i + 1);
        uint32_t vsize = (uint32_t)gxv_vertex_size(cp, vat);
        uint64_t total = 3 + (uint64_t)vsize * count;
        if (total > size - i) { ok = 0; break; }  /* cut short: the parser stops there */
        uint32_t a = cp[0x70 + vat];
        int fmt = (a >> 1) & 7, n = (a & 1) ? 3 : 2;
        if (fmt > 4) { ok = 0; break; }
        float scale = 1.0f / (float)(1u << ((a >> 4) & 31));
        uint32_t csz = (uint32_t)comp_size[fmt];
        const uint8_t* v = p + i + 3;
        for (uint32_t k = 0; k < count && ok; k++, v += vsize) {
            const uint8_t* q = v + pos_off;
            if (ptype != 1) {
                uint32_t idx = ptype == 2 ? q[0] : dlc_be16(q);
                uint64_t at = (uint64_t)base + (uint64_t)idx * stride;
                if (at + (uint64_t)n * csz > ram_size) { ok = 0; break; }
                q = ram + at;
            }
            float c[3] = {0.0f, 0.0f, 0.0f};
            for (int j = 0; j < n; j++) c[j] = dlc_comp(q + (uint32_t)j * csz, fmt, scale);
            for (int j = 0; j < 3; j++) {
                if (!isfinite(c[j])) { ok = 0; break; }
                if (c[j] < bb[j]) bb[j] = c[j];
                if (c[j] > bb[j + 3]) bb[j + 3] = c[j];
            }
        }
        vat_mask |= 1u << vat;
        draws++;
        verts += count;
        i += (uint32_t)total;
    }
    if (!draws) ok = 0;
    /* a list that is not cullable gets an entry too ("not cullable", looked at again when it is DLC_REFRESH_FRAMES
     * old), keyed on the VATs of the draws seen before the walk stopped */
    dlc_key_now(&e->k, addr, size, cp, vat_mask);
    e->made = frame;
    e->used = 1;
    e->cullable = (uint8_t)ok;
    e->draws = ok ? draws : 0;
    e->verts = ok ? verts : 0;
    if (ok) memcpy(e->bb, bb, sizeof bb);
    else memset(e->bb, 0, sizeof e->bb);
    return ok;
}

/* the factor on w the view is tested with: the margin, and the field of view setting (gx_render.h GX_XR_FOV: gx.vert
 * scales clip x and y by m = 1 / (tan(fs atan(1 / |P2|)) |P2|); m < 1 shows more than the game's projection, so the
 * test widens by 1 / m; m > 1 shows less and is left out, which only skips less). 0: do not skip (no usable value). */
static inline float dlc_view_k(float P2, float fs) {
    float k = DLC_MARGIN;
    if (fs > 0.0f && fs != 1.0f && P2 != 0.0f) {
        float m = 1.0f / (tanf(fs * atanf(1.0f / fabsf(P2))) * fabsf(P2));
        if (!(m > 0.0f) || !isfinite(m)) return 0.0f;
        if (m < 1.0f) k /= m;
    }
    return k;
}

enum { DLC_IN, DLC_OUT_LEFT, DLC_OUT_RIGHT, DLC_OUT_BOTTOM, DLC_OUT_TOP, DLC_OUT_BEHIND };

/* The box's 8 corners through the position matrix (3x4, row-major) and the GX perspective projection (gx.vert:
 * x = P0 vx + P1 vz, y = P2 vy + P3 vz, w = -vz). DLC_OUT_* when all 8 are outside the same plane: x < -k w,
 * x > k w, y < -k w, y > k w, or w <= 0 (behind the eye: the near plane is in front of it). Depth (near / far) is
 * not tested otherwise. Each plane is a half-space in clip space, so a convex box with all its corners in it lies
 * wholly in it, wherever w changes sign. DLC_IN when not (or when a value is not finite). */
static inline int dlc_box_outside(const float bb[6], const float m[12], const float P[4], float k) {
    int l = 1, r = 1, b = 1, t = 1, behind = 1;
    for (int c = 0; c < 8; c++) {
        float x = (c & 1) ? bb[3] : bb[0], y = (c & 2) ? bb[4] : bb[1], z = (c & 4) ? bb[5] : bb[2];
        float vx = m[0] * x + m[1] * y + m[2] * z + m[3];
        float vy = m[4] * x + m[5] * y + m[6] * z + m[7];
        float vz = m[8] * x + m[9] * y + m[10] * z + m[11];
        float cx = P[0] * vx + P[1] * vz, cy = P[2] * vy + P[3] * vz, cw = -vz;
        if (!isfinite(cx) || !isfinite(cy) || !isfinite(cw)) return DLC_IN;
        if (!(cx < -k * cw)) l = 0;
        if (!(cx > k * cw)) r = 0;
        if (!(cy < -k * cw)) b = 0;
        if (!(cy > k * cw)) t = 0;
        if (cw > 0.0f) behind = 0;
        if (!(l | r | b | t | behind)) return DLC_IN;
    }
    return behind ? DLC_OUT_BEHIND : l ? DLC_OUT_LEFT : r ? DLC_OUT_RIGHT : b ? DLC_OUT_BOTTOM : DLC_OUT_TOP;
}
