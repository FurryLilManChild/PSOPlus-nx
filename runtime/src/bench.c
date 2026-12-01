/* The graphics benchmark: record 120 frames of what the GP thread is given in a real session, then replay them
 * with no game running, four times over, and time the GP thread, the render thread and the GPU on the same work
 * each pass (docs/progress-log.md "Speed test 3"; the format: bench_fmt.h).
 *
 * Recording (the port menu's "Record graphics benchmark"; GP thread, written straight to the card): from the GP
 * thread's next frame boundary (its XFB copy, gx_render.c efb_copy) it saves the start state (GxState and the GP
 * side's 16:9 placement state, TMEM, all of guest RAM), then per frame the RAM changes since the last boundary
 * (against a shadow copy: changed runs, runs closer than 64 bytes merged), the frame's immediate stream as the
 * parser consumed it (gx_fifo.c parse at depth 0, our own commands included) and, inline before the command that
 * read it, the memory the GP read (display lists, indexed XF loads, TLUT loads) as GX_HOST_MEM blocks. The shadow
 * copy always holds what a replay's RAM holds at that point of the stream: a read whose bytes the shadow already
 * has is not written again (most display lists never change), and a block that is written updates the shadow.
 * The SR_GXSTAT survey runs for the recording's frames and is reported at its end. While recording, the GP thread
 * never skips an off-screen display list (gx_fifo.c dl_offscreen): every list's memory is in the recording, so a
 * replay can run with the skip off as well as on.
 * Files (platform_bench_dir: sdmc:/switch/psoplus/bench on the Switch, bench/ in the install folder elsewhere):
 * record.tmp while recording, then record.bin (the one before kept as record.prev.bin); run_next, the marker the
 * menu's "Run graphics benchmark" leaves for the next start. A recording holds game data: never share it.
 *
 * Replay (main.c, when run_next was there): no guest code runs and the save is not touched. The replay thread
 * (core 0) puts back the start state before each pass and feeds each frame's stream into the GP ring (the one the
 * game thread fills otherwise), at 30 frames a second at most; before a frame it waits until the GP thread has
 * consumed the frame before (so the GP never reads the next frame's memory early), then applies the frame's RAM
 * changes. The passes (speed test 4), all with copy method 1 for the register blocks (ubo_copy.h, render_deko.c):
 *   1  warm-up (textures decoded, shaders made): skip off-screen display lists on, decode helper wake batch 16
 *   2  skip off, batch 16
 *   3  skip on, batch 16
 *   4  skip on, batch 4 (gx_render.c g_dj_wake_batch; live play keeps 16)
 * The skip (gx_fifo.c dl_offscreen, gx_dlcull.h) runs in the replay as in live play, on the same GP state; its table
 * is emptied at the start of each pass, so every pass makes its boxes from the start. Then the program closes.
 *
 * What a replay measures: its frame rate is capped at 30 (frames are never fed faster), so the fps figure only shows
 * whether 30 was held; the result is the ms per frame of each thread and of the GPU. Vertex arrays and textures are
 * read from RAM as it was at each frame boundary (game writes in the middle of a frame are not replayed), and
 * pass 1 starts with no textures decoded: the replay is representative of live play, not identical to it. */
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <threads.h>
#include <time.h>

#include "bench.h"
#include "bench_fmt.h"
#include "gx.h"
#include "gx_render.h"
#include "overlay.h"
#include "perf_diag.h"
#include "runtime.h"
#include "settings.h"

#define BENCH_CAP_BYTES (600ull << 20)   /* a recording stops early (and is finished) before it passes this */
#define BENCH_STREAM_FLUSH (4u << 20)    /* stream bytes held before an S record is written mid-frame */
#define BENCH_MERGE_GAP 64               /* changed RAM runs closer than this are one run */
#define BENCH_TMEM (1u << 20)
#define BENCH_EXTRA 1024                 /* gx_render.c GX_BENCH_EXTRA */
#define TICKS_PER_FRAME (40500000ull / 30)

extern const char g_build_version[];
const uint8_t* gx_tmem(void);
void gx_tmem_set(const uint8_t* src);
size_t gx_render_bench_state(uint8_t* out, size_t cap);
void gx_render_bench_state_set(const uint8_t* in);
int gx_stat_set(int on);
void gx_stat_reset(void);
void gx_stat_report_now(void);
void gx_state_dirty(void);
void gx_bench_push(const uint8_t* b, size_t n);
size_t gx_gp_backlog(void);
int render_frames_idle(void);
void sched_set_guest_idle(int on);

int g_bench_rec;                 /* a recording is under way (GP thread; gx_fifo.c and gx_texture.c look at it) */
int g_bench_replay;              /* replay mode: set at start-up, before the GP thread runs */
volatile int g_ubo_copy_method = 1;  /* ubo_copy.h UBO_COPY_*: the register blocks copy (render_deko.c); 1 (UBO_COPY_VEC16)
                                      * everywhere since speed test 4 */
extern volatile int g_dlc_force;     /* gx_fifo.c: the skip of off-screen display lists per pass (-1 = the setting) */
extern volatile int g_dj_wake_batch; /* gx_render.c: the decode helper's wake batch (16 in live play) */
void gx_dlcull_reset(void);

typedef struct BenchGpState {
    GxState gx;
    uint32_t extra_len;
    uint8_t extra[BENCH_EXTRA];
} BenchGpState;

static void path_of(char* out, size_t n, const char* name) { snprintf(out, n, "%s/%s", platform_bench_dir(), name); }
static void make_dir(void) {
#ifdef _WIN32
    mkdir(platform_bench_dir());
#else
    mkdir(platform_bench_dir(), 0777);
#endif
}

/* ---- recording (GP thread) ---- */
static _Atomic int g_req;                 /* the menu asked for a recording */
static _Atomic unsigned g_rec_frames_pub; /* frames so far, for the menu */
static struct {
    FILE* f;
    uint8_t* shadow;
    BenchBuf stream, ram;
    BenchHeader h;
    uint32_t frames;
    uint64_t bytes, t0;
    int skip, end_pending, prev_gxstat;
    char tmp[256], path[256], prev[256];
} R;

static void rec_cleanup(void) {
    g_bench_rec = 0;
    if (R.f) fclose(R.f);
    R.f = NULL;
    free(R.shadow);
    R.shadow = NULL;
    bench_buf_free(&R.stream);
    bench_buf_free(&R.ram);
    gx_stat_set(R.prev_gxstat);
    atomic_store(&g_rec_frames_pub, 0);
}

static void rec_fail(const char* what, int err) {
    rt_log("[bench] recording failed: %s (errno %d: %s); nothing kept", what, err, strerror(err));
    rec_cleanup();
    remove(R.tmp);
}

static int rec_write(int type, const void* p, uint32_t n) {
    errno = 0;
    if (bench_write_record(R.f, type, p, n)) {
        rec_fail("cannot write the recording", errno ? errno : EIO);
        return -1;
    }
    R.bytes += 8 + (uint64_t)n + ((4 - (n & 3)) & 3);
    return 0;
}

static void rec_finish(const char* why) {
    if (rec_write(BENCH_REC_END, &R.frames, 4)) return;
    uint64_t ticks = rt_ticks() - R.t0;
    R.h.frames = R.frames;
    R.h.flags = BENCH_FLAG_COMPLETE;
    R.h.record_ticks = ticks;
    errno = 0;
    if (fflush(R.f) || fseek(R.f, 0, SEEK_SET) || bench_write_header(R.f, &R.h)) {
        rec_fail("cannot finish the recording's header", errno ? errno : EIO);
        return;
    }
    errno = 0;
    int bad = fclose(R.f);
    R.f = NULL;
    if (bad) {
        rec_fail("cannot close the recording", errno ? errno : EIO);
        return;
    }
    /* the survey of the recorded frames (SR_GXSTAT's lines), then the survey back to what it was */
    rt_log("[bench] the GX survey of the recorded frames ([gxstat] lines):");
    gx_stat_report_now();
    /* FAT cannot rename onto an existing file: the previous recording moves to record.prev.bin first */
    remove(R.prev);
    rename(R.path, R.prev);
    if (rename(R.tmp, R.path)) {
        int e = errno;
        rt_log("[bench] recording kept as %s: cannot rename it to %s (errno %d: %s)", R.tmp, R.path, e, strerror(e));
    }
    rt_log("[bench] recording done: %u frames, %.1f MB, %.1f s%s%s", R.frames, R.bytes / 1048576.0, ticks / 40500000.0,
           why ? "; stopped early: " : "", why ? why : "");
    rec_cleanup();
}

static void rec_start(void) {
    make_dir();
    path_of(R.tmp, sizeof R.tmp, "record.tmp");
    path_of(R.path, sizeof R.path, "record.bin");
    path_of(R.prev, sizeof R.prev, "record.prev.bin");
    R.shadow = malloc(GUEST_RAM_SIZE);
    if (!R.shadow) {
        rt_log("[bench] recording failed: no memory for the RAM copy (%u MB)", GUEST_RAM_SIZE >> 20);
        return;
    }
    R.f = fopen(R.tmp, "wb");
    if (!R.f) {
        int e = errno;
        free(R.shadow);
        R.shadow = NULL;
        rt_log("[bench] recording failed: cannot create %s (errno %d: %s)", R.tmp, e, strerror(e));
        return;
    }
    setvbuf(R.f, NULL, _IOFBF, 1u << 20);
    R.t0 = rt_ticks();
    R.prev_gxstat = gx_stat_set(1);  /* the survey for the recorded frames */
    gx_stat_reset();
    static BenchGpState gs;
    memset(&gs, 0, sizeof gs);
    gs.gx = g_gx;
    gs.extra_len = (uint32_t)gx_render_bench_state(gs.extra, sizeof gs.extra);
    memset(&R.h, 0, sizeof R.h);
    memcpy(R.h.magic, BENCH_MAGIC, 8);
    R.h.version = BENCH_VERSION;
    R.h.header_bytes = BENCH_HEADER_BYTES;
    snprintf(R.h.build, sizeof R.h.build, "%s", g_build_version);
    R.h.ram_size = GUEST_RAM_SIZE;
    R.h.gp_state_size = sizeof gs;
    R.h.tmem_size = BENCH_TMEM;
    R.h.wide_k = settings_wide_k();
    R.h.internal_scale = settings_internal_scale();
    R.h.frames_offset = BENCH_HEADER_BYTES + sizeof gs + BENCH_TMEM + (uint64_t)GUEST_RAM_SIZE;
    memcpy(R.shadow, mem_phys(0), GUEST_RAM_SIZE);  /* the game runs on: the file gets this copy, and so does a replay */
    errno = 0;
    if (bench_write_header(R.f, &R.h) || fwrite(&gs, 1, sizeof gs, R.f) != sizeof gs ||
        fwrite(gx_tmem(), 1, BENCH_TMEM, R.f) != BENCH_TMEM || fwrite(R.shadow, 1, GUEST_RAM_SIZE, R.f) != GUEST_RAM_SIZE) {
        rec_fail("cannot write the start state", errno ? errno : EIO);
        return;
    }
    R.bytes = R.h.frames_offset;
    R.frames = 0;
    R.skip = 1;  /* the command in progress is this frame boundary's XFB copy: the frame before */
    R.end_pending = 0;
    g_bench_rec = 1;
    if (rec_write(BENCH_REC_RAM, NULL, 0)) return;  /* frame 0: nothing changed yet */
    rt_log("[bench] recording started: %u frames to %s (start state %.1f MB)", BENCH_FRAMES, R.path, R.bytes / 1048576.0);
}

static void rec_flush_stream(void) {
    if (!R.stream.len) return;
    if (rec_write(BENCH_REC_STREAM, R.stream.p, (uint32_t)R.stream.len)) return;
    R.stream.len = 0;
}

static void rec_frame_close(void) {
    rec_flush_stream();
    if (!g_bench_rec || rec_write(BENCH_REC_FRAME, &R.frames, 4)) return;
    R.frames++;
    atomic_store(&g_rec_frames_pub, R.frames);
    if (R.frames % 30 == 0) rt_log("[bench] recording: %u frames, %.1f MB so far", R.frames, R.bytes / 1048576.0);
    if (R.frames >= BENCH_FRAMES) {
        rec_finish(NULL);
        return;
    }
    /* the next frame's RAM changes */
    R.ram.len = 0;
    if (bench_ram_diff(mem_phys(0), R.shadow, GUEST_RAM_SIZE, BENCH_MERGE_GAP, &R.ram) < 0) {
        rec_fail("out of memory for the RAM changes", ENOMEM);
        return;
    }
    if (R.bytes + R.ram.len + 8 > BENCH_CAP_BYTES) {
        rec_finish("the next frame would pass 600 MB");
        return;
    }
    rec_write(BENCH_REC_RAM, R.ram.p, (uint32_t)R.ram.len);
}

/* gx_render.c, GP thread: a frame boundary (the XFB copy; the command doing it is still being parsed) */
void bench_gp_frame_end(void) {
    if (g_bench_rec) {
        R.end_pending = 1;  /* the frame ends once this command is recorded (bench_gp_cmd) */
        return;
    }
    if (!atomic_load_explicit(&g_req, memory_order_relaxed) || !atomic_exchange(&g_req, 0) || g_bench_replay) return;
    rec_start();
}

/* gx_fifo.c parse, GP thread: one whole command of the immediate stream, after it ran */
void bench_gp_cmd(const uint8_t* p, size_t n) {
    if (R.skip) {
        R.skip = 0;
        return;
    }
    /* a stray 0xC3 byte in the game's stream (no GX opcode: the parser skipped it) is left out, so a replay never
     * takes it for one of our GX_HOST_MEM blocks */
    if (n == 1 && p[0] == GX_HOST_MEM) return;
    if (bench_buf_put(&R.stream, p, n)) {
        rec_fail("out of memory for the stream", ENOMEM);
        return;
    }
    if (R.end_pending) {
        R.end_pending = 0;
        rec_frame_close();
    } else if (R.stream.len >= BENCH_STREAM_FLUSH) {
        rec_flush_stream();
    }
}

/* the GP reads n bytes at physical addr (a display list, an indexed XF load) for the command being parsed: written
 * ahead of that command unless the replay's RAM holds them already */
void bench_gp_mem(uint32_t addr, uint32_t size) {
    addr &= 0x03FFFFFF;
    if (!R.shadow || !size || addr >= GUEST_RAM_SIZE || size > GUEST_RAM_SIZE - addr) return;
    const uint8_t* cur = mem_phys(addr);
    if (!memcmp(R.shadow + addr, cur, size)) return;
    memcpy(R.shadow + addr, cur, size);
    if (bench_mem_block(&R.stream, addr, R.shadow + addr, size)) rec_fail("out of memory for the stream", ENOMEM);
}

/* gx_texture.c, a TLUT load: the palette as loaded (the game-time copy, or RAM) at its source address */
void bench_gp_tlut(uint32_t src, const uint8_t* data, uint32_t n) {
    src &= 0x03FFFFFF;
    if (!R.shadow || !n || src >= GUEST_RAM_SIZE || n > GUEST_RAM_SIZE - src) return;
    if (!memcmp(R.shadow + src, data, n)) return;
    memcpy(R.shadow + src, data, n);
    if (bench_mem_block(&R.stream, src, data, n)) rec_fail("out of memory for the stream", ENOMEM);
}

/* ---- the menu (render thread) ---- */
void bench_request_record(void) {
    atomic_store(&g_req, 1);
    rt_log("[bench] recording asked for: it starts at the next frame");
}

int bench_record_state(unsigned* frames) {
    if (frames) *frames = atomic_load(&g_rec_frames_pub);
    if (*(volatile int*)&g_bench_rec) return 2;
    return atomic_load(&g_req) ? 1 : 0;
}

int bench_recording_info(char* out, size_t n) {
    static uint64_t last_ns;
    static int have;
    static char text[96];
    uint64_t now = platform_now_ns();
    if (!last_ns || now - last_ns > 1000000000ull) {  /* the card is looked at once a second at most */
        last_ns = now;
        char path[256];
        path_of(path, sizeof path, "record.bin");
        struct stat st;
        have = stat(path, &st) == 0 && st.st_size > 0;
        if (have) {
            time_t t = st.st_mtime;
            struct tm tmv;
            char date[32] = "";
#ifdef _WIN32
            if (localtime_s(&tmv, &t) == 0) strftime(date, sizeof date, "%Y-%m-%d %H:%M", &tmv);
#else
            if (localtime_r(&t, &tmv)) strftime(date, sizeof date, "%Y-%m-%d %H:%M", &tmv);
#endif
            snprintf(text, sizeof text, "%.0f MB, recorded %s", (double)st.st_size / 1048576.0, date[0] ? date : "(date unknown)");
        }
    }
    if (have && out && n) snprintf(out, n, "%s", text);
    return have;
}

int bench_schedule_run(void) {
    make_dir();
    char path[256];
    path_of(path, sizeof path, "run_next");
    FILE* f = fopen(path, "wb");
    if (!f) {
        int e = errno;
        rt_log("[bench] cannot write %s (errno %d: %s)", path, e, strerror(e));
        return -1;
    }
    fputs("the graphics benchmark runs at the next start\n", f);
    fclose(f);
    rt_log("[bench] the benchmark runs the next time the game is opened (%s written); leaving the game", path);
    return 0;
}

int bench_replay_mode(void) { return g_bench_replay; }

/* ---- replay ---- */
int bench_replay_requested(void) {
    char marker[256], path[256];
    path_of(marker, sizeof marker, "run_next");
    path_of(path, sizeof path, "record.bin");
    FILE* m = fopen(marker, "rb");
    if (!m) return 0;
    fclose(m);
    if (remove(marker)) {  /* gone, or at least out of the way: the next start plays the game again */
        char done[256];
        path_of(done, sizeof done, "run_next.done");
        remove(done);
        if (rename(marker, done)) {
            int e = errno;
            rt_log("[bench] cannot remove %s (errno %d: %s): not replaying (it would run at every start)", marker, e, strerror(e));
            return 0;
        }
    }
    FILE* f = fopen(path, "rb");
    if (!f) {
        rt_log("[bench] %s found but no recording at %s: the game starts as usual", marker, path);
        return 0;
    }
    fclose(f);
    g_bench_replay = 1;
    rt_log("[bench] replay mode: %s (no game code runs, the save is not touched)", path);
    return 1;
}

static void bench_leave(void) {
    rt_log("[bench] leaving");
    overlay_request_quit();  /* the render thread exits at the end of its frame */
}

/* the records of the replay: from memory (the whole file read once) or from the file */
typedef struct {
    FILE* f;
    uint64_t start;
    uint8_t* mem;
    size_t len, pos;
    BenchBuf buf;
} Cursor;
static void cur_rewind(Cursor* c) {
    c->pos = 0;
    if (!c->mem) fseek(c->f, (long)c->start, SEEK_SET);
}
static int cur_next(Cursor* c, int* type, const uint8_t** p, uint32_t* n) {  /* 0 ok, 1 end, -1 bad */
    if (c->mem) {
        if (c->pos >= c->len) return 1;
        size_t whole;
        if (bench_parse_record(c->mem + c->pos, c->len - c->pos, type, p, n, &whole)) return -1;
        c->pos += whole;
        return 0;
    }
    int r = bench_read_record(c->f, type, &c->buf, n);
    *p = c->buf.p;
    return r;
}

static void wait_gp(void) {  /* the GP thread has consumed everything pushed (its decode jobs synced at the XFB copy) */
    if (!gx_gp_backlog()) return;
    sched_set_guest_idle(1);  /* nothing runs on core 0 meanwhile: helper0 may decode */
    while (gx_gp_backlog()) platform_sleep_ns(50000);
    sched_set_guest_idle(0);
}
static void wait_until(uint64_t t) {
    if (rt_ticks() >= t) return;
    sched_set_guest_idle(1);
    while (rt_ticks() < t) {
        uint64_t left = t - rt_ticks();
        uint64_t ns = left * 2000 / 81;
        platform_sleep_ns(ns > 1000000 ? 1000000 : ns);
    }
    sched_set_guest_idle(0);
}

static PerfTotals totals(void) {
    PerfTotals t;
    memset(&t, 0, sizeof t);
    gx_perf_totals(&t);
#ifdef __SWITCH__
    render_perf_totals(&t);
#endif
    return t;
}

/* the passes' settings (the comment at the top) */
static const struct { int skip, batch; } k_pass[5] = {{0, 0}, {1, 16}, {0, 16}, {1, 16}, {1, 4}};
#define PASS_METHOD 1

static void pass_log(int pass, int method, const PerfTotals* a, const PerfTotals* b, uint64_t ticks, unsigned frames_pushed) {
    const double tk = 1.0 / 40500.0;
    double gpf = (double)(b->gp_frames - a->gp_frames), gp = gpf > 0 ? gpf : 1;
    double fps = ticks ? gpf * 40500000.0 / (double)ticks : 0;
    double busy = (b->gp_busy - a->gp_busy) * tk / gp;
    double draw = (b->gp_draw - a->gp_draw) * tk / gp, take = (b->gp_take_wait - a->gp_take_wait) * tk / gp;
    double drawx = draw > take ? draw - take : 0, parse = busy > drawx ? busy - drawx : 0;
    double vsetup = (b->gp_vsetup - a->gp_vsetup) * tk / gp, vdec = (b->gp_vdec - a->gp_vdec) * tk / gp;
    double decw = (b->gp_dec_wait - a->gp_dec_wait) * tk / gp, helper = (b->gp_helper - a->gp_helper) * tk / gp;
    double h0 = (b->h0_ticks - a->h0_ticks) * tk / gp, tko = (b->h0_takeovers - a->h0_takeovers) / gp;
    double dj[3];
    for (int k = 0; k < 3; k++) dj[k] = (b->dec_jobs[k] - a->dec_jobs[k]) / gp;
    char rt[512] = "render thread n/a (desktop), GPU n/a";
#ifdef __SWITCH__
    double rf = (double)(b->rt_frames - a->rt_frames), r = rf > 0 ? rf : 1;
    double rbusy = (b->rt_busy_ns - a->rt_busy_ns) / 1e6 / r, rwait = (b->rt_gpu_wait_ns - a->rt_gpu_wait_ns) / 1e6 / r;
    double rrec = rbusy > rwait ? rbusy - rwait : 0, rlist = (b->rt_list_ns - a->rt_list_ns) / 1e6 / r;
    double c[RTC_PARTS];
    for (int k = 0; k < RTC_PARTS; k++) c[k] = (b->rt_copy_ns[k] - a->rt_copy_ns[k]) / 1e6 / r;
    double ubocpu = (b->rt_ubo_cpu_ns - a->rt_ubo_cpu_ns) / 1e6 / r;
    double gf = (double)(b->gpu_frames - a->gpu_frames);
    double gpu = gf > 0 ? (b->gpu_ns - a->gpu_ns) / 1e6 / gf : 0;
    double din = (b->rt_draws_in - a->rt_draws_in) / r, dout = (b->rt_draws_out - a->rt_draws_out) / r;
    snprintf(rt, sizeof rt, "render thread %.2f ms (recording %.2f: copies vertices %.2f, indices %.2f, XF chunk images %.2f, register "
             "blocks and chunk tables %.3f (on the CPU %.3f); draw list %.2f; waiting for the GPU %.2f), GPU %.2f ms; draws %.0f in, "
             "%.0f out", rbusy, rrec, c[RTC_VTX], c[RTC_IDX], c[RTC_XFI], c[RTC_UBO], ubocpu, rlist, rwait, gpu, din, dout);
#endif
    rt_log("[bench] pass %d (copy method %d, skip off-screen %s, wake batch %d): fps %.1f (%.0f of %u frames shown in %.2f s); GP "
           "thread %.2f ms/frame (parsing and other %.2f, per-draw setup %.2f, decoding here %.2f, waiting for the helpers %.2f; "
           "helpers %.2f, of it helper0 %.2f; draws decoded: GP thread %.0f, helper1 %.0f, helper0 %.0f, taken over from helper0 "
           "%.2f), %s; %.0f vertices; display lists %.1f called, %.1f skipped off-screen (%.1f draws, %.0f vertices), %.2f boxes "
           "made",
           pass, method, k_pass[pass].skip ? "on" : "off", k_pass[pass].batch, fps, gpf, frames_pushed, ticks / 40500000.0, busy,
           parse, vsetup, vdec, decw, helper, h0, dj[0], dj[1], dj[2], tko, rt, (b->verts - a->verts) / gp,
           (b->dl_calls - a->dl_calls) / gp, (b->dl_skipped - a->dl_skipped) / gp, (b->dl_skip_draws - a->dl_skip_draws) / gp,
           (b->dl_skip_verts - a->dl_skip_verts) / gp, (b->dl_boxes - a->dl_boxes) / gp);
}

static int replay_thread(void* arg) {
    (void)arg;
    rt_thread_pin(0);
    rt_thread_name("bench");
    char path[256];
    path_of(path, sizeof path, "record.bin");
    FILE* f = fopen(path, "rb");
    BenchHeader h;
    int hr = f ? bench_read_header(f, &h) : -1;
    if (hr) {
        rt_log("[bench] cannot read %s (%s)", path, hr == -2 ? "not a recording" : hr == -3 ? "made by another version: record it again"
                                                                      : "read error");
        if (f) fclose(f);
        bench_leave();
        return 0;
    }
    if (h.ram_size != GUEST_RAM_SIZE || h.gp_state_size != sizeof(BenchGpState) || h.tmem_size != BENCH_TMEM ||
        !(h.flags & BENCH_FLAG_COMPLETE) || !h.frames) {
        rt_log("[bench] %s does not fit this build (RAM %u, GP state %u of %u bytes, TMEM %u, %s, %u frames): record it again", path,
               h.ram_size, h.gp_state_size, (unsigned)sizeof(BenchGpState), h.tmem_size,
               (h.flags & BENCH_FLAG_COMPLETE) ? "complete" : "not finished", h.frames);
        fclose(f);
        bench_leave();
        return 0;
    }
    if (strcmp(h.build, g_build_version))
        rt_log("[bench] note: recorded by build %s, replayed by %s", h.build, g_build_version);
    static BenchGpState gs;
    uint8_t* tmem = malloc(BENCH_TMEM);
    uint8_t* ram0 = malloc(GUEST_RAM_SIZE);
    if (!tmem || !ram0 || fread(&gs, 1, sizeof gs, f) != sizeof gs || fread(tmem, 1, BENCH_TMEM, f) != BENCH_TMEM ||
        fread(ram0, 1, GUEST_RAM_SIZE, f) != GUEST_RAM_SIZE) {
        rt_log("[bench] cannot read the start state of %s (%s)", path, !tmem || !ram0 ? "out of memory" : "read error");
        fclose(f);
        bench_leave();
        return 0;
    }
    Cursor c;
    memset(&c, 0, sizeof c);
    c.f = f;
    c.start = h.frames_offset;
    fseek(f, 0, SEEK_END);
    long end = ftell(f);
    size_t len = end > (long)h.frames_offset ? (size_t)(end - (long)h.frames_offset) : 0;
    /* the frames read once into memory when they fit (a budget of 256 MB, and only if the allocation succeeds):
     * otherwise read from the card during each pass (its read time then counts against the pacing) */
    if (len && len <= (256u << 20)) {
        c.mem = malloc(len);
        if (c.mem && (fseek(f, (long)h.frames_offset, SEEK_SET) || fread(c.mem, 1, len, f) != len)) {
            free(c.mem);
            c.mem = NULL;
        }
    }
    c.len = len;
    rt_log("[bench] recording: %u frames, %.1f MB (recorded by %s in %.1f s); frames %s", h.frames,
           (double)end / 1048576.0, h.build, h.record_ticks / 40500000.0,
           c.mem ? "loaded into memory" : "read from the card during each pass (not enough memory to hold them)");
    for (int pass = 1; pass <= 4; pass++) {
        int method = PASS_METHOD;
        if (pass == 1) {  /* what the passes run with: the clocks and the picture settings now (not those of the recording) */
            char clk[96];
            platform_clocks_str(clk, sizeof clk);
            rt_log("[bench] replaying with%s; internal %.2fx, %s (recorded with %.2fx, %s); helper0 %s",
                   *clk ? clk + 1 : " clocks unknown", (double)settings_internal_scale(), settings_wide_k() > 1.0f ? "16:9" : "4:3",
                   (double)h.internal_scale, h.wide_k > 1.0f ? "16:9" : "4:3",
                   getenv("SR_HELPER0") && atoi(getenv("SR_HELPER0")) == 0 ? "off (SR_HELPER0=0)" : "on (it decodes while this thread waits)");
        }
        wait_gp();
        for (int k = 0; k < 2000 && !render_frames_idle(); k++) platform_sleep_ns(1000000);
        /* the start state: GP registers, the GP side's 16:9 state, TMEM, all of RAM */
        g_gx = gs.gx;
        g_gx.regs_dirty = 1;
        g_gx.xfm_dirty = ~0u;
        if (gs.extra_len) gx_render_bench_state_set(gs.extra);
        gx_state_dirty();
        gx_tmem_set(tmem);
        memcpy(mem_phys(0), ram0, GUEST_RAM_SIZE);
        g_ubo_copy_method = method;
        g_dlc_force = k_pass[pass].skip;
        g_dj_wake_batch = k_pass[pass].batch;
        gx_dlcull_reset();  /* the GP thread empties the table at its next display list call */
        cur_rewind(&c);
        PerfTotals a = totals();
        uint64_t t0 = rt_ticks();
        unsigned frame = 0;
        int started = 0, bad = 0, type;
        const uint8_t* p;
        uint32_t n;
        for (;;) {
            int r = cur_next(&c, &type, &p, &n);
            if (r == 1 || (r == 0 && type == BENCH_REC_END)) break;
            if (r < 0) { bad = 1; break; }
            if ((type == BENCH_REC_RAM || type == BENCH_REC_STREAM) && !started) {
                started = 1;
                if (frame) wait_gp();  /* the frame before is consumed: its memory may change now */
                wait_until(t0 + frame * TICKS_PER_FRAME);  /* 30 frames a second at most */
            }
            if (type == BENCH_REC_RAM) {
                if (bench_ram_apply(mem_phys(0), GUEST_RAM_SIZE, p, n)) { bad = 1; break; }
            } else if (type == BENCH_REC_STREAM) {
                gx_bench_push(p, n);
            } else if (type == BENCH_REC_FRAME) {
                frame++;
                started = 0;
            }
        }
        wait_gp();
        for (int k = 0; k < 2000 && !render_frames_idle(); k++) platform_sleep_ns(1000000);
        uint64_t ticks = rt_ticks() - t0;
        PerfTotals b = totals();
        if (bad) {
            rt_log("[bench] pass %d: the recording is damaged after frame %u: stopped", pass, frame);
            break;
        }
        if (pass == 1)
            rt_log("[bench] pass 1 (warm-up, copy method %d, skip off-screen %s, wake batch %d): %u frames in %.2f s", method,
                   k_pass[1].skip ? "on" : "off", k_pass[1].batch, frame, ticks / 40500000.0);
        else
            pass_log(pass, method, &a, &b, ticks, frame);
    }
    g_ubo_copy_method = PASS_METHOD;
    g_dlc_force = -1;
    g_dj_wake_batch = 16;
    rt_log("[bench] done");
    fclose(f);
    bench_leave();
    return 0;
}

void bench_replay_start(void) { rt_thread_start(replay_thread, NULL); }
