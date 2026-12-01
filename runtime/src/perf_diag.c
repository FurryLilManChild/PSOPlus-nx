/* Pure parts of the slow-stretch diagnostics (perf_diag.h): no platform calls, tested on the host by
 * tools/tests/perf_diag_test.c. */
#include "perf_diag.h"

#include <stdio.h>
#include <string.h>

double slow_fps(unsigned shown, uint64_t elapsed_ns) {
    return elapsed_ns ? shown * 1e9 / (double)elapsed_ns : 0.0;
}

int slow_second(SlowState* s, unsigned shown, uint64_t elapsed_ns, int skip, double now_s, unsigned* events) {
    *events = 0;
    /* a "second" that took much longer than one (the console slept, the process was suspended) says nothing */
    if (!elapsed_ns || elapsed_ns > 1500000000ull) skip = 1;
    int kind;
    if (skip) {
        kind = SEC_SKIP;
        s->skip_total++;
    } else {
        double fps = slow_fps(shown, elapsed_ns);
        if (fps < SLOW_FPS) {
            kind = SEC_SLOW;
            s->slow_total++;
            if (!s->in_stretch) {
                s->in_stretch = 1;
                s->stretch_no++;
                s->stretch_secs = 0;
                s->stretch_fps_sum = 0;
                s->stretch_fps_min = fps;
                s->stretch_start_s = now_s;
                *events |= EV_STRETCH_BEGIN;
            }
            s->stretch_secs++;
            s->stretch_fps_sum += fps;
            if (fps < s->stretch_fps_min) s->stretch_fps_min = fps;
            s->normal_run = 0;
        } else {
            kind = s->prev_slow ? SEC_RECOVERY : SEC_NORMAL;
            s->normal_total++;
        }
    }
    if (kind != SEC_SLOW && s->in_stretch && ++s->normal_run >= STRETCH_END_SECS) {
        s->in_stretch = 0;
        s->normal_run = 0;
        *events |= EV_STRETCH_END;
    }
    if (kind != SEC_SKIP) s->prev_slow = kind == SEC_SLOW;  /* kept across a skipped second */
    return kind;
}

int line_cap_take(LineCap* c) {
    if (c->written < c->cap) {
        c->written++;
        return 1;
    }
    c->suppressed++;
    return 0;
}

int slow_line_take(SlowLineCap* c, int kind, int* note_thinning) {
    *note_thinning = 0;
    int take;
    if (c->written >= c->hard) take = 0;
    else if (kind == SEC_RECOVERY) take = c->last_slow_written;
    else if (c->written < c->full) take = 1;
    else take = ++c->slow_seen_after % c->every == 0;
    if (kind == SEC_SLOW) c->last_slow_written = take;
    if (take) c->written++;
    else {
        c->suppressed++;
        if (!c->thinning_noted && c->written >= c->full) {
            c->thinning_noted = 1;
            *note_thinning = 1;
        }
    }
    return take;
}

int logset_parse_name(const char* name, unsigned* num) {
    static const char pre[] = "psoplus-";
    if (strncmp(name, pre, sizeof pre - 1)) return 0;
    const char* p = name + sizeof pre - 1;
    unsigned long v = 0;
    int digits = 0;
    while (*p >= '0' && *p <= '9') {
        v = v * 10 + (unsigned long)(*p++ - '0');
        if (++digits > 9) return 0;
    }
    if (!digits) return 0;
    if (strcmp(p, ".log") && strcmp(p, ".err.log")) return 0;
    *num = (unsigned)v;
    return 1;
}

unsigned logset_plan(const unsigned* nums, size_t n, unsigned keep, unsigned* del, size_t max_del, size_t* ndel) {
    unsigned hi = 0;
    for (size_t i = 0; i < n; i++)
        if (nums[i] > hi) hi = nums[i];
    unsigned next = hi + 1;
    *ndel = 0;
    if (!keep) keep = 1;
    /* kept: the new set and the keep - 1 newest present ones, i.e. numbers above next - keep */
    unsigned floor_keep = next >= keep ? next - keep : 0;  /* delete every number <= floor_keep */
    for (;;) {  /* each number once, ascending: repeatedly the smallest not yet taken */
        unsigned best = 0;
        int found = 0;
        unsigned last = *ndel ? del[*ndel - 1] : 0;
        for (size_t i = 0; i < n; i++) {
            unsigned v = nums[i];
            if (v > floor_keep || (*ndel && v <= last)) continue;
            if (!found || v < best) { best = v; found = 1; }
        }
        if (!found || *ndel >= max_del) break;
        del[(*ndel)++] = best;
    }
    return next;
}

void prof_table_init(ProfTable* t, ProfEntry* storage, uint32_t size) {
    t->e = storage;
    t->size = size;
    prof_table_clear(t);
}

void prof_table_clear(ProfTable* t) {
    memset(t->e, 0, sizeof(ProfEntry) * t->size);
    t->used = 0;
    t->total = t->lost = 0;
}

void prof_table_add(ProfTable* t, uint32_t fn, uint32_t lr, uint32_t n) {
    t->total += n;
    uint32_t h = ((fn ^ (lr * 31u)) * 2654435761u) & (t->size - 1);
    for (uint32_t probe = 0; probe < 64; probe++) {
        ProfEntry* e = &t->e[(h + probe) & (t->size - 1)];
        if (e->count && e->fn == fn && e->lr == lr) { e->count += n; return; }
        if (!e->count) {
            if (t->used >= t->size - t->size / 8) break;  /* keep probing short: refuse new keys near full */
            e->fn = fn; e->lr = lr; e->count = n;
            t->used++;
            return;
        }
    }
    t->lost += n;
}

void prof_table_merge(ProfTable* dst, const ProfTable* src) {
    for (uint32_t i = 0; i < src->size; i++)
        if (src->e[i].count) prof_table_add(dst, src->e[i].fn, src->e[i].lr, src->e[i].count);
    dst->lost += src->lost;
    dst->total += src->lost;  /* lost samples still count in the total (percentages stay honest) */
}

unsigned prof_table_top(const ProfTable* t, ProfTop* out, unsigned k, ProfEntry* scratch) {
    /* per-function totals in scratch (fn -> count, lr unused) */
    ProfTable f;
    prof_table_init(&f, scratch, t->size);
    for (uint32_t i = 0; i < t->size; i++)
        if (t->e[i].count) prof_table_add(&f, t->e[i].fn, 0, t->e[i].count);
    unsigned n = 0;
    while (n < k) {
        uint32_t best = 0, bi = 0;
        for (uint32_t i = 0; i < f.size; i++)
            if (f.e[i].count > best) { best = f.e[i].count; bi = i; }
        if (!best) break;
        ProfTop* o = &out[n++];
        o->fn = f.e[bi].fn;
        o->count = best;
        o->lr = 0;
        o->lr_count = 0;
        for (uint32_t i = 0; i < t->size; i++)
            if (t->e[i].count && t->e[i].fn == o->fn && t->e[i].count > o->lr_count) {
                o->lr_count = t->e[i].count;
                o->lr = t->e[i].lr;
            }
        f.e[bi].count = 0;  /* taken (the slot stays occupied: no probe chain is cut) */
    }
    return n;
}

/* ---- the game's areas (zeroz41/pso-decomp include/pso/map/FloorArea.h, enum floor_area) ---- */
static const char* const k_area_names[] = {
    "Pioneer 2", "Forest 1", "Forest 2", "Cave 1", "Cave 2", "Cave 3", "Mine 1", "Mine 2", "Ruins 1", "Ruins 2",
    "Ruins 3", "Dragon", "De Rol Le", "Vol Opt", "Dark Falz", "Lobby", "Battle: Spaceship", "Battle: Palace",
    "Pioneer 2 (Lab)", "VR Temple Alpha", "VR Temple Beta", "VR Spaceship Alpha", "VR Spaceship Beta",
    "Central Control Area", "Jungle North", "Jungle East", "Mountain", "Seaside", "Seabed Upper", "Seabed Lower",
    "Gal Gryphon", "Olga Flow", "Barba Ray", "Gol Dragon", "Seaside Night", "Tower"};

const char* pso_area_name(uint32_t area) {
    return area < sizeof k_area_names / sizeof k_area_names[0] ? k_area_names[area] : "";
}
const char* pso_area_episode(uint32_t area) {
    if (area <= 0x0E) return "Episode I";
    if (area == 0x0F) return "lobby";
    if (area <= 0x11) return "battle mode";
    if (area <= 0x23) return "Episode II";
    return "";
}
int pso_area_is_boss(uint32_t area) { return (area >= 0x0B && area <= 0x0E) || (area >= 0x1E && area <= 0x21); }

/* ---- vertex formats ---- */
static const char* mode_name(uint32_t m) {
    static const char* const k[4] = {"-", "d", "i8", "i16"};
    return k[m & 3];
}
static const char* comp_name(uint32_t f) {
    static const char* const k[8] = {"u8", "s8", "u16", "s16", "f32", "?5", "?6", "?7"};
    return k[f & 7];
}
static const char* color_name(uint32_t f) {
    static const char* const k[8] = {"565", "888", "888x", "4444", "6666", "8888", "?6", "?7"};
    return k[f & 7];
}

void vtxfmt_describe(const VtxFmtTotals* f, char* out, size_t n) {
    size_t o = 0;
#define PUT(...) do { if (o < n) { int w_ = snprintf(out + o, n - o, __VA_ARGS__); if (w_ > 0) o += (size_t)w_; } } while (0)
    uint32_t lo = f->vcd_lo, hi = f->vcd_hi, a = f->vat_a, b = f->vat_b, c = f->vat_c;
    if (n) out[0] = 0;
    PUT("%uB:", f->size);
    if (lo & 1) PUT(" pnmtx");
    if ((lo >> 1) & 0xFF) PUT(" texmtx%02X", (lo >> 1) & 0xFF);
    PUT(" pos %s %s%s", mode_name(lo >> 9), comp_name(a >> 1), (a & 1) ? "x3" : "x2");
    if ((lo >> 11) & 3) PUT(", nrm %s %s", mode_name(lo >> 11), comp_name(a >> 10));
    if ((lo >> 13) & 3) PUT(", c0 %s %s", mode_name(lo >> 13), color_name(a >> 14));
    if ((lo >> 15) & 3) PUT(", c1 %s %s", mode_name(lo >> 15), color_name(a >> 18));
    static const struct { int word, cnt, fmt; } tex[8] = {
        {0, 21, 22}, {1, 0, 1}, {1, 9, 10}, {1, 18, 19}, {1, 27, 28}, {2, 5, 6}, {2, 14, 15}, {2, 23, 24}};
    for (int i = 0; i < 8; i++) {
        uint32_t m = (hi >> (2 * i)) & 3;
        if (!m) continue;
        uint32_t w = tex[i].word == 0 ? a : tex[i].word == 1 ? b : c;
        PUT(", t%d %s %s%s", i, mode_name(m), comp_name(w >> tex[i].fmt), ((w >> tex[i].cnt) & 1) ? "x2" : "x1");
    }
    PUT(" (VCD %08X %08X VAT %08X %08X %08X)", lo, hi, a, b, c);
#undef PUT
}

void vtxfmt_timing(uint64_t dec_ticks, uint64_t setup_ticks, uint64_t verts, uint64_t draws, uint32_t layout, char* out, size_t n) {
    const double ms = 1.0 / 40500.0;  /* ticks -> ms */
    snprintf(out, n, "%.1f ms (decode %.1f, setup %.1f), %llu vertices in %llu draws, decode %.0f ns/vertex, setup %.2f us/draw, %s layout",
             (dec_ticks + setup_ticks) * ms, dec_ticks * ms, setup_ticks * ms, (unsigned long long)verts, (unsigned long long)draws,
             verts ? dec_ticks * ms * 1e6 / (double)verts : 0.0, draws ? setup_ticks * ms * 1e3 / (double)draws : 0.0,
             layout == 1 ? "full" : "common");
}

/* ---- CPU time by thread ---- */
void thread_cpu_text(const ThreadCpu* t, unsigned n, double frames, char* out, size_t cap) {
    size_t o = 0;
#define PUT(...) do { if (o < cap) { int w_ = snprintf(out + o, cap - o, __VA_ARGS__); if (w_ > 0) o += (size_t)w_; } } while (0)
    if (cap) out[0] = 0;
    if (frames <= 0) frames = 1;
    int lo = 0, hi = -1;
    for (unsigned i = 0; i < n; i++) {
        if (i == 0 || t[i].core < lo) lo = t[i].core;
        if (i == 0 || t[i].core > hi) hi = t[i].core;
    }
    int first_core = 1;
    for (int core = lo; core <= hi; core++) {
        int first = 1;
        for (unsigned i = 0; i < n; i++) {
            if (t[i].core != core) continue;
            const char* nm = t[i].name ? t[i].name : "?";
            int seen = 0;  /* added up with an earlier one of the same name on this core */
            for (unsigned j = 0; j < i && !seen; j++)
                seen = t[j].core == core && !strcmp(t[j].name ? t[j].name : "?", nm);
            if (seen) continue;
            unsigned cnt = 0, ok = 0;
            double ms = 0;
            for (unsigned j = i; j < n; j++)
                if (t[j].core == core && !strcmp(t[j].name ? t[j].name : "?", nm)) {
                    cnt++;
                    if (t[j].ok) { ok++; ms += t[j].ms; }
                }
            if (first) PUT("%score %d ", first_core ? "" : "; ", core);
            else PUT(", ");
            first = first_core = 0;
            PUT("%s", nm);
            if (cnt > 1) PUT(" (%u)", cnt);
            if (ok) PUT(" %.1f", ms / frames);
            else PUT(" n/a");
        }
    }
#undef PUT
}
