/* Guest side of the renderer: decodes draws and EFB copies from the GX command stream into the
 * current frame's command list (gx_render.h). Runs on the guest thread that writes the FIFO. */
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <threads.h>

#include "gx.h"
#include "ppc.h"
#include "game_addrs.h"
#include "gx_render.h"
#include "settings.h"
#include "overlay.h"
#include "pso_hud.h"
#include "pso_wide.h"
#include "runtime.h"
#include "perf_diag.h"

void gx_texture_load_tlut(void);
int gx_texture_lookup(int map);
int gx_texture_copy_target(uint32_t addr, uint32_t w, uint32_t h);
int gx_texture_is_copy(uint32_t addr);
int gx_texture_live(void);
void gx_texture_decode_stats(unsigned long long* count, unsigned long long* bytes);
void gx_texture_new_frame(void);

static GxFrame* g_frame;
static int g_state_dirty = 1;
static unsigned long long g_frames;

void gx_state_dirty(void) { g_state_dirty = 1; }

static void* grow(void* p, uint32_t* cap, uint32_t need, size_t elem) {
    if (need <= *cap) return p;
    uint32_t n = *cap ? *cap : 256;
    while (n < need) n *= 2;
    p = realloc(p, n * elem);
    if (!p) rt_fatal("out of memory (frame)");
    *cap = n;
    return p;
}

/* host time (timebase ticks) for the [perf] breakdown */
static uint64_t g_wait_ticks, g_tex_ticks;
static uint64_t g_wait_total, g_tex_total;  /* never reset ([hitch] deltas) */
uint64_t gx_render_wait_total(void) { return g_wait_total; }  /* read by the GP thread itself (gx_fifo.c) */
static unsigned long long g_verts_total;  /* vertices emitted (after primitive expansion) */
static uint64_t g_draw_total;              /* time in gx_draw (decode, state, lookups) */
static uint64_t g_take_wait_all;           /* frame(): waits for a free frame (inside draw processing as a rule) */
static uint64_t g_draws_all, g_copies_all, g_copy_z_all, g_ind_all, g_ztex_all;  /* never reset (slow-second lines) */
static uint64_t g_decode_ticks, g_state_ticks;  /* parts of it: vertex decode, state snapshots ([perf]) */
static uint64_t g_decode_all, g_state_all, g_decwait_all;  /* the same, never reset, and of the decode the wait
                                                             * for the helper's job in progress ([pace] GP lines) */
static unsigned g_state_pushes;
static unsigned long long g_feat_ind, g_feat_fog, g_feat_ztex;  /* draws using unimplemented features */
static unsigned long long g_feat_copies, g_feat_copy_z;            /* EFB copies to textures, from depth */
static uint32_t g_feat_copy_fmts;                                   /* their target formats seen (bit per code) */

volatile int g_render_counts_fps;
static uint32_t g_nanch;  /* 2D draws of this frame remembered for wide_anchor */
static int g_frame_edges;  /* PSO 16:9 build B: this frame's HUD windows go to the screen edges (settings hud_edges) */
/* a vertex of this frame named by its layout and index together (the wide screen code keeps such names across
 * draws): bit 31 the layout, the rest the index in that layout's array. A range of names never spans both. */
#define VREF(l, i) ((uint32_t)(l) << 31 | (uint32_t)(i))
static inline GxVertex* vref(const GxFrame* f, uint32_t r) { return gx_vtx(f, (int)(r >> 31), r & 0x7FFFFFFFu); }
static GxFrame* frame(void) {
    if (!g_frame) {
        uint64_t t = rt_ticks();
        g_frame = render_take_free_frame();
        { uint64_t d = rt_ticks() - t; g_wait_ticks += d; g_wait_total += d; g_take_wait_all += d; }
        g_frame->ncmds = g_frame->nunis = g_frame->nretired = g_frame->nxchunks = g_frame->nxtabs = 0;
        g_frame->nvtx[GX_VL_COMMON] = g_frame->nvtx[GX_VL_FULL] = 0;
        g_frame->nidx = 0;
        /* the wide screen modes (gx_render.h GX_XR_WIDE_K): one factor for the whole frame */
        float k = settings_wide_k();
        g_frame->wide_k = k;
        memcpy(&g_gx.xf_reg[GX_XR_WIDE_K], &k, 4);
        /* PSO: no game-state probes yet (Riders read its race/menu flags here for the HUD layout and
         * bloom). The HUD stays in the 4:3 middle when the picture is wide; no bloom. */
        g_frame->in_race = 0;
        g_gx.xf_reg[GX_XR_WIDE_FLAGS] = g_settings.hud_stretch ? 0u : GX_WIDE_HUD_43;  /* GX_WIDE_HUD_PERSP: per draw */
        g_frame_edges = k > 1.0f && g_settings.hud_edges && !g_settings.hud_stretch;
        float fov = (float)g_fov_scale;
        memcpy(&g_gx.xf_reg[GX_XR_FOV], &fov, 4);
        float asp = settings_game_k() / k;  /* online: the room's camera wider than this screen */
        memcpy(&g_gx.xf_reg[GX_XR_ASPECT], &asp, 4);
        g_gx.regs_dirty = 1;
        g_gx.xfm_dirty = ~0u;  /* every chunk is copied into this frame's pool once */
        g_state_dirty = 1;
        gx_texture_new_frame();
        g_nanch = 0;
    }
    return g_frame;
}

void gx_frame_retire(int id) {
    GxFrame* f = frame();
    f->retired = grow(f->retired, &f->cap_retired, f->nretired + 1, sizeof(int));
    f->retired[f->nretired++] = id;
}

static GxCmd* push_cmd(int type) {
    GxFrame* f = frame();
    f->cmds = grow(f->cmds, &f->cap_cmds, f->ncmds + 1, sizeof(GxCmd));
    GxCmd* c = &f->cmds[f->ncmds++];
    memset(c, 0, sizeof *c);
    c->type = (uint8_t)type;
    return c;
}

/* Online play, each player's own view (docs/ONLINE.md): which halves of a two-player split screen this
 * frame drew 3D into: bit 0 the top, bit 1 the bottom (a full-width, half-height viewport with a
 * perspective projection). Read and cleared at the frame's XFB copy. */
static unsigned g_split_seen;
static void note_split_view(void) {
    const uint32_t* xr = g_gx.xf_reg;
    if (xr[0x26] != 0) return;  /* orthographic: 2D (the HUD) */
    float xs, ys, yo;
    memcpy(&xs, &xr[0x1A], 4); memcpy(&ys, &xr[0x1B], 4); memcpy(&yo, &xr[0x1E], 4);
    if (xs < 0) xs = -xs;
    if (ys < 0) ys = -ys;
    if (xs != 320.0f || ys != 120.0f) return;
    float vy = yo - ys - (float)(((g_gx.bp[0x59] >> 10) & 0x3FF) * 2);
    if (vy > -1.0f && vy < 1.0f) g_split_seen |= 1;
    else if (vy > 239.0f && vy < 241.0f) g_split_seen |= 2;
}

/* a state snapshot: copies of the XF memory chunks changed since the last one, a new chunk table
 * when any did, and a new register block only when a BP or XF register was written and differs.
 * A STATE command is pushed only when either changed. */
static void push_state(void) {
    GxFrame* f = frame();
    static uint32_t xtab[32];
    uint32_t dirty = g_gx.xfm_dirty & ((1u << GX_XFM_CHUNKS) - 1);
    for (int i = 0; i < GX_XFM_CHUNKS; i++) {
        if (!(dirty & (1u << i))) continue;
        f->xchunks = grow(f->xchunks, &f->cap_xchunks, (f->nxchunks + 1) * GX_XFM_CHUNK, sizeof(uint32_t));
        memcpy(f->xchunks + (size_t)f->nxchunks * GX_XFM_CHUNK, g_gx.xf_mem + i * GX_XFM_CHUNK, GX_XFM_CHUNK * 4);
        xtab[i] = f->nxchunks++;
    }
    g_gx.xfm_dirty = 0;
    g_state_dirty = 0;
    int new_tab = dirty || !f->nxtabs;
    if (new_tab) {
        f->xtabs = grow(f->xtabs, &f->cap_xtabs, f->nxtabs + 1, sizeof(GxXTab));
        memcpy(f->xtabs[f->nxtabs++].xtab, xtab, sizeof xtab);
    }
    int new_regs = 0;
    if (g_gx.regs_dirty) {
        g_gx.regs_dirty = 0;
        const GxUniforms* p = f->nunis ? &f->unis[f->nunis - 1] : NULL;
        if (!p || memcmp(p->bp, g_gx.bp, sizeof p->bp) || memcmp(p->xfr, g_gx.xf_reg, sizeof p->xfr) ||
            memcmp(p->konst, g_gx.konst, sizeof p->konst)) {
            f->unis = grow(f->unis, &f->cap_unis, f->nunis + 1, sizeof(GxUniforms));
            GxUniforms* u = &f->unis[f->nunis++];
            memcpy(u->bp, g_gx.bp, sizeof u->bp);
            memcpy(u->xfr, g_gx.xf_reg, sizeof u->xfr);
            memcpy(u->konst, g_gx.konst, sizeof u->konst);
            new_regs = 1;
            note_split_view();
        }
    }
    if (!new_tab && !new_regs) return;
    GxCmd* c = push_cmd(GXC_STATE);
    c->a = f->nunis - 1;
    c->b = f->nxtabs - 1;
}

/* ---- vertex decoding: gx_vdec.h (plans, the reference and the fast decoder, the recent plans table) ---- */
#include "gx_vdec.h"
_Static_assert(sizeof(GxVertex) == GX_VSTRIDE_FULL, "GxVertex is the full layout");
_Static_assert(offsetof(GxVertex, tex[2]) == GX_VSTRIDE_COMMON, "the common layout ends after tex[1]");

/* ---- the vertex decode helper ----
 * With the GP thread on (gx_async), a draw's vertices are decoded by a helper thread (on the render
 * thread's core, below it in priority: that core idles while the render thread waits for the GPU)
 * instead of on the GP thread, whose core was the limit in busy races. The draw's stream bytes are
 * copied (the FIFO ring is reused) and its place in the frame's vertex array is reserved. A job refers to
 * its plan's copy in g_dj_plans, made once per plan between two syncs (not per draw), which stays unchanged
 * until gx_decode_sync. Indexed attributes are read from guest RAM when decoded, so every job is finished
 * (the GP thread takes the ones not started) before anything that lets the game reuse that memory or
 * hands the frame on: draw done and tokens (gx_fifo.c), the frame's submission, and growing the
 * vertex array. SR_DECODE_HELPER=0 decodes on the GP thread as before. */
typedef struct DecJob { const FastPlan* fp; uint8_t* out; uint32_t count, src, fmt; } DecJob;

/* vertex formats by decode time (perf_diag.h VtxFmtTotals), for the slow-second reports: one slot per attribute
 * layout (VCD and the draw's VAT), filled by the GP thread; decode time is charged to it from the GP thread
 * (inline decodes, jobs it runs itself) and from the helper (its jobs), the per-draw setup (plan lookup, queueing)
 * from the GP thread. The last slot takes every layout past the table. */
typedef struct {
    uint32_t key[5], size;
    _Atomic int used;
    uint64_t verts, draws, gp_ticks, setup_ticks;   /* GP thread */
    _Atomic uint64_t helper_ticks;     /* the decode helper */
} VtxFmt;
static VtxFmt g_vfmt[VFMT_SLOTS];
static uint32_t vfmt_slot(int vat, uint32_t vertex_size) {
    uint32_t k[5] = {g_gx.cp[0x50], g_gx.cp[0x60], g_gx.cp[0x70 + vat], g_gx.cp[0x80 + vat], g_gx.cp[0x90 + vat]};
    static uint32_t last_k[5], last_slot = ~0u;
    if (last_slot != ~0u && !memcmp(k, last_k, sizeof k)) return last_slot;
    uint32_t h = (k[0] * 2654435761u ^ k[1] * 40503u ^ k[2] * 2246822519u ^ k[3] * 3266489917u ^ k[4]) % (VFMT_SLOTS - 1);
    uint32_t slot = VFMT_SLOTS - 1;
    for (uint32_t p = 0; p < VFMT_SLOTS - 1; p++) {
        VtxFmt* f = &g_vfmt[(h + p) % (VFMT_SLOTS - 1)];
        if (!atomic_load_explicit(&f->used, memory_order_relaxed)) {
            memcpy(f->key, k, sizeof k);
            f->size = vertex_size;
            atomic_store_explicit(&f->used, 1, memory_order_release);
            slot = (h + p) % (VFMT_SLOTS - 1);
            break;
        }
        if (!memcmp(f->key, k, sizeof k)) { slot = (h + p) % (VFMT_SLOTS - 1); break; }
    }
    memcpy(last_k, k, sizeof k);
    last_slot = slot;
    return slot;
}
unsigned gx_vtxfmt_totals(VtxFmtTotals* out, unsigned max) {
    unsigned n = 0;
    for (unsigned i = 0; i < VFMT_SLOTS && n < max; i++) {
        VtxFmt* f = &g_vfmt[i];
        if (i < VFMT_SLOTS - 1 && !atomic_load_explicit(&f->used, memory_order_acquire)) continue;
        VtxFmtTotals* o = &out[n++];
        o->vcd_lo = f->key[0]; o->vcd_hi = f->key[1]; o->vat_a = f->key[2]; o->vat_b = f->key[3]; o->vat_c = f->key[4];
        o->size = f->size;
        o->layout = (uint32_t)gx_vlayout_for(f->key[1]);
        o->verts = __atomic_load_n(&f->verts, __ATOMIC_RELAXED);
        o->draws = __atomic_load_n(&f->draws, __ATOMIC_RELAXED);
        o->ticks = __atomic_load_n(&f->gp_ticks, __ATOMIC_RELAXED) + atomic_load_explicit(&f->helper_ticks, memory_order_relaxed);
        o->setup_ticks = __atomic_load_n(&f->setup_ticks, __ATOMIC_RELAXED);
    }
    return n;
}
#define DJ_MAX 4096
#define DJ_BYTES (2u << 20)
#define DJ_PLANS 1024                              /* plan copies between two syncs */
/* a sleeping helper is woken only once this many jobs wait (one wake per batch, not per draw). Nothing depends on
 * the wake for correctness: a helper left asleep looks again after its 2 ms timed wait, and gx_decode_sync runs every
 * job not yet taken on the GP thread itself before anything reads the vertices. */
#define DJ_WAKE_BATCH 16
/* the batch now: DJ_WAKE_BATCH in live play; the graphics benchmark's replay tries another in one pass (bench.c) */
volatile int g_dj_wake_batch = DJ_WAKE_BATCH;
/* helper0 (core 0, the game thread's core, the same priority 0x3B): it works only while the game thread waits for
 * an interrupt with nothing to run (sched.c's "guest idle"), and gives the core back often. A thread of equal
 * priority that wakes does not take the core from a running one at once: the kernel (Atmosphere's mesosphere) only
 * rotates the priority-59 (0x3B) queue of cores 0-2 every 10 ms. So a game thread woken by an interrupt waits until
 * helper0 yields, which it does between jobs once it has run HELPER0_SLICE_US since its last yield, and it claims
 * only jobs of at most HELPER0_MAX_VERTS vertices (at about 0.2-0.4 us a vertex on the Switch's stock clock, under
 * 50 us). The 10 ms rotation can still hand core 0 to the game thread in the middle of one of helper0's jobs, for
 * up to 10 ms; the GP thread then takes that job over (gx_decode_sync, below) instead of waiting. */
#define HELPER0_SLICE_US 50
#define HELPER0_MAX_VERTS 128
#define HELPER0_TAKEOVER_US 100
/* The job pool comes in two halves, used by turns: each sync (gx_decode_sync) moves to the next generation, and
 * generation g uses half g & 1. The claim counter g_dj_next carries the generation in its high 32 bits, so a claim
 * read before a sync can never succeed after it. helper0 announces the generation it works in (g_dj_h0_gen) before
 * it claims, and the GP thread never starts to reuse a half while helper0 is still inside a job of that half (two
 * syncs earlier; see gx_decode_sync). So whatever helper0 is still reading (the job, its stream bytes, its plan copy)
 * stays unchanged until it has left, even after the GP took its job over.
 *
 * helper0's jobs, one state each (g_dj_st): claimed by helper0 (DJ_H0), taken over by the GP thread (DJ_TAKEN),
 * being copied out by helper0 (DJ_COMMIT), finished (DJ_FIN). helper0 decodes into a buffer of its own, then
 * moves DJ_H0 -> DJ_COMMIT by compare-and-swap, copies the vertices into the frame and counts the job finished; the
 * GP thread moves DJ_H0 -> DJ_TAKEN by compare-and-swap, decodes the job itself into the frame (the same plan and
 * bytes: the same vertices) and counts it finished. Only one of the two swaps succeeds, so the job is written into
 * the frame and counted (g_dj_done) exactly once; a helper0 that lost throws its own decode away and never touches the
 * frame. A job in DJ_COMMIT is waited for (a copy of 14 KB at most). The frame's vertex arrays are therefore never
 * written by helper0 after the GP thread has gone past the sync: nothing it grows, submits or resets can be hit. */
enum { DJ_NONE, DJ_H0, DJ_TAKEN, DJ_COMMIT, DJ_FIN };
static DecJob* g_dj[2];
static uint8_t* g_dj_bytes[2];
static FastPlan* g_dj_plans[2];
static _Atomic uint8_t* g_dj_st[2];                /* helper0 job states (DJ_*), per half */
static uint32_t g_dj_used;                         /* stream bytes queued (GP thread) */
static uint32_t g_dj_nplans;                       /* plan copies made in this generation (GP thread) */
static uint32_t g_dj_gen = 1;                      /* the generation being filled (GP thread; PlanEntry.pool_epoch; never 0) */
static _Atomic uint32_t g_dj_pub, g_dj_done;       /* jobs published, finished (this generation) */
static _Atomic uint64_t g_dj_next = (uint64_t)1 << 32;  /* generation << 32 | jobs claimed */
static _Atomic uint32_t g_dj_h0_gen;               /* the generation helper0 works in (0: none) */
/* the two helpers: [0] helper0 on core 0 (only while the guest idles), [1] helper1 on core 1 (the render thread's).
 * Each sleeps on its own condition variable, under the one lock; sleeping[h] is set under the lock before the
 * helper looks for work one last time and waits, and cleared by whoever wakes it (the GP thread, under the lock)
 * or by the helper itself after the wait, so each sleeper gets one wake per batch. */
static _Atomic int g_dj_sleeping[2];
static mtx_t g_dj_lock;
static cnd_t g_dj_cv[2];
static int g_dj_on = -1;
static int g_dj_h0_on;                             /* helper0 runs (SR_HELPER0=0: not started) */
static _Atomic uint64_t g_dj_helper_ticks;         /* decode time on the helpers ([perf]) */
static _Atomic uint64_t g_dj_helper_all;           /* the same, never reset ([pace] GP lines, [slow]) */
/* jobs and vertices decoded, never reset: [0] helper0, [1] helper1 (atomics: their own thread writes, others read);
 * the GP thread's (inline decodes and the jobs it ran itself) below; helper0's decode time; helper0's longest run
 * between two yields (us), kept for the slow-second lines and for the [perf] lines separately (each takes and
 * resets its own); the jobs the GP thread took over from helper0, and its waits for helper0 to leave a half
 * (ticks) */
static _Atomic uint64_t g_dj_hjobs[2], g_dj_hverts[2], g_dj_h0_ticks;
static uint64_t g_gp_jobs_all, g_gp_verts_all, g_dj_takeovers_all, g_dj_guard_ticks_all;
static _Atomic uint64_t g_dj_h0_run_max_sec, g_dj_h0_run_max_perf;
int sched_guest_idle(void);  /* sched.c */
/* the GP side's parts of vertex work (ticks, never reset; GP thread): per-draw setup (plan lookup or creation,
 * format slot, queueing with its stream copy), decoding on the GP thread (inline, and jobs it ran itself in
 * gx_decode_sync), waiting for the helper's job in progress (g_decwait_all), HUD placement (wide_place,
 * wide_anchor); and the time inside gx_decode_sync (so a sync inside a draw is not counted twice) */
static uint64_t g_vsetup_all, g_vdec_gp_all, g_hud_all, g_sync_all;
/* of the per-draw setup (inside g_vsetup_all, reported as a part of it, never added to it): waking the helpers,
 * from before the lock to after the unlock, and of that the wait for the lock (ticks); and the wakes */
static uint64_t g_wake_all, g_wake_lock_all, g_wakes_all;
static PlanCache g_plans;                           /* GP thread (hits and misses read by any thread, relaxed) */

/* claim the next job of the current generation. max_verts: only if it has at most that many vertices (helper0), 0 =
 * any. want_gen: only in that generation (helper0, which announced it), 0 = the current one. 1 and the job's index and
 * generation, or 0 */
static int dj_claim(uint32_t max_verts, uint32_t want_gen, uint32_t* idx, uint32_t* gen) {
    uint64_t v = atomic_load_explicit(&g_dj_next, memory_order_acquire);
    for (;;) {
        uint32_t g = (uint32_t)(v >> 32), i = (uint32_t)v;
        if (want_gen && g != want_gen) return 0;
        /* the GP thread stores pub = 0 before it moves g_dj_next to a new generation: pub read after v is never an
         * older generation's */
        if (i >= atomic_load_explicit(&g_dj_pub, memory_order_acquire)) return 0;
        if (max_verts && g_dj[g & 1][i].count > max_verts) return 0;  /* published: its fields are written */
        if (atomic_compare_exchange_weak_explicit(&g_dj_next, &v, v + 1, memory_order_acq_rel, memory_order_acquire)) {
            *idx = i;
            *gen = g;
            return 1;
        }
    }
}

static void dj_count(int who, const DecJob* j, uint64_t d) {
    if (who >= 0) {
        atomic_fetch_add_explicit(&g_dj_helper_ticks, d, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_dj_helper_all, d, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_vfmt[j->fmt].helper_ticks, d, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_dj_hjobs[who], 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_dj_hverts[who], j->count, memory_order_relaxed);
        if (who == 0) atomic_fetch_add_explicit(&g_dj_h0_ticks, d, memory_order_relaxed);
    } else {
        g_vfmt[j->fmt].gp_ticks += d;  /* the GP thread itself (gx_decode_sync) */
        g_gp_jobs_all++;
        g_gp_verts_all += j->count;
    }
}

/* claim and run the next job (the GP thread: who -1, helper1: 1) straight into the frame */
static int dj_run_one(int who) {
    uint32_t i, g;
    if (!dj_claim(0, 0, &i, &g)) return 0;
    uint64_t t = rt_ticks();
    const DecJob* j = &g_dj[g & 1][i];
    decode_run(g_dj_bytes[g & 1] + j->src, j->fp, j->out, j->count);
    dj_count(who, j, rt_ticks() - t);
    atomic_fetch_add_explicit(&g_dj_done, 1, memory_order_release);
    return 1;
}

/* helper0: claim and run one small job of the current generation, through its own buffer (see DJ_* above) */
static int dj_run_h0(void) {
    static _Alignas(16) uint8_t scratch[HELPER0_MAX_VERTS * GX_VSTRIDE_FULL];
    uint32_t g = (uint32_t)(atomic_load(&g_dj_next) >> 32);
    atomic_store(&g_dj_h0_gen, g);  /* announced before the claim, and the generation looked at again after it
                                     * (seq_cst both here and in gx_decode_sync: one of the two sees the other) */
    uint32_t i, gg;
    int got = (uint32_t)(atomic_load(&g_dj_next) >> 32) == g && dj_claim(HELPER0_MAX_VERTS, g, &i, &gg);
    if (got) {
        atomic_store_explicit(&g_dj_st[g & 1][i], DJ_H0, memory_order_release);
        uint64_t t = rt_ticks();
        const DecJob* j = &g_dj[g & 1][i];
        decode_run(g_dj_bytes[g & 1] + j->src, j->fp, scratch, j->count);
        uint8_t want = DJ_H0;
        if (atomic_compare_exchange_strong(&g_dj_st[g & 1][i], &want, DJ_COMMIT)) {
            memcpy(j->out, scratch, (size_t)j->count * j->fp->stride);
            atomic_store_explicit(&g_dj_st[g & 1][i], DJ_FIN, memory_order_release);
            dj_count(0, j, rt_ticks() - t);
            atomic_fetch_add_explicit(&g_dj_done, 1, memory_order_release);
        }  /* else the GP thread took it over: its decode stands, this one is dropped */
    }
    atomic_store(&g_dj_h0_gen, 0);  /* left the generation's half */
    return got;
}

/* a job this helper may claim waits at the head of the queue (h 0: helper0, a small one, and only while the guest
 * idles) */
static int dj_claimable(int h) {
    uint64_t v = atomic_load(&g_dj_next);
    uint32_t g = (uint32_t)(v >> 32), i = (uint32_t)v;
    if (i >= atomic_load(&g_dj_pub)) return 0;
    return h == 1 || (sched_guest_idle() && g_dj[g & 1][i].count <= HELPER0_MAX_VERTS);
}

/* a helper's wait: 2 ms at most; `h` its index */
static void dj_sleep(int h) {
    mtx_lock(&g_dj_lock);
    atomic_store(&g_dj_sleeping[h], 1);
    /* the last look under the lock: the GP thread publishes, then looks at sleeping[h] (seq_cst both sides), so
     * either it sees the flag and signals under the lock, or this sees the job */
    int work = dj_claimable(h);
    if (!work) {
        struct timespec ts;
        timespec_get(&ts, TIME_UTC);
        ts.tv_nsec += 2000000;
        if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
        cnd_timedwait(&g_dj_cv[h], &g_dj_lock, &ts);
    }
    atomic_store(&g_dj_sleeping[h], 0);
    mtx_unlock(&g_dj_lock);
    if (work && h == 0) rt_thread_yield();  /* helper0 never loops without giving the core a chance */
}

static void h0_note_run(uint64_t ticks) {  /* helper0: one run between two yields */
    uint64_t us = ticks * 1000000 / 40500000;
    if (us > atomic_load_explicit(&g_dj_h0_run_max_sec, memory_order_relaxed))
        atomic_store_explicit(&g_dj_h0_run_max_sec, us, memory_order_relaxed);
    if (us > atomic_load_explicit(&g_dj_h0_run_max_perf, memory_order_relaxed))
        atomic_store_explicit(&g_dj_h0_run_max_perf, us, memory_order_relaxed);
}

static int dj_thread(void* arg) {  /* helper1: core 1 */
    (void)arg;
    rt_thread_pin(1);
    rt_thread_name("helper1");
    rt_thread_lower_priority();
    for (;;) {
        if (dj_run_one(1)) continue;
        dj_sleep(1);
    }
    return 0;
}

static int dj_thread0(void* arg) {  /* helper0: core 0, only while the guest idles (see HELPER0_SLICE_US) */
    (void)arg;
    rt_thread_pin(0);
    rt_thread_name("helper0");
    rt_thread_lower_priority();  /* the Switch: stays at 0x3B, the game thread's (the lowest allowed); lower elsewhere */
    const uint64_t slice = 40500000ull * HELPER0_SLICE_US / 1000000;
    for (;;) {
        uint64_t run0 = rt_ticks();
        int did = 0;
        /* jobs while the guest idles; the flag is looked at before every claim, and the core is given back
         * (rt_thread_yield: a ready thread of this priority on core 0, such as the game thread woken by an
         * interrupt, runs first; none ready: it returns at once) whenever a slice has been used */
        while (sched_guest_idle()) {
            if (!dj_run_h0()) break;
            did = 1;
            uint64_t now = rt_ticks();
            if (now - run0 >= slice) {
                h0_note_run(now - run0);
                rt_thread_yield();
                run0 = rt_ticks();
            }
        }
        if (did) {
            h0_note_run(rt_ticks() - run0);
            rt_thread_yield();  /* the game thread may be waiting for the core: it goes first */
        }
        dj_sleep(0);  /* returns at once (after a yield) when a job it may take waits */
    }
    return 0;
}

/* GP thread: helper0's jobs of this generation that it has claimed and not finished are decoded here instead */
static unsigned dj_takeover(uint32_t gen, uint32_t pub) {
    unsigned n = 0;
    for (uint32_t i = 0; i < pub; i++) {
        uint8_t want = DJ_H0;
        if (atomic_load_explicit(&g_dj_st[gen & 1][i], memory_order_relaxed) != DJ_H0 ||
            !atomic_compare_exchange_strong(&g_dj_st[gen & 1][i], &want, DJ_TAKEN))
            continue;
        const DecJob* j = &g_dj[gen & 1][i];
        uint64_t t = rt_ticks();
        decode_run(g_dj_bytes[gen & 1] + j->src, j->fp, j->out, j->count);
        dj_count(-1, j, rt_ticks() - t);
        atomic_fetch_add_explicit(&g_dj_done, 1, memory_order_release);
        n++;
    }
    return n;
}

/* every queued draw decoded (GP thread): the ones not started here, then wait for the helpers' jobs in progress. A
 * job helper0 claimed and has not finished after HELPER0_TAKEOVER_US (the kernel's 10 ms rotation gave core 0 to
 * the game thread in the middle of it) is decoded here instead. Then the next generation, in the other half of the
 * pool; before it the half it will reuse must be free of helper0 (only if helper0 has been inside one job since two
 * syncs ago: a rare wait, counted). */
void gx_decode_sync(void) {
    uint32_t pub = atomic_load_explicit(&g_dj_pub, memory_order_relaxed);
    if (!pub) return;
    uint64_t t = rt_ticks();
    while (dj_run_one(-1)) {}
    uint64_t tw = rt_ticks(), scan = tw;
    const uint64_t tko = 40500000ull * HELPER0_TAKEOVER_US / 1000000;
    while (atomic_load_explicit(&g_dj_done, memory_order_acquire) != pub) {  /* the helpers' jobs in progress: short */
        if (g_dj_h0_on && rt_ticks() - scan >= tko) {
            g_dj_takeovers_all += dj_takeover(g_dj_gen, pub);
            scan = rt_ticks();
        }
    }
    uint64_t te = rt_ticks();
    g_decode_ticks += te - t;
    g_decode_all += te - t;
    g_vdec_gp_all += tw - t;
    g_decwait_all += te - tw;
    g_sync_all += te - t;
    uint32_t ng = g_dj_gen + 1;
    if (!ng) ng = 2;  /* never 0 (PlanEntry.pool_epoch), and the same half as by +1 */
    atomic_store(&g_dj_pub, 0);
    atomic_store(&g_dj_done, 0);
    atomic_store(&g_dj_next, (uint64_t)ng << 32);  /* seq_cst: before the look at helper0's generation below */
    uint32_t a = atomic_load(&g_dj_h0_gen);
    if (a && a != ng && !((a ^ ng) & 1)) {  /* helper0 is still inside a job of the half ng reuses */
        uint64_t tg = rt_ticks();
        while ((a = atomic_load(&g_dj_h0_gen)) && a != ng && !((a ^ ng) & 1)) {}
        g_dj_guard_ticks_all += rt_ticks() - tg;
    }
    g_dj_gen = ng;
    g_dj_used = 0;
    g_dj_nplans = 0;  /* no job of this generation refers to a plan copy yet */
}

static int dj_enabled(void) {
    if (g_dj_on < 0) {
        const char* e = getenv("SR_DECODE_HELPER");
        g_dj_on = gx_async() && !(e && atoi(e) == 0);
        if (g_dj_on) {
            for (int h = 0; h < 2; h++) {
                g_dj[h] = malloc(sizeof(DecJob) * DJ_MAX);
                g_dj_bytes[h] = malloc(DJ_BYTES);
                g_dj_plans[h] = malloc(sizeof(FastPlan) * DJ_PLANS);
                g_dj_st[h] = calloc(DJ_MAX, sizeof(_Atomic uint8_t));
                if (!g_dj[h] || !g_dj_bytes[h] || !g_dj_plans[h] || !g_dj_st[h]) rt_fatal("out of memory (decode helper)");
            }
            mtx_init(&g_dj_lock, mtx_plain);
            cnd_init(&g_dj_cv[0]);
            cnd_init(&g_dj_cv[1]);
            rt_thread_start(dj_thread, NULL);
            const char* e0 = getenv("SR_HELPER0");
            g_dj_h0_on = !(e0 && atoi(e0) == 0);
            if (g_dj_h0_on) rt_thread_start(dj_thread0, NULL);
        }
        rt_log("[gx] vertex decode helper threads %s%s", g_dj_on ? "on: helper1 (core 1)" : "off",
               !g_dj_on ? "" : g_dj_h0_on ? ", helper0 (core 0, while the game idles)" : "; helper0 off (SR_HELPER0=0)");
    }
    return g_dj_on;
}

/* GP thread, after publishing a job: wake a sleeping helper once a batch waits; helper0 only while the guest idles */
static void dj_wake(uint32_t queued) {
    if (queued < (uint32_t)g_dj_wake_batch) return;
    int w1 = atomic_load(&g_dj_sleeping[1]);
    int w0 = g_dj_h0_on && atomic_load(&g_dj_sleeping[0]) && sched_guest_idle();
    if (!w1 && !w0) return;
    uint64_t t0 = rt_ticks();
    mtx_lock(&g_dj_lock);
    uint64_t t1 = rt_ticks();
    /* woken: no second wake while it has not run yet (it clears its flag itself too, under the lock, when it wakes,
     * and sets it again only under the lock, before it waits) */
    for (int h = 0; h < 2; h++) {
        if (!(h ? w1 : w0) || !atomic_load(&g_dj_sleeping[h])) continue;
        cnd_signal(&g_dj_cv[h]);
        atomic_store(&g_dj_sleeping[h], 0);
        g_wakes_all++;
    }
    mtx_unlock(&g_dj_lock);
    uint64_t t2 = rt_ticks();
    g_wake_all += t2 - t0;
    g_wake_lock_all += t1 - t0;
}

/* queue a draw's decode; 0 when it must be decoded here (no room, or the helper is off) */
static int dj_queue(PlanEntry* pe, uint8_t* out, uint32_t count, const uint8_t* vertices, uint32_t bytes, uint32_t fmt) {
    if (!dj_enabled() || bytes > DJ_BYTES / 4) return 0;
    uint32_t n = atomic_load_explicit(&g_dj_pub, memory_order_relaxed);
    int need_plan = pe->pool_epoch != g_dj_gen;
    if (n >= DJ_MAX || g_dj_used + bytes > DJ_BYTES || (need_plan && g_dj_nplans >= DJ_PLANS)) {
        gx_decode_sync();
        n = 0;
        need_plan = 1;
    }
    const int h = (int)(g_dj_gen & 1);
    if (need_plan) {  /* this plan's copy for the jobs until the next sync (the table entry may be replaced) */
        g_dj_plans[h][g_dj_nplans] = pe->fp;
        pe->pool = g_dj_nplans++;
        pe->pool_epoch = g_dj_gen;
    }
    DecJob* j = &g_dj[h][n];
    j->fp = &g_dj_plans[h][pe->pool];
    j->out = out;
    j->count = count;
    j->fmt = fmt;
    j->src = g_dj_used;
    atomic_store_explicit(&g_dj_st[h][n], DJ_NONE, memory_order_relaxed);
    memcpy(g_dj_bytes[h] + g_dj_used, vertices, bytes);
    g_dj_used += (bytes + 7) & ~7u;
    atomic_store(&g_dj_pub, n + 1);  /* seq_cst: ordered before the look at the sleeping flags (dj_sleep) */
    dj_wake(n + 1 - (uint32_t)atomic_load_explicit(&g_dj_next, memory_order_relaxed));
    return 1;
}

/* the decode split, running totals (any thread): jobs and vertices by the GP thread, helper1, helper0; helper0's
 * decode ticks; the jobs the GP thread took over from helper0 and its waits for helper0 to leave a half (ticks) */
void gx_decode_split(uint64_t jobs[3], uint64_t verts[3], uint64_t* h0_ticks, uint64_t* takeovers, uint64_t* guard_ticks) {
    jobs[0] = __atomic_load_n(&g_gp_jobs_all, __ATOMIC_RELAXED);
    verts[0] = __atomic_load_n(&g_gp_verts_all, __ATOMIC_RELAXED);
    for (int h = 0; h < 2; h++) {
        jobs[2 - h] = atomic_load_explicit(&g_dj_hjobs[h], memory_order_relaxed);
        verts[2 - h] = atomic_load_explicit(&g_dj_hverts[h], memory_order_relaxed);
    }
    *h0_ticks = atomic_load_explicit(&g_dj_h0_ticks, memory_order_relaxed);
    *takeovers = __atomic_load_n(&g_dj_takeovers_all, __ATOMIC_RELAXED);
    *guard_ticks = __atomic_load_n(&g_dj_guard_ticks_all, __ATOMIC_RELAXED);
}
/* helper0's longest run between two yields (us) since the last call: for the slow-second lines (once a second) */
uint64_t gx_helper0_run_max_take(void) { return atomic_exchange(&g_dj_h0_run_max_sec, 0); }

/* the texture bound to `map` for this draw (timed for [perf] and [hitch]) */
static void lookup_map(GxCmd* c, int map) {
    uint64_t t = rt_ticks();
    c->tex[map] = gx_texture_lookup(map);
    uint64_t d = rt_ticks() - t;
    g_tex_ticks += d;
    g_tex_total += d;
}

static void draw_impl(int prim, int vat, uint32_t count, const uint8_t* vertices, uint32_t vertex_size);
static void draw(int prim, int vat, uint32_t count, const uint8_t* vertices, uint32_t vertex_size) {
    if (gx_async()) {  /* on the GP thread: the profiler's variable is the game core's */
        draw_impl(prim, vat, count, vertices, vertex_size);
        return;
    }
    uint32_t prev = g_ppc_cur_fn;
    g_ppc_cur_fn = PROF_DRAW;
    draw_impl(prim, vat, count, vertices, vertex_size);
    g_ppc_cur_fn = prev;
}
/* wide screen modes (gx_render.h GX_ANCHOR_*): where a 2D (orthographic) draw goes, decided once for
 * the whole draw from its extent in clip space (X -1..1 = the game's 640 columns), so the pieces of
 * one HUD element move together. Spanning the width: stretched (fades, backgrounds, the speed-blur
 * copy, whose inner vertices must not move against its texture). With GX_WIDE_HUD_EDGES, a draw
 * whose middle is left (right) of the dead zone moves with the left (right) screen edge.
 * A band made of several pieces side by side (the title's top and bottom bands) is stretched as a
 * whole: when the draws touching each other (X ranges meet, Y ranges overlap) cover the width, every
 * one of them is stretched (they may be marked again after they were decoded: the frame is drawn
 * only once it is complete). */
#define ANCHOR_DEAD_ZONE 0.3f  /* clip units around the middle that stay in the middle (TIME, PRESS START) */
#define ANCHOR_MAX 64          /* 2D draws of a frame remembered for the bands */
#define ANCHOR_LETTER_W 0.15f  /* clip units: narrower draws may be letters of a text line */
#define ANCHOR_LETTER_GAP 0.15f /* the widest gap between letters of one line (a word space) */
typedef struct { uint32_t v0, n; float x0, x1, y0, y1; int code, full; } Anchored;
static Anchored g_anch[ANCHOR_MAX];
static void anchor_set(GxFrame* f, Anchored* a, int code) {
    a->code = code;
    for (uint32_t i = 0; i < a->n; i++) vref(f, a->v0 + i)->nrm[3] = (float)code;
}
/* side by side: X ranges meet or overlap a little, Y ranges overlap by a good part (text on a band is not
 * part of it); draws that span the width alone (backgrounds) and narrow ones (the letters of a line
 * of text, side by side too) join nothing */
#define ANCHOR_BAND_MIN_W 0.1f  /* clip units (32 of the 640 columns) */
static int anchor_touch(const Anchored* a, const Anchored* b) {
    if (a->full || b->full || a->x1 - a->x0 < ANCHOR_BAND_MIN_W || b->x1 - b->x0 < ANCHOR_BAND_MIN_W) return 0;
    float yover = (a->y1 < b->y1 ? a->y1 : b->y1) - (a->y0 > b->y0 ? a->y0 : b->y0);
    float ha = a->y1 - a->y0, hb = b->y1 - b->y0;
    /* thin bars may be offset a little (the menus' dark bars: pieces 0.108 and 0.100 high, 43% shared);
     * bigger pieces must share half their height (the round menu backgrounds must not join) */
    float hmax = ha > hb ? ha : hb;
    if (yover < (hmax < 0.15f ? 0.35f : 0.5f) * hmax) return 0;
    /* bigger pieces of one bar have the same height; the Track Select row (panel 0.45, arrow panels 0.39,
     * course pictures 0.35 high) is a frame with pictures, which stretching tore apart (v0.5.1, Fit window) */
    if (hmax >= 0.15f && (ha < hb ? ha : hb) < 0.9f * hmax) return 0;
    float over = (a->x1 < b->x1 ? a->x1 : b->x1) - (a->x0 > b->x0 ? a->x0 : b->x0);
    float wa = a->x1 - a->x0, wb = b->x1 - b->x0;
    return over >= -0.01f && over <= 0.5f * (wa < wb ? wa : wb);
}
/* SR_ANCHORLOG=<frame>: log that frame's 2D draws and their anchors (frames counted as SR_GXDEBUG) */
static int anchor_log(void) {
    static int at = -1;
    if (at < 0) at = getenv("SR_ANCHORLOG") ? atoi(getenv("SR_ANCHORLOG")) : 0;
    return at && g_frames + 1 == (unsigned)at;
}
/* The game's movie player draws each frame as one screen-sized quad, one TEV stage, from a 640x480 RGBA8
 * texture in RAM (decoded by the CPU). Backgrounds use other formats/sizes; the speed blur and pause
 * backgrounds are EFB copies, which must stay stretched (the EFB itself is wide). Not with "stretch HUD". */
static int is_movie_draw(void) {
    if (!(g_gx.xf_reg[GX_XR_WIDE_FLAGS] & GX_WIDE_HUD_43)) return 0;
    if ((g_gx.bp[0x00] >> 10) & 15) return 0;               /* more than one TEV stage */
    uint32_t order = g_gx.bp[0x28] & 0xFFF;
    if (!(order & 0x40) || (order & 7) != 0) return 0;     /* stage 0 samples texture map 0 */
    uint32_t i0 = g_gx.bp[0x88];
    if ((i0 & 0x3FF) != 639 || ((i0 >> 10) & 0x3FF) != 479 || ((i0 >> 20) & 15) != 6) return 0;
    return !gx_texture_is_copy((g_gx.bp[0x94] & 0xFFFFFF) << 5);
}
/* a draw's extent in clip space (X -1..1 = the game's viewport): orthographic, or perspective (PSO's 2D goes
 * through its perspective projection with a screen space matrix: divided by w; points behind the eye left out) */
static void draw_extent(const GxFrame* f, uint32_t v0, uint32_t count, int persp, float* xlo, float* xhi, float* ylo_, float* yhi_) {
    float P0, P1, P2, P3, xs;
    memcpy(&P0, &g_gx.xf_reg[0x20], 4);
    memcpy(&P1, &g_gx.xf_reg[0x21], 4);
    memcpy(&P2, &g_gx.xf_reg[0x22], 4);
    memcpy(&P3, &g_gx.xf_reg[0x23], 4);
    memcpy(&xs, &g_gx.xf_reg[0x1A], 4);
    float lo = 1e30f, hi = -1e30f, ylo = 1e30f, yhi = -1e30f;
    for (uint32_t i = 0; i < count; i++) {
        const GxVertex* v = vref(f, v0 + i);
        uint32_t pm = ((uint32_t)v->pos[3] * 4) & 0xFFC;
        float r[12];
        memcpy(r, &g_gx.xf_mem[pm], sizeof r);
        float vx = r[0] * v->pos[0] + r[1] * v->pos[1] + r[2] * v->pos[2] + r[3];
        float vy = r[4] * v->pos[0] + r[5] * v->pos[1] + r[6] * v->pos[2] + r[7];
        float x, y;
        if (persp) {
            float vz = r[8] * v->pos[0] + r[9] * v->pos[1] + r[10] * v->pos[2] + r[11];
            if (!(-vz > 1e-6f)) continue;
            x = (P0 * vx + P1 * vz) / -vz;
            y = (P2 * vy + P3 * vz) / -vz;
        } else {
            x = P0 * vx + P1;
            y = P2 * vy + P3;
        }
        if (xs < 0.0f) x = -x;  /* a mirrored viewport */
        if (x < lo) lo = x;
        if (x > hi) hi = x;
        if (y < ylo) ylo = y;
        if (y > yhi) yhi = y;
    }
    *xlo = lo; *xhi = hi; *ylo_ = ylo; *yhi_ = yhi;
}
static int anchor_place(GxFrame* f, uint32_t v0, uint32_t count, float lo, float hi, float ylo, float yhi, int movie_ok);
static void wide_anchor(GxFrame* f, uint32_t v0, uint32_t count) {
    float lo, hi, ylo, yhi;
    draw_extent(f, v0, count, 0, &lo, &hi, &ylo, &yhi);
    anchor_place(f, v0, count, lo, hi, ylo, yhi, 1);
}
/* the anchor code of a 2D draw from its extent (and the bands it joins); returns the code */
static int anchor_place(GxFrame* f, uint32_t v0, uint32_t count, float lo, float hi, float ylo, float yhi, int movie_ok) {
    uint32_t fl = g_gx.xf_reg[GX_XR_WIDE_FLAGS];
    int code = GX_ANCHOR_MIDDLE;
    if (movie_ok && lo <= -0.99f && hi >= 0.99f && ylo <= -0.99f && yhi >= 0.99f && is_movie_draw()) {
        /* a movie frame (story scenes, Theater, intro): kept 4:3 with black bars instead of stretched */
        if (anchor_log()) rt_log("[anchor] draw %u: movie frame -> 4:3", g_nanch);
        for (uint32_t i = 0; i < count; i++) vref(f, v0 + i)->nrm[3] = (float)GX_ANCHOR_MIDDLE;
        return GX_ANCHOR_MIDDLE;
    }
    if (lo <= -0.99f && hi >= 0.99f) code = GX_ANCHOR_STRETCH;
    else if (fl & GX_WIDE_HUD_EDGES) {
        float mid = 0.5f * (lo + hi);
        code = mid < -ANCHOR_DEAD_ZONE ? GX_ANCHOR_LEFT : mid > ANCHOR_DEAD_ZONE ? GX_ANCHOR_RIGHT : GX_ANCHOR_MIDDLE;
    }
    if (g_nanch == ANCHOR_MAX) {  /* keep the newer half */
        memmove(g_anch, g_anch + ANCHOR_MAX / 2, sizeof g_anch[0] * (ANCHOR_MAX / 2));
        g_nanch = ANCHOR_MAX / 2;
    }
    /* a line of text: the game draws each letter as its own draw, one after another on the same row.
     * At the edges the letters left of the dead zone went left and the others right, tearing subtitles
     * and dialog lines apart; the whole run of letters is anchored by the middle of the line instead */
    if ((fl & GX_WIDE_HUD_EDGES) && code != GX_ANCHOR_STRETCH) {
        static struct { GxFrame* f; unsigned long long frame; uint64_t draw; uint32_t v0, vend; float lo, hi, y0, y1; } run;  /* draw: g_draws_all then (the run only joins the very next draw, of either layout) */
        float h = yhi - ylo, gap = lo - run.hi;
        int narrow = hi - lo < ANCHOR_LETTER_W && h > 0.0f;
        if (narrow && run.f == f && run.frame == g_frames && run.draw + 1 == g_draws_all && run.vend == v0 && fabsf(ylo - run.y0) < 0.25f * h &&
            fabsf(yhi - run.y1) < 0.25f * h && gap > -0.02f && gap < ANCHOR_LETTER_GAP) {
            if (lo < run.lo) run.lo = lo;
            if (hi > run.hi) run.hi = hi;
            run.vend = v0 + count;
            run.draw = g_draws_all;
            float mid = 0.5f * (run.lo + run.hi);
            code = mid < -ANCHOR_DEAD_ZONE ? GX_ANCHOR_LEFT : mid > ANCHOR_DEAD_ZONE ? GX_ANCHOR_RIGHT : GX_ANCHOR_MIDDLE;
            for (uint32_t i = run.v0; i < v0; i++) vref(f, i)->nrm[3] = (float)code;  /* run.vend == v0: one layout */
        } else if (narrow) {
            run.f = f; run.frame = g_frames; run.draw = g_draws_all; run.v0 = v0; run.vend = v0 + count;
            run.lo = lo; run.hi = hi; run.y0 = ylo; run.y1 = yhi;
        } else
            run.f = NULL;
    }
    Anchored* me = &g_anch[g_nanch++];
    if (anchor_log())
        rt_log("[anchor] draw %u: %u verts x %.3f..%.3f y %.3f..%.3f -> %d", g_nanch - 1, count, lo, hi, ylo, yhi, code);
    *me = (Anchored){v0, count, lo, hi, ylo, yhi, GX_ANCHOR_MIDDLE, code == GX_ANCHOR_STRETCH};
    anchor_set(f, me, code);
    if (code == GX_ANCHOR_STRETCH) return code;
    /* the band this draw belongs to: the draws connected to it */
    uint64_t in = 1ull << (g_nanch - 1);
    float b0 = lo, b1 = hi;
    for (int grew = 1; grew;) {
        grew = 0;
        for (uint32_t j = 0; j + 1 < g_nanch; j++) {
            if (in & (1ull << j)) continue;
            for (uint32_t m = 0; m < g_nanch; m++)
                if ((in & (1ull << m)) && anchor_touch(&g_anch[j], &g_anch[m])) {
                    if (anchor_log()) rt_log("[anchor]   draw %u touches draw %u", j, m);
                    in |= 1ull << j;
                    if (g_anch[j].x0 < b0) b0 = g_anch[j].x0;
                    if (g_anch[j].x1 > b1) b1 = g_anch[j].x1;
                    grew = 1;
                    break;
                }
        }
    }
    if (b0 <= -0.99f && b1 >= 0.99f)
        for (uint32_t j = 0; j < g_nanch; j++)
            if ((in & (1ull << j)) && g_anch[j].code != GX_ANCHOR_STRETCH) {
                anchor_set(f, &g_anch[j], GX_ANCHOR_STRETCH);
                if (anchor_log()) rt_log("[anchor]   draw %u joins a band: stretched", j);
            }
    return me->code;
}

/* ---- PSO 16:9 (pso_wide.h, docs/widescreen-research.md build A): where each perspective draw goes ----
 * The game thread's marks (pso_wide.c), read here in order with the GX stream, say which object draws now
 * and how its 2D is placed. A screen space draw is one whose position matrix holds the matrix the last
 * load_screen_space_matrix calls loaded (kept when they ran: WIDE_MARK_SS). For an object placed as HUD:
 * its screen space draws are 4:3 in the middle, or stretched when they span the width (anchor_place, the
 * same rule as the orthographic 2D); its other perspective draws (the radar's own overhead view) likewise,
 * unless their projection is one of the game's widened ones (WIDE_MARK_PROJ), which already draw right.
 * Follow: kept at their place, as narrow as in 4:3 (per object for speech bubbles, per draw for the lens
 * flare's sprites). Everything else is left as the widened projection draws it. */
static struct { uint8_t place, layer, force, split, tag, menu, backdrop; uint32_t name, unit; unsigned seq; int world_logged; } g_wctx = {
    WIDE_OUTSIDE, WIDE_NO_LAYER, 0, 0, 0, 0, 0, 0, 0, 0, 0};
static uint32_t g_ss_mtx[4][12];  /* the last screen space matrices (position matrix 0 after the load) */
static int g_nss;
static uint32_t g_wproj[4][6];    /* the last widened projections (XF 0x1020-0x1025) */
static int g_nwproj;
static unsigned long long g_wide_draws[6];  /* [wide] line: draws centred, stretched, follow, 3D in HUD left, world 2D,
                                            * menu screen panels */
static int g_hudlog = -1;         /* SR_HUDLOG=0: no [hud] lines */

/* the graphics benchmark (bench.c): the GP side's 16:9 placement state (set by the marks in the stream, kept across
 * frames) saved with a recording's start state and put back before each replay pass */
#define GX_BENCH_EXTRA 1024
size_t gx_render_bench_state(uint8_t* out, size_t cap) {
    size_t n = sizeof g_wctx + sizeof g_ss_mtx + sizeof g_nss + sizeof g_wproj + sizeof g_nwproj + sizeof g_split_seen;
    _Static_assert(sizeof g_wctx + sizeof g_ss_mtx + sizeof g_nss + sizeof g_wproj + sizeof g_nwproj + sizeof g_split_seen
                       <= GX_BENCH_EXTRA, "the GP side's extra state fits the benchmark's room for it");
    if (cap < n) return 0;
    uint8_t* o = out;
    memcpy(o, &g_wctx, sizeof g_wctx); o += sizeof g_wctx;
    memcpy(o, g_ss_mtx, sizeof g_ss_mtx); o += sizeof g_ss_mtx;
    memcpy(o, &g_nss, sizeof g_nss); o += sizeof g_nss;
    memcpy(o, g_wproj, sizeof g_wproj); o += sizeof g_wproj;
    memcpy(o, &g_nwproj, sizeof g_nwproj); o += sizeof g_nwproj;
    memcpy(o, &g_split_seen, sizeof g_split_seen);
    return n;
}
void gx_render_bench_state_set(const uint8_t* in) {
    const uint8_t* q = in;
    memcpy(&g_wctx, q, sizeof g_wctx); q += sizeof g_wctx;
    memcpy(g_ss_mtx, q, sizeof g_ss_mtx); q += sizeof g_ss_mtx;
    memcpy(&g_nss, q, sizeof g_nss); q += sizeof g_nss;
    memcpy(g_wproj, q, sizeof g_wproj); q += sizeof g_wproj;
    memcpy(&g_nwproj, q, sizeof g_nwproj); q += sizeof g_nwproj;
    memcpy(&g_split_seen, q, sizeof g_split_seen);
    g_state_dirty = 1;
}

static int wide_unit_tag(void);
void gx_wide_mark(int kind, int place, int layer, uint32_t name, uint32_t unit) {  /* GP thread (gx_fifo.c) */
    int flags = kind & ~(int)WIDE_MARK_KIND;
    kind &= (int)WIDE_MARK_KIND;
    if (kind == WIDE_MARK_CTX) {
        g_wctx.menu = (flags & WIDE_CTX_MENU) != 0;
        g_wctx.backdrop = (flags & WIDE_CTX_BACKDROP) != 0;
        g_wctx.place = (uint8_t)(place & 7);
        g_wctx.force = (uint8_t)((place >> 3) & 7);
        g_wctx.split = (uint8_t)((place >> 6) & 1);
        g_wctx.layer = (uint8_t)layer;
        g_wctx.name = name;
        g_wctx.unit = unit;
        g_wctx.seq++;
        g_wctx.world_logged = 0;
        g_wctx.tag = (uint8_t)wide_unit_tag();
    } else if (kind == WIDE_MARK_SS) {
        memcpy(g_ss_mtx[g_nss++ & 3], &g_gx.xf_mem[0], sizeof g_ss_mtx[0]);
    } else if (kind == WIDE_MARK_PROJ) {
        memcpy(g_wproj[g_nwproj++ & 3], &g_gx.xf_reg[0x20], sizeof g_wproj[0]);
    }
}
static int ss_matrix(uint32_t pm) {
    const uint32_t* m = &g_gx.xf_mem[(pm * 4) & 0xFFC];
    int n = g_nss < 4 ? g_nss : 4;
    for (int i = 0; i < n; i++)
        if (!memcmp(m, g_ss_mtx[i], sizeof g_ss_mtx[i])) return 1;
    return 0;
}
static int proj_widened(void) {
    int n = g_nwproj < 4 ? g_nwproj : 4;
    for (int i = 0; i < n; i++)
        if (!memcmp(&g_gx.xf_reg[0x20], g_wproj[i], sizeof g_wproj[i])) return 1;
    return 0;
}

/* [hud] lines: one per new (layer, class, placement), so an element shown wrongly can be named from the log */
enum { HL_CENTRED, HL_STRETCHED, HL_FOLLOW, HL_3D_LEFT, HL_WORLD_2D, HL_BACKDROP };
static void hud_log(int what) {
    if (g_hudlog < 0) { const char* e = getenv("SR_HUDLOG"); g_hudlog = !(e && e[0] == '0'); }
    if (!g_hudlog) return;
    static struct { uint32_t name; uint8_t layer, place, what, used; } seen[1024];
    static int nlines;
    uint32_t h = (g_wctx.name * 2654435761u ^ (uint32_t)g_wctx.layer * 40503u ^ (uint32_t)what * 977u ^ g_wctx.place) & 1023u;
    for (int k = 0; k < 16; k++) {
        uint32_t i = (h + (uint32_t)k) & 1023u;
        if (seen[i].used) {
            if (seen[i].name == g_wctx.name && seen[i].layer == g_wctx.layer && seen[i].what == what &&
                seen[i].place == g_wctx.place)
                return;
            continue;
        }
        seen[i].used = 1;
        seen[i].name = g_wctx.name; seen[i].layer = g_wctx.layer; seen[i].what = (uint8_t)what; seen[i].place = g_wctx.place;
        if (++nlines > 600) return;
        char name[48] = "(no class)";
        if (g_wctx.place == WIDE_OUTSIDE) snprintf(name, sizeof name, "(outside the task tree)");
        else if (g_wctx.name && guest_span_ok(g_wctx.name, 1)) {
            uint32_t n = 0;
            while (n < sizeof name - 1 && guest_span_ok(g_wctx.name + n, 1) && ld8r(g_wctx.name + n)) {
                name[n] = (char)ld8r(g_wctx.name + n);
                n++;
            }
            name[n] = 0;
        }
        static const char* const places[] = {"world", "HUD", "follow (one piece)", "follow (each sprite)", "outside"};
        static const char* const whats[] = {"centred 4:3", "2D stretched to the width (spans 640)",
                                            "2D follows its 3D point", "3D with a widened camera, left as drawn",
                                            "2D left stretched (world object)",
                                            "menu screen panel: its 4:3 edges carried to the screen edges"};
        rt_log("[hud] %s %s (%s): %s", g_wctx.layer < WIDE_LAYERS ? k_wide_layer_names[g_wctx.layer] : "-", name,
               places[g_wctx.place < 5 ? g_wctx.place : 0], whats[what]);
        if (nlines == 600) rt_log("[hud] 600 lines: no more");
        return;
    }
}

/* ---- PSO 16:9 build B (pso_hud.h): HUD windows at the screen edges ----
 * Every HUD draw of a window (pso_wide.c: the object under a layer or a container that its draws belong to)
 * is noted with the x range it covers on the 4:3 frame (its extent through the projection and the viewport,
 * cut to its scissor) and the vertices it wrote. When the frame is complete (its XFB copy), each window gets
 * one placement from all its draws (hud_decide: its hud_anchor.txt line, the measured rule, split screen),
 * and all its vertices and states are marked at once: a window never comes apart. The states carry the window
 * (GX_WIDE_UNIT_*), so the pin flags for the backends' scissor can be set on them afterwards. */
#define WUNITS 255
typedef struct { uint32_t unit, name; uint8_t layer, force, split, mirror, menu; float lo, hi; uint32_t draws; } WUnit;
static WUnit g_wu[WUNITS];
static int g_nwu, g_wu_full_logged;
static uint16_t g_wu_hash[512];  /* index + 1 */
typedef struct { uint32_t v0, v1; uint8_t tag; } WSeg;
static WSeg* g_wseg;
static uint32_t g_nwseg, g_cap_wseg;
static GxFrame* g_wseg_frame;
static unsigned long long g_hud_units[HUD_PLACES], g_hud_forced, g_hud_split, g_hud_menu, g_hud_unit_draws[HUD_PLACES];

/* the window of the current context: its index + 1 in this frame's table (0: none, not HUD, or table full) */
static int wide_unit_tag(void) {
    if (!g_wctx.unit || g_wctx.place != WIDE_HUD) return 0;
    uint32_t h = (g_wctx.unit >> 2) * 2654435761u >> 23;
    for (int k = 0; k < 512; k++) {
        uint32_t i = (h + (uint32_t)k) & 511u;
        int t = g_wu_hash[i];
        if (t && g_wu[t - 1].unit == g_wctx.unit) {
            WUnit* u = &g_wu[t - 1];
            if (u->force == HUD_NONE) u->force = g_wctx.force;  /* the first own line among its classes */
            u->split |= g_wctx.split;
            u->menu |= g_wctx.menu;
            return t;
        }
        if (!t) {
            if (g_nwu == WUNITS) {
                if (!g_wu_full_logged++) rt_log("[hud] more than %d windows in a frame: the rest stay in the middle", WUNITS);
                return 0;
            }
            WUnit* u = &g_wu[g_nwu++];
            *u = (WUnit){g_wctx.unit, g_wctx.name, g_wctx.layer, g_wctx.force, g_wctx.split, 0, g_wctx.menu, 1e30f, -1e30f, 0};
            g_wu_hash[i] = (uint16_t)g_nwu;
            return g_nwu;
        }
    }
    return 0;
}

/* one HUD draw of the current window: x range lo..hi in clip units of its viewport (lo > hi: nothing seen) */
static void wide_unit_note(GxFrame* f, uint32_t v0, uint32_t count, float lo, float hi) {
    if (!g_frame_edges || !g_wctx.tag) return;
    WUnit* u = &g_wu[g_wctx.tag - 1];
    float xs, xo;
    memcpy(&xs, &g_gx.xf_reg[0x1A], 4);
    memcpy(&xo, &g_gx.xf_reg[0x1D], 4);
    if (xs < 0.0f) u->mirror = 1;
    float ax = xs < 0.0f ? -xs : xs;
    int sox = (int)(g_gx.bp[0x59] & 0x3FF) * 2;
    if (lo <= hi) {
        float p0 = xo - (float)sox + lo * ax, p1 = xo - (float)sox + hi * ax;
        float s0 = (float)((int)((g_gx.bp[0x20] >> 12) & 0x7FF) - sox), s1 = (float)((int)((g_gx.bp[0x21] >> 12) & 0x7FF) - sox + 1);
        if (s0 < 0.0f) s0 = 0.0f;
        if (s1 > 640.0f) s1 = 640.0f;
        if (p0 < s0) p0 = s0;  /* what the scissor lets through (the radar's map runs past its box) */
        if (p1 > s1) p1 = s1;
        if (p0 <= p1) {
            if (p0 < u->lo) u->lo = p0;
            if (p1 > u->hi) u->hi = p1;
        }
    }
    u->draws++;
    if (g_wseg_frame != f) { g_wseg_frame = f; g_nwseg = 0; }
    if (g_nwseg && g_wseg[g_nwseg - 1].tag == g_wctx.tag && g_wseg[g_nwseg - 1].v1 == v0) {
        g_wseg[g_nwseg - 1].v1 = v0 + count;
        return;
    }
    g_wseg = grow(g_wseg, &g_cap_wseg, g_nwseg + 1, sizeof(WSeg));
    g_wseg[g_nwseg++] = (WSeg){v0, v0 + count, g_wctx.tag};
}

static void wide_class_name(uint32_t name, char* out, size_t n) {
    snprintf(out, n, "(no class)");
    if (!name || !guest_span_ok(name, 1)) return;
    uint32_t i = 0;
    while (i < n - 1 && guest_span_ok(name + i, 1) && ld8r(name + i)) {
        out[i] = (char)ld8r(name + i);
        i++;
    }
    out[i] = 0;
}

/* [hud] window lines: one per (class, layer, placement), with the x range measured the first time */
static void wide_unit_log(const WUnit* u, int code, int why) {
    if (g_hudlog < 0) { const char* e = getenv("SR_HUDLOG"); g_hudlog = !(e && e[0] == '0'); }
    if (!g_hudlog) return;
    static struct { uint32_t name; uint8_t layer, code, used; } seen[1024];
    static int nlines;
    uint32_t h = (u->name * 2654435761u ^ (uint32_t)u->layer * 40503u ^ (uint32_t)code * 977u) & 1023u;
    for (int k = 0; k < 16; k++) {
        uint32_t i = (h + (uint32_t)k) & 1023u;
        if (seen[i].used) {
            if (seen[i].name == u->name && seen[i].layer == u->layer && seen[i].code == code) return;
            continue;
        }
        seen[i].used = 1;
        seen[i].name = u->name; seen[i].layer = u->layer; seen[i].code = (uint8_t)code;
        if (++nlines > 400) return;
        char name[48], range[48];
        wide_class_name(u->name, name, sizeof name);
        if (u->lo <= u->hi) snprintf(range, sizeof range, "x %.0f..%.0f of 640", u->lo, u->hi);
        else snprintf(range, sizeof range, "no x range");
        const char* line = u->force != HUD_NONE ? k_hud_place_names[u->force] : "-";
        rt_log("[hud] window %s %s: %s (%s, %s; own line %s; %u draws)", u->layer < WIDE_LAYERS ? k_wide_layer_names[u->layer] : "-",
               name, code == HUD_LEFT ? "pinned left" : code == HUD_RIGHT ? "pinned right" : code == HUD_STRETCH ? "stretched" : "centred",
               range, k_hud_why[why], line, u->draws);
        if (nlines == 400) rt_log("[hud] 400 window lines: no more");
        return;
    }
}

/* the frame is complete: one placement per window, applied to all its vertices and states */
static void wide_units_finish(GxFrame* f) {
    if (g_frame_edges && f->wide_k > 1.0f && g_nwu) {
        const HudRules* rules = pso_hud_rules();
        uint8_t code[WUNITS];
        int pins = 0;
        for (int i = 0; i < g_nwu; i++) {
            const WUnit* u = &g_wu[i];
            int why;
            /* the menu screen: the game thread already gave each window its class's menu: placement */
            int c = hud_decide_menu(u->force, u->menu ? rules->menu_dflt : rules->dflt, u->lo, u->hi, u->split, u->menu, &why);
            if (u->mirror && c != HUD_CENTRE) { c = HUD_CENTRE; why = HUD_WHY_MIRROR; }
            code[i] = (uint8_t)c;
            pins |= c == HUD_LEFT || c == HUD_RIGHT;
            if (u->draws) {
                g_hud_units[c]++;
                g_hud_unit_draws[c] += u->draws;
                if (why == HUD_WHY_FILE) g_hud_forced++;
                if (why == HUD_WHY_SPLIT) g_hud_split++;
                if (u->menu) g_hud_menu++;
                wide_unit_log(u, c, why);
            }
        }
        if (g_wseg_frame == f)
            for (uint32_t j = 0; j < g_nwseg; j++) {
                const WSeg* sg = &g_wseg[j];
                int c = sg->tag && sg->tag <= g_nwu ? code[sg->tag - 1] : HUD_CENTRE;
                if (c == HUD_CENTRE) continue;
                float a = c == HUD_LEFT ? (float)GX_ANCHOR_LEFT : c == HUD_RIGHT ? (float)GX_ANCHOR_RIGHT : (float)GX_ANCHOR_STRETCH;
                uint32_t lim = VREF(sg->v0 >> 31, f->nvtx[sg->v0 >> 31]);  /* a segment is in one layout */
                uint32_t v1 = sg->v1 < lim ? sg->v1 : lim;
                for (uint32_t v = sg->v0; v < v1; v++)
                    if (vref(f, v)->nrm[3] == (float)GX_ANCHOR_MIDDLE) vref(f, v)->nrm[3] = a;
            }
        if (pins)
            for (uint32_t i = 0; i < f->nunis; i++) {
                uint32_t* fl = &f->unis[i].xfr[GX_XR_WIDE_FLAGS];
                uint32_t t = (*fl & GX_WIDE_UNIT_MASK) >> GX_WIDE_UNIT_SHIFT;
                if (!t || t > (uint32_t)g_nwu) continue;
                if (code[t - 1] == HUD_LEFT) *fl |= GX_WIDE_PIN_LEFT;
                else if (code[t - 1] == HUD_RIGHT) *fl |= GX_WIDE_PIN_RIGHT;
            }
    }
    g_nwu = 0;
    memset(g_wu_hash, 0, sizeof g_wu_hash);
    g_nwseg = 0;
    g_wseg_frame = NULL;
    g_wctx.tag = 0;
}

/* before the state snapshot: 0 = as drawn, 1 = HUD 2D (middle / stretch), 2 = follow (one piece), 3 = follow
 * (this draw), 4 = HUD 3D (middle, never stretched: the radar's map runs past its scissor) */
static int wide_kind(void) {
    uint8_t pl = g_wctx.place;
    if (pl == WIDE_WORLD && (g_wctx.world_logged || !g_hudlog)) return 0;
    int ss = !(g_gx.cp[0x50] & 1) && ss_matrix(g_gx.cp[0x30] & 63);
    switch (pl) {
    case WIDE_WORLD:
        if (ss) { hud_log(HL_WORLD_2D); g_wctx.world_logged = 1; g_wide_draws[4]++; }
        return 0;
    case WIDE_HUD:
        if (ss) return 1;
        if (proj_widened()) { hud_log(HL_3D_LEFT); g_wide_draws[3]++; return 0; }
        return 4;  /* 3D with a 4:3 camera of its own (the radar's overhead view): 4:3 in the middle */
    case WIDE_OUTSIDE: return ss ? 1 : 0;
    case WIDE_FOLLOW_UNIT: return ss ? 2 : 0;
    case WIDE_FOLLOW_DRAW: return ss ? 3 : 0;
    }
    return 0;
}

/* the menu screen's panels (TWindowCtrlScreen's own draws, pso_wide.c WIDE_CTX_BACKDROP): each vertex placed by
 * pso_hud.h hud_backdrop_place (on the 4:3 frame's left / right edge: to the screen's edge; else in the middle),
 * in both HUD modes. Only for a draw in the full-screen viewport, not mirrored, not split screen, with the 4:3
 * HUD on (otherwise 0: placed as any HUD draw). lo..hi: the draw's extent in clip units. */
static int backdrop_place(GxFrame* f, uint32_t v0, uint32_t count, float lo, float hi) {
    if (g_wctx.split || !(g_gx.xf_reg[GX_XR_WIDE_FLAGS] & GX_WIDE_HUD_43)) return 0;
    float xs, xo, P0, P1;
    memcpy(&xs, &g_gx.xf_reg[0x1A], 4);
    memcpy(&xo, &g_gx.xf_reg[0x1D], 4);
    memcpy(&P0, &g_gx.xf_reg[0x20], 4);
    memcpy(&P1, &g_gx.xf_reg[0x21], 4);
    int sox = (int)(g_gx.bp[0x59] & 0x3FF) * 2;
    if (fabsf(xs - 320.0f) > 1.0f || fabsf(xo - (float)sox - 320.0f) > 1.0f) return 0;
    float plo = 320.0f + 320.0f * lo, phi = 320.0f + 320.0f * hi;  /* columns of the 4:3 frame */
    for (uint32_t i = 0; i < count; i++) {
        GxVertex* v = vref(f, v0 + i);
        uint32_t pm = ((uint32_t)v->pos[3] * 4) & 0xFFC;
        float r[12];
        memcpy(r, &g_gx.xf_mem[pm], sizeof r);
        float vx = r[0] * v->pos[0] + r[1] * v->pos[1] + r[2] * v->pos[2] + r[3];
        float vz = r[8] * v->pos[0] + r[9] * v->pos[1] + r[10] * v->pos[2] + r[11];
        int p = HUD_CENTRE;
        if (-vz > 1e-6f) p = hud_backdrop_place(320.0f + 320.0f * (P0 * vx + P1 * vz) / -vz, plo, phi);
        v->nrm[3] = (float)(p == HUD_LEFT ? GX_ANCHOR_LEFT : p == HUD_RIGHT ? GX_ANCHOR_RIGHT : GX_ANCHOR_MIDDLE);
    }
    if (anchor_log()) rt_log("[anchor] menu screen panel: %u verts x %.1f..%.1f, edges to the screen edges", count, plo, phi);
    return 1;
}

/* follow: every vertex gets GX_ANCHOR_FOLLOW + the middle of its piece (one object's draws together) */
static struct { GxFrame* f; unsigned long long frame; unsigned seq; uint32_t n; uint32_t v0[256], cnt[256]; float lo, hi; } g_unit;
static void follow_set(GxFrame* f, uint32_t v0, uint32_t n, float mid) {
    if (mid < -8.0f) mid = -8.0f;
    if (mid > 8.0f) mid = 8.0f;
    for (uint32_t i = 0; i < n; i++) vref(f, v0 + i)->nrm[3] = GX_ANCHOR_FOLLOW + mid;
}
static void wide_place(GxFrame* f, uint32_t v0, uint32_t count, int kind) {
    float lo, hi, ylo, yhi;
    if (kind == 4) {
        for (uint32_t i = 0; i < count; i++) vref(f, v0 + i)->nrm[3] = (float)GX_ANCHOR_MIDDLE;
        g_wide_draws[0]++;
        hud_log(HL_CENTRED);
        if (g_frame_edges && g_wctx.tag) {  /* build B: its window's x range (cut to the scissor) */
            draw_extent(f, v0, count, 1, &lo, &hi, &ylo, &yhi);
            wide_unit_note(f, v0, count, lo, hi);
        }
        return;
    }
    draw_extent(f, v0, count, 1, &lo, &hi, &ylo, &yhi);
    int seen = lo <= hi;
    if (!seen) { lo = hi = 0.0f; }  /* nothing in front of the eye: drawn nowhere */
    if (kind == 1) {
        if (g_frame_edges && g_wctx.tag) wide_unit_note(f, v0, count, seen ? lo : 1.0f, seen ? hi : -1.0f);
        if (g_wctx.backdrop && seen && backdrop_place(f, v0, count, lo, hi)) {
            g_wide_draws[5]++;
            hud_log(HL_BACKDROP);
            return;
        }
        int code = anchor_place(f, v0, count, lo, hi, ylo, yhi, 0);
        g_wide_draws[code == GX_ANCHOR_STRETCH]++;
        hud_log(code == GX_ANCHOR_STRETCH ? HL_STRETCHED : HL_CENTRED);
        if (anchor_log())
            rt_log("[anchor]   (perspective 2D, %s class %08X)", g_wctx.layer < WIDE_LAYERS ? k_wide_layer_names[g_wctx.layer] : "-",
                   g_wctx.name);
        return;
    }
    g_wide_draws[2]++;
    hud_log(HL_FOLLOW);
    float xs;
    memcpy(&xs, &g_gx.xf_reg[0x1A], 4);
    if (xs < 0.0f) { float t = -lo; lo = -hi; hi = t; }  /* gx.vert applies the middle before the mirror */
    if (kind == 3) { follow_set(f, v0, count, 0.5f * (lo + hi)); return; }
    if (g_unit.f != f || g_unit.frame != g_frames || g_unit.seq != g_wctx.seq) {
        g_unit.f = f; g_unit.frame = g_frames; g_unit.seq = g_wctx.seq; g_unit.n = 0;
        g_unit.lo = lo; g_unit.hi = hi;
    }
    if (lo < g_unit.lo) g_unit.lo = lo;
    if (hi > g_unit.hi) g_unit.hi = hi;
    if (g_unit.n < 256) { g_unit.v0[g_unit.n] = v0; g_unit.cnt[g_unit.n] = count; g_unit.n++; }
    float mid = 0.5f * (g_unit.lo + g_unit.hi);  /* the piece so far: earlier draws are marked again */
    for (uint32_t j = 0; j < g_unit.n; j++) follow_set(f, g_unit.v0[j], g_unit.cnt[j], mid);
    if (g_unit.n == 256) follow_set(f, v0, count, mid);
}

/* every 10 s with the [pace] line (frame_pacing.c) */
void gx_wide_report(void) {
    unsigned long long t = g_wide_draws[0] + g_wide_draws[1] + g_wide_draws[2] + g_wide_draws[3] + g_wide_draws[4] + g_wide_draws[5];
    if (!t && !(settings_wide_k() > 1.0f)) return;
    rt_log("[wide] GP side: 2D draws centred %llu, stretched %llu, follow %llu; HUD 3D left as drawn %llu; world 2D classes %llu; "
           "menu screen panels %llu",
           g_wide_draws[0], g_wide_draws[1], g_wide_draws[2], g_wide_draws[3], g_wide_draws[4], g_wide_draws[5]);
    memset(g_wide_draws, 0, sizeof g_wide_draws);
    if (g_settings.hud_edges)
        rt_log("[wide] HUD windows (frames x windows): left %llu (%llu draws), right %llu (%llu), centred %llu (%llu), "
               "stretched %llu (%llu); by own hud_anchor.txt line %llu, kept in the middle for split screen %llu, "
               "on the menu screen %llu",
               g_hud_units[HUD_LEFT], g_hud_unit_draws[HUD_LEFT], g_hud_units[HUD_RIGHT], g_hud_unit_draws[HUD_RIGHT],
               g_hud_units[HUD_CENTRE], g_hud_unit_draws[HUD_CENTRE], g_hud_units[HUD_STRETCH], g_hud_unit_draws[HUD_STRETCH],
               g_hud_forced, g_hud_split, g_hud_menu);
    else
        rt_log("[wide] HUD windows: all in the middle (Display > HUD: middle)");
    memset(g_hud_units, 0, sizeof g_hud_units);
    memset(g_hud_unit_draws, 0, sizeof g_hud_unit_draws);
    g_hud_forced = g_hud_split = g_hud_menu = 0;
}

static void draw_impl(int prim, int vat, uint32_t count, const uint8_t* vertices, uint32_t vertex_size) {
    if (!count) return;
    /* PSO 16:9: a perspective draw placed like 2D sets GX_WIDE_HUD_PERSP in its state (pso_wide.h) */
    int wkind = 0;
    {
        GxFrame* fw = frame();
        if (fw->wide_k > 1.0f && g_gx.xf_reg[0x26] == 0) wkind = wide_kind();
        uint32_t fl = g_gx.xf_reg[GX_XR_WIDE_FLAGS], want = wkind ? fl | GX_WIDE_HUD_PERSP : fl & ~GX_WIDE_HUD_PERSP;
        /* build B: a window's HUD draws carry its number, so its states can be pinned when the frame is done */
        want &= ~GX_WIDE_UNIT_MASK;
        if ((wkind == 1 || wkind == 4) && g_frame_edges && g_wctx.tag) want |= (uint32_t)g_wctx.tag << GX_WIDE_UNIT_SHIFT;
        if (want != fl) {
            g_gx.xf_reg[GX_XR_WIDE_FLAGS] = want;
            g_gx.regs_dirty = 1;
            g_state_dirty = 1;
        }
    }
    if (g_state_dirty) {
        uint64_t ts = rt_ticks();
        push_state();
        uint64_t d = rt_ticks() - ts;
        g_state_ticks += d;
        g_state_all += d;
        g_state_pushes++;
    }
    GxFrame* f = frame();
    /* decode each vertex once into the frame; quads, strips and fans become index lists */
    uint32_t out_n, kind;
    switch (prim) {
    case 0: case 1: out_n = count / 4 * 6; kind = GXP_TRIANGLES; break;  /* quads */
    case 2: out_n = count / 3 * 3; kind = GXP_TRIANGLES; break;
    case 3: case 4: out_n = count >= 3 ? (count - 2) * 3 : 0; kind = GXP_TRIANGLES; break;
    case 5: out_n = count / 2 * 2; kind = GXP_LINES; break;
    case 6: out_n = count >= 2 ? (count - 1) * 2 : 0; kind = GXP_LINES; break;
    default: out_n = count; kind = GXP_POINTS; break;
    }
    if (!out_n) return;
    /* per-draw setup: the plan (recent plans table, gx_vdec.h), the vertex format slot, the room in the layout's
     * array; then the decode (queued for the helper or here), then the HUD placement; each timed on its own
     * (g_vsetup_all, g_vdec_gp_all, g_hud_all; a sync inside is timed by gx_decode_sync and left out here) */
    uint64_t td = rt_ticks(), dec0 = g_decode_all, dect0 = g_decode_ticks, sync0 = g_sync_all;
    int hit;
    PlanEntry* pe = plan_get(&g_plans, g_gx.cp, vat, &hit);
    if (pe->fmt == ~0u) pe->fmt = vfmt_slot(vat, vertex_size);
    const uint32_t fmt = pe->fmt;
    const int layout = pe->fp.layout;
    const uint32_t vstride = pe->fp.stride;
    if (f->nvtx[layout] + count > f->cap_vtx[layout]) gx_decode_sync();  /* queued decodes write into the array */
    f->vtx[layout] = grow(f->vtx[layout], &f->cap_vtx[layout], f->nvtx[layout] + count, vstride);
    uint8_t* vout = f->vtx[layout] + (size_t)f->nvtx[layout] * vstride;
    const uint32_t v0ref = VREF(layout, f->nvtx[layout]);
    static int check = -1;
    if (check < 0) check = getenv("SR_DECODECHECK") != NULL;
    /* 2D in a wide mode: decoded here, the anchor needs the positions (wide_anchor) */
    int anchor = (g_gx.xf_reg[0x26] != 0 && (g_gx.xf_reg[GX_XR_WIDE_FLAGS] & GX_WIDE_HUD_43) && f->wide_k > 1.0f) || wkind;
    uint64_t tdec = 0;  /* decoding here */
    if (!check) {
        if (anchor || !dj_queue(pe, vout, count, vertices, count * vertex_size, fmt)) {
            uint64_t t = rt_ticks();
            decode_run(vertices, &pe->fp, vout, count);
            tdec = rt_ticks() - t;
            g_gp_jobs_all++;
            g_gp_verts_all += count;
        }
    } else {  /* SR_DECODECHECK: the reference decoder too, compared bit for bit (the compact vertex expanded) */
        static unsigned long long checked, bad;
        uint64_t t = rt_ticks();
        const uint8_t* p = vertices;
        const uint8_t* q = vertices;
        for (uint32_t i = 0; i < count; i++) {
            GxVtxRef ref, got;
            decode_planned(&q, &pe->pl, &ref);
            GxVertex* v = (GxVertex*)(vout + (size_t)i * vstride);
            decode_fast(&p, &pe->fp, v);
            gx_vtx_expand(v, layout, &got);
            checked++;
            if (memcmp(&ref, &got, sizeof ref) || p != q) {
                if (bad++ < 10)
                    rt_log("[decodecheck] mismatch: vat %d vcd %08X %08X vat %08X %08X %08X, vertex %u (stream %+d), %s layout", vat,
                           g_gx.cp[0x50], g_gx.cp[0x60], g_gx.cp[0x70 + vat], g_gx.cp[0x80 + vat], g_gx.cp[0x90 + vat], i,
                           (int)(p - q), layout == GX_VL_FULL ? "full" : "common");
                p = q;
            }
        }
        if ((checked & ~0xFFFFFull) != ((checked - count) & ~0xFFFFFull))
            rt_log("[decodecheck] %llu vertices compared, %llu mismatches", checked, bad);
        tdec = rt_ticks() - t;
        g_gp_jobs_all++;
        g_gp_verts_all += count;
    }
    uint64_t th = rt_ticks();
    if (wkind) wide_place(f, v0ref, count, wkind);
    else if (anchor) wide_anchor(f, v0ref, count);
    {
        uint64_t te = rt_ticks(), hud = te - th, d = te - td, synced = g_sync_all - sync0;
        uint64_t own = tdec + hud + synced, setup = d > own ? d - own : 0;
        g_decode_ticks = dect0 + d;
        g_decode_all = dec0 + d;  /* setup, decoding here, any sync inside and the HUD placement, once */
        g_vsetup_all += setup;
        g_vdec_gp_all += tdec;
        g_hud_all += hud;
        VtxFmt* vf = &g_vfmt[fmt];
        vf->gp_ticks += tdec;
        vf->setup_ticks += setup;
        vf->verts += count;
        vf->draws++;
    }
    f->idx = grow(f->idx, &f->cap_idx, f->nidx + out_n, sizeof(uint32_t));
    uint32_t* o = f->idx + f->nidx;
    const uint32_t v0 = f->nvtx[layout];  /* indices into the layout's own array */
    uint32_t k = 0;
    switch (prim) {
    case 0: case 1:
        for (uint32_t i = 0; i + 3 < count; i += 4) {
            o[k++] = v0 + i; o[k++] = v0 + i + 1; o[k++] = v0 + i + 2;
            o[k++] = v0 + i; o[k++] = v0 + i + 2; o[k++] = v0 + i + 3;
        }
        break;
    case 3:
        for (uint32_t i = 2; i < count; i++) {
            if (i & 1) { o[k++] = v0 + i - 1; o[k++] = v0 + i - 2; o[k++] = v0 + i; }
            else { o[k++] = v0 + i - 2; o[k++] = v0 + i - 1; o[k++] = v0 + i; }
        }
        break;
    case 4:
        for (uint32_t i = 2; i < count; i++) { o[k++] = v0; o[k++] = v0 + i - 1; o[k++] = v0 + i; }
        break;
    case 6:
        for (uint32_t i = 1; i < count; i++) { o[k++] = v0 + i - 1; o[k++] = v0 + i; }
        break;
    default:
        for (uint32_t i = 0; i < out_n; i++) o[k++] = v0 + i;
        break;
    }
    /* features in use, for the [perf] line: indirect stages (genmode bits 16-18), fog (BP 0xF1 bits
     * 21-23, the fog type; drawn by gx.frag), Z textures (BP 0xF4 bits 2-3) */
    if ((g_gx.bp[0x00] >> 16) & 7) { g_feat_ind++; g_ind_all++; }
    if ((g_gx.bp[0xF1] >> 21) & 7) {
        g_feat_fog++;
        /* each new fog setup, logged (the first 60): type, A, B, shift, C, colour, and the range
         * adjustment (BP 0xE8 bit 10 on = fog wider towards the screen sides, not drawn yet) */
        static uint32_t seen[60][3];
        static int nseen;
        uint32_t key[3] = {g_gx.bp[0xEE] ^ (g_gx.bp[0xF0] << 24), g_gx.bp[0xEF] ^ (g_gx.bp[0xF1] << 8),
                           g_gx.bp[0xF2] ^ (g_gx.bp[0xE8] << 8)};
        static uint32_t last[3];
        int known = !memcmp(last, key, sizeof key);  /* the common case: the same setup as the last draw */
        memcpy(last, key, sizeof key);
        for (int i = 0; i < nseen && !known; i++) known = !memcmp(seen[i], key, sizeof key);
        if (!known && nseen < 60) {
            memcpy(seen[nseen++], key, sizeof key);
            rt_log("[fog] setup %d: type %u%s, EE %06X EF %06X F0 %06X F1 %06X colour %06X, range %s (E8 %06X E9-ED %06X %06X %06X %06X %06X)",
                   nseen, (g_gx.bp[0xF1] >> 21) & 7, (g_gx.bp[0xF1] >> 20) & 1 ? " orthographic" : "",
                   g_gx.bp[0xEE] & 0xFFFFFF, g_gx.bp[0xEF] & 0xFFFFFF, g_gx.bp[0xF0] & 0xFFFFFF, g_gx.bp[0xF1] & 0xFFFFFF,
                   g_gx.bp[0xF2] & 0xFFFFFF, (g_gx.bp[0xE8] >> 10) & 1 ? "ON (not drawn yet)" : "off", g_gx.bp[0xE8] & 0xFFFFFF,
                   g_gx.bp[0xE9] & 0xFFFFFF, g_gx.bp[0xEA] & 0xFFFFFF, g_gx.bp[0xEB] & 0xFFFFFF, g_gx.bp[0xEC] & 0xFFFFFF,
                   g_gx.bp[0xED] & 0xFFFFFF);
        }
    }
    if ((g_gx.bp[0xF4] >> 2) & 3) { g_feat_ztex++; g_ztex_all++; }
    /* textures used by the enabled TEV stages, looked up first: a lookup may queue a texture blit,
     * which must come before the draw */
    GxCmd tc;
    for (int i = 0; i < 8; i++) tc.tex[i] = -1;
    int stages = (int)((g_gx.bp[0x00] >> 10) & 15) + 1;
    for (int s = 0; s < stages; s++) {
        uint32_t order = g_gx.bp[0x28 + s / 2] >> ((s & 1) ? 12 : 0);
        int map = (int)(order & 7);
        if ((order >> 6) & 1 && tc.tex[map] < 0) lookup_map(&tc, map);
    }
    /* the indirect stages' textures (RAS1_IREF) */
    for (int n = 0; n < (int)((g_gx.bp[0x00] >> 16) & 7) && n < 4; n++) {
        int map = (int)((g_gx.bp[0x27] >> (6 * n)) & 7);
        if (tc.tex[map] < 0) lookup_map(&tc, map);
    }
    {
        int bs, bd;
        uint32_t bw, bh;
        int gx_texture_take_blit(int* src, int* dst, uint32_t* w, uint32_t* h);
        while (gx_texture_take_blit(&bs, &bd, &bw, &bh)) {
            GxCmd* b = push_cmd(GXC_TEXBLIT);
            b->copy[0] = (uint32_t)bs; b->copy[1] = (uint32_t)bd; b->copy[2] = bw; b->copy[3] = bh;
        }
    }
    GxCmd* c = push_cmd(GXC_DRAW);
    c->prim = (uint8_t)kind;
    c->layout = (uint8_t)layout;
    c->a = f->nidx;
    c->b = k;
    memcpy(c->tex, tc.tex, sizeof c->tex);
    f->nvtx[layout] += count;
    f->nidx += k;
    g_verts_total += count;
    g_draws_all++;
}

/* BP 0x52: copy the EFB (or a part) to an XFB or a texture, optionally clearing it */
/* draws: decoded on the thread writing the GX FIFO (the game's), timed for [hitch] and [perf] */
void gx_draw(int prim, int vat, uint32_t count, const uint8_t* vertices, uint32_t vertex_size) {
    uint64_t t = rt_ticks();
    draw(prim, vat, count, vertices, vertex_size);
    g_draw_total += rt_ticks() - t;
}

/* Online play, each player's own view, full screen (docs/ONLINE.md "Own view"). A two-player race is a split
 * screen: player 1's 3D in the top half (a 640x240 viewport), player 2's in the bottom half, then one
 * full-screen 2D pass with both HUDs and the track map across the middle. Every machine must still compute
 * both views (the game state), so only the finished frame's states are changed before it is drawn, never
 * game memory:
 *  - this player's half viewports become the full screen; the 3D sees more above and below
 *    (SR_OWNVIEW=1, default) or is zoomed in with the sides cut (SR_OWNVIEW=2); 0 = the old half picture;
 *  - the other player's half draws nothing (empty scissor), and its EFB copies clear nothing;
 *  - EFB copies of this player's half (screen effects) take the whole screen;
 *  - the HUD: each 2D draw of this player's half keeps its size and moves whole to the top or bottom of the
 *    screen (by which part of the half it is in); the other player's HUD is hidden; the map (draws across the
 *    middle and everything inside them) stays; player 1's timer (top middle) is shown to player 2 too.
 * Per-draw moves are new copies of the draw's register block with the orthographic projection changed
 * (clip' = s * clip + o), so the shaders and backends need nothing new. */
static int ownview_mode(void) {
    static int m = -1;
    if (m < 0) m = getenv("SR_OWNVIEW") ? atoi(getenv("SR_OWNVIEW")) : 1;
    return m;
}
static float fbits(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static uint32_t ubits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
/* the viewport of a register block: 0 top half, 1 bottom half, 2 full screen, -1 other */
static int ov_viewport(const GxUniforms* u) {
    float xs = fabsf(fbits(u->xfr[0x1A])), ys = fabsf(fbits(u->xfr[0x1B])), yo = fbits(u->xfr[0x1E]);
    float vy = yo - ys - (float)(((u->bp[0x59] >> 10) & 0x3FF) * 2);
    if (xs != 320.0f) return -1;
    if (ys == 120.0f) return vy > -1.0f && vy < 1.0f ? 0 : vy > 239.0f && vy < 241.0f ? 1 : -1;
    return ys == 240.0f && vy > -1.0f && vy < 1.0f ? 2 : -1;
}
/* clip' = s * clip + o; hide: nothing drawn; tm >= 0: the texture matrix at that XF word address gets its t row
 * as ts * t + to (the speed blur's picture coordinates) */
typedef struct { float sx, ox, sy, oy; int hide, tm; float ts, to; } OvXform;
#define OV_NONE ((OvXform){1.0f, 0.0f, 1.0f, 0.0f, 0, -1, 1.0f, 0.0f})
typedef struct { int src, xt, idx, xidx; OvXform t; } OvCached;
static int ov_identity(const OvXform* t) {
    return !t->hide && t->tm < 0 && t->sx == 1.0f && t->ox == 0.0f && t->sy == 1.0f && t->oy == 0.0f;
}
static void ov_no_scissor(GxUniforms* u) { u->bp[0x21] = (u->bp[0x21] & ~0x7FFu) | ((u->bp[0x20] & 0x7FFu) - 1u); }
/* a draw's extent in clip space (orthographic register block u, XF chunk table t): x0 x1 y0 y1, +y = up */
static void ov_bbox(const GxFrame* f, const GxCmd* d, const GxUniforms* u, const GxXTab* t, float b[4]) {
    float P0 = fbits(u->xfr[0x20]), P1 = fbits(u->xfr[0x21]), P2 = fbits(u->xfr[0x22]), P3 = fbits(u->xfr[0x23]);
    b[0] = b[2] = 1e30f;
    b[1] = b[3] = -1e30f;
    for (uint32_t i = 0; i < d->b; i++) {
        const GxVertex* v = gx_vtx(f, d->layout, f->idx[d->a + i]);
        uint32_t pm = ((uint32_t)v->pos[3] * 4) & 0xFFC;
        float r[8];
        for (uint32_t k = 0; k < 8; k++) {
            uint32_t w = pm + k;
            r[k] = w / GX_XFM_CHUNK < GX_XFM_CHUNKS
                       ? fbits(f->xchunks[(size_t)t->xtab[w / GX_XFM_CHUNK] * GX_XFM_CHUNK + w % GX_XFM_CHUNK]) : 0.0f;
        }
        float x = P0 * (r[0] * v->pos[0] + r[1] * v->pos[1] + r[2] * v->pos[2] + r[3]) + P1;
        float y = P2 * (r[4] * v->pos[0] + r[5] * v->pos[1] + r[6] * v->pos[2] + r[7]) + P3;
        if (fbits(u->xfr[0x1A]) < 0.0f) x = -x;
        if (x < b[0]) b[0] = x;
        if (x > b[1]) b[1] = x;
        if (y < b[2]) b[2] = y;
        if (y > b[3]) b[3] = y;
    }
}
/* cull.c: the box around the object-space positions of the vertices each display list decoded
 * (gx_fifo.c's call_display_list notes the list's index range here). The vertices are unpacked by the
 * decode helper (dj_queue) after the list is parsed, so the boxes are worked out when the frame is
 * complete, after gx_decode_sync (gx_bounds_frame); test 7 read them too early and saw garbage. */
typedef struct { uint32_t dl, a, b; } BoundsRange;
static BoundsRange* g_bounds; static uint32_t g_nbounds, g_cap_bounds;
uint32_t gx_bounds_mark(void) { return g_frame ? g_frame->nidx : 0; }
void gx_bounds_record(uint32_t mark, uint32_t dl) {
    void cull_set_proj(const float p[4]);
    if (!g_frame || g_frame->nidx <= mark) return;
    g_bounds = grow(g_bounds, &g_cap_bounds, g_nbounds + 1, sizeof *g_bounds);
    g_bounds[g_nbounds++] = (BoundsRange){dl, mark, g_frame->nidx};
    if (g_gx.xf_reg[0x26] == 0) {  /* a perspective projection */
        float p[4];
        for (int k = 0; k < 4; k++) p[k] = fbits(g_gx.xf_reg[0x20 + k]);
        cull_set_proj(p);
    }
}
static void gx_bounds_frame(const GxFrame* f) {
    void cull_store(uint32_t addr, const float bb[6], int ok);
    int cull_enabled(void);
    if (!cull_enabled()) { g_nbounds = 0; return; }  /* SR_CULL unset: no bounds work at all */
    /* the draws in index order (their index ranges follow each other): which layout each index refers to */
    static uint32_t* da; static uint8_t* dl; static uint32_t nda, cap_da, cap_dl;
    nda = 0;
    for (uint32_t i = 0; i < f->ncmds; i++) {
        if (f->cmds[i].type != GXC_DRAW || !f->cmds[i].b) continue;
        da = grow(da, &cap_da, nda + 1, sizeof *da);
        dl = grow(dl, &cap_dl, nda + 1, 1);
        da[nda] = f->cmds[i].a;
        dl[nda++] = f->cmds[i].layout;
    }
    for (uint32_t r = 0; r < g_nbounds; r++) {
        const BoundsRange* br = &g_bounds[r];
        if (br->b > f->nidx) continue;
        float bb[6] = {1e30f, 1e30f, 1e30f, -1e30f, -1e30f, -1e30f};
        int ok = 1;
        uint32_t lo = 0, hi = nda;  /* the last draw starting at or before br->a */
        while (hi - lo > 1) { uint32_t m = (lo + hi) / 2; if (da[m] <= br->a) lo = m; else hi = m; }
        for (uint32_t i = br->a, d = lo; i < br->b; i++) {
            while (d + 1 < nda && da[d + 1] <= i) d++;
            const GxVertex* v = gx_vtx(f, nda ? dl[d] : GX_VL_COMMON, f->idx[i]);
            if (v->pos[3] != 0.0f) ok = 0;  /* another position matrix (skinned): never culled */
            for (int k = 0; k < 3; k++) {
                if (v->pos[k] < bb[k]) bb[k] = v->pos[k];
                if (v->pos[k] > bb[k + 3]) bb[k + 3] = v->pos[k];
            }
        }
        if (!(bb[0] <= bb[3] && bb[1] <= bb[4] && bb[2] <= bb[5]) || !isfinite(bb[0] + bb[1] + bb[2] + bb[3] + bb[4] + bb[5]))
            ok = 0;
        cull_store(br->dl, bb, ok);
    }
    g_nbounds = 0;
}
/* SR_GXSTAT: how many of a frame's 3D draws land wholly outside the view (every vertex past the same
 * edge of the view volume, or behind the camera): drawing the game sends that no one can see. Draws
 * inside the view but hidden behind walls or terrain are not detected here. */
unsigned long long g_cull_draws, g_cull_off, g_cull_behind, g_cull_verts, g_cull_off_verts;
static void gx_cull_stats(const GxFrame* f) {
    int cu = -1, ct = -1;
    for (uint32_t i = 0; i < f->ncmds; i++) {
        const GxCmd* d = &f->cmds[i];
        if (d->type == GXC_STATE) { cu = (int)d->a; ct = (int)d->b; continue; }
        if (d->type != GXC_DRAW || cu < 0 || ct < 0 || d->b == 0) continue;
        const GxUniforms* u = &f->unis[cu];
        if (u->xfr[0x26] != 0) continue;  /* perspective draws only (the HUD and 2D are orthographic) */
        const GxXTab* t = &f->xtabs[ct];
        float P0 = fbits(u->xfr[0x20]), P1 = fbits(u->xfr[0x21]), P2 = fbits(u->xfr[0x22]), P3 = fbits(u->xfr[0x23]);
        unsigned out_l = 1, out_r = 1, out_b = 1, out_t = 1, behind = 1;
        for (uint32_t k = 0; k < d->b; k++) {
            const GxVertex* v = gx_vtx(f, d->layout, f->idx[d->a + k]);
            uint32_t pm = ((uint32_t)v->pos[3] * 4) & 0xFFC;
            float r[12];
            for (uint32_t j = 0; j < 12; j++) {
                uint32_t w = pm + j;
                r[j] = w / GX_XFM_CHUNK < GX_XFM_CHUNKS
                           ? fbits(f->xchunks[(size_t)t->xtab[w / GX_XFM_CHUNK] * GX_XFM_CHUNK + w % GX_XFM_CHUNK]) : 0.0f;
            }
            float x = r[0] * v->pos[0] + r[1] * v->pos[1] + r[2] * v->pos[2] + r[3];
            float y = r[4] * v->pos[0] + r[5] * v->pos[1] + r[6] * v->pos[2] + r[7];
            float z = r[8] * v->pos[0] + r[9] * v->pos[1] + r[10] * v->pos[2] + r[11];
            float cx = P0 * x + P1 * z, cy = P2 * y + P3 * z, cw = -z;  /* GX perspective: w = -z */
            if (cw > 0.0f) behind = 0;
            if (!(cx < -cw)) out_l = 0;
            if (!(cx > cw)) out_r = 0;
            if (!(cy < -cw)) out_b = 0;
            if (!(cy > cw)) out_t = 0;
            if (!(behind | out_l | out_r | out_b | out_t)) break;  /* a vertex inside: visible (or partly) */
        }
        g_cull_draws++;
        g_cull_verts += d->b;
        if (behind) { g_cull_behind++; g_cull_off++; g_cull_off_verts += d->b; }
        else if (out_l | out_r | out_b | out_t) { g_cull_off++; g_cull_off_verts += d->b; }
    }
}
/* Local split-screen HUD. The perspective viewports establish ownership; the HUD itself is drawn
 * later in one full-screen ortho pass. Work on the completed frame so neither letter runs nor bands
 * can join players. Projection copies translate whole groups; the existing shader preserves size.
 * No guest memory, perspective registers, scissors, copies or online own-view state are changed. */
typedef struct { float cx, cy, hx, hy; } HudView;
typedef struct {
    uint32_t cmd, uni, group, layer;
    float b[4], move;
    HudView source;
    int owner, tex, cover;
} HudDraw;

static HudView hud_viewport(const GxUniforms* u) {
    float xs = fabsf(fbits(u->xfr[0x1A])), ys = fabsf(fbits(u->xfr[0x1B]));
    float x = fbits(u->xfr[0x1D]) - (float)((u->bp[0x59] & 0x3FF) * 2);
    float y = fbits(u->xfr[0x1E]) - (float)(((u->bp[0x59] >> 10) & 0x3FF) * 2);
    return (HudView){x / 320.0f - 1.0f, 1.0f - y / 240.0f, xs / 320.0f, ys / 240.0f};
}
static int hud_near(float a, float b) { return fabsf(a - b) < 0.005f; }
static int hud_view_id(HudView v, int quad) {
    if (!hud_near(v.hy, 0.5f) || !hud_near(v.hx, quad ? 0.5f : 1.0f) ||
        !hud_near(fabsf(v.cy), 0.5f) || !hud_near(quad ? fabsf(v.cx) : v.cx, quad ? 0.5f : 0.0f)) return -1;
    return (v.cy < 0.0f ? (quad ? 2 : 1) : 0) + (quad && v.cx > 0.0f);
}
static HudView hud_player_view(int owner, int quad) {
    return (HudView){quad ? (owner & 1 ? 0.5f : -0.5f) : 0.0f,
                     owner >= (quad ? 2 : 1) ? -0.5f : 0.5f, quad ? 0.5f : 1.0f, 0.5f};
}
static int hud_contains(const float a[4], const float b[4], float eps) {
    return b[0] >= a[0] - eps && b[1] <= a[1] + eps && b[2] >= a[2] - eps && b[3] <= a[3] + eps;
}
static int hud_owner(const float b[4], unsigned mask, int quad) {
    for (int j = 0; j < (quad ? 4 : 2); j++) {
        if (!(mask & (1u << j))) continue;
        HudView v = hud_player_view(j, quad);
        float rect[4] = {v.cx - v.hx, v.cx + v.hx, v.cy - v.hy, v.cy + v.hy};
        if (hud_contains(rect, b, 0.002f)) return j;
    }
    return -1;
}
static int hud_cover(const float b[4], int quad) {
    for (int j = 0; j < (quad ? 4 : 2); j++) {
        HudView v = hud_player_view(j, quad);
        if (b[0] <= v.cx - v.hx + 0.015f && b[1] >= v.cx + v.hx - 0.015f &&
            b[2] <= v.cy - v.hy + 0.015f && b[3] >= v.cy + v.hy - 0.015f &&
            fabsf(0.5f * (b[0] + b[1]) - v.cx) < 0.04f &&
            fabsf(0.5f * (b[2] + b[3]) - v.cy) < 0.04f) return 1;
    }
    return 0;
}
static float hud_group_anchor(float lo, float hi, float height, HudView v) {
    /* A group centred in its own view stays centred, including player-specific notifications.
     * The complete compact HUD has unequal edge margins even when its individual digits cross
     * the old global dead zone. This tolerance is relative to the view, never a resolution offset. */
    float mid = (0.5f * (lo + hi) - v.cx) / v.hx;
    float dead = height > v.hy ? 0.15f : 0.5f;
    return v.cx + (mid < -dead ? -v.hx : mid > dead ? v.hx : 0.0f);
}
static uint32_t hud_root(HudDraw* d, uint32_t i) {
    while (d[i].group != i) { d[i].group = d[d[i].group].group; i = d[i].group; }
    return i;
}
static int hud_join(const float a[4], const float b[4], int quad) {
    float xo = fminf(a[1], b[1]) - fmaxf(a[0], b[0]);
    float yo = fminf(a[3], b[3]) - fmaxf(a[2], b[2]);
    float ha = a[3] - a[2], hb = b[3] - b[2];
    if (xo >= 0 && yo >= 0) return 1;
    /* Original HUD artwork has small gaps between its backing, gauge and lap digits. These are
     * tolerances in source clip space, independent of output resolution/aspect. A short text line
     * beside a tall gauge is a separate group unless their pictures actually overlap. */
    if (xo >= 0.25f * fminf(a[1] - a[0], b[1] - b[0]) && yo >= -0.05f) return 1;
    return xo >= -0.04f && yo >= 0.35f * fminf(ha, hb) &&
           /* The halves boost backing is shallow and has a small gap from its ring panel.
            * Join that complete panel even when their heights differ; retain quarter tolerances. */
           (xo >= (quad ? -0.006f : -0.0125f) || fminf(ha, hb) >= 0.5f * fmaxf(ha, hb));
}
static void local_hud_frame(GxFrame* f) {
    if (!(f->wide_k > 1.0f)) return;
    return;  /* PSO: Riders' split-screen HUD regrouping is not used (no game-state probes yet) */
    /* Respect original 4:3, menus/results, and the online picture-aspect policy. */
    if (g_settings.screen != SCREEN_FIT && !settings_wide_k_fixed()) return;
    unsigned halves = 0, quarters = 0;
    for (uint32_t i = 0; i < f->nunis; i++) {
        const GxUniforms* u = &f->unis[i];
        if (u->xfr[0x26]) continue;
        int h = hud_view_id(hud_viewport(u), 0), q = hud_view_id(hud_viewport(u), 1);
        if (h >= 0) halves |= 1u << h;
        if (q >= 0) quarters |= 1u << q;
    }
    int quad = quarters == 7 || quarters == 15;
    unsigned mask = quad ? quarters : halves;
    if (!quad && halves != 3) return;
    HudDraw* draws = NULL;
    uint32_t n = 0, cap = 0;
    int cu = -1, ct = -1;
    for (uint32_t i = 0; i < f->ncmds; i++) {
        const GxCmd* c = &f->cmds[i];
        if (c->type == GXC_STATE) { cu = (int)c->a; ct = (int)c->b; continue; }
        if (c->type != GXC_DRAW || cu < 0 || ct < 0 || !f->unis[cu].xfr[0x26]) continue;
        const GxUniforms* u = &f->unis[cu];
        if (!(u->xfr[GX_XR_WIDE_FLAGS] & GX_WIDE_HUD_43)) continue;
        HudView vp = hud_viewport(u);
        int full = hud_near(vp.cx, 0) && hud_near(vp.cy, 0) && hud_near(vp.hx, 1) && hud_near(vp.hy, 1);
        if (!full && hud_view_id(vp, quad) < 0) continue;
        draws = grow(draws, &cap, n + 1, sizeof *draws);
        HudDraw* d = &draws[n++];
        *d = (HudDraw){.cmd = i, .uni = (uint32_t)cu, .group = n - 1, .source = vp, .tex = c->tex[0]};
        ov_bbox(f, c, u, &f->xtabs[ct], d->b);
        d->b[0] = vp.cx + vp.hx * d->b[0]; d->b[1] = vp.cx + vp.hx * d->b[1];
        d->b[2] = vp.cy + vp.hy * d->b[2]; d->b[3] = vp.cy + vp.hy * d->b[3];
        d->cover = hud_cover(d->b, quad);
        d->owner = d->cover ? -1 : hud_owner(d->b, mask, quad);
    }
    /* In halves the shared clock fits entirely inside P1, so containment alone gives it the wrong
     * owner. Seed its centred, shallow upper backing as shared before reserving its digit run.
     * Use original clip bounds, independent of output aspect; quarter layouts already straddle it.
     * Neighbouring P1 art overlaps this backing, but extends outside its horizontal bounds. */
    if (!quad) for (uint32_t i = 0; i < n; i++) {
        HudDraw* d = &draws[i];
        float height = d->b[3] - d->b[2];
        if (d->owner == 0 && !d->cover && hud_near(d->source.hy, 1.0f) &&
            fabsf(d->b[0] + d->b[1]) < 0.03f && d->b[0] < -0.2f && d->b[1] > 0.2f &&
            d->b[2] > 0.7f && d->b[3] < 0.95f && height > 0 && height < 0.12f)
            d->owner = -1;
    }
    /* Map/fade draws straddle splits. Reserve the whole map, including marker draws, and the global
     * timer's line below its centred backing. Only horizontally contained neighbours join a shared
     * line: the timer backing overlaps the edge of the adjacent player's boost label. */
    for (uint32_t i = 0; i < n; i++) {
        HudDraw* seed = &draws[i];
        if (seed->owner >= 0 || seed->cover || seed->b[1] - seed->b[0] >= 1.5f ||
            seed->b[3] - seed->b[2] >= 1.8f) continue;
        float b[4]; memcpy(b, seed->b, sizeof b);
        for (int grew = 1; grew;) {
            grew = 0;
            for (uint32_t j = 0; j < n; j++) {
                HudDraw* d = &draws[j];
                if (d->cover || d->b[0] < b[0] - 0.002f || d->b[1] > b[1] + 0.002f ||
                    d->b[2] > b[3] + 0.006f || d->b[3] < b[2] - 0.006f) continue;
                d->owner = -1;
                if (d->b[2] < b[2]) b[2] = d->b[2], grew = 1;
                if (d->b[3] > b[3]) b[3] = d->b[3], grew = 1;
            }
        }
    }
    /* Notifications after the shared map may overlap a gauge and reuse its atlas. Shared/global
     * layers separate their components from the earlier HUD; late gauge pieces before the map still join.
     * Compact messages retain the inner half of their view about its centre, rather than snapping a
     * slightly offset text run to an edge. Tall HUD columns use their complete group's edge margins. */
    uint32_t layer = 0;
    int owned = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (draws[i].owner < 0) { if (owned) layer++; owned = 0; }
        else { draws[i].layer = layer; owned = 1; }
    }
    for (uint32_t i = 0; i < n; i++) {
        if (draws[i].owner < 0) continue;
        for (uint32_t j = 0; j < i; j++)
            if (draws[i].owner == draws[j].owner && draws[i].layer == draws[j].layer &&
                draws[i].tex == draws[j].tex && hud_join(draws[i].b, draws[j].b, quad))
                draws[hud_root(draws, i)].group = hud_root(draws, j);
    }
    for (uint32_t i = 0; i < n; i++) {
        if (draws[i].owner < 0) continue;
        uint32_t root = hud_root(draws, i);
        float lo = draws[i].b[0], hi = draws[i].b[1], ylo = draws[i].b[2], yhi = draws[i].b[3];
        for (uint32_t j = 0; j < n; j++)
            if (draws[j].owner >= 0 && hud_root(draws, j) == root) {
                lo = fminf(lo, draws[j].b[0]); hi = fmaxf(hi, draws[j].b[1]);
                ylo = fminf(ylo, draws[j].b[2]); yhi = fmaxf(yhi, draws[j].b[3]);
            }
        float anchor = hud_group_anchor(lo, hi, yhi - ylo, hud_player_view(draws[i].owner, quad));
        draws[i].move = (f->wide_k - 1.0f) * (anchor - draws[i].source.cx) / draws[i].source.hx;
    }
    const char* at = getenv("SR_LOCALHUDLOG");
    int log = at && g_frames + 1 == (unsigned)atoi(at);
    if (log) rt_log("[localhud] layout %s active %X draws %u wide %.4f", quad ? "quarters" : "halves", mask, n, f->wide_k);
    /* Insert projection-only state copies, cached by source and translation. Keep every copy/present
     * command in place; vertices, texture matrices, depth and scissor retain their original meanings. */
    GxCmd* out = malloc(sizeof *out * ((size_t)f->ncmds + 2 * (size_t)n + 1));
    if (!out) { free(draws); return; }
    struct { uint32_t src, dst; float move; } cache[64];
    unsigned nc = 0;
    uint32_t no = 0, di = 0;
    cu = ct = -1;
    int emitted = -1;
    for (uint32_t i = 0; i < f->ncmds; i++) {
        GxCmd c = f->cmds[i];
        if (c.type == GXC_STATE) { cu = (int)c.a; ct = (int)c.b; emitted = cu; out[no++] = c; continue; }
        if (c.type != GXC_DRAW) { out[no++] = c; continue; }
        int want = cu;
        if (di < n && draws[di].cmd == i) {
            HudDraw* d = &draws[di++];
            if (log) rt_log("[localhud] cmd %u owner %d tex %d x %.4f %.4f y %.4f %.4f move %.4f cover %d",
                i, d->owner, d->tex, d->b[0], d->b[1], d->b[2], d->b[3], d->move, d->cover);
            if (d->owner >= 0 || d->cover) {
                for (uint32_t j = 0; j < c.b; j++)
                    gx_vtx(f, c.layout, f->idx[c.a + j])->nrm[3] = d->cover ? GX_ANCHOR_STRETCH : GX_ANCHOR_MIDDLE;
            } else if (d->b[1] - d->b[0] < 1.5f && d->b[3] - d->b[2] < 1.8f) {
                for (uint32_t j = 0; j < c.b; j++) gx_vtx(f, c.layout, f->idx[c.a + j])->nrm[3] = GX_ANCHOR_MIDDLE;
            }
            if (d->move != 0.0f) {
                unsigned j = 0;
                while (j < nc && !(cache[j].src == d->uni && cache[j].move == d->move)) j++;
                if (j < nc) want = (int)cache[j].dst;
                else {
                    GxUniforms u = f->unis[d->uni];
                    float sign = fbits(u.xfr[0x1A]) < 0 ? -1.0f : 1.0f;
                    u.xfr[0x21] = ubits(fbits(u.xfr[0x21]) + sign * d->move);
                    want = (int)f->nunis;
                    f->unis = grow(f->unis, &f->cap_unis, f->nunis + 1, sizeof *f->unis);
                    f->unis[f->nunis++] = u;
                    if (nc < 64) { cache[nc].src = d->uni; cache[nc].dst = (uint32_t)want; cache[nc++].move = d->move; }
                }
            }
        }
        if (want != emitted && want >= 0 && ct >= 0) {
            GxCmd state = {.type = GXC_STATE, .a = (uint32_t)want, .b = (uint32_t)ct};
            out[no++] = state; emitted = want;
        }
        out[no++] = c;
    }
    f->cmds = grow(f->cmds, &f->cap_cmds, no, sizeof *f->cmds);
    memcpy(f->cmds, out, no * sizeof *out); f->ncmds = no;
    free(out); free(draws);
}

static void ownview_frame(GxFrame* f, int me) {
    int mode = ownview_mode();
    uint32_t nu0 = f->nunis, nd = 0;
    for (uint32_t i = 0; i < f->ncmds; i++) nd += f->cmds[i].type == GXC_DRAW;
    int8_t* vp = malloc(nu0 + 1);
    OvXform* tx = calloc(nd + 1, sizeof *tx);
    float(*bb)[4] = calloc(nd + 1, sizeof *bb);
    GxCmd* out = malloc(sizeof(GxCmd) * (2 * (size_t)f->ncmds + 1));
    if (!vp || !tx || !bb || !out) { free(vp); free(tx); free(bb); free(out); return; }
    for (uint32_t i = 0; i < nu0; i++) vp[i] = (int8_t)ov_viewport(&f->unis[i]);
    /* 1: the 2D draws' extents (original registers) and the map's (draws across the middle, not the width) */
    float map[4] = {1e30f, -1e30f, 1e30f, -1e30f};
    int cu = -1, ct = -1;
    uint32_t di = 0;
    for (uint32_t i = 0; i < f->ncmds; i++) {
        const GxCmd* c = &f->cmds[i];
        if (c->type == GXC_STATE) { cu = (int)c->a; ct = (int)c->b; continue; }
        if (c->type != GXC_DRAW) continue;
        float* b = bb[di];
        tx[di++] = OV_NONE;
        if (cu < 0 || ct < 0 || f->unis[cu].xfr[0x26] == 0 || (vp[cu] != 2 && vp[cu] != me)) continue;
        ov_bbox(f, c, &f->unis[cu], &f->xtabs[ct], b);
        if (vp[cu] == 2 && b[2] < -0.02f && b[3] > 0.02f && b[1] - b[0] < 1.0f) {
            if (b[0] < map[0]) map[0] = b[0];
            if (b[1] > map[1]) map[1] = b[1];
            if (b[2] < map[2]) map[2] = b[2];
            if (b[3] > map[3]) map[3] = b[3];
        }
    }
    /* 2: each 2D draw's move */
    cu = ct = -1;
    di = 0;
    for (uint32_t i = 0; i < f->ncmds; i++) {
        const GxCmd* c = &f->cmds[i];
        if (c->type == GXC_STATE) { cu = (int)c->a; ct = (int)c->b; continue; }
        if (c->type != GXC_DRAW) continue;
        OvXform* t = &tx[di];
        const float* b = bb[di++];
        if (cu < 0 || f->unis[cu].xfr[0x26] == 0) continue;  /* 3D: its register block changes in step 3 */
        float cx = 0.5f * (b[0] + b[1]), cy = 0.5f * (b[2] + b[3]);
        if (vp[cu] == me) {  /* 2D in this player's half viewport (made the whole screen): follows the 3D */
            if (b[2] <= -0.99f && b[3] >= 0.99f) continue;  /* covers the view (a screen effect): stays covering */
            t->sy = 0.5f;
            if (mode == 2) t->ox = cx, t->oy = 0.5f * cy;
            continue;
        }
        if (vp[cu] != 2) continue;
        /* a screen effect over one half (the speed blur: copies of the view, some a little enlarged, so they reach
         * past the middle): full width, about a half high, centred on a half; this view's covers the whole screen */
        if (b[0] <= -0.99f && b[1] >= 0.99f && b[3] - b[2] > 0.95f && b[3] - b[2] < 1.6f && fabsf(fabsf(cy) - 0.5f) < 0.15f) {
            if ((cy >= 0.0f ? 0 : 1) != me) { t->hide = 1; continue; }
            t->sy = 2.0f, t->oy = me == 0 ? -1.0f : 1.0f;
            /* its picture is a copy of the whole screen (now all this player's), of which it shows its half: the
             * picture coordinates (t, through texture matrix 0) are stretched to the whole copy too, the half's
             * outer edge kept (player 1: t0 stays, t1 -> 2 t1 - t0; player 2 the other way) */
            const GxVertex* v0 = gx_vtx(f, c->layout, f->idx[c->a]);
            uint32_t a = ((uint32_t)v0->tmtx[0] * 4u) & 0xFFC;
            uint32_t info = f->unis[cu].xfr[0x40];
            if (ct < 0 || ((info >> 4) & 7) != 0 || a + 8 > GX_XFM_CHUNKS * GX_XFM_CHUNK || (a + 4) / GX_XFM_CHUNK != (a + 7) / GX_XFM_CHUNK)
                continue;
            float r[4], lo = 1e30f, hi = -1e30f;
            for (uint32_t k = 0; k < 4; k++) {
                uint32_t w = a + 4 + k;
                r[k] = fbits(f->xchunks[(size_t)f->xtabs[ct].xtab[w / GX_XFM_CHUNK] * GX_XFM_CHUNK + w % GX_XFM_CHUNK]);
            }
            for (uint32_t k = 0; k < c->b; k++) {
                const GxVertex* v = gx_vtx(f, c->layout, f->idx[c->a + k]);
                float tt = r[0] * v->tex[0][0] + r[1] * v->tex[0][1] + r[2] + r[3];
                if (tt < lo) lo = tt;
                if (tt > hi) hi = tt;
            }
            if (!(hi > lo)) continue;
            t->tm = (int)a;
            t->ts = 2.0f;
            t->to = me == 0 ? -lo : -hi;
            continue;
        }
        if (b[2] < -0.02f && b[3] > 0.02f) continue;  /* across the middle: the map, fades, backgrounds */
        if (b[0] >= map[0] - 0.02f && b[1] <= map[1] + 0.02f && b[2] >= map[2] - 0.02f && b[3] <= map[3] + 0.02f)
            continue;  /* on the map: the racers' marks */
        int half = cy >= 0.0f ? 0 : 1;
        if (half != me) {
            if (!(me == 1 && cy > 0.5f && fabsf(cx) < 0.3f)) t->hide = 1;  /* player 1's timer: shown to both */
            continue;
        }
        if (me == 0 && cy < 0.5f) t->oy = -1.0f;  /* the half's inner part goes to the other screen edge */
        if (me == 1 && cy >= -0.5f) t->oy = 1.0f;
    }
    /* a tall HUD piece (the speed gauge, most of the half high) and every piece in its column move together,
     * to the bottom of the screen; split by the rule above, its top stayed up while the rest moved down */
    {
        cu = -1;
        di = 0;
        uint8_t* own = calloc(nd + 1, 1);
        if (own) {
            for (uint32_t i = 0; i < f->ncmds; i++) {
                const GxCmd* c = &f->cmds[i];
                if (c->type == GXC_STATE) { cu = (int)c->a; continue; }
                if (c->type != GXC_DRAW) continue;
                const float* b = bb[di];
                own[di] = cu >= 0 && f->unis[cu].xfr[0x26] != 0 && vp[cu] == 2 && !tx[di].hide && tx[di].sy == 1.0f && b[3] - b[2] < 1.0f && b[1] - b[0] < 1.0f &&
                          (me == 0 ? b[2] >= -0.02f : b[3] <= 0.02f) &&
                          !(b[0] >= map[0] - 0.02f && b[1] <= map[1] + 0.02f && b[2] >= map[2] - 0.02f && b[3] <= map[3] + 0.02f);
                di++;
            }
            for (uint32_t a = 0; a < nd; a++) {
                if (!own[a] || bb[a][3] - bb[a][2] < 0.4f || bb[a][1] - bb[a][0] > 0.5f) continue;  /* tall and narrow: over 40% of the half */
                for (uint32_t j = 0; j < nd; j++) {
                    if (!own[j]) continue;
                    float ov = (bb[a][1] < bb[j][1] ? bb[a][1] : bb[j][1]) - (bb[a][0] > bb[j][0] ? bb[a][0] : bb[j][0]);
                    if (ov < 0.5f * (bb[j][1] - bb[j][0])) continue;
                    if (bb[j][2] < bb[a][2] - 0.15f || bb[j][3] > bb[a][3] + 0.15f) continue;
                    tx[j].oy = me == 0 ? -1.0f : 0.0f;
                }
            }
            free(own);
        }
    }
    {   /* SR_OVLOG=<frame>: that frame's 2D draws, their extents and moves (frames counted as SR_GXDEBUG) */
        static int at = -1;
        if (at < 0) at = getenv("SR_OVLOG") ? atoi(getenv("SR_OVLOG")) : 0;
        if (at && g_frames + 1 == (unsigned)at) {
            cu = -1;
            di = 0;
            for (uint32_t i = 0; i < f->ncmds; i++) {
                const GxCmd* c = &f->cmds[i];
                if (c->type == GXC_STATE) { cu = (int)c->a; continue; }
                if (c->type != GXC_DRAW) continue;
                const float* b = bb[di];
                const OvXform* t = &tx[di++];
                if (cu < 0 || f->unis[cu].xfr[0x26] == 0) continue;
                rt_log("[ownview] draw %u vp %d tex %d x %.3f..%.3f y %.3f..%.3f -> s %.2f %.2f o %.2f %.2f hide %d", di - 1,
                       vp[cu], c->tex[0], b[0], b[1], b[2], b[3], t->sx, t->sy, t->ox, t->oy, t->hide);
            }
        }
    }
    /* 3: the half viewports' register blocks, in place (each is used by its own view only) */
    for (uint32_t i = 0; i < nu0; i++) {
        GxUniforms* u = &f->unis[i];
        if (vp[i] != 0 && vp[i] != 1) continue;
        if (vp[i] != me) { ov_no_scissor(u); continue; }  /* the other player's view: nothing drawn */
        uint32_t off = ((u->bp[0x59] >> 10) & 0x3FF) * 2;
        u->xfr[0x1B] = ubits(2.0f * fbits(u->xfr[0x1B]));
        u->xfr[0x1E] = ubits((float)off + 240.0f);
        u->bp[0x20] = (u->bp[0x20] & ~0x7FFu) | off;
        u->bp[0x21] = (u->bp[0x21] & ~0x7FFu) | (off + 479u);
        if (u->xfr[0x26] != 0) continue;
        if (mode == 2) {  /* zoomed in: twice as wide, the sides cut */
            u->xfr[0x20] = ubits(2.0f * fbits(u->xfr[0x20]));
            u->xfr[0x21] = ubits(2.0f * fbits(u->xfr[0x21]));
        } else {  /* twice as tall: more above and below */
            u->xfr[0x22] = ubits(0.5f * fbits(u->xfr[0x22]));
            u->xfr[0x23] = ubits(0.5f * fbits(u->xfr[0x23]));
        }
    }
    /* 4: the command list again, a moved copy of the register block before each moved draw */
    OvCached cache[64];
    int ncache = 0, emitted_u = -1, emitted_t = -1;
    uint32_t no = 0;
    cu = ct = -1;
    di = 0;
    for (uint32_t i = 0; i < f->ncmds; i++) {
        const GxCmd* c = &f->cmds[i];
        if (c->type == GXC_STATE) {
            cu = (int)c->a; ct = (int)c->b;
            out[no++] = *c;
            emitted_u = cu; emitted_t = ct;
            continue;
        }
        if (c->type == GXC_COPY && !c->copy[4] && c->copy[0] == 0 && c->copy[2] == 640 && c->copy[3] == 240 &&
            (c->copy[1] == 0 || c->copy[1] == 240)) {
            GxCmd cc = *c;
            if (c->copy[1] == (uint32_t)me * 240) cc.copy[1] = 0, cc.copy[3] = 480;  /* this view: the whole screen */
            else cc.copy[5] = 0;  /* the other view's: no clear (it would clear this player's picture) */
            out[no++] = cc;
            continue;
        }
        if (c->type != GXC_DRAW) { out[no++] = *c; continue; }
        OvXform t = tx[di++];
        if (cu < 0 || ct < 0) { out[no++] = *c; continue; }
        int want = cu, want_t = ct;
        if (!ov_identity(&t)) {
            int k = 0;
            while (k < ncache && !(cache[k].src == cu && cache[k].xt == ct && !memcmp(&cache[k].t, &t, sizeof t))) k++;
            if (k < ncache) want = cache[k].idx, want_t = cache[k].xidx;
            else {
                if (t.tm >= 0) {  /* a copy of the chunk holding the texture matrix's t row, in a new chunk table */
                    uint32_t ch = ((uint32_t)t.tm + 4) / GX_XFM_CHUNK;
                    f->xchunks = grow(f->xchunks, &f->cap_xchunks, (f->nxchunks + 1) * GX_XFM_CHUNK, sizeof(uint32_t));
                    uint32_t* nc = f->xchunks + (size_t)f->nxchunks * GX_XFM_CHUNK;
                    memcpy(nc, f->xchunks + (size_t)f->xtabs[ct].xtab[ch] * GX_XFM_CHUNK, GX_XFM_CHUNK * 4);
                    uint32_t o = ((uint32_t)t.tm + 4) % GX_XFM_CHUNK;
                    for (int q = 0; q < 4; q++) nc[o + q] = ubits(t.ts * fbits(nc[o + q]));
                    nc[o + 3] = ubits(fbits(nc[o + 3]) + t.to);
                    f->xtabs = grow(f->xtabs, &f->cap_xtabs, f->nxtabs + 1, sizeof(GxXTab));
                    f->xtabs[f->nxtabs] = f->xtabs[ct];
                    f->xtabs[f->nxtabs].xtab[ch] = f->nxchunks++;
                    want_t = (int)f->nxtabs++;
                }
                f->unis = grow(f->unis, &f->cap_unis, f->nunis + 1, sizeof(GxUniforms));
                GxUniforms* u = &f->unis[f->nunis];
                *u = f->unis[cu];
                if (t.hide) ov_no_scissor(u);
                u->xfr[0x20] = ubits(t.sx * fbits(u->xfr[0x20]));
                u->xfr[0x21] = ubits(t.sx * fbits(u->xfr[0x21]) + t.ox);
                u->xfr[0x22] = ubits(t.sy * fbits(u->xfr[0x22]));
                u->xfr[0x23] = ubits(t.sy * fbits(u->xfr[0x23]) + t.oy);
                want = (int)f->nunis++;
                if (ncache < 64) cache[ncache++] = (OvCached){cu, ct, want, want_t, t};
            }
        }
        if (want != emitted_u || want_t != emitted_t) {
            GxCmd s;
            memset(&s, 0, sizeof s);
            s.type = GXC_STATE;
            s.a = (uint32_t)want;
            s.b = (uint32_t)want_t;
            out[no++] = s;
            emitted_u = want;
            emitted_t = want_t;
        }
        out[no++] = *c;
    }
    f->cmds = grow(f->cmds, &f->cap_cmds, no, sizeof(GxCmd));
    memcpy(f->cmds, out, sizeof(GxCmd) * no);
    f->ncmds = no;
    free(vp); free(tx); free(bb); free(out);
}

/* [pace] GP lines: the GP thread's work per presented frame, over each 10 s, and its worst frame with its
 * parts (frame_pacing.c calls gx_pace_report after its own [pace] line). Measured at each frame's end on
 * the GP thread from counters kept anyway, plus one kernel call for the thread's CPU time (Switch): a
 * frame whose work took far longer on the wall clock than on the CPU waited for its core. */
typedef struct {
    uint64_t draw, busy, cpu, dec, decwait, state, tex, wait;  /* ticks (40.5 MHz); cpu in ns */
} GpFrame;
static struct {
    unsigned frames, worst_frame;
    int cpu_unknown;
    uint64_t draw, busy, cpu, helper;
    GpFrame worst;
} g_gps;
static mtx_t g_gps_lock;
static once_flag g_gps_once = ONCE_FLAG_INIT;
static void gps_init(void) { mtx_init(&g_gps_lock, mtx_plain); }

static void gp_frame_stats(void) {
    static GpFrame prev;
    static uint64_t helper0;
    static int have;
    uint64_t gx_gp_busy_now(void);
    GpFrame now = {g_draw_total, gx_gp_busy_now(), rt_thread_cpu_ns(), g_decode_all, g_decwait_all, g_state_all,
                   g_tex_total, g_wait_total};
    uint64_t helper = atomic_load_explicit(&g_dj_helper_all, memory_order_relaxed);
    if (!have) {
        have = 1;
        prev = now;
        helper0 = helper;
        call_once(&g_gps_once, gps_init);
        return;
    }
    GpFrame d = {now.draw - prev.draw, now.busy - prev.busy, now.cpu - prev.cpu, now.dec - prev.dec,
                 now.decwait - prev.decwait, now.state - prev.state, now.tex - prev.tex, now.wait - prev.wait};
    int cpu_ok = now.cpu && prev.cpu && now.cpu >= prev.cpu;
    prev = now;
    mtx_lock(&g_gps_lock);
    g_gps.frames++;
    g_gps.draw += d.draw;
    g_gps.busy += d.busy;
    if (cpu_ok) g_gps.cpu += d.cpu;
    else g_gps.cpu_unknown = 1;
    g_gps.helper += helper - helper0;
    if (g_gps.frames == 1 || d.draw > g_gps.worst.draw) {
        g_gps.worst = d;
        if (!cpu_ok) g_gps.worst.cpu = 0;
        g_gps.worst_frame = (unsigned)g_frames;
    }
    mtx_unlock(&g_gps_lock);
    helper0 = helper;
}

void gx_pace_report(void) {
    call_once(&g_gps_once, gps_init);
    mtx_lock(&g_gps_lock);
    __typeof__(g_gps) s = g_gps;
    memset(&g_gps, 0, sizeof g_gps);
    mtx_unlock(&g_gps_lock);
    const double ms = 1000.0 / 40500000.0;
    if (s.frames) {
        double n = s.frames;
        char cpu[48], wcpu[48];
        if (s.cpu_unknown) snprintf(cpu, sizeof cpu, "unknown");
        else snprintf(cpu, sizeof cpu, "%.2f", s.cpu / 1e6 / n);
        if (s.worst.cpu) snprintf(wcpu, sizeof wcpu, "%.1f", s.worst.cpu / 1e6);
        else snprintf(wcpu, sizeof wcpu, "unknown");
        rt_log("[pace] %s: %u frames; per frame busy %.2f ms (on the CPU %s), draw processing %.2f; decode helper %.2f",
               gx_async() ? "GP thread" : "GX work (game thread)", s.frames, s.busy * ms / n, cpu, s.draw * ms / n, s.helper * ms / n);
        /* the parts: decode on this thread (the frame end's sync included) and of it the wait for the helper's
         * job in progress, state snapshots, texture lookups, waits for the render thread (a free frame, the
         * submission): what a frame's busy time is made of, apart from parsing the FIFO */
        rt_log("[pace]   worst frame %u: draw processing %.1f ms (GP busy %.1f, on the CPU %s); vertex decode %.1f (of it "
               "waiting for the helper %.1f), state snapshots %.1f, texture lookups %.1f, waiting for the render thread %.1f",
               s.worst_frame, s.worst.draw * ms, s.worst.busy * ms, wcpu, s.worst.dec * ms, s.worst.decwait * ms,
               s.worst.state * ms, s.worst.tex * ms, s.worst.wait * ms);
    }
    OverlayStats o;
    overlay_take_stats(&o);
    if (o.pictures || o.open) {
        char mcpu[48];
        if (o.cpu_known && o.pictures) snprintf(mcpu, sizeof mcpu, "%.1f ms", o.draw_cpu_ms);
        else snprintf(mcpu, sizeof mcpu, "unknown");
        rt_log("[pace]   menu %s now: %u pictures drawn (helper thread %.1f ms in all, longest %.1f, on the CPU %s), "
               "%u ImGui frames on the render thread (%.1f ms in all, longest %.2f)", o.open ? "open" : "closed", o.pictures,
               o.draw_ms, o.draw_max_ms, mcpu, o.ui_frames, o.ui_ms, o.ui_max_ms);
    }
}

static int g_picture_id = -1;
static void efb_copy(uint32_t v) {
    uint32_t tl = g_gx.bp[0x49], wh = g_gx.bp[0x4A];
    uint32_t x = tl & 0x3FF, y = (tl >> 10) & 0x3FF, w = (wh & 0x3FF) + 1, h = ((wh >> 10) & 0x3FF) + 1;
    uint32_t dest = ((g_gx.bp[0x4B] & 0xFFFFFF) << 5) & GX_PHYS_MASK;
    int to_xfb = (v >> 14) & 1, clear = (v >> 11) & 1, half = (v >> 9) & 1;
    if (!to_xfb) {  /* render-to-texture copies, for the [perf] line: from depth, and target formats */
        g_feat_copies++;
        g_copies_all++;
        if ((g_gx.bp[0x43] & 7) == 3) { g_feat_copy_z++; g_copy_z_all++; }
        g_feat_copy_fmts |= 1u << (((v >> 4) & 7) | ((v >> 3) & 1) << 3);
    }
    if (g_state_dirty) push_state();
    GxCmd* c = push_cmd(GXC_COPY);
    c->copy[0] = x; c->copy[1] = y; c->copy[2] = w; c->copy[3] = h;
    c->copy[4] = to_xfb; c->copy[5] = clear;
    c->copy[6] = (g_gx.bp[0x4F] & 0xFFFF) << 16 | (g_gx.bp[0x50] & 0xFFFF);  /* A R G B */
    c->copy[7] = g_gx.bp[0x51] & 0xFFFFFF;
    c->copy[8] = to_xfb ? (uint32_t)g_picture_id  /* -1: the EFB; else a picture to show instead (gx_picture_present) */
                        : (uint32_t)gx_texture_copy_target(dest, half ? w / 2 : w, half ? h / 2 : h);
    c->copy[9] = v;
    c->copy[10] = dest;
    if (to_xfb) {
        /* online: show only this machine's player's half of a two-player split screen (copy[11] = the
         * rows shown: first << 16 | count; the backend scales the picture uniformly) */
        int netplay_view_player(void);
        int p = netplay_view_player();
        int own = p >= 0 && p < 2 && g_split_seen == 3 && x == 0 && y == 0 && w == 640 && h == 480;
        if (own && ownview_mode() <= 0)
            c->copy[11] = (uint32_t)(p * 240) << 16 | 240;
        own = own && ownview_mode() > 0;  /* the whole frame re-laid for this player (ownview_frame) */
        g_split_seen = 0;
        /* SR_DUMPRAM=FRAME[,FRAME...]: guest RAM to build/ram.bin (one frame) or build/ram_<frame>.bin (a list) at
         * those presented frames (debugging, desktop) */
        {
            static const char* dl = (const char*)-1;
            if (dl == (const char*)-1) dl = getenv("SR_DUMPRAM");
            for (const char* q = dl; q && *q; q = strchr(q, ',') ? strchr(q, ',') + 1 : NULL) {
                if (g_frames + 1 != (unsigned)atoi(q)) continue;
                char fn[64];
                if (strchr(dl, ',')) snprintf(fn, sizeof fn, "build/ram_%u.bin", (unsigned)atoi(q));
                else snprintf(fn, sizeof fn, "build/ram.bin");
                FILE* df = fopen(fn, "wb");
                if (df) { fwrite(mem_phys(0), 1, GUEST_RAM_SIZE, df); fclose(df); rt_log("[gx] guest RAM dumped to %s", fn); }
            }
        }
        game_mods_frame();
        push_cmd(GXC_PRESENT);
        gx_decode_sync();
        wide_units_finish(g_frame);  /* PSO 16:9 build B: the HUD windows' placements */
        if (p < 0) local_hud_frame(g_frame);
        if (own) ownview_frame(g_frame, p);
        uint32_t ndraws = 0;
        for (uint32_t i = 0; i < g_frame->ncmds; i++) ndraws += g_frame->cmds[i].type == GXC_DRAW;
        { extern int g_gxstat; if (g_gxstat == 1) gx_cull_stats(g_frame); }
        { int cull_enabled(void); if (cull_enabled()) gx_bounds_frame(g_frame); }  /* after gx_decode_sync: every vertex unpacked */
        /* "waiting for the render thread" in [perf] / [hitch]: render_submit alone (tests 7-9 counted the
         * bounds pass and SR_GXSTAT's count here too) */
        uint64_t ts = rt_ticks();
        render_submit(g_frame);
        { uint64_t d = rt_ticks() - ts; g_wait_ticks += d; g_wait_total += d; }
        g_frame = NULL;
        g_frames++;
        gp_frame_stats();
        { void gx_dff_frame_end(unsigned frames); gx_dff_frame_end((unsigned)g_frames); }
        { void bench_gp_frame_end(void); bench_gp_frame_end(); }  /* the graphics benchmark: a recording's frames */
        /* [hitch]: a presented frame that took over 50 ms, and what the game thread spent it on */
        {
            static uint64_t last, tex0, wait0, disc_t0, draw0, idle0;
            static unsigned long long disc_b0, dec0, decb0;
            static unsigned card0;
            uint64_t now = rt_ticks();
            unsigned long long dec, decb;
            gx_texture_decode_stats(&dec, &decb);
            if (last && now - last > 40500000ull / 20) {
                double ms = 1000.0 / 40500000.0;
                double total = (now - last) * ms, disc = (di_read_ticks() - disc_t0) * ms, tex = (g_tex_total - tex0) * ms;
                double wait = (g_wait_total - wait0) * ms;
                double drw = (g_draw_total - draw0) * ms - tex, idle = (sched_idle_total() - idle0) * ms;
                rt_log("[hitch] frame %u took %.0f ms: game code %.0f ms, guest idle %.0f ms, GX draws %.1f ms, disc %.1f ms "
                       "(%llu KB), %llu new textures (%llu KB RGBA, lookups %.1f ms), waiting for the render thread %.1f ms, "
                       "card file writes %u", g_frames, total, total - disc - tex - wait - drw - idle, idle, drw, disc,
                       (di_bytes_read() - disc_b0) >> 10, dec - dec0, (decb - decb0) >> 10, tex, wait,
                       exi_card_file_writes() - card0);
            }
            last = now;
            tex0 = g_tex_total;
            wait0 = g_wait_total;
            draw0 = g_draw_total;
            idle0 = sched_idle_total();
            disc_t0 = di_read_ticks();
            disc_b0 = di_bytes_read();
            dec0 = dec;
            decb0 = decb;
            card0 = exi_card_file_writes();
        }
        if (g_frames % 30 == 0) {  /* the overlay's FPS counter */
            static uint64_t t30;
            uint64_t now = rt_ticks();
            if (t30 && !g_render_counts_fps) overlay_set_fps((float)(30.0 * 40500000.0 / (double)(now - t30)));
            t30 = now;
        }
        /* performance line every 120 frames: presented frames and VI fields per second */
        static uint64_t t0;
        static uint32_t f0;
        static unsigned long long draws_acc, disc0;
        draws_acc += ndraws;
        if (g_frames % 120 == 0) {
            uint64_t t = rt_ticks();
            uint32_t f = vi_field_count();
            if (t0) {
                double secs = (double)(t - t0) / 40500000.0;
                rt_log("[perf] %.1f fps, %.1f retraces/s, %llu draws/frame, %llu MB disc, %llu AX frames, %d textures", 120 / secs,
                       (f - f0) / secs, draws_acc / 120, di_bytes_read() >> 20, ax_list_count(), gx_texture_live());
                /* where the guest thread's time went (ms per frame): textures decoded/hashed,
                 * blocked on the render thread, reading the disc image */
                double ms = 1000.0 / 40500000.0 / 120;
                uint64_t idle, late_avg, late_max;
                sched_stats(&idle, &late_avg, &late_max);
                rt_log("[perf]   draws/frame using indirect textures %llu (dynamic matrices not implemented), fog %llu (drawn), Z textures %llu (not implemented)",
                       g_feat_ind / 120, g_feat_fog / 120, g_feat_ztex / 120);
                extern unsigned long long g_pipe_stores, g_pipe_bytes;
                static unsigned long long st0, by0;
                static uint64_t draw_t0;
                static unsigned long long verts0;
                uint64_t gx_gp_busy_ticks(void); uint64_t gx_gp_wait_ticks(void);
                rt_log("[perf]   GX pipe: %llu stores/frame (%llu KB); draw processing %.2f ms/frame (lookups included), "
                       "%llu vertices/frame; GP thread busy %.2f ms/frame (+ %.2f waiting for the render thread)", (g_pipe_stores - st0) / 120,
                       (g_pipe_bytes - by0) / 120 >> 10, (g_draw_total - draw_t0) * 1000.0 / 40500000.0 / 120,
                       (g_verts_total - verts0) / 120, gx_gp_busy_ticks() * 1000.0 / 40500000.0 / 120, gx_gp_wait_ticks() * 1000.0 / 40500000.0 / 120);
                draw_t0 = g_draw_total;
                verts0 = g_verts_total;
                st0 = g_pipe_stores;
                by0 = g_pipe_bytes;
                {
                    extern unsigned long long g_tsnap_used, g_tsnap_missed;
                    static unsigned long long u0, m0;
                    rt_log("[perf]   palette loads/frame: from the game-time copy %.1f, read late from RAM %.1f",
                           (g_tsnap_used - u0) / 120.0, (g_tsnap_missed - m0) / 120.0);
                    u0 = g_tsnap_used; m0 = g_tsnap_missed;
                }
                {   /* vertex decode in parts (ms/frame): per-draw setup, decoding on this thread, waiting for the
                     * helper, HUD placement; and how often a draw's plan was reused from the recent plans table */
                    static uint64_t su0, dg0, dw0, hu0, ph0, pm0, wk0, wl0, wn0;
                    uint64_t ph = g_plans.hits, pm = g_plans.misses;
                    rt_log("[perf]   draw processing parts: vertex decode %.2f ms/frame [per-draw setup %.2f (of it waking the helper "
                           "%.3f, %.1f wakes/frame, of it waiting for the lock %.3f), decoding on this thread "
                           "%.2f, waiting for the helper %.2f, HUD placement %.2f] (+ %.2f on the helper thread), state snapshots "
                           "%.2f ms/frame (%u/frame); draw plans per frame: %.0f reused, %.0f made",
                           g_decode_ticks * 1000.0 / 40500000.0 / 120, (g_vsetup_all - su0) * ms, (g_wake_all - wk0) * ms,
                           (g_wakes_all - wn0) / 120.0, (g_wake_lock_all - wl0) * ms, (g_vdec_gp_all - dg0) * ms,
                           (g_decwait_all - dw0) * ms, (g_hud_all - hu0) * ms,
                           atomic_exchange(&g_dj_helper_ticks, 0) * 1000.0 / 40500000.0 / 120, g_state_ticks * 1000.0 / 40500000.0 / 120,
                           g_state_pushes / 120, (ph - ph0) / 120.0, (pm - pm0) / 120.0);
                    su0 = g_vsetup_all; dg0 = g_vdec_gp_all; dw0 = g_decwait_all; hu0 = g_hud_all; ph0 = ph; pm0 = pm;
                    wk0 = g_wake_all; wl0 = g_wake_lock_all; wn0 = g_wakes_all;
                }
                {   /* who decoded the vertices: the GP thread, helper1, helper0 (jobs = draws), per frame */
                    static uint64_t j0[3], v0[3], h0t0, tk0, gd0;
                    uint64_t j[3], v[3], h0t, tk, gd;
                    gx_decode_split(j, v, &h0t, &tk, &gd);
                    rt_log("[perf]   vertex decode split per frame: GP thread %.0f draws %.0f vertices, helper1 %.0f jobs %.0f vertices, "
                           "helper0 %.0f jobs %.0f vertices (%.2f ms); helper0 longest run between yields %llu us; jobs taken over "
                           "from helper0 %.2f, waiting for helper0 to leave the pool %.3f ms%s",
                           (j[0] - j0[0]) / 120.0, (v[0] - v0[0]) / 120.0, (j[1] - j0[1]) / 120.0, (v[1] - v0[1]) / 120.0,
                           (j[2] - j0[2]) / 120.0, (v[2] - v0[2]) / 120.0, (h0t - h0t0) * ms,
                           (unsigned long long)atomic_exchange(&g_dj_h0_run_max_perf, 0), (tk - tk0) / 120.0, (gd - gd0) * ms,
                           g_dj_h0_on ? "" : " (helper0 off)");
                    memcpy(j0, j, sizeof j0); memcpy(v0, v, sizeof v0); h0t0 = h0t; tk0 = tk; gd0 = gd;
                }
                g_decode_ticks = g_state_ticks = 0;
                g_state_pushes = 0;
                rt_log("[perf]   EFB copies to textures/frame %.1f, from depth %.1f, target format codes seen %04X",
                       g_feat_copies / 120.0, g_feat_copy_z / 120.0, g_feat_copy_fmts);
                g_feat_ind = g_feat_fog = g_feat_ztex = g_feat_copies = g_feat_copy_z = 0;
                g_feat_copy_fmts = 0;
                {   /* the skip of display lists wholly outside the view (gx_fifo.c, gx_dlcull.h), per frame */
                    void gx_dlcull_totals(uint64_t out[5]);
                    int gx_dlcull_on(void);
                    static uint64_t dl0[5];
                    uint64_t dl[5];
                    gx_dlcull_totals(dl);
                    rt_log("[perf]   display lists per frame: %.1f called, %.1f skipped as off-screen (%.1f draws, %.0f vertices left "
                           "out), %.2f boxes made (new or %u frames old); skip off-screen models %s",
                           (dl[0] - dl0[0]) / 120.0, (dl[1] - dl0[1]) / 120.0, (dl[2] - dl0[2]) / 120.0, (dl[3] - dl0[3]) / 120.0,
                           (dl[4] - dl0[4]) / 120.0, 30u, gx_dlcull_on() ? "on" : "off");
                    memcpy(dl0, dl, sizeof dl0);
                }
                rt_log("[perf]   ms/frame: textures %.2f, render wait %.2f, disc %.2f, guest idle %.2f; timer late avg %.3f max %.3f ms",
                       g_tex_ticks * ms, g_wait_ticks * ms, (di_read_ticks() - disc0) * ms, idle * ms, late_avg * ms * 120,
                       late_max * ms * 120);
                {
                    void sched_idle_split(uint64_t* idle, uint64_t* waiting_gp);
                    uint64_t sidle, sgp;
                    sched_idle_split(&sidle, &sgp);
                    extern unsigned g_cp_reads, g_pe_reads;
                    rt_log("[perf]   game core: no ready thread %.2f ms/frame, of it with GP work queued %.2f; CP reads %u, PE reads %u per frame",
                           sidle * ms, sgp * ms, g_cp_reads / 120, g_pe_reads / 120);
                    void gx_drawdone_stats(uint64_t*, uint64_t*, uint64_t*);
                    uint64_t ddt, ddm, ddn;
                    gx_drawdone_stats(&ddt, &ddm, &ddn);
                    rt_log("[perf]   draw done reached by the GP thread %.2f ms after the game issued it (avg of %llu, max %.2f)",
                           ddn ? ddt * 1000.0 / 40500000.0 / ddn : 0.0, (unsigned long long)ddn, ddm * 1000.0 / 40500000.0);
                    g_cp_reads = g_pe_reads = 0;
                }
                {
                    /* SR_PEEK=ADDR,LEN (hex): dump guest memory with each [perf] block (debugging) */
                    static int peek_init;
                    static uint32_t peek_addr, peek_len;
                    if (!peek_init++) {
                        const char* pk = getenv("SR_PEEK");
                        if (pk) sscanf(pk, "%x,%x", &peek_addr, &peek_len);
                    }
                    /* SR_POKE=ADDR,BYTE (hex): keep a guest byte set (debugging) */
                    static int poke_init;
                    static uint32_t poke_addr, poke_val;
                    if (!poke_init++) {
                        const char* pk = getenv("SR_POKE");
                        if (pk) sscanf(pk, "%x,%x", &poke_addr, &poke_val);
                    }
                    if (poke_addr) *mem_phys(poke_addr & 0x3FFFFFFF) = (uint8_t)poke_val;
                    for (uint32_t o = 0; o < peek_len; o += 32) {
                        char line[128];
                        int n = snprintf(line, sizeof line, "[peek] %08X:", peek_addr + o);
                        for (uint32_t k = o; k < o + 32 && k < peek_len; k++)
                            n += snprintf(line + n, sizeof line - n, "%s%02X", (k & 3) ? "" : " ", *mem_phys((peek_addr + k) & 0x3FFFFFFF));
                        rt_log("%s", line);
                    }
                }
                {
                    void dsp_aram_stats(uint64_t*, uint64_t*);
                    void dsp_ax_stats(uint64_t*);
                    uint64_t axt;
                    dsp_ax_stats(&axt);
                    void di_late_stats(uint64_t*, uint64_t*, uint64_t*);
                    uint64_t ab, at, da, dm, dn;
                    dsp_aram_stats(&ab, &at);
                    di_late_stats(&da, &dm, &dn);
                    void dsp_ax_late_stats(unsigned*, uint64_t*);
                    unsigned axl;
                    uint64_t axw;
                    dsp_ax_late_stats(&axl, &axw);
                    rt_log("[perf]   devices: ARAM DMA %llu KB in %.1f ms (game thread); %llu disc completions, late avg %.2f max %.2f ms; "
                           "audio mixing %.2f ms/frame, %u mixes started late (longest wait %.1f ms)",
                           (unsigned long long)(ab >> 10), at * ms * 120, (unsigned long long)dn, da * ms * 120, dm * ms * 120, axt * ms,
                           axl, axw * 1000.0 / 40500000.0);
                }
            }
            t0 = t;
            f0 = f;
            draws_acc = 0;
            g_tex_ticks = g_wait_ticks = 0;
            disc0 = di_read_ticks();
        }
    }
}

void gx_bp_written(uint32_t reg, uint32_t value) {
    g_state_dirty = 1;
    if (reg == 0x52) efb_copy(value);
    else if (reg == 0x65) gx_texture_load_tlut();
}

unsigned long long gx_frames_presented(void) { return g_frames; }

/* the slow-second lines' GP side (platform_switch.c, once a second; written by the GP thread) */
uint64_t gx_gp_busy_total(void);
void gx_perf_totals(PerfTotals* t) {
#define LD(x) __atomic_load_n(&(x), __ATOMIC_RELAXED)
    t->gp_frames = LD(g_frames);
    t->gp_busy = gx_gp_busy_total();
    t->gp_draw = LD(g_draw_total);
    t->gp_take_wait = LD(g_take_wait_all);
    t->gp_wait = LD(g_wait_total);
    t->gp_dec = LD(g_decode_all);
    t->gp_dec_wait = LD(g_decwait_all);
    t->gp_state = LD(g_state_all);
    t->gp_tex = LD(g_tex_total);
    t->gp_helper = atomic_load_explicit(&g_dj_helper_all, memory_order_relaxed);
    t->gp_vsetup = LD(g_vsetup_all);
    t->gp_vdec = LD(g_vdec_gp_all);
    t->gp_hud = LD(g_hud_all);
    t->gp_wake = LD(g_wake_all);
    t->gp_wake_lock = LD(g_wake_lock_all);
    t->gp_wakes = LD(g_wakes_all);
    gx_decode_split(t->dec_jobs, t->dec_verts, &t->h0_ticks, &t->h0_takeovers, &t->h0_guard_ticks);
    t->ax_frames = ax_list_count();
    t->plan_hits = LD(g_plans.hits);
    t->plan_misses = LD(g_plans.misses);
    uint64_t gx_ring_wait_total(void);
    t->ring_wait = gx_ring_wait_total();
    t->draws = LD(g_draws_all);
    t->verts = LD(g_verts_total);
    t->efb_copies = LD(g_copies_all);
    t->efb_copy_z = LD(g_copy_z_all);
    t->ind_draws = LD(g_ind_all);
    t->ztex_draws = LD(g_ztex_all);
#undef LD
    unsigned long long n, b;
    gx_texture_decode_stats(&n, &b);
    t->tex_decodes = n;
    t->tex_decode_bytes = b;
    t->disc_bytes = di_bytes_read();
    void gx_dlcull_totals(uint64_t out[5]);
    uint64_t dl[5];
    gx_dlcull_totals(dl);
    t->dl_calls = dl[0];
    t->dl_skipped = dl[1];
    t->dl_skip_draws = dl[2];
    t->dl_skip_verts = dl[3];
    t->dl_boxes = dl[4];
}

/* the GP frames so far (XFB copies; gx_fifo.c's skip of off-screen display lists ages its boxes by it) */
unsigned long long gx_gp_frame_no(void) { return g_frames; }

/* gx_fifo.c, before skipping a display list as off-screen: 1 when no 16:9 placement can move the list's draws on the
 * GP side. In 16:9 a perspective draw outside the world context (WIDE_HUD, WIDE_FOLLOW_*, WIDE_OUTSIDE: the HUD the
 * game draws through its perspective projection, speech bubbles, the radar's own camera) may be placed like 2D
 * (draw_impl's wide_kind, gx.vert's GX_WIDE_HUD_PERSP), which moves it on screen: never skipped. */
int gx_dlcull_view_ok(void) {
    float k = g_frame ? g_frame->wide_k : settings_wide_k();
    return !(k > 1.0f) || g_wctx.place == WIDE_WORLD;
}

/* GP thread (gx_fifo.c, our command GX_HOST_PICTURE): a picture the CPU made (movie_xfb.c, the opening
 * movies written straight to the XFB) shown as a frame: an XFB copy whose source is that picture instead
 * of the EFB, through the same path as the game's own frames (overlay, screenshots, [perf] lines) */
void gx_picture_present(int slot) {
    const uint8_t* movie_picture(int slot, uint32_t* w, uint32_t* h);
    void movie_picture_done(int slot);
    int gx_texture_picture(const uint8_t* rgba, uint32_t w, uint32_t h);
    uint32_t w, h;
    const uint8_t* px = movie_picture(slot, &w, &h);
    if (!px) return;
    g_picture_id = gx_texture_picture(px, w, h);
    movie_picture_done(slot);
    uint32_t s49 = g_gx.bp[0x49], s4a = g_gx.bp[0x4A];
    g_gx.bp[0x49] = 0;
    g_gx.bp[0x4A] = (w - 1) | (h - 1) << 10;
    efb_copy(1u << 14);  /* to the XFB, no clear */
    g_gx.bp[0x49] = s49;
    g_gx.bp[0x4A] = s4a;
    g_picture_id = -1;
}
