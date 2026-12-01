/* Host test of runtime/src/perf_diag.c: the slow-second classification, the log line cap, the numbered log
 * sets (names, next number, what is deleted), the profiler's counting table and its top list, the area names
 * and the vertex format text. Prints RESULT: PASS or RESULT: FAIL. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "perf_diag.h"

static int g_fail, g_checks;
#define CHECK(cond, ...) do { g_checks++; if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

#define SEC 1000000000ull

static void test_slow(void) {
    SlowState s;
    memset(&s, 0, sizeof s);
    unsigned ev;
    /* 30 fps: normal */
    CHECK(slow_second(&s, 30, SEC, 0, 1, &ev) == SEC_NORMAL && ev == 0, "30 fps normal");
    /* 28 exactly is not slow (below 28 is) */
    CHECK(slow_second(&s, 28, SEC, 0, 2, &ev) == SEC_NORMAL, "28 fps normal");
    /* 27.9 fps: 279 frames in 10 s worth of ns -> per second 27 frames in 1 s */
    CHECK(slow_second(&s, 27, SEC, 0, 3, &ev) == SEC_SLOW && ev == EV_STRETCH_BEGIN, "27 slow, begin");
    CHECK(s.in_stretch && s.stretch_no == 1, "in stretch 1");
    /* the same frames over a longer second: 28 in 1.05 s = 26.7 fps, slow */
    CHECK(slow_second(&s, 28, 1050000000ull, 0, 4, &ev) == SEC_SLOW && ev == 0, "28 in 1.05 s slow");
    /* 29 in 1.0 s after a slow second: recovery */
    CHECK(slow_second(&s, 29, SEC, 0, 5, &ev) == SEC_RECOVERY && ev == 0, "recovery");
    CHECK(slow_second(&s, 30, SEC, 0, 6, &ev) == SEC_NORMAL && ev == 0, "normal 2");
    CHECK(slow_second(&s, 30, SEC, 0, 7, &ev) == SEC_NORMAL && ev == EV_STRETCH_END, "end after 3 normal");
    CHECK(!s.in_stretch && s.stretch_secs == 2, "stretch had 2 slow seconds (%u)", s.stretch_secs);
    CHECK(s.stretch_fps_min > 26.6 && s.stretch_fps_min < 26.7, "min fps %.2f", s.stretch_fps_min);
    /* a slow second inside the end window restarts the count */
    CHECK(slow_second(&s, 10, SEC, 0, 8, &ev) == SEC_SLOW && ev == EV_STRETCH_BEGIN && s.stretch_no == 2, "stretch 2");
    CHECK(slow_second(&s, 30, SEC, 0, 9, &ev) == SEC_RECOVERY, "rec");
    CHECK(slow_second(&s, 30, SEC, 0, 10, &ev) == SEC_NORMAL && ev == 0, "n1");
    CHECK(slow_second(&s, 20, SEC, 0, 11, &ev) == SEC_SLOW && ev == 0, "slow again in the same stretch");
    CHECK(s.stretch_no == 2 && s.stretch_secs == 2, "still stretch 2 with 2 seconds");
    /* skipped seconds (paused, unfocused, a long second) are neither, and count towards the end */
    CHECK(slow_second(&s, 0, SEC, 1, 12, &ev) == SEC_SKIP && ev == 0, "skip (paused)");
    CHECK(slow_second(&s, 0, 2 * SEC, 0, 13, &ev) == SEC_SKIP && ev == 0, "skip (2 s second)");
    CHECK(slow_second(&s, 0, 0, 0, 14, &ev) == SEC_SKIP && ev == EV_STRETCH_END, "skip (0 ns), stretch ends");
    /* the last measured second (11) was slow: the first measured one after the skips is its recovery */
    CHECK(slow_second(&s, 30, SEC, 0, 15, &ev) == SEC_RECOVERY, "recovery kept across skipped seconds");
    CHECK(slow_second(&s, 30, SEC, 0, 15.5, &ev) == SEC_NORMAL, "then normal");
    CHECK(s.slow_total == 4 && s.skip_total == 3, "totals slow %llu skip %llu", s.slow_total, s.skip_total);
    /* a slow second then a skip: the skip is not the recovery, the next measured second is */
    CHECK(slow_second(&s, 5, SEC, 0, 16, &ev) == SEC_SLOW, "slow");
    CHECK(slow_second(&s, 5, SEC, 1, 17, &ev) == SEC_SKIP, "skip after slow");
    CHECK(slow_second(&s, 30, SEC, 0, 18, &ev) == SEC_RECOVERY, "recovery after the skip");
    CHECK(slow_second(&s, 30, SEC, 0, 19, &ev) == SEC_NORMAL, "normal");
    /* a skip after a normal second does not make the next one a recovery */
    CHECK(slow_second(&s, 30, SEC, 1, 20, &ev) == SEC_SKIP && slow_second(&s, 30, SEC, 0, 21, &ev) == SEC_NORMAL,
          "normal, skip, normal");
}

static void test_cap(void) {
    LineCap c = {3, 0, 0};
    int w = 0;
    for (int i = 0; i < 10; i++) w += line_cap_take(&c);
    CHECK(w == 3 && c.written == 3 && c.suppressed == 7, "cap 3 of 10");
}

static void test_slow_lines(void) {
    SlowLineCap c;
    memset(&c, 0, sizeof c);
    c.full = 300; c.every = 5; c.hard = 2000;
    int note, notes = 0, w = 0;
    /* 300 slow seconds: all written */
    for (int i = 0; i < 300; i++) { w += slow_line_take(&c, SEC_SLOW, &note); notes += note; }
    CHECK(w == 300 && notes == 0 && c.written == 300, "first 300 written (%d)", w);
    /* the next 100: every 5th (20), the notice once, at the first held back */
    int first_note_at = -1;
    w = 0;
    for (int i = 0; i < 100; i++) {
        int t = slow_line_take(&c, SEC_SLOW, &note);
        w += t;
        if (note) { notes++; if (first_note_at < 0) first_note_at = i; }
    }
    CHECK(w == 20 && notes == 1 && first_note_at == 0, "every 5th after 300: %d written, %d notes at %d", w, notes, first_note_at);
    CHECK(c.suppressed == 80, "80 held back (%u)", c.suppressed);
    /* a recovery line follows only a written slow line */
    c.slow_seen_after = 0;
    slow_line_take(&c, SEC_SLOW, &note);  /* 1st after reset: held back */
    CHECK(!slow_line_take(&c, SEC_RECOVERY, &note), "recovery after a held-back slow line: held back");
    for (int i = 0; i < 4; i++) slow_line_take(&c, SEC_SLOW, &note);  /* the 5th is written */
    CHECK(c.last_slow_written && slow_line_take(&c, SEC_RECOVERY, &note), "recovery after a written slow line");
    /* the hard cap */
    SlowLineCap h;
    memset(&h, 0, sizeof h);
    h.full = 10; h.every = 1; h.hard = 15;
    w = 0;
    for (int i = 0; i < 100; i++) w += slow_line_take(&h, SEC_SLOW, &note);
    CHECK(w == 15 && h.suppressed == 85, "hard cap 15 (%d)", w);
    /* before the threshold, recovery lines are always written */
    SlowLineCap r;
    memset(&r, 0, sizeof r);
    r.full = 300; r.every = 5; r.hard = 2000;
    CHECK(slow_line_take(&r, SEC_SLOW, &note) && slow_line_take(&r, SEC_RECOVERY, &note), "slow + recovery early");
}

static void test_logset(void) {
    unsigned n;
    CHECK(logset_parse_name("psoplus-001.log", &n) && n == 1, "001.log");
    CHECK(logset_parse_name("psoplus-042.err.log", &n) && n == 42, "042.err.log");
    CHECK(logset_parse_name("psoplus-1234.log", &n) && n == 1234, "1234 (past 999)");
    CHECK(!logset_parse_name("psoplus.log", &n), "psoplus.log is not a set");
    CHECK(!logset_parse_name("psoplus.prev.log", &n), "prev");
    CHECK(!logset_parse_name("psoplus-.log", &n), "no digits");
    CHECK(!logset_parse_name("psoplus-001.txt", &n), "txt");
    CHECK(!logset_parse_name("psoplus-001.log.bak", &n), "bak");
    CHECK(!logset_parse_name("psoplus-1234567890.log", &n), "too long");
    CHECK(!logset_parse_name("xpsoplus-001.log", &n), "prefix");

    unsigned del[64];
    size_t nd;
    /* empty folder: 1, nothing deleted */
    CHECK(logset_plan(NULL, 0, 10, del, 64, &nd) == 1 && nd == 0, "empty");
    /* 1..9 present (both files each): next 10, nothing deleted (10 kept with the new one) */
    unsigned nine[18];
    for (int i = 0; i < 9; i++) nine[2 * i] = nine[2 * i + 1] = (unsigned)(i + 1);
    CHECK(logset_plan(nine, 18, 10, del, 64, &nd) == 10 && nd == 0, "9 present: next 10, none deleted (nd %zu)", nd);
    /* 1..10 present: next 11, delete 1 */
    unsigned ten[10];
    for (int i = 0; i < 10; i++) ten[i] = (unsigned)(10 - i);  /* any order */
    CHECK(logset_plan(ten, 10, 10, del, 64, &nd) == 11 && nd == 1 && del[0] == 1, "10 present: delete 1");
    /* gaps and a lone err log: 3, 7, 7, 20, 21 -> next 22, keep 13..22: delete 3 and 7 once each */
    unsigned gaps[] = {7, 3, 20, 7, 21};
    CHECK(logset_plan(gaps, 5, 10, del, 64, &nd) == 22 && nd == 2 && del[0] == 3 && del[1] == 7, "gaps: %zu", nd);
    /* many old sets (a crash loop): 1..40 -> next 41, delete 1..31 */
    unsigned many[40];
    for (int i = 0; i < 40; i++) many[i] = (unsigned)(i + 1);
    unsigned nx = logset_plan(many, 40, 10, del, 64, &nd);
    int ok = nx == 41 && nd == 31;
    for (size_t i = 0; ok && i < nd; i++) ok = del[i] == i + 1;
    CHECK(ok, "40 present: next %u, %zu deleted", nx, nd);
    /* max_del bounds the list */
    logset_plan(many, 40, 10, del, 5, &nd);
    CHECK(nd == 5 && del[4] == 5, "max_del 5");
    /* keep 1: only the new set stays */
    CHECK(logset_plan(gaps, 5, 1, del, 64, &nd) == 22 && nd == 4, "keep 1: delete all 4 numbers (%zu)", nd);
}

static void test_prof(void) {
    static ProfEntry a_s[1024], b_s[1024], scratch[1024];
    ProfTable a, b;
    prof_table_init(&a, a_s, 1024);
    prof_table_init(&b, b_s, 1024);
    /* fn 100 from two callers (60 + 30), fn 200 from one (50), fn 300 (5) */
    for (int i = 0; i < 60; i++) prof_table_add(&a, 100, 1, 1);
    for (int i = 0; i < 30; i++) prof_table_add(&a, 100, 2, 1);
    prof_table_add(&b, 200, 7, 50);
    prof_table_add(&b, 300, 8, 5);
    prof_table_merge(&a, &b);
    CHECK(a.total == 145, "total %llu", (unsigned long long)a.total);
    ProfTop top[5];
    unsigned n = prof_table_top(&a, top, 5, scratch);
    CHECK(n == 3, "3 functions (%u)", n);
    CHECK(top[0].fn == 100 && top[0].count == 90 && top[0].lr == 1 && top[0].lr_count == 60, "top 100 from 1");
    CHECK(top[1].fn == 200 && top[1].count == 50 && top[1].lr == 7, "second 200");
    CHECK(top[2].fn == 300 && top[2].count == 5, "third 300");
    /* fill past the table: refused keys are counted as lost, still in the total */
    static ProfEntry s_s[64];
    ProfTable s;
    prof_table_init(&s, s_s, 64);
    for (uint32_t i = 0; i < 200; i++) prof_table_add(&s, 0x80000000u + i * 4, 0, 1);
    CHECK(s.total == 200 && s.lost > 0 && s.used <= 56, "full table: used %u lost %llu", s.used, (unsigned long long)s.lost);
    prof_table_clear(&s);
    CHECK(s.total == 0 && s.used == 0, "clear");
}

static void test_names(void) {
    CHECK(!strcmp(pso_area_name(0x20), "Barba Ray") && pso_area_is_boss(0x20), "Barba Ray");
    CHECK(!strcmp(pso_area_name(0x21), "Gol Dragon") && pso_area_is_boss(0x21), "Gol Dragon");
    CHECK(!strcmp(pso_area_name(0x1E), "Gal Gryphon") && pso_area_is_boss(0x1E), "Gal Gryphon");
    CHECK(!strcmp(pso_area_name(0x1F), "Olga Flow") && pso_area_is_boss(0x1F), "Olga Flow");
    CHECK(!strcmp(pso_area_episode(0x20), "Episode II") && !strcmp(pso_area_episode(0x0B), "Episode I"), "episodes");
    CHECK(!pso_area_is_boss(0x18) && !pso_area_is_boss(0x0F), "not bosses");
    CHECK(!strcmp(pso_area_name(0x24), "") && !strcmp(pso_area_episode(0x99), ""), "unknown");
    /* position index16 f32 xyz, colour direct rgba8, tex0 index16 s16 st (VCD lo: pos 3 << 9, c0 1 << 13; hi: t0 3) */
    VtxFmtTotals f = {(3u << 9) | (1u << 13), 3u, 1u | (4u << 1) | (5u << 14) | (1u << 21) | (3u << 22), 0, 0, 7, 0, 0, 0, 0, 0};
    char s[256];
    vtxfmt_describe(&f, s, sizeof s);
    CHECK(strstr(s, "7B:") && strstr(s, "pos i16 f32x3") && strstr(s, "c0 d 8888") && strstr(s, "t0 i16 s16x2") &&
              !strstr(s, "nrm"), "describe: %s", s);
    char tiny[8];
    vtxfmt_describe(&f, tiny, sizeof tiny);
    CHECK(strlen(tiny) < sizeof tiny, "truncated safely");
    /* the timing text: 40500 ticks = 1 ms of decode over 1000 vertices = 1000 ns/vertex; 4050 ticks = 0.1 ms of
     * setup over 10 draws = 10 us/draw */
    vtxfmt_timing(40500, 4050, 1000, 10, 0, s, sizeof s);
    CHECK(strstr(s, "1.1 ms (decode 1.0, setup 0.1)") && strstr(s, "1000 vertices in 10 draws") &&
              strstr(s, "decode 1000 ns/vertex") && strstr(s, "setup 10.00 us/draw") && strstr(s, "common layout"), "timing: %s", s);
    vtxfmt_timing(0, 0, 0, 0, 1, s, sizeof s);
    CHECK(strstr(s, "decode 0 ns/vertex") && strstr(s, "full layout"), "timing, nothing counted: %s", s);
}

static void test_thread_cpu(void) {
    char out[512];
    /* 30 frames: ms in the second / 30 */
    ThreadCpu t[] = {{"GP", 2, 903, 1},     {"render", 1, 426, 1}, {"guest", 0, 6, 1}, {"helper", 1, 183, 1},
                     {"guest", 0, 6, 1},    {"vi", 2, 3, 1},       {"game", 0, 900, 1}, {"ai", 2, 0, 0},
                     {NULL, 3, 30, 1}};
    thread_cpu_text(t, 9, 30, out, sizeof out);
    CHECK(!strcmp(out, "core 0 guest (2) 0.4, game 30.0; core 1 render 14.2, helper 6.1; core 2 GP 30.1, vi 0.1, ai n/a; core 3 ? 1.0"),
          "thread line: %s", out);
    thread_cpu_text(t, 0, 30, out, sizeof out);
    CHECK(out[0] == 0, "no threads: empty");
    thread_cpu_text(t, 1, 0, out, sizeof out);
    CHECK(!strcmp(out, "core 2 GP 903.0"), "no frames: per second (%s)", out);
    char small[12];
    thread_cpu_text(t, 9, 30, small, sizeof small);
    CHECK(strlen(small) == 11, "cut to the buffer (%s)", small);
}

int main(void) {
    test_thread_cpu();
    test_slow();
    test_cap();
    test_slow_lines();
    test_logset();
    test_prof();
    test_names();
    printf("%d checks, %d failed\nRESULT: %s\n", g_checks, g_fail, g_fail ? "FAIL" : "PASS");
    return g_fail != 0;
}
