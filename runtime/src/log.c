/* Logging to stderr (on the Switch a file on the SD card, fully buffered: platform_switch.c).
 * The buffer is flushed at most once a second, on fatal errors and at exit: flushing every line
 * to the SD card made bursts of log lines (a save logged per card command) freeze the game. */
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "runtime.h"

#ifdef __ANDROID__
#include <android/log.h>
#endif

/* Switch (platform_switch.c): the session log is the numbered logs/psoplus-NNN.log (stderr); psoplus.log is a
 * copy written with it (the name testers know), flushed together; psoplus-NNN.err.log gets a fatal error's
 * message (and anything written to stdout). NULL elsewhere. */
FILE* g_log_mirror;
FILE* g_log_err;

void rt_log_flush(void) {
    fflush(stderr);
    if (g_log_mirror) fflush(g_log_mirror);
}

void rt_log(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    if (g_log_mirror) {
        char buf[2048];
        va_list ap2;
        va_copy(ap2, ap);
        vsnprintf(buf, sizeof buf, fmt, ap2);  /* the copy holds up to 2047 characters of a line */
        va_end(ap2);
        flockfile(g_log_mirror);  /* text and newline as one: lines from other threads cannot land between */
        fputs(buf, g_log_mirror);
        fputc('\n', g_log_mirror);
        funlockfile(g_log_mirror);
    }
#ifdef __ANDROID__
    {   /* also to logcat (tag "psoplus"): adb logcat follows the game live */
        char buf[1024];
        va_list ap2;
        va_copy(ap2, ap);
        vsnprintf(buf, sizeof buf, fmt, ap2);
        va_end(ap2);
        __android_log_write(ANDROID_LOG_INFO, "psoplus", buf);
    }
#elif defined(SR_IOS)
    {   /* stderr is the log file in Documents (platform_host.c); stdout reaches the Mac live
         * (tools/ios_run.py run: devicectl --console); flushed with the log below */
        va_list ap2;
        va_copy(ap2, ap);
        vfprintf(stdout, fmt, ap2);
        va_end(ap2);
        fputc('\n', stdout);
    }
#endif
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    static _Atomic uint64_t last;
    static int sync = -1;  /* SR_LOGSYNC: flush every line (finding where a hang stops) */
    if (sync < 0) sync = getenv("SR_LOGSYNC") != NULL;
    /* host time: the guest time base stands still while the game is paused, and the log must still reach the
     * card then */
    uint64_t now = platform_now_ns();
    if (sync || now - atomic_load(&last) >= 1000000000ull) {
        atomic_store(&last, now);
        rt_log_flush();
#ifdef SR_IOS
        fflush(stdout);
#endif
    }
}

_Noreturn void rt_fatal(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
#ifdef __ANDROID__
    {
        char buf[1024];
        va_list ap2;
        va_copy(ap2, ap);
        vsnprintf(buf, sizeof buf, fmt, ap2);
        va_end(ap2);
        __android_log_print(ANDROID_LOG_FATAL, "psoplus", "FATAL: %s", buf);
    }
#endif
#ifdef SR_IOS
    {
        va_list ap2;
        va_copy(ap2, ap);
        fputs("FATAL: ", stdout);
        vfprintf(stdout, fmt, ap2);
        va_end(ap2);
        fputc('\n', stdout);
        fflush(stdout);
    }
#endif
    if (g_log_mirror || g_log_err) {
        char buf[1024];
        va_list ap2;
        va_copy(ap2, ap);
        vsnprintf(buf, sizeof buf, fmt, ap2);
        va_end(ap2);
        if (g_log_mirror) fprintf(g_log_mirror, "FATAL: %s\n", buf);
        if (g_log_err) {
            fprintf(g_log_err, "FATAL: %s\n", buf);
            fflush(g_log_err);
        }
    }
    fputs("FATAL: ", stderr);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    platform_clock_release_at_exit();  /* Switch: no CPU override left behind */
    rt_log_flush();
    platform_fatal_exit();  /* Switch: ends the process without libnx's exit cleanup; elsewhere abort() */
}
