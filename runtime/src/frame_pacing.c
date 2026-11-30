/* Frame pacing for PSO Episode I & II Plus (PsoV3.dol).
 *
 * The game paces itself: its display flip (Sega's Ninja layer, 0x803DCF2C) sets the next frame buffer,
 * waits until at least two retraces have passed since the previous flip (the interval is set once at
 * boot, 0x8000FB2C via 0x803DD080), then VIFlush and VIWaitForRetrace. With the runtime's VI model
 * raising retraces at 59.94 Hz that gives the original 30 fps cap, so this file does not change the
 * timing. It hooks the flip (config/GPOE8P/hle.txt, "frame_end") only to:
 *   - hold the game thread while the host pauses it (rt_host_pause),
 *   - mark one game frame for perftest.c,
 *   - log the frame rate every 10 s ([pace] lines): frames flipped per second and the game thread's
 *     work per frame (the flip's own wait left out);
 *   - watch for a stall: no flip for 5 s while the host is not pausing the game logs [stall] with the last
 *     function entries (the trace ring, on from the first flip), the hardware registers and every guest
 *     thread with where it is parked, once per stall, and the game keeps running (test 2's black screen
 *     after movie.rel was linked left no trace at all).
 * Based on sonic-riders-recomp's frame_pacing.c (MPL-2.0); Riders' 30/60 fps modes are not used here.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#include <threads.h>

#include "runtime.h"
#include "perf_diag.h"
#include "game_addrs.h"
#include "net_native.h"
#include "settings.h"

void f_803DCF2C_orig(Cpu* c);  /* the game's display flip (generated) */

/* the checksum of 1 MB block `blk` of guest RAM (SR_RAMHASH; netplay.c's per-frame state checksum) */
uint32_t ram_block_hash(uint32_t blk) {
    const uint64_t* p = (const uint64_t*)(mem_phys(0) + ((size_t)blk << 20));
    uint64_t h0 = 0x9E3779B97F4A7C15ull, h1 = 0, h2 = 0, h3 = 0;  /* cheap: 4 lanes, add/xor/rotate */
    for (size_t i = 0; i < (1u << 20) / 8; i += 4) {
        h0 = ((h0 << 5) | (h0 >> 59)) ^ p[i];
        h1 = ((h1 << 7) | (h1 >> 57)) + p[i + 1];
        h2 = ((h2 << 11) | (h2 >> 53)) ^ p[i + 2];
        h3 = ((h3 << 13) | (h3 >> 51)) + p[i + 3];
    }
    uint64_t h = (h0 ^ (h1 * 3) ^ (h2 * 5) ^ (h3 * 7)) * 0x100000001B3ull;
    return (uint32_t)(h ^ (h >> 32));
}

/* Pausing the game (rt_pause_set): the host (window minimized, iOS background) or the port's menu on the Switch
 * (offline only; platform_switch.c). While any reason is set the time base stands still (cpu.c rt_clock_hold),
 * so no retrace, alarm, audio DMA or disc completion falls due, and the game thread waits at its next flip:
 * between two frames, where the game holds no lock of its own and every guest thread is parked (one guest
 * thread runs at a time, sched.c, and this one keeps the CPU while it waits). Released, the time base carries
 * on from the same value: the game sees no time pass, so nothing catches up afterwards. */
static _Atomic unsigned g_pause_bits, g_pause_gen;
static _Atomic int g_pause_held;
static _Atomic uint64_t g_pause_end_ns, g_pause_req_ns;
static mtx_t g_pause_lock;
static once_flag g_pause_once = ONCE_FLAG_INIT;
static void pause_init(void) { mtx_init(&g_pause_lock, mtx_plain); }
void rt_pause_set(unsigned reason, int on) {
    call_once(&g_pause_once, pause_init);
    mtx_lock(&g_pause_lock);
    unsigned old = atomic_load(&g_pause_bits), now = on ? old | reason : old & ~reason;
    if (now != old) {
        if (!old) atomic_store(&g_pause_req_ns, platform_now_ns());
        atomic_store(&g_pause_bits, now);
        if (!old || !now) {
            if (!now) atomic_store(&g_pause_end_ns, platform_now_ns());
            rt_clock_hold(now != 0);
            atomic_fetch_add(&g_pause_gen, 1);
        }
    }
    mtx_unlock(&g_pause_lock);
}
unsigned rt_pause_bits(void) { return atomic_load(&g_pause_bits); }
int rt_pause_held(void) { return atomic_load(&g_pause_held); }
unsigned rt_pause_generation(void) { return atomic_load(&g_pause_gen); }
uint64_t rt_pause_last_end_ns(void) { return atomic_load(&g_pause_end_ns); }
void rt_host_pause(int on) { rt_pause_set(RT_PAUSE_HOST, on); }
#define g_host_pause (atomic_load(&g_pause_bits) != 0)

void cpu_dump_trace(void);
void mmio_dump(void);
void sched_dump(void);
extern int g_ppc_trace;

static volatile uint64_t g_last_flip_ns;
static uint64_t g_t0_ns;  /* the first flip: [pace] lines give the time since then */
static int stall_watch(void* arg) {
    (void)arg;
    int reported = 0;
    for (;;) {
        platform_sleep_ns(1000000000ull);
        uint64_t last = g_last_flip_ns, now = platform_now_ns();
        if (g_host_pause || !last) continue;
        {   /* just resumed: the last flip is from before the pause */
            uint64_t e = rt_pause_last_end_ns();
            if (e && now - e < 6000000000ull) continue;
        }
        { int rel_is_linked(void);  /* a Sofdec movie (movie.rel) writes its frames straight to the XFB: no flips */
          if (rel_is_linked()) { reported = 0; continue; } }
        if (now - last < 5000000000ull) { reported = 0; continue; }
        if (reported) continue;
        reported = 1;
        rt_log("[stall] no frame for %.1f s (field %u): where the game is", (now - last) / 1e9, vi_field_count());
        cpu_dump_trace();
        mmio_dump();
        sched_dump();
        platform_sample_threads();  /* every host thread's PC (exe+offset): the generated function a busy loop is in */
        { void sched_irq_state_dump(void);  /* the same counters 1 s later: which ones are still climbing */
          platform_sleep_ns(1000000000ull); rt_log("[stall] one second later:"); sched_irq_state_dump();
          platform_sample_threads(); }
        rt_log("[stall] end of report; the game keeps running");
        fflush(stderr);
    }
    return 0;
}

static uint32_t g_stat_field, g_n_frames;
static uint64_t g_work_ns, g_last_return_ns;
/* running totals for the slow-second lines (platform_switch.c reads them once a second) */
static _Atomic uint64_t g_flips_total, g_work_total_ns;
static _Atomic uint32_t g_area_now, g_floor_now;

void pace_perf_totals(PerfTotals* t) {
    t->flips = atomic_load_explicit(&g_flips_total, memory_order_relaxed);
    t->work_ns = atomic_load_explicit(&g_work_total_ns, memory_order_relaxed);
    t->idle_ticks = sched_idle_total();
    t->area = atomic_load_explicit(&g_area_now, memory_order_relaxed);
    t->floor = atomic_load_explicit(&g_floor_now, memory_order_relaxed);
}

/* the game's current floor and its area type (set_current_floor_area 0x80203470, game_addrs.h): logged when
 * they change, at most 400 times */
static void area_watch(void) {
    uint32_t area = ld32(PSO_CURRENT_FLOOR_AREA), floor = ld32(PSO_CURRENT_FLOOR_INDEX);
    static uint32_t last_area = ~0u, last_floor = ~0u;
    static unsigned logged;
    if (area == last_area && floor == last_floor) return;
    last_area = area;
    last_floor = floor;
    atomic_store_explicit(&g_area_now, area, memory_order_relaxed);
    atomic_store_explicit(&g_floor_now, floor, memory_order_relaxed);
    if (logged++ >= 400) return;
    const char* name = pso_area_name(area);
    rt_log("[area] floor %u, area type 0x%02X %s%s(%s), frame %llu, %u s since the first frame", floor, area,
           *name ? name : "(no name known)", pso_area_is_boss(area) ? " boss arena " : " ",
           *pso_area_episode(area) ? pso_area_episode(area) : "episode unknown", (unsigned long long)g_flips_total,
           g_t0_ns ? (unsigned)((platform_now_ns() - g_t0_ns) / 1000000000ull) : 0u);
}

void hle_frame_end(Cpu* c) {
    if (g_host_pause) {  /* held here, between two frames, until every pause reason is gone */
        uint64_t t = platform_now_ns(), req = atomic_load(&g_pause_req_ns);
        atomic_store(&g_pause_held, 1);
        rt_log("[pause] game thread held at its frame end (%.1f ms after the pause began)", req && t > req ? (t - req) / 1e6 : 0.0);
        while (g_host_pause) platform_sleep_ns(5000000);
        atomic_store(&g_pause_held, 0);
        /* the wait is no game work: the next frame's measurement starts after it */
        uint64_t d = platform_now_ns() - t;
        if (g_last_return_ns) g_last_return_ns += d;
        if (g_last_flip_ns) g_last_flip_ns += d;
    }
    void perftest_frame_begin(void); void perftest_frame_done(void);
    perftest_frame_begin();
    uint64_t now = platform_now_ns();
    uint64_t sched_idle_total(void);  /* sched.c: time the game core waited with no ready thread (40.5 MHz ticks) */
    static uint64_t idle_at_return;
    if (g_last_return_ns) {  /* game work since the last flip returned, less the time it waited idle */
        uint64_t busy = now - g_last_return_ns, idle = (sched_idle_total() - idle_at_return) * 1000000ull / 40500;
        g_work_ns += idle < busy ? busy - idle : 0;
        atomic_fetch_add_explicit(&g_work_total_ns, idle < busy ? busy - idle : 0, memory_order_relaxed);
    }
    f_803DCF2C_orig(c);  /* the game's own flip: waits for its retraces */
    g_last_return_ns = platform_now_ns();
    idle_at_return = sched_idle_total();
    net_frame(c);  /* online: sends what is queued, delivers receive callbacks (net_native.c); nothing when offline */
    if (!g_last_flip_ns) g_t0_ns = g_last_return_ns;
    if (!g_last_flip_ns) {  /* first flip: start the stall watch and the function-entry trace it reports */
#ifdef __SWITCH__
        g_ppc_trace = 0;  /* the function-entry trace costs speed; the console report has the rest */
#else
        g_ppc_trace = getenv("SR_NO_STALL_TRACE") == NULL;
#endif
        rt_thread_start(stall_watch, NULL);
    }
    g_last_flip_ns = g_last_return_ns;
    perftest_frame_done();
    g_n_frames++;
    atomic_fetch_add_explicit(&g_flips_total, 1, memory_order_relaxed);
    area_watch();
    uint32_t f = vi_field_count();
    if (!g_stat_field) g_stat_field = f;
    if (f - g_stat_field >= 600) {
        double s = (f - g_stat_field) / 59.94;
        { void gx_stat_report(void); gx_stat_report(); }
        { void cull_report(void); cull_report(); }
        char clk[96];
        platform_clocks_str(clk, sizeof clk);
        rt_log("[pace] %.1f frames/s (game target 30), game work %.1f ms per frame (idle waits left out), GPU %.1f ms per frame%s, "
               "screen %s, %u s since the first frame",
               g_n_frames / s, g_n_frames ? g_work_ns / 1e6 / g_n_frames : 0.0, platform_gpu_frame_ms(), clk,
               settings_wide_k() > 1.0f ? "16:9" : "4:3", (unsigned)((platform_now_ns() - g_t0_ns) / 1000000000ull));
        { void pso_wide_report(void); pso_wide_report(); }  /* 16:9: hooks and placements (pso_wide.c, gx_render.c) */
        { void gx_wide_report(void); gx_wide_report(); }
        { void gx_pace_report(void); gx_pace_report(); }  /* the GP thread's frames and the menu's cost (gx_render.c) */
        g_stat_field = f; g_n_frames = 0; g_work_ns = 0;
    }
}
