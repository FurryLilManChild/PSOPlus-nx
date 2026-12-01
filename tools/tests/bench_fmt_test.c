/* Host test of runtime/src/bench_fmt.c, the graphics benchmark's recording format: the header and records written and
 * read back (from a file and from memory), the RAM changes (runs, merging, the shadow copy kept equal) applied to a
 * copy, the GX_HOST_MEM block layout, and a whole synthetic recording replayed the way bench.c does it (RAM changes
 * before each frame, memory blocks inline in the stream) giving the recorded RAM at every frame boundary.
 * Prints RESULT: PASS or RESULT: FAIL. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bench_fmt.h"

static int g_fail, g_checks;
#define CHECK(cond, ...) do { g_checks++; if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint32_t g_rng = 12345;
static uint32_t rnd(void) { g_rng = g_rng * 1103515245u + 12345u; return g_rng >> 8; }

static void test_header_records(void) {
    FILE* f = tmpfile();
    CHECK(f != NULL, "tmpfile");
    if (!f) return;
    BenchHeader h;
    memset(&h, 0, sizeof h);
    memcpy(h.magic, BENCH_MAGIC, 8);
    h.version = BENCH_VERSION;
    h.header_bytes = BENCH_HEADER_BYTES;
    snprintf(h.build, sizeof h.build, "abc1234");
    h.frames = 0;
    h.ram_size = 4096;
    h.gp_state_size = 100;
    h.tmem_size = 64;
    h.frames_offset = BENCH_HEADER_BYTES;
    CHECK(bench_write_header(f, &h) == 0, "header written");
    CHECK(ftell(f) == BENCH_HEADER_BYTES, "header is %u bytes (%ld)", BENCH_HEADER_BYTES, ftell(f));
    uint8_t pay[13];
    for (int i = 0; i < 13; i++) pay[i] = (uint8_t)(i * 7 + 1);
    CHECK(bench_write_record(f, BENCH_REC_RAM, NULL, 0) == 0, "empty record");
    CHECK(bench_write_record(f, BENCH_REC_STREAM, pay, 13) == 0, "13-byte record");
    uint32_t fr = 7;
    CHECK(bench_write_record(f, BENCH_REC_FRAME, &fr, 4) == 0, "frame record");
    long end = ftell(f);
    CHECK(end == BENCH_HEADER_BYTES + 8 + (8 + 16) + (8 + 4), "records padded to 4 (%ld)", end);
    /* the header finished afterwards, as bench.c does */
    h.frames = 1;
    h.flags = BENCH_FLAG_COMPLETE;
    fseek(f, 0, SEEK_SET);
    CHECK(bench_write_header(f, &h) == 0, "header rewritten");
    fseek(f, 0, SEEK_SET);
    BenchHeader r;
    CHECK(bench_read_header(f, &r) == 0, "header read");
    CHECK(r.frames == 1 && r.flags == BENCH_FLAG_COMPLETE && r.ram_size == 4096 && !strcmp(r.build, "abc1234"), "header fields");
    BenchBuf b = {0};
    int type;
    uint32_t n;
    CHECK(bench_read_record(f, &type, &b, &n) == 0 && type == BENCH_REC_RAM && n == 0, "record 1");
    CHECK(bench_read_record(f, &type, &b, &n) == 0 && type == BENCH_REC_STREAM && n == 13 && !memcmp(b.p, pay, 13), "record 2");
    CHECK(bench_read_record(f, &type, &b, &n) == 0 && type == BENCH_REC_FRAME && n == 4 && !memcmp(b.p, &fr, 4), "record 3");
    CHECK(bench_read_record(f, &type, &b, &n) == 1, "end of file");
    /* the same records from memory */
    fseek(f, BENCH_HEADER_BYTES, SEEK_SET);
    size_t len = (size_t)(end - BENCH_HEADER_BYTES);
    uint8_t* mem = malloc(len);
    CHECK(fread(mem, 1, len, f) == len, "read back");
    size_t pos = 0, whole;
    const uint8_t* p;
    CHECK(!bench_parse_record(mem + pos, len - pos, &type, &p, &n, &whole) && type == BENCH_REC_RAM && n == 0 && whole == 8, "m1");
    pos += whole;
    CHECK(!bench_parse_record(mem + pos, len - pos, &type, &p, &n, &whole) && type == BENCH_REC_STREAM && n == 13 && whole == 24 &&
          !memcmp(p, pay, 13), "m2");
    pos += whole;
    CHECK(!bench_parse_record(mem + pos, len - pos, &type, &p, &n, &whole) && type == BENCH_REC_FRAME && whole == 12, "m3");
    pos += whole;
    CHECK(pos == len, "all consumed");
    CHECK(bench_parse_record(mem, 20, &type, &p, &n, &whole) == 0, "first fits in 20");
    CHECK(bench_parse_record(mem + 8, 20, &type, &p, &n, &whole) == -1, "a cut record is refused");
    free(mem);
    /* not a recording / another version */
    fseek(f, 0, SEEK_SET);
    BenchHeader bad = h;
    bad.magic[0] = 'X';
    bench_write_header(f, &bad);
    fseek(f, 0, SEEK_SET);
    CHECK(bench_read_header(f, &r) == -2, "bad magic");
    fseek(f, 0, SEEK_SET);
    bad = h;
    bad.version = 99;
    bench_write_header(f, &bad);
    fseek(f, 0, SEEK_SET);
    CHECK(bench_read_header(f, &r) == -3, "other version");
    bench_buf_free(&b);
    fclose(f);
}

static void test_diff(void) {
    const size_t size = 1 << 20;
    uint8_t* cur = malloc(size);
    uint8_t* shadow = malloc(size);
    uint8_t* replay = malloc(size);
    for (size_t i = 0; i < size; i++) cur[i] = (uint8_t)rnd();
    memcpy(shadow, cur, size);
    memcpy(replay, cur, size);
    BenchBuf out = {0};
    CHECK(bench_ram_diff(cur, shadow, size, 64, &out) == 0 && out.len == 0, "no change: no runs");
    /* two changes 40 bytes apart: one run; one far away: another; one in the last word */
    cur[1000] ^= 1;
    cur[1040] ^= 1;
    cur[500000] ^= 0xFF;
    cur[size - 1] ^= 0x80;
    long runs = bench_ram_diff(cur, shadow, size, 64, &out);
    CHECK(runs == 3, "three runs (%ld)", runs);
    CHECK(!memcmp(cur, shadow, size), "the shadow follows");
    /* the first run: 8-byte words 1000..1047 -> [1000 & ~7, 1048) */
    uint32_t a, l;
    memcpy(&a, out.p, 4);
    memcpy(&l, out.p + 4, 4);
    CHECK(a == 1000 && l == 48, "first run %u+%u", a, l);
    CHECK(bench_ram_apply(replay, size, out.p, (uint32_t)out.len) == 0, "applied");
    CHECK(!memcmp(cur, replay, size), "the replay copy matches");
    /* a gap of exactly 64 equal bytes is not merged, 56 is */
    out.len = 0;
    cur[2000] ^= 1;  /* word 2000 */
    cur[2072] ^= 1;  /* word 2072: 64 bytes after the end of word 2000's (2008) */
    CHECK(bench_ram_diff(cur, shadow, size, 64, &out) == 2, "gap of 64 bytes: two runs");
    out.len = 0;
    cur[3000] ^= 1;
    cur[3064] ^= 1;  /* word 3064 starts 56 bytes after 3008 */
    CHECK(bench_ram_diff(cur, shadow, size, 64, &out) == 1, "gap of 56 bytes: one run");
    /* many random changes: still exact */
    memcpy(replay, shadow, size);
    out.len = 0;
    for (int k = 0; k < 5000; k++) cur[rnd() % size] = (uint8_t)rnd();
    runs = bench_ram_diff(cur, shadow, size, 64, &out);
    CHECK(runs > 0, "random runs (%ld)", runs);
    CHECK(bench_ram_apply(replay, size, out.p, (uint32_t)out.len) == 0 && !memcmp(cur, replay, size), "random: exact");
    /* malformed payloads are refused */
    uint8_t badrun[12] = {0};
    uint32_t big = (uint32_t)size;
    memcpy(badrun, &big, 4);  /* address at the end, length 0: fine */
    CHECK(bench_ram_apply(replay, size, badrun, 8) == 0, "zero run at the end");
    uint32_t len4 = 4;
    memcpy(badrun + 4, &len4, 4);
    CHECK(bench_ram_apply(replay, size, badrun, 12) == -1, "run past the end refused");
    CHECK(bench_ram_apply(replay, size, badrun, 5) == -1, "cut run refused");
    bench_buf_free(&out);
    free(cur);
    free(shadow);
    free(replay);
}

static uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

static void test_mem_block(void) {
    BenchBuf b = {0};
    uint8_t d[5] = {1, 2, 3, 4, 5};
    CHECK(bench_mem_block(&b, 0x00123456, d, 5) == 0, "block");
    CHECK(b.len == GX_HOST_MEM_HEAD + 5 && b.p[0] == GX_HOST_MEM && be32(b.p + 1) == 0x00123456 && be32(b.p + 5) == 5 &&
          !memcmp(b.p + 9, d, 5), "layout: C3, address, length (big-endian), bytes");
    bench_buf_free(&b);
}

/* A synthetic recording, made as bench.c makes one, replayed as bench.c replays it: at each frame boundary the
 * replay's RAM must equal what the recorder saw, and every memory read inline must find the bytes the recorder saw. */
static void test_record_replay(void) {
    const size_t size = 256 * 1024;
    uint8_t* game = malloc(size);    /* the game's RAM, changing */
    uint8_t* shadow = malloc(size);  /* the recorder's copy */
    uint8_t* replay = malloc(size);
    for (size_t i = 0; i < size; i++) game[i] = (uint8_t)rnd();
    memcpy(shadow, game, size);
    uint8_t* start = malloc(size);
    memcpy(start, shadow, size);
    FILE* f = tmpfile();
    enum { FRAMES = 12, READS = 20 };
    /* what the GP read during each frame, as the recorder saw it */
    static uint32_t ra[FRAMES][READS], rn[FRAMES][READS];
    static uint8_t rd[FRAMES][READS][64];
    BenchBuf ram = {0}, stream = {0};
    for (int fr = 0; fr < FRAMES; fr++) {
        ram.len = 0;
        if (fr) bench_ram_diff(game, shadow, size, 64, &ram);
        bench_write_record(f, BENCH_REC_RAM, ram.p, (uint32_t)ram.len);
        stream.len = 0;
        for (int k = 0; k < READS; k++) {
            /* the game changes memory during the frame (a display list rewritten), then the GP reads some */
            if (rnd() % 3 == 0) game[rnd() % size] = (uint8_t)rnd();
            uint32_t a = (rnd() % (uint32_t)(size - 64)) & ~3u, n = 4 + rnd() % 60;
            if (k == 5) game[a] ^= 0x55;  /* surely different from the shadow */
            ra[fr][k] = a;
            rn[fr][k] = n;
            memcpy(rd[fr][k], game + a, n);
            if (memcmp(shadow + a, game + a, n)) {
                memcpy(shadow + a, game + a, n);
                bench_mem_block(&stream, a, shadow + a, n);
            }
            uint8_t cmd[5] = {0x61, (uint8_t)fr, (uint8_t)k, 0, 0};  /* the command that read it */
            bench_buf_put(&stream, cmd, 5);
        }
        bench_write_record(f, BENCH_REC_STREAM, stream.p, (uint32_t)stream.len);
        uint32_t frn = (uint32_t)fr;
        bench_write_record(f, BENCH_REC_FRAME, &frn, 4);
        for (int k = 0; k < 200; k++) game[rnd() % size] = (uint8_t)rnd();  /* between frames */
    }
    uint32_t nf = FRAMES;
    bench_write_record(f, BENCH_REC_END, &nf, 4);
    /* replay, twice (passes start from the same state) */
    for (int pass = 0; pass < 2; pass++) {
        memcpy(replay, start, size);
        fseek(f, 0, SEEK_SET);
        BenchBuf b = {0};
        int type, fr = 0, k = 0, ok = 1;
        uint32_t n;
        while (bench_read_record(f, &type, &b, &n) == 0 && type != BENCH_REC_END) {
            if (type == BENCH_REC_RAM) {
                if (bench_ram_apply(replay, size, b.p, n)) ok = 0;
                k = 0;
            } else if (type == BENCH_REC_STREAM) {
                for (size_t i = 0; i < n;) {  /* a tiny parser: memory blocks and 5-byte commands */
                    if (b.p[i] == GX_HOST_MEM) {
                        uint32_t a = be32(b.p + i + 1), m = be32(b.p + i + 5);
                        memcpy(replay + a, b.p + i + 9, m);
                        i += 9 + m;
                    } else {
                        if (fr < FRAMES && k < READS && memcmp(replay + ra[fr][k], rd[fr][k], rn[fr][k])) ok = 0;
                        k++;
                        i += 5;
                    }
                }
            } else if (type == BENCH_REC_FRAME) {
                fr++;
            }
        }
        CHECK(ok, "pass %d: every read found the recorded bytes", pass + 1);
        CHECK(fr == FRAMES, "pass %d: %d frames", pass + 1, fr);
        CHECK(!memcmp(replay, shadow, size), "pass %d: the replay's RAM is the recorder's shadow at the end", pass + 1);
        bench_buf_free(&b);
    }
    bench_buf_free(&ram);
    bench_buf_free(&stream);
    fclose(f);
    free(game);
    free(shadow);
    free(replay);
    free(start);
}

int main(void) {
    test_header_records();
    test_diff();
    test_mem_block();
    test_record_replay();
    printf("%d checks, %d failed\nRESULT: %s\n", g_checks, g_fail, g_fail ? "FAIL" : "PASS");
    return g_fail != 0;
}
