/* Diagnostics for slow stretches (the Episode II boss fights): the pure parts, kept apart so a host test
 * (tools/tests/perf_diag_test.c) can run them.
 *   - slow-second classification: a second whose shown frame rate is under SLOW_FPS is "slow"; the second
 *     after a slow one is logged too ("recovery"); a stretch of slow seconds ends after STRETCH_END_SECS
 *     seconds in a row that are not slow. Seconds the game did not run normally (the port menu's pause,
 *     HOME or sleep, before the first frame) are skipped: neither slow nor normal.
 *   - numbered log sets (psoplus-NNN.log, psoplus-NNN.err.log): the next number and the old sets to delete.
 *   - a counting table for the sampling profiler: (function, return address) pairs.
 * The per-second figures themselves (PerfTotals) are gathered on the Switch by platform_switch.c. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SLOW_FPS 28.0
#define STRETCH_END_SECS 3

/* ---- running totals, never reset, read once a second (any thread; each field written by one thread) ----
 * ticks: the guest timebase (40.5 MHz, rt_ticks); ns: host nanoseconds */
typedef struct PerfTotals {
    /* frame_pacing.c (game thread) */
    uint64_t flips;              /* the game's display flips (game frames) */
    uint64_t work_ns;            /* game work between flips, idle waits left out (as the [pace] line) */
    uint64_t idle_ticks;         /* sched.c: the guest CPU idle, no ready thread */
    uint32_t area, floor;        /* the game's current area type and floor number (game_addrs.h) */
    uint64_t ring_wait;          /* gx_fifo.c: game thread blocked waiting for room in the GP ring (ticks; inside work_ns) */
    /* gx_render.c / gx_fifo.c (GP thread and its decode helper) */
    uint64_t gp_frames;          /* frames the GP thread finished (XFB copies) */
    uint64_t gp_busy;            /* GP thread busy (ticks; its waits for the render thread left out) */
    uint64_t gp_draw;            /* of it, draw processing (decode, states, lookups; the take-frame wait inside) */
    uint64_t gp_take_wait;       /* waits for a free frame from inside draw processing */
    uint64_t gp_wait;            /* all waits for the render thread (a free frame, the submission) */
    uint64_t gp_dec, gp_dec_wait, gp_state, gp_tex;  /* parts of draw processing */
    uint64_t gp_helper;          /* vertex decode on the helper thread */
    /* of gp_dec (ticks): per-draw setup (plan lookup or creation, format slot, queueing), decoding on the GP thread
     * (inline, and jobs it ran itself), HUD placement (wide_place / wide_anchor); the rest of gp_dec is gp_dec_wait */
    uint64_t gp_vsetup, gp_vdec, gp_hud;
    /* of gp_vsetup (ticks): waking the decode helper (from before its lock to after the unlock), and of that the wait
     * for the lock; and the wakes */
    uint64_t gp_wake, gp_wake_lock, gp_wakes;
    uint64_t plan_hits, plan_misses;  /* the recent plans table (gx_vdec.h) */
    /* the vertex decode split: draws (jobs) and vertices decoded by [0] the GP thread (inline and the jobs it ran
     * itself), [1] helper1 (core 1), [2] helper0 (core 0, while the game idles); helper0's decode time (ticks) */
    uint64_t dec_jobs[3], dec_verts[3], h0_ticks;
    /* helper0's jobs the GP thread decoded itself (helper0 preempted mid-job), and the GP thread's waits for helper0 to
     * leave a half of the job pool before reusing it (ticks) */
    uint64_t h0_takeovers, h0_guard_ticks;
    uint64_t ax_frames;          /* ax.c: AX command lists mixed (one per 5 ms audio frame; 200 a second needed) */
    uint64_t draws, verts;
    uint64_t efb_copies, efb_copy_z, ind_draws, ztex_draws;
    uint64_t tex_decodes, tex_decode_bytes;  /* gx_texture.c: textures decoded (new or changed) */
    uint64_t disc_bytes;
    /* gx_fifo.c's skip of display lists wholly outside the view (GP thread): display list calls, calls skipped, the
     * draws and vertices the skipped lists hold, boxes made (a key seen for the first time, or its box 30 frames old) */
    uint64_t dl_calls, dl_skipped, dl_skip_draws, dl_skip_verts, dl_boxes;
    /* the render backend (render thread, GPU timestamps) */
    uint64_t shown;              /* game frames presented on screen (the menu's pause frames not counted) */
    uint64_t rt_frames, rt_busy_ns, rt_gpu_wait_ns;
    uint64_t rt_setup_ns, rt_list_ns, rt_upload_ns, rt_overlay_ns;  /* parts of the recording: copies of vertices and
                                                                      * states, the draw list (texture uploads inside it,
                                                                      * counted on their own too), the overlay */
    /* of rt_setup_ns: the copies into the frame's GPU memory, time (ns) and bytes, RTC_*; and the counts copied */
    uint64_t rt_copy_ns[4], rt_copy_bytes[4];
    uint64_t rt_unis, rt_xtabs;  /* register blocks, chunk tables */
    uint64_t rt_ubo_cpu_ns;      /* of the register blocks and chunk tables copy: the render thread's time on the CPU */
    uint64_t rt_draws_in, rt_draws_out;  /* the draw list's GX draws, and the GPU draws recorded after merging */
    uint64_t gpu_frames, gpu_ns;
    uint64_t gpu_part_ns[4];     /* GPU_PART_*: scene, EFB copies, picture options, upscale / present */
    uint64_t gpu_split_frames;   /* frames with the split measured */
    uint64_t prims, frag;        /* GPU counters: input primitives, fragment shader runs */
    uint64_t tex_uploads, tex_upload_bytes;
} PerfTotals;
enum { GPU_PART_SCENE, GPU_PART_COPY, GPU_PART_PICTURE, GPU_PART_PRESENT, GPU_PARTS };
/* the render thread's copies (PerfTotals.rt_copy_*): vertices, indices, XF memory chunk images, register blocks
 * and chunk tables (uniform blocks) */
enum { RTC_VTX, RTC_IDX, RTC_XFI, RTC_UBO, RTC_PARTS };
void pace_perf_totals(PerfTotals* t);    /* frame_pacing.c */
void gx_perf_totals(PerfTotals* t);      /* gx_render.c */
void render_perf_totals(PerfTotals* t);  /* the render backend (Switch: render_deko.c) */

/* vertex formats by decode time (gx_render.c): the attribute layout (VCD low / high, VAT A / B / C) */
#define VFMT_SLOTS 256
typedef struct VtxFmtTotals {
    uint32_t vcd_lo, vcd_hi, vat_a, vat_b, vat_c, size;  /* size: bytes per vertex in the stream */
    uint32_t layout;                                      /* the decoded vertex's layout (gx_render.h GX_VL_*) */
    uint64_t verts, draws, ticks;                         /* ticks: decode time, the GP thread and the helper */
    uint64_t setup_ticks;                                 /* per-draw setup on the GP thread (plan, queueing) */
} VtxFmtTotals;
/* a copy of the table (any thread); returns the formats filled (the last slot holds every format past the table) */
unsigned gx_vtxfmt_totals(VtxFmtTotals* out, unsigned max);
/* "pos f32x3 i16, nrm -, c0 d rgba8, tex0 i16 s16x2, ..." */
void vtxfmt_describe(const VtxFmtTotals* f, char* out, size_t n);
/* one format's line in the vertex format report, after its share: "1.2 ms (decode 0.9, setup 0.3), 900 vertices in 100
 * draws, decode 1000 ns/vertex, setup 3.00 us/draw, common layout" (ticks: 40.5 MHz) */
void vtxfmt_timing(uint64_t dec_ticks, uint64_t setup_ticks, uint64_t verts, uint64_t draws, uint32_t layout, char* out, size_t n);

/* ---- CPU time by thread (platform_switch.c: the threads registered by rt_thread_pin, read once a second) ----
 * One thread's CPU time in a second: ms on a CPU (all its cores), ok 0 when the kernel would not tell. */
typedef struct ThreadCpu {
    const char* name;  /* rt_thread_name's, or "?" */
    int core;
    double ms;
    int ok;
} ThreadCpu;
/* "core 1 render 14.2, helper 6.1; core 2 GP 30.1, vi 0.1": each thread's ms divided by `frames`, by core
 * (ascending), threads of the same name and core added up ("guest (9) 0.4" for nine), in the order first seen;
 * an unreadable thread is "n/a" */
void thread_cpu_text(const ThreadCpu* t, unsigned n, double frames, char* out, size_t cap);

/* the game's area type (pso-decomp floor_area) -> name and episode ("" when unknown) */
const char* pso_area_name(uint32_t area);
const char* pso_area_episode(uint32_t area);
int pso_area_is_boss(uint32_t area);

/* ---- slow seconds ---- */
enum { SEC_SKIP, SEC_NORMAL, SEC_SLOW, SEC_RECOVERY };  /* what one second was */
enum { EV_STRETCH_BEGIN = 1, EV_STRETCH_END = 2 };     /* events at that second (bits) */
typedef struct SlowState {
    int prev_slow;            /* the second before was slow */
    int in_stretch;
    unsigned normal_run;      /* seconds in a row that were not slow (skipped ones count) */
    unsigned stretch_no;      /* stretches so far (the current one's number while in_stretch) */
    unsigned stretch_secs;    /* slow seconds in the current stretch */
    double stretch_fps_sum, stretch_fps_min;
    double stretch_start_s;   /* session time of its first slow second */
    unsigned long long slow_total, skip_total, normal_total;
} SlowState;
/* one second: shown frames over elapsed_ns. skip: the game did not run normally in it. Returns SEC_*; *events
 * gets EV_* bits. now_s: the second's session time (for the stretch's start). */
int slow_second(SlowState* s, unsigned shown, uint64_t elapsed_ns, int skip, double now_s, unsigned* events);
double slow_fps(unsigned shown, uint64_t elapsed_ns);

/* ---- log rate limit: at most `cap` lines; *suppressed counts the rest ---- */
typedef struct LineCap {
    unsigned cap, written, suppressed;
} LineCap;
int line_cap_take(LineCap* c);  /* 1: write it */

/* ---- the [slow] lines: every one up to `full`, then every `every`th slow second (recovery lines only after a
 * written slow line), never more than `hard` ---- */
typedef struct SlowLineCap {
    unsigned full, every, hard;
    unsigned written, suppressed, slow_seen_after;
    int last_slow_written;  /* the last slow second's line was written */
    int thinning_noted;     /* 1 once the caller was told the thinning began */
} SlowLineCap;
/* kind: SEC_SLOW or SEC_RECOVERY. 1: write the line; *note_thinning set once, at the first line held back */
int slow_line_take(SlowLineCap* c, int kind, int* note_thinning);

/* ---- numbered log sets ---- */
/* "psoplus-NNN.log" or "psoplus-NNN.err.log" (NNN decimal, at least one digit) -> 1 and *num */
int logset_parse_name(const char* name, unsigned* num);
/* the next set's number (one more than the highest present, 1 when none) and the sets to delete so that,
 * with the new one, `keep` remain. nums may repeat (both files of a set). del gets each number once,
 * ascending; returns how many (at most max_del). */
unsigned logset_plan(const unsigned* nums, size_t n, unsigned keep, unsigned* del, size_t max_del, size_t* ndel);

/* ---- counting table (fn, lr) -> count; open addressing, no deletes ---- */
typedef struct ProfEntry {
    uint32_t fn, lr, count;
} ProfEntry;
typedef struct ProfTable {
    ProfEntry* e;
    uint32_t size;  /* a power of two */
    uint32_t used;
    uint64_t total, lost;
} ProfTable;
void prof_table_init(ProfTable* t, ProfEntry* storage, uint32_t size);
void prof_table_clear(ProfTable* t);
void prof_table_add(ProfTable* t, uint32_t fn, uint32_t lr, uint32_t n);
void prof_table_merge(ProfTable* dst, const ProfTable* src);
/* the top functions by samples (all return addresses together), each with its busiest return address and
 * that address's share; returns how many (at most k). scratch: room for t->size function totals. */
typedef struct ProfTop {
    uint32_t fn, count, lr, lr_count;
} ProfTop;
unsigned prof_table_top(const ProfTable* t, ProfTop* out, unsigned k, ProfEntry* scratch);

#ifdef __cplusplus
}
#endif
