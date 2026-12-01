/* The graphics benchmark (bench.c): record 120 frames of the GP's input from a real session, then replay them with
 * no game running and time the GP thread, the render thread and the GPU on exactly the same work each pass. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BENCH_FRAMES 120

/* the port menu (render thread) */
void bench_request_record(void);              /* record from the GP thread's next frame on */
int bench_record_state(unsigned* frames);     /* 0 idle, 1 asked (waits for the next frame), 2 recording (*frames so far) */
/* the recording on the card: 1 and "312 MB, recorded 2026-12-01 14:03" in out, or 0 when there is none */
int bench_recording_info(char* out, size_t n);
int bench_schedule_run(void);                 /* writes the marker for the next start; 0 ok, -1 it could not */
int bench_replay_mode(void);                  /* 1 in replay mode (no game) */

/* start-up (main.c): 1 when the marker was there (it is removed): run the replay instead of the game */
int bench_replay_requested(void);
void bench_replay_start(void);               /* the replay thread (core 0); it leaves the program when done */

#ifdef __cplusplus
}
#endif
