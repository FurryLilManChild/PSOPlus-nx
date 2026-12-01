/* Switch platform layer: SD-card paths and log, threads, the guest memory window.
 *
 * Files (sdmc:/switch/psoplus/):
 *   psoplus.nro     the program
 *   *.iso               the user's own disc image (GPOE8P rev 2, the first .iso or .gcm found)
 *   *.rvz, *.wia        a Dolphin image instead: converted once to <name>.iso at the first start
 *                       (disc_convert_switch.c; <name>.iso.part while it is written)
 *   saves/card_a.raw    memory card in slot A (created formatted on first start)
 *   logs/psoplus-NNN.log      the session log, one numbered set per launch (the last 10 kept)
 *   logs/psoplus-NNN.err.log  a fatal error's message and anything written to stdout (empty after a clean run)
 *   psoplus.log         a copy of the current session's log (psoplus.prev.log: the session before)
 *
 * Guest memory follows SwitchWakerHD (runtime/src/platform/core_switch.cpp): Horizon commits every
 * mapping, so a code-memory region is reserved for the whole physical window and only MEM1 (+ the
 * REL area) and the locked cache are backed, by mapping heap pages there. That needs
 * svcMapProcessCodeMemory, available when the Homebrew Menu runs in title mode (hold R while
 * starting a game); otherwise svcMapMemory into the stack region is used. */
#include <dirent.h>
#include <errno.h>
#include <stdatomic.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <switch.h>
#include <unistd.h>

#include "chat_kbd.h"
#include "net_native.h"
#include "perf_diag.h"
#include "runtime.h"
#include "settings.h"

#define BASE_DIR "sdmc:/switch/psoplus"

/* newlib declares C11 timespec_get but libnx does not provide it; CLOCK_REALTIME is also the clock
 * of cnd_timedwait's absolute deadlines */
int timespec_get(struct timespec* ts, int base) {
    if (base != TIME_UTC || clock_gettime(CLOCK_REALTIME, ts)) return 0;
    return base;
}

/* Sleep mode, HOME menu: the system's applet messages are logged (with how far the CPU tick counter
 * moved since the last one), and a monitor reports a stall: no new frame for 5 s while the game has
 * focus -> where every thread is (once per stall). It also logs a jump of the tick counter (which
 * shows whether the counter runs on while the console sleeps). */
static AppletHookCookie g_hook;
_Atomic int g_switch_log_input;  /* input_hid.c logs the next button press */
static void clk_on_applet(AppletHookType type);  /* the CPU clock setting, below */
static void applet_hook(AppletHookType type, void* param) {
    (void)param;
    static uint64_t last;
    uint64_t now = armGetSystemTick();
    static const char* const names[] = {"focus state", "operation mode", "performance mode", "exit request",
                                        "resume (after sleep)", "capture button", "screenshot", "request to display"};
    rt_log("[applet] %s; focus %d, %.1f s since the previous message", type < 8 ? names[type] : "?",
           (int)appletGetFocusState(), last ? armTicksToNs(now - last) / 1e9 : 0.0);
    last = now;
    if (type == AppletHookType_OnResume || (type == AppletHookType_OnFocusState && appletGetFocusState() == AppletFocusState_InFocus))
        g_switch_log_input = 1;
    /* online (net_native.c): back after 15 s or more away (HOME or sleep) the connections are ended */
    if (type == AppletHookType_OnResume) net_platform_event(NET_EV_RESUME);
    if (type == AppletHookType_OnFocusState) {  /* time away counts only in the background (HOME, sleep), not while
                                                    an applet such as the chat keyboard is in front (OutOfFocus) */
        AppletFocusState fs = appletGetFocusState();
        net_platform_event(fs == AppletFocusState_InFocus ? NET_EV_FOCUS_BACK
                           : fs == AppletFocusState_Background ? NET_EV_FOCUS_LOST : NET_EV_FOCUS_OUT);
    }
    if (type == AppletHookType_OnFocusState || type == AppletHookType_OnResume || type == AppletHookType_OnOperationMode ||
        type == AppletHookType_OnPerformanceMode)
        clk_on_applet(type);
    fflush(stderr);  /* rare; the log must hold it if the game hangs right after */
}

/* Handheld GPU clock: Nintendo's own 384 MHz configuration for games (the system default in handheld
 * is 307.2 MHz; CPU 1020 and memory 1331 MHz stay), as SwitchWakerHD does (its round 29: +5 fps where
 * the GPU was the limit). Not an overclock: an official profile, selected through apm, which needs
 * title mode. Only the handheld ("Normal") mode is changed; docked keeps the system's 768 MHz. The
 * previous configuration is restored at exit. SR_HANDHELD_GPU=0 (env.txt) leaves the clocks alone. */
#define APM_CONF_HANDHELD_GPU384 0x00020004u
static u32 g_apm_prev;
static int g_apm_set;
static void apm_restore(void) {
    if (g_apm_set) apmSetPerformanceConfiguration(ApmPerformanceMode_Normal, g_apm_prev);
}
static int g_apm_ready = -1;  /* -1 not tried, 0 unavailable, 1 ready (previous configuration saved) */
void platform_set_handheld_gpu(int on) {
    const char* e = getenv("SR_HANDHELD_GPU");
    if (e && atoi(e) == 0) on = 0;  /* env.txt override: leave the clocks alone */
    if (g_apm_ready < 0) {
        if (!on) return;  /* nothing to change and nothing to restore yet */
        g_apm_ready = 0;
        Result rc = apmInitialize();
        if (R_FAILED(rc)) {
            rt_log("[switch] apm unavailable (0x%X; applet mode?): handheld GPU stays at 307 MHz", rc);
            return;
        }
        if (R_FAILED(apmGetPerformanceConfiguration(ApmPerformanceMode_Normal, &g_apm_prev))) return;
        g_apm_ready = 1;
        atexit(apm_restore);
    }
    if (g_apm_ready != 1) return;
    u32 want = on ? APM_CONF_HANDHELD_GPU384 : g_apm_prev;
    Result rc = apmSetPerformanceConfiguration(ApmPerformanceMode_Normal, want);
    g_apm_set = R_SUCCEEDED(rc);
    rt_log("[switch] handheld performance configuration -> 0x%08X (%s): rc 0x%X", want, on ? "GPU 384 MHz" : "system default", rc);
}

/* ---- clocks: reading them ([pace] lines, the menu) and the menu's CPU clock setting ----
 * clkrst (system 8.0+) or pcv (older systems), one session per clock, shared by every caller under
 * g_clk_lock (the game thread's [pace] line, the render thread's menu and applet messages, the watch on
 * the stall thread).
 *
 * The CPU setting (Settings.cpu_clock, 0 = stock): set with clkrstSetClockRate / pcvSetClockRate only while
 * the game has focus. Focus lost (HOME menu, sleep, a system screen such as the controller setup) or exit:
 * the CPU is set back to 1020 MHz, the clock every game profile uses; focus back, a resume or a docked /
 * handheld change: set again. While an override is set, clock_override.txt exists, so a launch after a
 * crash sets the CPU back to stock first and logs it. Another tool (sys-clk with a profile) can set the
 * clock after us: the watch (once a second, clock_watch) reads it back, sets it once more after a mismatch
 * (a docked / handheld change can land after our message), and when it still differs reports another tool
 * in the log and the menu. Nothing here talks to sys-clk. */
#define CPU_STOCK_HZ 1020000000u
#define CLOCK_MARKER BASE_DIR "/clock_override.txt"
static Mutex g_clk_lock;
static int g_clk_mode = -1;  /* -1 not tried, 0 none, 1 clkrst, 2 pcv */
static ClkrstSession g_clk_ses[3];
static u32 g_cpu_want_hz;     /* the menu's choice, 0 = stock (nothing set) */
static volatile int g_cpu_applied;  /* our rate is set now */
static int g_cpu_reset_done;  /* the watch set it again once since the last event */
static int g_cpu_mismatch;    /* reads in a row that differ */
static _Atomic int g_clk_other;  /* another tool sets the CPU clock */
static _Atomic int g_clk_failed;  /* the last attempt to set the CPU clock was refused */
static _Atomic u32 g_clk_now[3];  /* last read: CPU, GPU, memory (Hz; 0 unknown) */
static _Atomic u64 g_clk_asked;  /* tick of the last platform_clock_info call (the menu wants reads) */

static void clk_init_locked(void) {
    if (g_clk_mode >= 0) return;
    g_clk_mode = 0;
    if (hosversionAtLeast(8, 0, 0) && R_SUCCEEDED(clkrstInitialize())) {
        if (R_SUCCEEDED(clkrstOpenSession(&g_clk_ses[0], PcvModuleId_CpuBus, 3)) &&
            R_SUCCEEDED(clkrstOpenSession(&g_clk_ses[1], PcvModuleId_GPU, 3)) &&
            R_SUCCEEDED(clkrstOpenSession(&g_clk_ses[2], PcvModuleId_EMC, 3)))
            g_clk_mode = 1;
    }
    if (!g_clk_mode && R_SUCCEEDED(pcvInitialize())) g_clk_mode = 2;
    rt_log("[clocks] read and set through %s", g_clk_mode == 1 ? "clkrst" : g_clk_mode == 2 ? "pcv" : "nothing (unavailable)");
}

static void clk_read_locked(u32 hz[3]) {
    hz[0] = hz[1] = hz[2] = 0;
    if (g_clk_mode == 1) {
        for (int i = 0; i < 3; i++) clkrstGetClockRate(&g_clk_ses[i], &hz[i]);
    } else if (g_clk_mode == 2) {
        pcvGetClockRate(PcvModule_CpuBus, &hz[0]);
        pcvGetClockRate(PcvModule_GPU, &hz[1]);
        pcvGetClockRate(PcvModule_EMC, &hz[2]);
    }
    for (int i = 0; i < 3; i++) g_clk_now[i] = hz[i];
}

static Result clk_set_cpu_locked(u32 hz) {
    if (g_clk_mode == 1) return clkrstSetClockRate(&g_clk_ses[0], hz);
    if (g_clk_mode == 2) return pcvSetClockRate(PcvModule_CpuBus, hz);
    return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
}

static int clk_has_focus(void) {
    AppletFocusState st = appletGetFocusState();
    return st != AppletFocusState_OutOfFocus && st != AppletFocusState_Background;
}

static int mhz_close(u32 a, u32 b) { return (a > b ? a - b : b - a) < 2000000u; }

/* sets or releases the CPU clock as the setting and the focus ask; force: set again even if set */
static void clk_apply_locked(const char* why, int force) {
    clk_init_locked();
    if (!g_clk_mode) return;
    g_cpu_reset_done = 0;
    g_cpu_mismatch = 0;
    u32 hz[3];
    if (g_cpu_want_hz && clk_has_focus()) {
        if (g_cpu_applied && !force) return;
        if (!g_cpu_applied) {  /* before the change: a crash from here on leaves the marker */
            FILE* m = fopen(CLOCK_MARKER, "w");
            if (m) {
                fprintf(m, "CPU %u MHz set by PSO Episode I and II Plus; removed when set back to stock\n", g_cpu_want_hz / 1000000);
                fclose(m);
            }
        }
        Result rc = clk_set_cpu_locked(g_cpu_want_hz);
        g_clk_failed = R_FAILED(rc);
        g_cpu_applied = R_SUCCEEDED(rc);
        if (!g_cpu_applied) remove(CLOCK_MARKER);
        clk_read_locked(hz);
        rt_log("[clocks] CPU %u MHz requested (%s): rc 0x%X%s, reads back %u MHz", g_cpu_want_hz / 1000000, why, rc,
               g_cpu_applied ? "" : " (refused: the clock stays as it is)", hz[0] / 1000000);
    } else if (g_cpu_applied) {
        Result rc = clk_set_cpu_locked(CPU_STOCK_HZ);
        g_cpu_applied = 0;
        remove(CLOCK_MARKER);
        clk_read_locked(hz);
        rt_log("[clocks] CPU set back to stock %u MHz (%s): rc 0x%X, reads back %u MHz", CPU_STOCK_HZ / 1000000, why, rc,
               hz[0] / 1000000);
    }
}

void platform_set_cpu_clock(int mhz) {
    mutexLock(&g_clk_lock);
    u32 want = mhz > 0 ? (u32)mhz * 1000000u : 0;
    int changed = want != g_cpu_want_hz;
    g_cpu_want_hz = want;
    if (changed) {
        g_clk_other = 0;
        g_clk_failed = 0;
    }
    /* forced: apply() selects the apm configuration just before, which can set the CPU back to 1020 MHz */
    clk_apply_locked(changed ? "menu setting" : "settings applied", 1);
    mutexUnlock(&g_clk_lock);
}

/* applet messages (render thread, inside appletMainLoop) */
static void clk_on_applet(AppletHookType type) {
    const char* why = type == AppletHookType_OnFocusState     ? (clk_has_focus() ? "focus back" : "focus lost")
                      : type == AppletHookType_OnResume        ? "resume"
                      : type == AppletHookType_OnOperationMode ? "docked / handheld change"
                                                               : "performance mode change";
    mutexLock(&g_clk_lock);
    if (g_cpu_want_hz || g_cpu_applied) clk_apply_locked(why, type != AppletHookType_OnFocusState);
    mutexUnlock(&g_clk_lock);
}

/* exit (atexit) and rt_fatal: set back without waiting for the lock (a thread may hold it while it dies) */
void platform_clock_release_at_exit(void) {
    if (!g_cpu_applied || g_clk_mode <= 0) return;
    g_cpu_applied = 0;
    Result rc = clk_set_cpu_locked(CPU_STOCK_HZ);
    remove(CLOCK_MARKER);
    rt_log("[clocks] exit: CPU set back to stock %u MHz: rc 0x%X", CPU_STOCK_HZ / 1000000, rc);
}

/* rt_fatal's end (log.c), after it has written the message, set the clock back and flushed the log.
 * Before, rt_fatal ended in abort(): newlib's exit path ran __libnx_exit, which closes hid, applet and the
 * other services while the render thread (render_deko.c render_thread, input_hid.c input_pump) still polls
 * the controllers, so hid itself aborted with svcBreak (result 0x1159) and Atmosphere showed a crash
 * screen instead of our message (the Schtserv download quest crash, 2026-11-27). Stopping the other host
 * threads first is not robust: the fatal can come from any thread, even the render thread itself or one
 * holding a lock the others wait for. So the process ends at once: the log is synced to the SD card, then
 * svcExitProcess, which ends every thread together and lets the kernel close all handles (services,
 * files, sockets, the guest memory mappings) without running any library teardown. The system then
 * returns to HOME, as after closing the game there. No atexit handlers run (they never did after abort):
 * the memory card file is written by exi.c's writer half a second after the game's last card write. */
extern FILE* g_log_mirror;  /* log.c */
extern FILE* g_log_err;
_Noreturn void platform_fatal_exit(void) {
    fflush(stderr);
    fsync(fileno(stderr));
    if (g_log_mirror) { fflush(g_log_mirror); fsync(fileno(g_log_mirror)); }
    if (g_log_err) { fflush(g_log_err); fsync(fileno(g_log_err)); }
    svcExitProcess();
    __builtin_unreachable();
}

/* ---- a crash (data abort, bad instruction, ...): the CPU clock back to stock first ----
 * The kernel hands a CPU exception to the program's entry point; nx-hbloader forwards it to the NRO, whose
 * libnx start code jumps to __libnx_exception_entry. libnx's own version (no __libnx_exception_handler
 * defined, as in this port until now) passes it straight back with svcReturnFromException(0xF801,
 * "unhandled"), and the system then handles the crash as usual (Atmosphere: the error screen and the crash
 * report). The version below does the same, after one thing: if the menu's CPU clock is set, one IPC
 * message to clkrst (or pcv) sets it back to 1020 MHz.
 *
 * Why not libnx's __libnx_exception_handler: libnx runs that after telling the kernel the exception was
 * handled, on another stack, and then calls svcBreak; the crash would then be reported as a break at that
 * point, not as the original fault with its registers. Here the fault is still the one reported: the
 * kernel's saved frame (x0-x8, lr, sp, pc) is never touched, and every other register (x1-x6, x8-x30,
 * sp, q0-q31, fpcr, fpsr) is saved before the call and put back before svcReturnFromException. Only x0
 * (the result code, as in libnx) and x7 (nx-hbloader's forwarding already overwrites it) differ, and the
 * kernel keeps both in the saved frame.
 *
 * The call runs on a stack of its own (the crashing thread's stack may be the fault), takes no lock, does
 * no allocation, file or log output: it reads two variables and sends one message through the crashing
 * thread's own IPC buffer. The kernel lets one thread at a time handle an exception, so one static stack
 * and save area are enough. clock_override.txt is left in place (no file access here), so the next start
 * logs that the last session ended with the override set and sets stock again. If the call itself faulted,
 * the kernel would treat that second fault as unhandled: still a crash report, of the second fault. */
void psoplus_exc_release_clock(void) {
    if (!g_cpu_applied || g_clk_mode <= 0) return;
    g_cpu_applied = 0;
    clk_set_cpu_locked(CPU_STOCK_HZ);
}
__attribute__((aligned(16))) u8 psoplus_exc_stack[16 * 1024];
__attribute__((aligned(16))) u64 psoplus_exc_save[96];  /* x1-x6, x8-x30, sp, fpcr, fpsr; q0-q31 from byte 256 */
__asm__(
    ".section .text.__libnx_exception_entry, \"ax\", %progbits\n"
    ".align 2\n"
    ".global __libnx_exception_entry\n"
    ".type __libnx_exception_entry, %function\n"
    "__libnx_exception_entry:\n"
    "    adrp x7, psoplus_exc_save\n"
    "    add  x7, x7, #:lo12:psoplus_exc_save\n"
    "    stp  x1, x2, [x7, #0]\n"
    "    stp  x3, x4, [x7, #16]\n"
    "    stp  x5, x6, [x7, #32]\n"
    "    stp  x8, x9, [x7, #48]\n"
    "    stp  x10, x11, [x7, #64]\n"
    "    stp  x12, x13, [x7, #80]\n"
    "    stp  x14, x15, [x7, #96]\n"
    "    stp  x16, x17, [x7, #112]\n"
    "    stp  x18, x19, [x7, #128]\n"
    "    stp  x20, x21, [x7, #144]\n"
    "    stp  x22, x23, [x7, #160]\n"
    "    stp  x24, x25, [x7, #176]\n"
    "    stp  x26, x27, [x7, #192]\n"
    "    stp  x28, x29, [x7, #208]\n"
    "    mov  x8, sp\n"
    "    stp  x30, x8, [x7, #224]\n"
    "    mrs  x8, fpcr\n"
    "    mrs  x9, fpsr\n"
    "    stp  x8, x9, [x7, #240]\n"
    "    add  x8, x7, #256\n"
    "    stp  q0, q1, [x8, #0]\n"
    "    stp  q2, q3, [x8, #32]\n"
    "    stp  q4, q5, [x8, #64]\n"
    "    stp  q6, q7, [x8, #96]\n"
    "    stp  q8, q9, [x8, #128]\n"
    "    stp  q10, q11, [x8, #160]\n"
    "    stp  q12, q13, [x8, #192]\n"
    "    stp  q14, q15, [x8, #224]\n"
    "    stp  q16, q17, [x8, #256]\n"
    "    stp  q18, q19, [x8, #288]\n"
    "    stp  q20, q21, [x8, #320]\n"
    "    stp  q22, q23, [x8, #352]\n"
    "    stp  q24, q25, [x8, #384]\n"
    "    stp  q26, q27, [x8, #416]\n"
    "    stp  q28, q29, [x8, #448]\n"
    "    stp  q30, q31, [x8, #480]\n"
    "    adrp x8, psoplus_exc_stack\n"
    "    add  x8, x8, #:lo12:psoplus_exc_stack\n"
    "    add  x8, x8, #0x4000\n"  /* the top of psoplus_exc_stack (16 KB) */
    "    mov  sp, x8\n"
    "    bl   psoplus_exc_release_clock\n"
    "    adrp x7, psoplus_exc_save\n"
    "    add  x7, x7, #:lo12:psoplus_exc_save\n"
    "    add  x8, x7, #256\n"
    "    ldp  q0, q1, [x8, #0]\n"
    "    ldp  q2, q3, [x8, #32]\n"
    "    ldp  q4, q5, [x8, #64]\n"
    "    ldp  q6, q7, [x8, #96]\n"
    "    ldp  q8, q9, [x8, #128]\n"
    "    ldp  q10, q11, [x8, #160]\n"
    "    ldp  q12, q13, [x8, #192]\n"
    "    ldp  q14, q15, [x8, #224]\n"
    "    ldp  q16, q17, [x8, #256]\n"
    "    ldp  q18, q19, [x8, #288]\n"
    "    ldp  q20, q21, [x8, #320]\n"
    "    ldp  q22, q23, [x8, #352]\n"
    "    ldp  q24, q25, [x8, #384]\n"
    "    ldp  q26, q27, [x8, #416]\n"
    "    ldp  q28, q29, [x8, #448]\n"
    "    ldp  q30, q31, [x8, #480]\n"
    "    ldp  x8, x9, [x7, #240]\n"
    "    msr  fpcr, x8\n"
    "    msr  fpsr, x9\n"
    "    ldp  x30, x8, [x7, #224]\n"
    "    mov  sp, x8\n"
    "    ldp  x28, x29, [x7, #208]\n"
    "    ldp  x26, x27, [x7, #192]\n"
    "    ldp  x24, x25, [x7, #176]\n"
    "    ldp  x22, x23, [x7, #160]\n"
    "    ldp  x20, x21, [x7, #144]\n"
    "    ldp  x18, x19, [x7, #128]\n"
    "    ldp  x16, x17, [x7, #112]\n"
    "    ldp  x14, x15, [x7, #96]\n"
    "    ldp  x12, x13, [x7, #80]\n"
    "    ldp  x10, x11, [x7, #64]\n"
    "    ldp  x8, x9, [x7, #48]\n"
    "    ldp  x5, x6, [x7, #32]\n"
    "    ldp  x3, x4, [x7, #16]\n"
    "    ldp  x1, x2, [x7, #0]\n"
    "    mov  w0, #0xf801\n"  /* KERNELRESULT(UnhandledUserInterrupt), as libnx and nx-hbloader */
    "    svc  0x28\n"          /* svcReturnFromException: does not come back */
    "    b    .\n"
    ".size __libnx_exception_entry, . - __libnx_exception_entry\n"
    ".previous\n");

/* start-up: an override left by a session that did not end normally */
static void clk_startup_check(void) {
    FILE* m = fopen(CLOCK_MARKER, "r");
    if (!m) return;
    char line[128] = "";
    if (!fgets(line, sizeof line, m)) line[0] = 0;
    fclose(m);
    line[strcspn(line, "\r\n")] = 0;
    mutexLock(&g_clk_lock);
    clk_init_locked();
    Result rc = clk_set_cpu_locked(CPU_STOCK_HZ);
    u32 hz[3];
    clk_read_locked(hz);
    mutexUnlock(&g_clk_lock);
    remove(CLOCK_MARKER);
    rt_log("[clocks] the last session ended with a CPU override still set (%s): set back to stock %u MHz first: rc 0x%X, reads back %u MHz",
           line, CPU_STOCK_HZ / 1000000, rc, hz[0] / 1000000);
}

/* once a second (stall thread): reads the clocks while the menu shows them or an override
 * is set; checks the override held */
static void clock_watch(void) {
    int asked = armTicksToNs(armGetSystemTick() - g_clk_asked) < 3000000000ull;
    if (!asked && !g_cpu_want_hz) return;
    mutexLock(&g_clk_lock);
    clk_init_locked();
    if (!g_clk_mode) {
        mutexUnlock(&g_clk_lock);
        return;
    }
    u32 hz[3];
    clk_read_locked(hz);
    if (clk_has_focus()) {
        u32 expect = g_cpu_applied ? g_cpu_want_hz : CPU_STOCK_HZ;
        if (g_cpu_want_hz && !g_cpu_applied) expect = 0;  /* not set yet (no focus message yet): nothing to check */
        if (expect && hz[0] && !mhz_close(hz[0], expect)) {
            if (++g_cpu_mismatch >= 2) {
                if (g_cpu_applied && !g_cpu_reset_done) {
                    g_cpu_reset_done = 1;
                    g_cpu_mismatch = 0;
                    Result rc = clk_set_cpu_locked(g_cpu_want_hz);
                    rt_log("[clocks] CPU reads %u MHz, wanted %u MHz: set again: rc 0x%X", hz[0] / 1000000,
                           g_cpu_want_hz / 1000000, rc);
                } else if (!g_clk_other) {
                    g_clk_other = 1;
                    rt_log("[clocks] CPU reads %u MHz, the menu's setting is %u MHz (%s): another tool sets the clock (sys-clk?)",
                           hz[0] / 1000000, expect / 1000000, g_cpu_applied ? "set by the port" : "stock");
                }
            }
        } else if (expect && hz[0]) {
            if (g_clk_other) rt_log("[clocks] CPU reads %u MHz again, as the menu's setting", hz[0] / 1000000);
            g_clk_other = 0;
            g_cpu_mismatch = 0;
        }
    }
    mutexUnlock(&g_clk_lock);
}

void platform_clock_info(PlatformClockInfo* out) {
    g_clk_asked = armGetSystemTick();
    out->available = g_clk_mode != 0;  /* -1 (not tried yet) counts as available */
    out->cpu_mhz = g_clk_now[0] / 1000000;
    out->gpu_mhz = g_clk_now[1] / 1000000;
    out->mem_mhz = g_clk_now[2] / 1000000;
    out->docked = appletGetOperationMode() == AppletOperationMode_Console;
    out->other_tool = g_clk_other;
    out->overridden = g_cpu_applied;
    out->set_failed = g_clk_failed;
}

/* the clocks the console actually runs at (sys-clk or other overclock tools included), for the [pace]
 * lines: "" when neither clkrst nor pcv answers */
void platform_clocks_str(char* out, size_t n) {
    u32 hz[3];
    mutexLock(&g_clk_lock);
    clk_init_locked();
    int mode = g_clk_mode;
    clk_read_locked(hz);
    mutexUnlock(&g_clk_lock);
    if (!mode) { if (n) out[0] = 0; return; }
    snprintf(out, n, ", CPU %u / GPU %u / memory %u MHz %s", hz[0] / 1000000, hz[1] / 1000000, hz[2] / 1000000,
             appletGetOperationMode() == AppletOperationMode_Console ? "docked" : "handheld");
}

/* the numbered log set (perf_diag.c logset_*): logs/psoplus-NNN.log becomes stderr and psoplus-NNN.err.log
 * stdout; the sets older than the last 10 are deleted first. Returns NNN, or 0 when the log cannot be opened
 * there (note says why; the caller then writes psoplus.log alone, as before this build). */
#define LOG_DIR BASE_DIR "/logs"
#define LOG_SETS_KEPT 10
static unsigned logs_open(char* note, size_t n) {
    mkdir(LOG_DIR, 0777);
    static unsigned nums[4096], del[4096];
    size_t nn = 0, nd = 0;
    DIR* d = opendir(LOG_DIR);
    if (!d) {
        snprintf(note, n, "the folder %s cannot be opened (errno %d)", LOG_DIR, errno);
        return 0;
    }
    struct dirent* e;
    while ((e = readdir(d)) && nn < sizeof nums / sizeof nums[0]) {
        unsigned v;
        if (logset_parse_name(e->d_name, &v)) nums[nn++] = v;
    }
    unsigned next = logset_plan(nums, nn, LOG_SETS_KEPT, del, sizeof del / sizeof del[0], &nd);
    unsigned removed = 0, failed = 0;
    if (nd) {  /* each file whose number is in the list, whatever its digits */
        rewinddir(d);
        static char names[64][300];
        size_t nnames;
        do {  /* removing while reading a FAT directory can skip entries: collect a batch, remove it, read again */
            nnames = 0;
            rewinddir(d);
            while ((e = readdir(d)) && nnames < 64) {
                unsigned v;
                if (!logset_parse_name(e->d_name, &v)) continue;
                for (size_t i = 0; i < nd; i++)
                    if (del[i] == v) { snprintf(names[nnames++], sizeof names[0], LOG_DIR "/%s", e->d_name); break; }
            }
            for (size_t i = 0; i < nnames; i++) {
                if (remove(names[i])) failed++;
                else removed++;
            }
        } while (nnames == 64 && !failed);
    }
    closedir(d);
    char path[96];
    snprintf(path, sizeof path, LOG_DIR "/psoplus-%03u.log", next);
    if (!freopen(path, "w", stderr)) {
        snprintf(note, n, "%s cannot be opened (errno %d)", path, errno);
        return 0;
    }
    snprintf(path, sizeof path, LOG_DIR "/psoplus-%03u.err.log", next);
    if (freopen(path, "w", stdout)) {
        static char errbuf[4096];
        setvbuf(stdout, errbuf, _IOLBF, sizeof errbuf);
        g_log_err = stdout;
    }
    if (nd)
        snprintf(note, n, "%zu older log files found, %u deleted (sets %u to %u)%s", nn, removed, del[0], del[nd - 1],
                 failed ? ", some could NOT be deleted" : "");
    else
        snprintf(note, n, "%zu older log files found, none deleted", nn);
    return next;
}

void platform_init(void) {
    appletHook(&g_hook, applet_hook, NULL);  /* before the render thread runs appletMainLoop */
    mkdir(BASE_DIR, 0777);
    mkdir(BASE_DIR "/saves", 0777);
    /* the previous session's log is kept (a relaunch would otherwise erase it) */
    remove(BASE_DIR "/psoplus.prev.log");
    rename(BASE_DIR "/psoplus.log", BASE_DIR "/psoplus.prev.log");
    char note[512];
    unsigned num = logs_open(note, sizeof note);
    if (!num && !freopen(BASE_DIR "/psoplus.log", "w", stderr)) return;  /* no numbered log: psoplus.log, as before */
    static char logbuf[64 * 1024];
    setvbuf(stderr, logbuf, _IOFBF, sizeof logbuf);  /* flushed by rt_log at most once a second */
    if (num) {
        g_log_mirror = fopen(BASE_DIR "/psoplus.log", "w");
        static char mirrorbuf[64 * 1024];
        if (g_log_mirror) setvbuf(g_log_mirror, mirrorbuf, _IOFBF, sizeof mirrorbuf);
    }
    extern const char g_build_version[], g_port_version[];  /* build/<target>/gen/version.c (tools/write_version.py) */
    rt_log("[switch] PSO Episode I and II Plus native port %s (build %s); log started", g_port_version, g_build_version);
    if (num)
        rt_log("[log] this session: logs/psoplus-%03u.log (errors: logs/psoplus-%03u.err.log%s), copied to psoplus.log%s; %s",
               num, num, g_log_err ? "" : ", NOT opened", g_log_mirror ? "" : " (NOT opened: the copy is missing)", note);
    else
        rt_log("[log] this session: psoplus.log only; %s", note);
    /* debugging switches (SR_WATCHDOG, ...) as KEY=VALUE lines in env.txt, there being no environment */
    FILE* f = fopen(BASE_DIR "/env.txt", "r");
    if (f) {
        static char line[8192];  /* SR_INPUT scripts get long */
        while (fgets(line, sizeof line, f)) {
            line[strcspn(line, "\r\n")] = 0;
            char* eq = strchr(line, '=');
            if (!eq || line[0] == '#') continue;
            *eq = 0;
            setenv(line, eq + 1, 1);
            rt_log("[switch] env %s=%s", line, eq + 1);
        }
        fclose(f);
    }
    clk_startup_check();
    atexit(platform_clock_release_at_exit);
}

/* the first .iso or .gcm; without one, the first GPOE8P .rvz/.wia is converted to .iso once (behind a progress
 * screen), and with no image at all a screen says where it goes (disc_convert_switch.c) */
const char* platform_disc_path(void) {
    static char path[512];
    void disc_find_or_convert(char* path, size_t n);
    disc_find_or_convert(path, sizeof path);
    return path;
}

/* SR_CARD=<file> (env.txt): another memory card image (determinism tests run every machine on the same save) */
/* online play (net_native.c): libnx's BSD sockets (bsd:u) and nifm (nifm:u) for the connection's settings.
 * Both are services every homebrew NRO may use (no extra permissions); started once, ended at exit. */
static int g_nifm_ok;
int platform_net_init(void) {
    Result r = socketInitializeDefault();
    Result rn = nifmInitialize(NifmServiceType_User);
    g_nifm_ok = R_SUCCEEDED(rn);
    rt_log("[switch] sockets: socketInitializeDefault 0x%X, nifmInitialize 0x%X", r, rn);
    return R_SUCCEEDED(r) ? 0 : -1;
}
void platform_net_exit(void) {
    if (g_nifm_ok) nifmExit();
    g_nifm_ok = 0;
    socketExit();
}
int platform_net_ipconfig(NetIpConfig* out) {
    if (!g_nifm_ok) return 0;
    u32 ip = 0, mask = 0, gw = 0, d1 = 0, d2 = 0;  /* network byte order, as in_addr.s_addr */
    Result r = nifmGetCurrentIpConfigInfo(&ip, &mask, &gw, &d1, &d2);
    if (R_FAILED(r)) {
        rt_log("[switch] nifmGetCurrentIpConfigInfo 0x%X (no connection?)", r);
        return 0;
    }
    memcpy(out->ip, &ip, 4);
    memcpy(out->mask, &mask, 4);
    memcpy(out->gateway, &gw, 4);
    memcpy(out->dns1, &d1, 4);
    memcpy(out->dns2, &d2, 4);
    return 1;
}
/* linked = the console has an address. Not nifm's internet status: that also needs Nintendo's connection test
 * to pass, which a DNS that blocks Nintendo (90DNS and the like) makes fail on a working network */
int platform_net_link(void) {
    if (!g_nifm_ok) return -1;
    u32 ip = 0;
    return R_SUCCEEDED(nifmGetCurrentIpAddress(&ip)) && ip != 0;
}

/* chat (chat_kbd.c): the system keyboard. Called on chat_kbd.c's own thread; the game, its network and the
 * render thread run on behind it */
int platform_text_input(const char* header, char* out, size_t n) {
    SwkbdConfig kbd;
    Result rc = swkbdCreate(&kbd, 0);
    if (R_FAILED(rc)) {
        rt_log("[switch] swkbdCreate 0x%X", rc);
        return -1;
    }
    swkbdConfigMakePresetDefault(&kbd);
    swkbdConfigSetType(&kbd, SwkbdType_Latin);
    swkbdConfigSetHeaderText(&kbd, header);
    swkbdConfigSetGuideText(&kbd, "Chat line (letters, digits and ASCII symbols)");
    swkbdConfigSetStringLenMax(&kbd, 80);
    out[0] = 0;
    rc = swkbdShow(&kbd, out, n);
    swkbdClose(&kbd);
    if (R_FAILED(rc)) {
        rt_log("[switch] swkbdShow 0x%X (cancelled?)", rc);
        return 0;
    }
    return 1;
}

/* ---- the port menu pauses the game (offline) ----
 * input_hid.c calls this after every controller poll (render thread) with the menu's state. Offline, opening
 * the menu pauses the game: rt_pause_set (frame_pacing.c) stops the guest time base at once (no retraces,
 * alarms, audio DMA or disc completions fall due) and holds the game thread at its next frame end, between two
 * frames; the audio fades to silence (audio_switch.c); the render thread draws the menu over the last picture
 * (render_deko.c pause_tick). Closing it releases all of that, and the time base carries on from where it
 * stopped, so the game sees no time pass and nothing catches up. Online (the game's network library started,
 * net_native.c) the game keeps running, as before: the server and the other players do not wait. HOME and
 * sleep work as always (the render thread keeps running appletMainLoop). */
static int g_menu_state = -1;  /* the menu's last state seen: -1 unknown, 0 closed, 1 open */
static int g_menu_paused;
static uint64_t g_menu_pause_t0;
void platform_menu_pause_sync(int open) {
    open = open != 0;
    if (open == g_menu_state) return;
    g_menu_state = open;
    if (open) {
        if (net_session_active()) {
            rt_log("[menu] game keeps running (online)");
            return;
        }
        g_menu_paused = 1;
        g_menu_pause_t0 = platform_now_ns();
        platform_audio_pause(1);
        rt_pause_set(RT_PAUSE_MENU, 1);
        rt_log("[menu] game paused (offline)");
    } else if (g_menu_paused) {
        g_menu_paused = 0;
        int held = rt_pause_held();  /* the game thread reached its frame end during the pause */
        rt_pause_set(RT_PAUSE_MENU, 0);
        platform_audio_pause(0);
        rt_log("[menu] game resumed after %.1f s%s", (platform_now_ns() - g_menu_pause_t0) / 1e9,
               held ? "" : " (the game thread had not reached a frame end: it was loading or waiting; its time stood still)");
    }
}

const char* platform_save_path(void) { return getenv("SR_CARD") ? getenv("SR_CARD") : BASE_DIR "/saves/card_a.raw"; }
const char* platform_settings_path(void) { return BASE_DIR "/settings.ini"; }
const char* platform_mods_dir(void) { return BASE_DIR "/mods"; }
const char* platform_bench_dir(void) { return BASE_DIR "/bench"; }

uint64_t platform_now_ns(void) { return armTicksToNs(armGetSystemTick()); }  /* the CPU's tick counter */
void platform_sleep_ns(uint64_t ns) { svcSleepThread((s64)ns); }

/* the console's local clock (time service), for the GameCube RTC */
void platform_local_time(int* year, int* month, int* day, int* hour, int* minute, int* second) {
    u64 now = 0;
    TimeCalendarTime ct = {0};
    TimeCalendarAdditionalInfo info;
    if (R_FAILED(timeGetCurrentTime(TimeType_Default, &now)) || R_FAILED(timeToCalendarTimeWithMyRule(now, &ct, &info))) {
        static int warned;
        if (!warned++) rt_log("[switch] the time service failed: the game's clock starts at 2000-01-01");
        ct.year = 2000; ct.month = 1; ct.day = 1;
    }
    *year = ct.year; *month = ct.month; *day = ct.day;
    *hour = ct.hour; *minute = ct.minute; *second = ct.second;
}

/* ---- threads: libnx gives threads created without attributes a 128 KiB stack ---- */
typedef struct { int (*fn)(void*); void* arg; } Start;
static void* trampoline(void* p) {
    Start s = *(Start*)p;
    free(p);
    s.fn(s.arg);
    return NULL;
}
void rt_thread_start(int (*fn)(void*), void* arg) {
    Start* s = malloc(sizeof *s);
    s->fn = fn;
    s->arg = arg;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 4 << 20);
    pthread_t t;
    if (pthread_create(&t, &a, trampoline, s)) rt_fatal("cannot create a thread");
    pthread_attr_destroy(&a);
}

/* Horizon runs the highest-priority ready thread of a core: a busy thread one step below the others
 * yields to them whenever they wake. But threads start at 0x3B (libnx's pthread_create), and 0x3B is the
 * lowest priority this NRO may use: the console logs of tests 12 and 13 show every call failing with
 * 0xE001 (invalid priority 0x3C), so the "lower" threads (the GP thread, the vertex decode helper, the
 * menu's picture thread) have always run at 0x3B like the others on their cores. Since 0.5.0 nothing is
 * asked of the kernel (the result is the same) and one line says so; threads that must give way do it
 * themselves (menu.cpp's picture thread yields between pieces of work). */
void rt_thread_lower_priority(void) {
    s32 prio = 0x3B;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    if (prio >= 0x3B) {
        static _Atomic int logged;
        if (!atomic_exchange(&logged, 1))
            rt_log("[switch] thread priority 0x%X is already the lowest this program may use: threads asked to run "
                   "lower stay there (equal to the others on their core)", prio);
        return;
    }
    Result rc = svcSetThreadPriority(CUR_THREAD_HANDLE, (u32)prio + 1);
    if (R_FAILED(rc)) rt_log("[switch] svcSetThreadPriority(%d) failed (0x%X)", prio + 1, rc);
}

/* time the calling thread has run on a CPU (all cores), in ns; 0 when the kernel cannot tell. Against the
 * wall clock it shows how long a thread was ready but not running (another thread had its core). */
uint64_t rt_thread_cpu_ns(void) {
    u64 ticks = 0;
    Result rc = hosversionAtLeast(13, 0, 0) ? svcGetInfo(&ticks, InfoType_ThreadTickCount, CUR_THREAD_HANDLE, TickCountInfo_Total)
                                            : svcGetInfo(&ticks, InfoType_ThreadTickCountDeprecated, CUR_THREAD_HANDLE, TickCountInfo_Total);
    return R_SUCCEEDED(rc) ? armTicksToNs(ticks) : 0;
}

/* let another ready thread of the same priority on this core run (none ready: returns at once) */
void rt_thread_yield(void) { svcSleepThread(YieldType_WithoutCoreMigration); }

/* one step above: preempts the render thread on its core whenever it wakes (the audio mixer must
 * finish each 5 ms frame in time; the render thread can run for a whole video frame) */
void rt_thread_raise_priority(void) {
    s32 prio = 0x2C;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    Result rc = svcSetThreadPriority(CUR_THREAD_HANDLE, (u32)prio - 1);
    if (R_FAILED(rc)) rt_log("[switch] svcSetThreadPriority(%d) failed (0x%X)", prio - 1, rc);
}

/* ---- the runtime's threads, for their CPU time by thread ([slow] lines) ----
 * Each thread pins itself to its core at its start (rt_thread_pin): that call registers it, with its kernel
 * handle, the core and where it was called from (an offset from the start of the program, __start__ in libnx's
 * linker script, for addr2line against the ELF); rt_thread_name names it. The profiler thread lists new ones
 * ([threads] lines) and reads each one's CPU time once a second (thr_second). */
#define THR_MAX 32
typedef struct {
    Handle h;
    _Atomic int core;
    uint32_t off;
    const char* _Atomic name;
    _Atomic int ready;
    int bad;            /* svcGetInfo failed for it: unavailable from then on (profiler thread) */
    uint64_t prev_ns;   /* its CPU time at the last read (profiler thread) */
    double sec_ms;      /* its CPU time in the last second */
    int sec_ok;
} ThrReg;
static ThrReg g_thr[THR_MAX];
static _Atomic unsigned g_thr_claim;
static unsigned g_thr_listed;  /* entries already in a [threads] line (profiler thread) */
extern char __start__[] __attribute__((visibility("hidden")));

static ThrReg* thr_find(Handle h) {
    unsigned n = atomic_load(&g_thr_claim);
    if (n > THR_MAX) n = THR_MAX;
    for (unsigned i = 0; i < n; i++)
        if (atomic_load_explicit(&g_thr[i].ready, memory_order_acquire) && g_thr[i].h == h) return &g_thr[i];
    return NULL;
}

__attribute__((noinline)) void rt_thread_pin(int core) {
    Result rc = svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, 1u << core);
    if (R_FAILED(rc)) rt_log("[switch] svcSetThreadCoreMask(%d) failed (0x%X)", core, rc);
    Handle h = threadGetCurHandle();
    ThrReg* r = thr_find(h);
    if (r) {  /* pinned again: the new core */
        atomic_store(&r->core, core);
        return;
    }
    unsigned i = atomic_fetch_add(&g_thr_claim, 1);
    if (i >= THR_MAX) {
        if (i == THR_MAX) rt_log("[threads] more than %d threads: the rest get no CPU time figures", THR_MAX);
        return;
    }
    r = &g_thr[i];
    r->h = h;
    atomic_store(&r->core, core);
    r->off = (uint32_t)((uintptr_t)__builtin_return_address(0) - (uintptr_t)__start__);
    atomic_store(&r->name, "?");
    atomic_store_explicit(&r->ready, 1, memory_order_release);
}

void rt_thread_name(const char* name) {
    ThrReg* r = thr_find(threadGetCurHandle());
    if (r) atomic_store(&r->name, name);
}

/* a thread's CPU time (ns) by its handle; 0 and *rc on failure */
static uint64_t thr_cpu_ns(Handle h, Result* rc) {
    u64 ticks = 0;
    *rc = hosversionAtLeast(13, 0, 0) ? svcGetInfo(&ticks, InfoType_ThreadTickCount, h, TickCountInfo_Total)
                                      : svcGetInfo(&ticks, InfoType_ThreadTickCountDeprecated, h, TickCountInfo_Total);
    return R_SUCCEEDED(*rc) ? armTicksToNs(ticks) : 0;
}

/* once a second (profiler thread): lists threads registered since the last call, and each one's CPU time in the
 * second (sec_ms) */
static void thr_second(void) {
    unsigned n = atomic_load(&g_thr_claim);
    if (n > THR_MAX) n = THR_MAX;
    while (g_thr_listed < n && atomic_load_explicit(&g_thr[g_thr_listed].ready, memory_order_acquire)) {
        const ThrReg* r = &g_thr[g_thr_listed];
        if (!g_thr_listed)
            rt_log("[threads] name core offset (from the program's start, for addr2line -f -e the .elf), one line each:");
        rt_log("[threads] %s %d 0x%X", atomic_load(&r->name), atomic_load(&r->core), r->off);
        g_thr_listed++;
    }
    for (unsigned i = 0; i < n; i++) {
        ThrReg* r = &g_thr[i];
        r->sec_ok = 0;
        if (!atomic_load_explicit(&r->ready, memory_order_acquire)) continue;
        if (r->bad) continue;
        Result rc;
        uint64_t ns = thr_cpu_ns(r->h, &rc);
        if (R_FAILED(rc)) {
            static int logged;
            if (!logged++)
                rt_log("[threads] svcGetInfo (thread tick count) failed for thread %s (0x%X): such threads are shown as n/a",
                       atomic_load(&r->name), rc);
            r->bad = 1;
            continue;
        }
        if (r->prev_ns && ns >= r->prev_ns) {
            r->sec_ms = (ns - r->prev_ns) / 1e6;
            r->sec_ok = 1;
        }
        r->prev_ns = ns ? ns : 1;
    }
}

/* the [slow] line's companion: each thread's CPU ms per shown frame in the last second, by core */
static void thr_slow_line(double frames) {
    unsigned n = atomic_load(&g_thr_claim);
    if (n > THR_MAX) n = THR_MAX;
    ThreadCpu t[THR_MAX];
    unsigned k = 0;
    for (unsigned i = 0; i < n; i++) {
        ThrReg* r = &g_thr[i];
        if (!atomic_load_explicit(&r->ready, memory_order_acquire)) continue;
        t[k].name = atomic_load(&r->name);
        t[k].core = atomic_load(&r->core);
        t[k].ms = r->sec_ms;
        t[k].ok = r->sec_ok;
        k++;
    }
    if (!k) return;
    static char line[1024];
    thread_cpu_text(t, k, frames, line, sizeof line);
    rt_log("[slow]   CPU by thread, ms/frame (%.0f frames shown): %s", frames, line);
}

/* ---- guest memory window (ppc_mem_base_var is defined in memory.c) ---- */

static const struct { uint32_t start, size; } k_ranges[] = {
    {0x00000000, GUEST_RAM_SIZE},              /* MEM1 + the REL area above it */
    {LOCKED_CACHE_PHYS, 0x10000},              /* the 16 KiB locked cache (mapped in 64 KiB) */
};

/* Map heap pages over [window + start, +size) for each guest range. Code memory (title mode) is
 * tried first, as on SwitchWakerHD; svcMapMemory into the stack region is the fallback (also what
 * emulators allow: they do not give homebrew its own process handle). */
static int map_ranges(uint8_t* window, int code) {
    Handle self = envGetOwnProcessHandle();
    for (size_t i = 0; i < sizeof k_ranges / sizeof k_ranges[0]; i++) {
        void* backing = aligned_alloc(0x1000, k_ranges[i].size);
        if (!backing) rt_fatal("out of memory for guest RAM");
        memset(backing, 0, k_ranges[i].size);
        uint8_t* dst = window + k_ranges[i].start;
        Result rc;
        if (code) {
            rc = svcMapProcessCodeMemory(self, (u64)dst, (u64)backing, k_ranges[i].size);
            if (R_SUCCEEDED(rc)) {
                rc = svcSetProcessMemoryPermission(self, (u64)dst, k_ranges[i].size, Perm_Rw);
                if (R_FAILED(rc)) rt_fatal("svcSetProcessMemoryPermission %08X failed (0x%X)", k_ranges[i].start, rc);
            }
        } else {
            rc = svcMapMemory(dst, backing, k_ranges[i].size);
        }
        if (R_FAILED(rc)) {
            if (code && i == 0) {
                free(backing);
                rt_log("[mem] code memory mapping failed (0x%X); using svcMapMemory", rc);
                return 0;
            }
            rt_fatal("%s %08X failed (0x%X)", code ? "svcMapProcessCodeMemory" : "svcMapMemory", k_ranges[i].start, rc);
        }
    }
    return 1;
}

static int try_window(int code) {
    const uint64_t window_size = 0x20010000ull;
    virtmemLock();
    void* window = code ? virtmemFindCodeMemory(window_size, 0x10000) : virtmemFindStack(window_size, 0x10000);
    VirtmemReservation* rv = window ? virtmemAddReservation(window, window_size) : NULL;
    virtmemUnlock();
    if (!rv) rt_fatal("cannot reserve the guest address window");
    if (!map_ranges((uint8_t*)window, code)) {
        virtmemLock();
        virtmemRemoveReservation(rv);
        virtmemUnlock();
        return 0;
    }
    ppc_mem_base_var = (uint8_t*)window;
    rt_log("[mem] guest window at %p (%s)", window, code ? "code memory" : "svcMapMemory");
    return 1;
}

void mem_init(void) {
    int code = envIsSyscallHinted(0x77) && envIsSyscallHinted(0x73) && envGetOwnProcessHandle() != INVALID_HANDLE;
    if (!(code && try_window(1)) && !try_window(0)) rt_fatal("cannot map guest memory");
}

/* ---- the game-thread profiler and the slow-second reports (always on) ----
 * A thread on core 2 (one priority step above the GP thread there) reads g_ppc_cur_fn, the guest function entered last on the game core (or a PROF_* tag for
 * runtime work), and g_ppc_cur_lr, its return address, every millisecond. A sample is charged to the last
 * function entered, so a caller's own code after a call returns counts for the callee: the return address
 * shown with each function names the caller whose code that may be (the desktop build samples real
 * instruction pointers, platform/host/profile_win.c; charging the caller properly needs a hook at every
 * function return in the generated code, not done).
 * Once a second the same thread reads the running totals (perf_diag.h PerfTotals) and classifies the second by
 * the frames shown on screen (perf_diag.c slow_second): under 28 is slow. The second's samples go to the slow
 * or the normal tables. Logged:
 *   [slow]          one line per slow second and for the second after it: the whole breakdown (all of the first
 *                   300, then every 5th slow second, 2000 at most; perf_diag.c slow_line_take)
 *   [slow] stretch  when a stretch of slow seconds begins and ends (3 seconds in a row not slow)
 *   [profile-slow]  top 25 functions of the slow samples, at each stretch's end and every 10 s while there are
 *                   any; the top 5 vertex formats by decode time in those seconds
 *   [profile-session] every 60 s and at a clean exit: slow-second counts and the sampler's own CPU time, the
 *                   whole session's slow samples (top 25; not repeated while unchanged), the normal ones (top 15,
 *                   every 5 minutes and at exit) for comparison
 * SR_PROFILE=1 (env.txt) also gives the old report of all samples every 10 s. */
#define PROF_BUCKETS 16384u
static struct { uint32_t fn, lr, count; } g_prof[PROF_BUCKETS];
static uint32_t g_prof_samples, g_prof_overflow;

static void prof_report(void) {
    uint32_t n = g_prof_samples;
    if (!n) return;
    rt_log("[profile] %u samples (1 ms) over the last 10 s: last function entered on the game core, and its return address:", n);
    /* the same samples per function, whatever called it (the pairs below split a busy function by caller) */
    {
        static uint32_t fns[PROF_BUCKETS], cnt[PROF_BUCKETS];
        uint32_t nf = 0;
        for (uint32_t i = 0; i < PROF_BUCKETS; i++) {
            if (!g_prof[i].count && !g_prof[i].fn) continue;
            uint32_t c = g_prof[i].count;
            for (uint32_t j = 0; j < nf; j++) if (fns[j] == g_prof[i].fn) { cnt[j] += c; c = 0; break; }
            if (c && nf < PROF_BUCKETS) { fns[nf] = g_prof[i].fn; cnt[nf++] = c; }
        }
        rt_log("[profile] by function:");
        for (int k = 0; k < 40; k++) {
            uint32_t best = 0, bi = 0;
            for (uint32_t j = 0; j < nf; j++) if (cnt[j] > best) { best = cnt[j]; bi = j; }
            if (!best) break;
            rt_log("[profile]   %5.1f%%  %08X", 100.0 * best / n, fns[bi]);
            cnt[bi] = 0;
        }
    }
    rt_log("[profile] by function and return address:");
    for (int k = 0; k < 30; k++) {
        uint32_t best = 0, bi = 0;
        for (uint32_t i = 0; i < PROF_BUCKETS; i++)
            if (g_prof[i].count > best) { best = g_prof[i].count; bi = i; }
        if (!best) break;
        uint32_t fn = g_prof[bi].fn, lr = g_prof[bi].lr;
        const char* tag = fn == PROF_IDLE ? " (idle)" : fn == PROF_DRAW ? " (draw processing)" : fn == PROF_PIPE ? " (GX FIFO)" : fn == PROF_SWITCH ? " (thread switch)" : fn == PROF_RESUMED ? " (resumed thread)" : "";
        if (*tag) rt_log("[profile]   %5.1f%%  %08X%s", 100.0 * best / n, fn, tag);
        else rt_log("[profile]   %5.1f%%  %08X  from %08X", 100.0 * best / n, fn, lr);
        g_prof[bi].count = 0;
    }
    if (g_prof_overflow) rt_log("[profile]   (%u samples lost: table full)", g_prof_overflow);
    memset(g_prof, 0, sizeof g_prof);
    g_prof_samples = g_prof_overflow = 0;
}

static void prof_old_add(uint32_t fn, uint32_t lr) {
    uint32_t h = ((fn ^ (lr * 31u)) * 2654435761u) >> 18;
    for (uint32_t probe = 0;; probe++) {
        uint32_t i = (h + probe) & (PROF_BUCKETS - 1);
        if (g_prof[i].fn == fn && g_prof[i].lr == lr && g_prof[i].count) { g_prof[i].count++; break; }
        if (!g_prof[i].count) { g_prof[i].fn = fn; g_prof[i].lr = lr; g_prof[i].count = 1; break; }
        if (probe == 64) { g_prof_overflow++; break; }
    }
    g_prof_samples++;
}

/* the slow / normal tables (perf_diag.h ProfTable); g_ps_lock: the sampler thread and the exit report */
#define PS_SEC 2048u
#define PS_BIG 16384u
static ProfEntry g_ps_sec_e[PS_SEC], g_ps_win_e[PS_BIG], g_ps_ses_e[PS_BIG], g_ps_norm_e[PS_BIG], g_ps_scratch[PS_BIG];
static ProfTable g_ps_sec, g_ps_win, g_ps_ses, g_ps_norm;
static Mutex g_ps_lock;
static SlowState g_slow;
/* [slow] lines: every one for the first 300, then every 5th slow second (a long fight stays covered), 2000 at most */
static SlowLineCap g_slow_cap = {300, 5, 2000, 0, 0, 0, 0, 0};
static LineCap g_prof_cap = {150, 0, 0};
static unsigned g_win_secs, g_ses_secs, g_norm_secs;  /* seconds whose samples are in each table */
static PerfTotals g_pt_prev;
static uint64_t g_pt_prev_ns, g_ps_t0_ns;
static unsigned g_ps_pause_gen;
static int g_ps_started;
static uint64_t g_sampler_cpu_ns;  /* the sampler thread's own CPU time (rt_thread_cpu_ns), last read */
/* vertex formats: the totals last second, and their growth in slow seconds (this window, the session) */
static VtxFmtTotals g_vf_prev[VFMT_SLOTS], g_vf_now[VFMT_SLOTS];
static unsigned g_vf_prev_n;
static struct { uint64_t verts, draws, ticks, setup; } g_vf_win[VFMT_SLOTS], g_vf_ses[VFMT_SLOTS];
static VtxFmtTotals g_vf_key[VFMT_SLOTS];  /* the layout of each slot (index as in g_vf_now) */

static const char* prof_tag(uint32_t fn) {
    return fn == PROF_IDLE ? "(guest idle)" : fn == PROF_DRAW ? "(draw processing)" : fn == PROF_PIPE ? "(GX FIFO)"
         : fn == PROF_SWITCH ? "(thread switch)" : fn == PROF_RESUMED ? "(resumed thread)" : NULL;
}

static void prof_top_log(const char* tag, const char* what, const ProfTable* t, unsigned k, unsigned secs) {
    if (!t->total) return;
    static ProfTop top[32];
    if (k > 32) k = 32;
    unsigned n = prof_table_top(t, top, k, g_ps_scratch);
    rt_log("[%s] %s: %llu samples over %u s (%.0f a second of the 1000 asked for); top %u by last function entered, "
           "with its busiest return address (the caller; its code after the call is charged to the function) and that "
           "address's share:", tag, what, (unsigned long long)t->total, secs, secs ? (double)t->total / secs : 0.0, n);
    for (unsigned i = 0; i < n; i++) {
        const char* pt = prof_tag(top[i].fn);
        double pc = 100.0 * top[i].count / (double)t->total, share = top[i].count ? 100.0 * top[i].lr_count / top[i].count : 0;
        if (pt && top[i].fn != PROF_RESUMED) rt_log("[%s]   %5.1f%%  %s", tag, pc, pt);
        else if (pt) rt_log("[%s]   %5.1f%%  %s back to %08X (%.0f%%)", tag, pc, pt, top[i].lr, share);
        else rt_log("[%s]   %5.1f%%  %08X  from %08X (%.0f%%)", tag, pc, top[i].fn, top[i].lr, share);
    }
    if (t->lost) rt_log("[%s]   (%llu samples not placed: table full; counted in the total)", tag, (unsigned long long)t->lost);
}

static void vf_top_log(const char* tag, const char* what, const __typeof__(g_vf_win[0])* acc) {
    uint64_t all = 0;
    for (unsigned i = 0; i < VFMT_SLOTS; i++) all += acc[i].ticks + acc[i].setup;
    if (!all) return;
    rt_log("[%s] %s: vertex formats by decode and setup time (decode on the GP thread and the helper, setup per draw on the "
           "GP thread), top 5 of %.1f ms:", tag, what, all / 40500.0);
    static uint8_t taken[VFMT_SLOTS];
    memset(taken, 0, sizeof taken);
    for (int k = 0; k < 5; k++) {
        uint64_t best = 0;
        unsigned bi = 0;
        for (unsigned i = 0; i < VFMT_SLOTS; i++)
            if (!taken[i] && acc[i].ticks + acc[i].setup > best) { best = acc[i].ticks + acc[i].setup; bi = i; }
        if (!best) break;
        taken[bi] = 1;
        char d[256], t[200];
        vtxfmt_describe(&g_vf_key[bi], d, sizeof d);
        vtxfmt_timing(acc[bi].ticks, acc[bi].setup, acc[bi].verts, acc[bi].draws, g_vf_key[bi].layout, t, sizeof t);
        rt_log("[%s]   %5.1f%%  %s  %s", tag, 100.0 * best / all, t, d);
    }
}

/* the window of slow samples (since the last report): logged and emptied */
static void slow_window_report(const char* what) {
    if (!g_ps_win.total) return;
    if (line_cap_take(&g_prof_cap)) {
        prof_top_log("profile-slow", what, &g_ps_win, 25, g_win_secs);
        vf_top_log("profile-slow", what, g_vf_win);
    }
    prof_table_clear(&g_ps_win);
    memset(g_vf_win, 0, sizeof g_vf_win);
    g_win_secs = 0;
}

static void session_report(const char* when, int full) {
    rt_log("[profile-session] %s: %llu slow seconds in %u stretches, %llu normal, %llu not measured (paused, HOME, sleep, "
           "before the first frame); slow lines written %u, not written %u (after 300, every 5th slow second; 2000 at most); profile reports not written %u; "
           "sampler thread CPU %.1f ms in all",
           when, g_slow.slow_total, g_slow.stretch_no, g_slow.normal_total, g_slow.skip_total, g_slow_cap.written,
           g_slow_cap.suppressed, g_prof_cap.suppressed, g_sampler_cpu_ns / 1e6);
    static uint64_t reported;  /* slow samples at the last full list: unchanged, the list is not repeated */
    if (full > 1 || g_ps_ses.total != reported) {
        reported = g_ps_ses.total;
        prof_top_log("profile-session", "slow seconds, whole session", &g_ps_ses, 25, g_ses_secs);
        vf_top_log("profile-session", "slow seconds, whole session", g_vf_ses);
    }
    if (full) prof_top_log("profile-session", "normal seconds, whole session (for comparison)", &g_ps_norm, 15, g_norm_secs);
}

static void perf_exit_report(void) {
    if (!g_ps_started) return;
    mutexLock(&g_ps_lock);
    if (g_slow.in_stretch) slow_window_report("slow stretch still under way at exit");
    else slow_window_report("slow seconds since the last report");
    session_report("at exit", 2);
    mutexUnlock(&g_ps_lock);
}

static PerfTotals perf_read(void) {
    PerfTotals t;
    memset(&t, 0, sizeof t);
    pace_perf_totals(&t);
    gx_perf_totals(&t);
    render_perf_totals(&t);
    return t;
}

static uint64_t g_h0_run_max_us;  /* helper0's longest run between yields in the last second (gx_render.c) */
uint64_t gx_helper0_run_max_take(void);

/* the one-line breakdown of a slow second (or the one after it) */
static void slow_line(const PerfTotals* a, const PerfTotals* b, uint64_t elapsed_ns, double now_s, int kind, uint64_t samples) {
    const double tk = 1.0 / 40500.0;  /* ticks -> ms */
    double fps = slow_fps((unsigned)(b->shown - a->shown), elapsed_ns);
    double flips = (double)(b->flips - a->flips), gpf = (double)(b->gp_frames - a->gp_frames);
    double rtf = (double)(b->rt_frames - a->rt_frames), gpuf = (double)(b->gpu_frames - a->gpu_frames);
    double spf = (double)(b->gpu_split_frames - a->gpu_split_frames);
    double fl = flips > 0 ? flips : 1, gp = gpf > 0 ? gpf : 1, rt = rtf > 0 ? rtf : 1, gu = gpuf > 0 ? gpuf : 1, sp = spf > 0 ? spf : 1;
    double work = (b->work_ns - a->work_ns) / 1e6 / fl, idle = (b->idle_ticks - a->idle_ticks) * tk / fl;
    double ring = (b->ring_wait - a->ring_wait) * tk / fl;  /* inside work: blocked on a full GP ring */
    double own = work > ring ? work - ring : 0;
    double busy = (b->gp_busy - a->gp_busy) * tk / gp;
    double draw = (b->gp_draw - a->gp_draw) * tk / gp, take = (b->gp_take_wait - a->gp_take_wait) * tk / gp;
    double drawx = draw > take ? draw - take : 0, parse = busy > drawx ? busy - drawx : 0;
    double dec = (b->gp_dec - a->gp_dec) * tk / gp, decw = (b->gp_dec_wait - a->gp_dec_wait) * tk / gp;
    double helper = (b->gp_helper - a->gp_helper) * tk / gp, state = (b->gp_state - a->gp_state) * tk / gp;
    double vsetup = (b->gp_vsetup - a->gp_vsetup) * tk / gp, vdec = (b->gp_vdec - a->gp_vdec) * tk / gp;
    double hud = (b->gp_hud - a->gp_hud) * tk / gp;
    /* the decode split per frame (GP thread, helper1, helper0) and audio frames per second */
    double dj[3], dv[3];
    for (int k = 0; k < 3; k++) {
        dj[k] = (b->dec_jobs[k] - a->dec_jobs[k]) / gp;
        dv[k] = (b->dec_verts[k] - a->dec_verts[k]) / gp;
    }
    double h0ms = (b->h0_ticks - a->h0_ticks) * tk / gp;
    double tko = (b->h0_takeovers - a->h0_takeovers) / gp, guard = (b->h0_guard_ticks - a->h0_guard_ticks) * tk / gp;
    double axps = elapsed_ns ? (b->ax_frames - a->ax_frames) * 1e9 / (double)elapsed_ns : 0;
    /* waking the decode helper: a part of the per-draw setup (shown inside it, not added to any total) */
    double wake = (b->gp_wake - a->gp_wake) * tk / gp, wlock = (b->gp_wake_lock - a->gp_wake_lock) * tk / gp;
    double wakes = (b->gp_wakes - a->gp_wakes) / gp;
    double phit = (b->plan_hits - a->plan_hits) / gp, pmiss = (b->plan_misses - a->plan_misses) / gp;
    double tex = (b->gp_tex - a->gp_tex) * tk / gp, gpwait = (b->gp_wait - a->gp_wait) * tk / gp;
    double rbusy = (b->rt_busy_ns - a->rt_busy_ns) / 1e6 / rt, rwait = (b->rt_gpu_wait_ns - a->rt_gpu_wait_ns) / 1e6 / rt;
    double rrec = rbusy > rwait ? rbusy - rwait : 0;  /* recording: execute() less its wait for the GPU */
    double rsetup = (b->rt_setup_ns - a->rt_setup_ns) / 1e6 / rt, rlist = (b->rt_list_ns - a->rt_list_ns) / 1e6 / rt;
    double rup = (b->rt_upload_ns - a->rt_upload_ns) / 1e6 / rt, rov = (b->rt_overlay_ns - a->rt_overlay_ns) / 1e6 / rt;
    double rother = rrec > rsetup + rlist + rov ? rrec - rsetup - rlist - rov : 0;
    double cms[RTC_PARTS], cmb[RTC_PARTS], csum = 0;  /* the copies: ms and MB per frame */
    for (int k = 0; k < RTC_PARTS; k++) {
        cms[k] = (b->rt_copy_ns[k] - a->rt_copy_ns[k]) / 1e6 / rt;
        cmb[k] = (b->rt_copy_bytes[k] - a->rt_copy_bytes[k]) / 1048576.0 / rt;
        csum += cms[k];
    }
    double cother = rsetup > csum ? rsetup - csum : 0;  /* texture preparation, binding, the bloom scan */
    double nunis = (b->rt_unis - a->rt_unis) / rt, nxtabs = (b->rt_xtabs - a->rt_xtabs) / rt;
    double ubocpu = (b->rt_ubo_cpu_ns - a->rt_ubo_cpu_ns) / 1e6 / rt;
    double din = (b->rt_draws_in - a->rt_draws_in) / rt, dout = (b->rt_draws_out - a->rt_draws_out) / rt;
    double gpu = (b->gpu_ns - a->gpu_ns) / 1e6 / gu;
    double part[GPU_PARTS];
    for (int k = 0; k < GPU_PARTS; k++) part[k] = (b->gpu_part_ns[k] - a->gpu_part_ns[k]) / 1e6 / sp;
    /* the largest per-frame time of the four stages that run in parallel (each on its own core, or the GPU), each
     * without its waits for the next one: game thread work less its waits for the GP ring, GP thread busy (its
     * render-thread waits already out), render thread recording (its GPU wait out), GPU time */
    const char* names[4] = {"game thread", "GP thread", "render thread recording", "GPU"};
    double v[4] = {own, busy, rrec, gpuf > 0 ? gpu : 0};
    int lim = 0;
    for (int k = 1; k < 4; k++) if (v[k] > v[lim]) lim = k;
    char clk[96];
    platform_clocks_str(clk, sizeof clk);  /* ", CPU x / GPU y / memory z MHz handheld" */
    const char* an = pso_area_name(b->area);
    rt_log("[slow] %.0f s: %.1f fps shown%s, %llu profiler samples | game thread %.1f ms/frame work (of it waiting for "
           "the GP ring %.1f), guest idle %.1f (%.0f game frames) | GP thread %.1f ms/frame busy: parsing and other %.1f, vertex decode %.1f "
           "[per-draw setup %.2f (of it waking the helper %.3f ms, %.1f wakes, of it waiting for the lock %.3f), decoding on this thread %.2f, waiting for the helper %.2f, HUD placement %.2f; draw plans per frame "
           "%.0f reused, %.0f made] + helper %.1f (decode split: GP thread %.0f draws %.0f vertices, helper1 %.0f jobs %.0f vertices, "
           "helper0 %.0f jobs %.0f vertices %.2f ms, helper0 longest run between yields %llu us, taken over from helper0 %.2f, "
           "waiting for helper0 to leave the pool %.3f ms), state snapshots %.1f, texture "
           "lookups %.1f; waiting for the render thread %.1f "
           "(%.0f frames); display lists %.1f called, %.1f skipped off-screen (%.1f draws, %.0f vertices), %.2f boxes made | render thread %.1f ms/frame: waiting for the GPU %.1f, recording %.1f (vertex and state copies %.1f "
           "[vertices %.2f ms %.2f MB, indices %.2f ms %.2f MB, XF chunk images %.2f ms %.2f MB, register blocks and chunk tables "
           "%.2f ms (on the CPU %.2f) %.2f MB, other setup %.2f; %.0f register blocks, %.0f chunk tables], draw list %.1f "
           "of it texture uploads %.1f, overlay and present %.1f, other %.1f; draws %.0f in, %.0f to the GPU) | GPU %.1f ms/frame: scene %.1f, EFB copies %.1f, picture "
           "options %.1f, upscale / present %.1f | per frame %.0f GX draws, %.0f vertices, %.0f primitives, %.0f fragment "
           "shader runs, EFB copies %.1f (from depth %.1f), indirect-texture draws %.1f, Z-texture draws %.1f | this "
           "second %llu texture uploads (%llu KB), %llu textures decoded, disc %llu KB |%s, internal %.2fx, %s | floor %u, "
           "area 0x%02X %s (%s) | audio %.0f AX frames/s | largest of the parallel per-frame times: %s%s",
           now_s, fps, kind == SEC_RECOVERY ? " (the second after a slow one)" : "", (unsigned long long)samples, work, ring,
           idle, flips, busy, parse, dec, vsetup, wake, wakes, wlock, vdec, decw, hud, phit, pmiss, helper, dj[0], dv[0], dj[1], dv[1],
           dj[2], dv[2], h0ms, (unsigned long long)g_h0_run_max_us, tko, guard, state, tex, gpwait, gpf,
           (b->dl_calls - a->dl_calls) / gp, (b->dl_skipped - a->dl_skipped) / gp, (b->dl_skip_draws - a->dl_skip_draws) / gp,
           (b->dl_skip_verts - a->dl_skip_verts) / gp, (b->dl_boxes - a->dl_boxes) / gp, rbusy, rwait, rrec,
           rsetup, cms[RTC_VTX], cmb[RTC_VTX], cms[RTC_IDX], cmb[RTC_IDX], cms[RTC_XFI], cmb[RTC_XFI], cms[RTC_UBO], ubocpu, cmb[RTC_UBO],
           cother, nunis, nxtabs, rlist, rup, rov, rother, din, dout, gpu, part[0], part[1], part[2], part[3],
           (b->draws - a->draws) / gp, (b->verts - a->verts) / gp, (b->prims - a->prims) / gu, (b->frag - a->frag) / gu,
           (b->efb_copies - a->efb_copies) / gp, (b->efb_copy_z - a->efb_copy_z) / gp, (b->ind_draws - a->ind_draws) / gp,
           (b->ztex_draws - a->ztex_draws) / gp, (unsigned long long)(b->tex_uploads - a->tex_uploads),
           (unsigned long long)((b->tex_upload_bytes - a->tex_upload_bytes) >> 10),
           (unsigned long long)(b->tex_decodes - a->tex_decodes), (unsigned long long)((b->disc_bytes - a->disc_bytes) >> 10),
           *clk ? clk + 1 : " clocks unknown", (double)settings_internal_scale(), settings_wide_k() > 1.0f ? "16:9" : "4:3",
           b->floor, b->area, *an ? an : "no name known", *pso_area_episode(b->area) ? pso_area_episode(b->area) : "?", axps,
           names[lim], v[lim] > 33.4 ? " (over the 33.3 ms of a 30 fps frame)" : "");
}

/* once a second, on the sampler thread */
static void perf_second(void) {
    uint64_t now = platform_now_ns();
    PerfTotals cur = perf_read();
    unsigned vn = gx_vtxfmt_totals(g_vf_now, VFMT_SLOTS);
    if (!g_pt_prev_ns) {
        thr_second();  /* the first reads: each thread's CPU time from here on */
        g_pt_prev = cur;
        g_pt_prev_ns = g_ps_t0_ns = now;
        memcpy(g_vf_prev, g_vf_now, sizeof g_vf_now);
        g_vf_prev_n = vn;
        prof_table_clear(&g_ps_sec);
        return;
    }
    uint64_t elapsed = now - g_pt_prev_ns;
    thr_second();
    g_h0_run_max_us = gx_helper0_run_max_take();
    unsigned gen = rt_pause_generation();
    int skip = rt_pause_bits() != 0 || gen != g_ps_pause_gen || appletGetFocusState() != AppletFocusState_InFocus ||
               g_pt_prev.shown == 0;
    g_ps_pause_gen = gen;
    double now_s = (now - g_ps_t0_ns) / 1e9;
    unsigned ev;
    mutexLock(&g_ps_lock);
    int kind = slow_second(&g_slow, (unsigned)(cur.shown - g_pt_prev.shown), elapsed, skip, now_s, &ev);
    if (ev & EV_STRETCH_BEGIN) {
        const char* an = pso_area_name(cur.area);
        rt_log("[slow] stretch %u begins at %.0f s (floor %u, area 0x%02X %s)", g_slow.stretch_no, now_s, cur.floor, cur.area,
               *an ? an : "no name known");
    }
    if (kind == SEC_SLOW || kind == SEC_RECOVERY) {
        int note;
        if (slow_line_take(&g_slow_cap, kind, &note)) {
            slow_line(&g_pt_prev, &cur, elapsed, now_s, kind, g_ps_sec.total);
            thr_slow_line((double)(cur.shown - g_pt_prev.shown));
        }
        if (note)
            rt_log("[slow] %u lines written: from now on one slow second in 5 gets a line (stretch and profile reports "
                   "go on as before; %u lines at most)", g_slow_cap.written, g_slow_cap.hard);
    }
    /* the samples of this second, and the vertex formats' growth in it */
    if (kind == SEC_SLOW) {
        prof_table_merge(&g_ps_win, &g_ps_sec);
        prof_table_merge(&g_ps_ses, &g_ps_sec);
        g_win_secs++;
        g_ses_secs++;
        for (unsigned i = 0; i < vn; i++) {
            /* a format's index in the copy can change as new ones appear: matched by layout */
            const VtxFmtTotals* c = &g_vf_now[i];
            const VtxFmtTotals* p = NULL;
            for (unsigned j = 0; j < g_vf_prev_n && !p; j++)
                if (!memcmp(&g_vf_prev[j], c, 6 * sizeof(uint32_t))) p = &g_vf_prev[j];
            uint64_t dv = c->verts - (p ? p->verts : 0), dd = c->draws - (p ? p->draws : 0), dt = c->ticks - (p ? p->ticks : 0);
            uint64_t ds = c->setup_ticks - (p ? p->setup_ticks : 0);
            if (!dt && !dv && !ds) continue;
            /* the accumulators are kept by layout too (g_vf_key) */
            unsigned k = 0;
            while (k < VFMT_SLOTS && (g_vf_ses[k].ticks || g_vf_ses[k].verts || g_vf_ses[k].setup) &&
                   memcmp(&g_vf_key[k], c, 6 * sizeof(uint32_t)))
                k++;
            if (k == VFMT_SLOTS) continue;
            g_vf_key[k] = *c;
            g_vf_win[k].verts += dv; g_vf_win[k].draws += dd; g_vf_win[k].ticks += dt; g_vf_win[k].setup += ds;
            g_vf_ses[k].verts += dv; g_vf_ses[k].draws += dd; g_vf_ses[k].ticks += dt; g_vf_ses[k].setup += ds;
        }
    } else if (kind != SEC_SKIP) {
        prof_table_merge(&g_ps_norm, &g_ps_sec);
        g_norm_secs++;
    }
    prof_table_clear(&g_ps_sec);
    if (ev & EV_STRETCH_END) {
        rt_log("[slow] stretch %u ended at %.0f s: %u slow seconds from %.0f s, %.1f fps on average in them, lowest %.1f",
               g_slow.stretch_no, now_s, g_slow.stretch_secs, g_slow.stretch_start_s, g_slow.stretch_fps_sum / g_slow.stretch_secs,
               g_slow.stretch_fps_min);
        char what[96];
        snprintf(what, sizeof what, "slow stretch %u (its slow seconds since the last report)", g_slow.stretch_no);
        slow_window_report(what);
    }
    static unsigned secs;
    secs++;
    if (secs % 10 == 0) slow_window_report("slow seconds in the last 10 s");
    if (secs % 60 == 0 && (g_ps_ses.total || g_ps_norm.total)) {
        uint64_t c = rt_thread_cpu_ns();
        if (c) g_sampler_cpu_ns = c;
        session_report("every 60 s", secs % 300 == 0);  /* the normal seconds' list every 5 minutes */
    }
    mutexUnlock(&g_ps_lock);
    g_pt_prev = cur;
    g_pt_prev_ns = now;
    memcpy(g_vf_prev, g_vf_now, sizeof g_vf_now);
    g_vf_prev_n = vn;
}

static int prof_thread(void* arg) {
    (void)arg;
    rt_thread_pin(2);
    rt_thread_name("profiler");
    /* one step above the GP thread and the timers on core 2: equal priorities are only rotated every 10 ms, so at
     * 0x3B a busy GP thread kept the sampler waiting and its samples bunched where the GP thread was idle. Each
     * wake is a few microseconds; the samples actually taken are logged with each report. */
    rt_thread_raise_priority();
    int old = getenv("SR_PROFILE") != NULL;
    uint64_t next_report = armGetSystemTick() + armNsToTicks(10000000000ull);
    uint64_t next_sec = armGetSystemTick() + armNsToTicks(1000000000ull);
    for (;;) {
        svcSleepThread(1000000);
        uint32_t fn = g_ppc_cur_fn, lr = fn >= 0xF0000000u && fn != PROF_RESUMED ? 0 : g_ppc_cur_lr;
        prof_table_add(&g_ps_sec, fn, lr, 1);
        if (old) prof_old_add(fn, lr);
        uint64_t t = armGetSystemTick();
        if (t >= next_sec) {
            perf_second();
            next_sec = t + armNsToTicks(1000000000ull);
        }
        if (old && t >= next_report) {
            prof_report();
            next_report = armGetSystemTick() + armNsToTicks(10000000000ull);
        }
    }
    return 0;
}

void sched_dump(void);
void mmio_dump(void);
unsigned long long gx_frames_presented(void);
static int stall_thread(void* arg) {
    (void)arg;
    rt_thread_pin(2);
    rt_thread_name("stall");
    unsigned long long last_frames = gx_frames_presented();
    unsigned still = 0;
    int reported = 0;
    uint64_t prev = armGetSystemTick();
    for (;;) {
        svcSleepThread(1000000000);
        clock_watch();
        uint64_t now = armGetSystemTick();
        double gap = armTicksToNs(now - prev) / 1e9;
        if (gap > 3.0) rt_log("[clock] the tick counter moved %.1f s during a 1 s wait (sleep or suspension)", gap);
        prev = now;
        unsigned long long f = gx_frames_presented();
        int rel_is_linked(void);  /* rel.c: a Sofdec movie (movie.rel) writes the XFB directly, no new frames */
        uint64_t resumed = rt_pause_last_end_ns();  /* paused by the menu (no frames on purpose), or just resumed */
        int paused = rt_pause_bits() != 0 || (resumed && platform_now_ns() - resumed < 6000000000ull);
        if (f != last_frames || appletGetFocusState() != AppletFocusState_InFocus || rel_is_linked() || paused) {
            if (reported && f != last_frames) rt_log("[stall] frames again after %u s", still);
            last_frames = f;
            still = 0;
            reported = 0;
            continue;
        }
        if (++still == 5 && !reported) {
            reported = 1;
            rt_log("[stall] no new frame for 5 s with focus (frame %llu, retrace %u): state follows", f, vi_field_count());
            mmio_dump();
            sched_dump();
            fflush(stderr);
        }
    }
    return 0;
}

void profile_register_thread(void) {}
void profile_start(void) {
    rt_thread_start(stall_thread, NULL);
    prof_table_init(&g_ps_sec, g_ps_sec_e, PS_SEC);
    prof_table_init(&g_ps_win, g_ps_win_e, PS_BIG);
    prof_table_init(&g_ps_ses, g_ps_ses_e, PS_BIG);
    prof_table_init(&g_ps_norm, g_ps_norm_e, PS_BIG);
    g_ps_started = 1;
    rt_atexit(perf_exit_report);
    rt_log("[profile] sampling the game core every 1 ms; slow seconds (under %.0f frames shown) get a [slow] line and "
           "[profile-slow] reports, the session a [profile-session] summary every 60 s and at exit%s", SLOW_FPS,
           getenv("SR_PROFILE") ? "; SR_PROFILE: all samples every 10 s too" : "");
    rt_thread_start(prof_thread, NULL);
}
void profile_dump(void) {}

void platform_sample_threads(void) {}  /* desktop debugging only */
