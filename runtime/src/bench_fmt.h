/* The graphics benchmark's recording format (bench.c): the pure parts, kept apart so a host test
 * (tools/tests/bench_fmt_test.c) can run them. Little-endian, as the Switch and the PCs that build the port.
 *
 *   header      BenchHeader (BENCH_HEADER_BYTES)
 *   GP state    gp_state_size bytes (bench.c BenchGpState: GxState, then the 16:9 placement state of the GP side)
 *   TMEM        tmem_size bytes (gx_texture.c)
 *   RAM         ram_size bytes: all of guest RAM at the start
 *   records     from frames_offset to the end, each: u8 type, 3 zero bytes, u32 payload length, the payload, zero
 *               bytes to a multiple of 4. Per frame, in order:
 *       'R'  the RAM changes to apply before the frame: runs of (u32 address, u32 length, the bytes, zero bytes to a
 *            multiple of 4); frame 0's is empty
 *       'S'  the frame's immediate GX stream, as the GP thread's parser consumed it at depth 0 (one or more S records),
 *            our own commands included (GX_HOST_PICTURE 0xC1, GX_HOST_MARK 0xC2) and, inline where the GP read it, the
 *            memory it read (display lists, indexed XF loads, TLUT loads) as GX_HOST_MEM blocks (below) whenever
 *            the replay's RAM would not already hold those bytes
 *       'F'  the frame ends (u32 frame number)
 *     and at the end 'E' (u32 frames).
 *   GX_HOST_MEM (0xC3, not a GX opcode; only ever produced by the recorder and read by a replay): 0xC3, u32 address
 *   and u32 length big-endian (as the GX stream's own words), then the bytes; the replay's parser copies them into
 *   guest RAM at that address before it goes on. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BENCH_MAGIC "PSOBENCH"
#define BENCH_VERSION 1u
#define BENCH_HEADER_BYTES 128u
#define GX_HOST_MEM 0xC3
#define GX_HOST_MEM_HEAD 9u   /* opcode, address, length */

enum { BENCH_REC_RAM = 'R', BENCH_REC_STREAM = 'S', BENCH_REC_FRAME = 'F', BENCH_REC_END = 'E' };
enum { BENCH_FLAG_COMPLETE = 1 };  /* the file was finished (header written at the end) */

typedef struct BenchHeader {
    char magic[8];
    uint32_t version, header_bytes;
    char build[48];          /* g_build_version of the program that recorded it */
    uint32_t frames;         /* frames recorded */
    uint32_t flags;          /* BENCH_FLAG_* */
    uint32_t ram_size, gp_state_size, tmem_size;
    float wide_k;            /* the picture settings when recorded: the EFB width factor (1 = 4:3) */
    uint64_t frames_offset;  /* where the records start */
    uint64_t record_ticks;   /* how long recording took (40.5 MHz ticks) */
    float internal_scale;    /* ... and the internal resolution (1, 1.25, 1.5, 2) */
    uint8_t reserved[12];
} BenchHeader;

/* a growable byte buffer */
typedef struct BenchBuf {
    uint8_t* p;
    size_t len, cap;
} BenchBuf;
int bench_buf_put(BenchBuf* b, const void* p, size_t n);  /* 0, or -1 out of memory */
void bench_buf_free(BenchBuf* b);

/* header: write (BENCH_HEADER_BYTES, zero padded) and read (checks the magic, the version and the header size) */
int bench_write_header(FILE* f, const BenchHeader* h);
int bench_read_header(FILE* f, BenchHeader* h);  /* 0 ok; -1 read error; -2 not a recording; -3 another version */

/* one record (type, payload) */
int bench_write_record(FILE* f, int type, const void* p, uint32_t n);
/* the record at p (avail bytes): its type, payload and the bytes it takes in all; 0 ok, -1 cut short */
int bench_parse_record(const uint8_t* p, size_t avail, int* type, const uint8_t** payload, uint32_t* n, size_t* whole);
/* the next record from f into buf (grown); 0 ok, 1 end of file, -1 error */
int bench_read_record(FILE* f, int* type, BenchBuf* buf, uint32_t* n);

/* RAM changes: compare cur against shadow (size bytes, a multiple of 8) and add every changed run to out as
 * (address, length, bytes) entries, runs closer than `gap` bytes merged; shadow is updated to cur for those runs and the
 * bytes written are the shadow's (cur may change while this runs). Returns the runs, or -1 out of memory. */
long bench_ram_diff(const uint8_t* cur, uint8_t* shadow, size_t size, size_t gap, BenchBuf* out);
/* apply a RAM record's payload to ram (size bytes); 0, or -1 malformed (nothing past the first bad run is applied) */
int bench_ram_apply(uint8_t* ram, size_t size, const uint8_t* payload, uint32_t n);

/* a GX_HOST_MEM block for (addr, data, n) appended to out; 0 or -1 */
int bench_mem_block(BenchBuf* out, uint32_t addr, const void* data, uint32_t n);

#ifdef __cplusplus
}
#endif
