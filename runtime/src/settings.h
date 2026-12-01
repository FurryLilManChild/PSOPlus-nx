/* User options (the hold-Minus menu, menu.cpp), saved as settings.ini in the game's folder (Switch:
 * sdmc:/switch/psoplus/settings.ini). A missing file means the defaults. */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* SCREEN_FIT: the window's (or screen's) aspect, 4:3 to 32:9, with a wider picture (not stretched) */
/* 2 was "16:9 stretched" (removed 2026-11-06): a saved 2 reads as SCREEN_WIDE */
enum { SCREEN_4_3, SCREEN_WIDE, SCREEN_REMOVED_2, SCREEN_FIT, SCREEN_MODES };

/* Switch button map (menu > Controls): for each GameCube input, the Switch button that presses it. Used for
 * the Pro Controller, a Joy-Con pair and handheld mode, all four players; a single Joy-Con held sideways keeps
 * its fixed layout (input_hid.c). Minus is not offered: holding it always opens the menu. */
enum { GC_IN_A, GC_IN_B, GC_IN_X, GC_IN_Y, GC_IN_Z, GC_IN_L, GC_IN_R, GC_IN_START, GC_IN_UP, GC_IN_DOWN, GC_IN_LEFT,
       GC_IN_RIGHT, GC_INPUTS };
enum { SW_NONE, SW_A, SW_B, SW_X, SW_Y, SW_L, SW_R, SW_ZL, SW_ZR, SW_PLUS, SW_LSTICK, SW_RSTICK, SW_UP, SW_DOWN,
       SW_LEFT, SW_RIGHT, SW_BUTTONS };

typedef struct Settings {
    int screen;    /* SCREEN_*: 4:3 letterboxed, 16:9 widescreen (patched cameras), 16:9 stretched, fit window */
    int perf_overlay;  /* the frame rate counter ("30 FPS") in the top left corner; off by default */
    int resolution;  /* RES_*: internal resolution of the Switch renderer (the PC build keeps 2x) */
    int fullscreen;     /* PC: borderless fullscreen window (F11 / Alt+Enter, or the menu); unused on the Switch */
    int framerate;      /* FR_*: what happens when a frame takes longer than a 60 Hz retrace (frame_pacing.c) */
    int handheld_gpu;   /* Switch: Nintendo's 384 MHz handheld GPU configuration (platform_set_handheld_gpu) */
    int hud_stretch;    /* SCREEN_WIDE: 2D (HUD, menus) stretched to the width instead of 4:3 in the middle;
                           SCREEN_FIT always moves the HUD to the screen edges */
    int hud_edges;      /* PSO, SCREEN_WIDE: the HUD windows at the screen edges (1, default) or 4:3 in the middle (0)
                           (pso_hud.h, gx_render.c wide_units_finish) */
    int fov;            /* field of view in percent of the game's (FOV_MIN..FOV_MAX, 100 = original) */
    int pc_scale;       /* PC: internal resolution, 1-4 x 640x528 (2 = the old fixed 2x) */
    int msaa;           /* PC: anti-aliasing samples per pixel, 1 (off), 2, 4 or 8 */
    /* PC: bloom and colour grading of the 3D picture (render_gl.c post_process; the HUD is drawn after it) */
    int bloom;          /* glow strength in percent, 0 (off)..100 */
    int grade_bright;   /* brightness -50..50 (0 = as is) */
    int grade_contrast; /* contrast in percent, 50..150 (100 = as is) */
    int grade_sat;      /* saturation in percent, 0..200 (100 = as is) */
    int grade_warm;     /* warmth -50 (cooler, bluer)..50 (warmer, redder) */
    int char_light;     /* PC: 1 = lighting of lit 3D draws per pixel (gx.frag PERPIXEL_LIGHT), 0 = per vertex */
    int pc_fps;         /* PC: pictures per second, with in-between pictures (render_gl.c): 0 = the game's own
                           (60, or 30 in its 30 fps mode), PC_FPS_UNLIMITED, or one of settings_pc_fps_presets */
    int pad_background; /* PC: controllers keep working while the window is not focused (SDL hint) */
    int sharpness;      /* PC: FSR 1 RCAS sharpening of the final picture in percent, 0 (off)..100 */
    int update_check;   /* PC: ask GitHub at start-up whether a newer release exists (update_check.c) */
    int cpu_clock;      /* Switch: CPU clock in MHz while the game has focus, 0 = stock (1020, the system decides);
                           else 1224, 1428 or 1785 (platform_set_cpu_clock) */
    int pad_map[GC_INPUTS];  /* Switch: SW_* for each GC_IN_*; saved as map_<input>=<button> (settings.c) */
    int right_stick;    /* RIGHT_STICK_*: what the right stick (the GameCube C-stick) does in the field (cam_stick.c) */
    int cam_invert_x;   /* right stick camera: 1 = left and right turn the other way */
    int cam_invert_y;   /* right stick camera: 1 = up and down move the camera the other way */
    int skip_offscreen; /* 1: the GP thread skips display lists wholly outside the view (gx_fifo.c, gx_dlcull.h;
                           speed test 4, on by default in that test build) */
    /* online play (net_native.c): the DNS server(s) asked for the game's server names, "a.b.c.d" or
     * "a.b.c.d:port", or two of them separated by a comma (the second asked when the first does not answer).
     * Empty (the default): Schtserv's 3.18.217.27, then its older 144.217.87.48. Saved as net_dns=... */
    char net_dns[48];
    /* online play: the server whose address the game gets for its server names, looked up with the system's
     * resolver (a host name, or an IPv4 address used as it is; "off": the DNS servers above only). Default
     * SETTINGS_NET_SERVER_DEFAULT; saved as net_server=... */
    char net_server[64];
} Settings;

enum { FR_60, FR_AUTO, FR_30, FR_MODES };
/* RIGHT_STICK_MENUS: the original game (the C-stick's direction buttons); RIGHT_STICK_CAMERA: in single-player
 * view it turns the follow camera and moves its eye height, and it is the game's again while a window is open */
enum { RIGHT_STICK_MENUS, RIGHT_STICK_CAMERA, RIGHT_STICK_MODES };
enum { PC_FPS_UNLIMITED = -1 };
/* the PC frame rate presets (F1 > Performance): 30 = the game's 30 fps mode, 60 = as the game draws,
 * the others with in-between pictures; 0-terminated, PC_FPS_UNLIMITED last */
extern const int settings_pc_fps_presets[];
int settings_pc_fps_valid(int v);

enum { RES_1X, RES_1_5X, RES_2X, RES_1_25X, RES_MODES };  /* saved by number: 1.25x was added last (2026-11-14) */

enum { FOV_MIN = 80, FOV_MAX = 130 };
enum { PC_SCALE_MIN = 1, PC_SCALE_MAX = 4 };  /* 5x-6x tanked the fps on the maintainer's PC (2026-11-07) */

extern Settings g_settings;
extern volatile double g_aspect_scale;  /* camera aspect factor (gx_render.c, GX_XR_ASPECT) */
extern volatile double g_fov_scale;     /* field of view multiplier (gx_render.c, GX_XR_FOV; gx.vert) */

void settings_load(void);   /* at start-up: reads the file, applies */
int settings_handheld_pc(void);  /* Steam Deck / gamescope (first-run defaults, window size) */
void settings_apply(void);  /* after a change: applies, saves and logs */
float settings_display_aspect(void);  /* of the presented picture: 4/3, 16/9 or the window's */
/* the wide modes draw a wider EFB instead of stretching: its width is 640 x this (1 = the original);
 * the backends scale viewports, scissors and copies by it (gx_render.c frame start) */
float settings_wide_k(void);  /* this machine's EFB width factor (its own screen shape) */
float settings_game_k(void);  /* the game's camera aspect factor (game state; online: the room's) */
/* backends: the window's or screen's aspect (width / height), for SCREEN_FIT; cheap when unchanged */
void settings_set_window_aspect(float aspect);
const char* settings_screen_name(int mode);
/* online sessions, recordings and replays (netplay.c): the camera aspect is game state, so it is fixed
 * for the whole run, the same on every machine (EFB width factor k; 0 = not fixed). Screen settings
 * and window size changes then only change how the picture is shown. */
void settings_fix_wide_k(float k);
int settings_cpu_clock_valid(int mhz);  /* 0 (stock), 1224, 1428 or 1785 */
#define SETTINGS_NET_SERVER_DEFAULT "psobb.dyndns.org"  /* Schtserv (ragol.org's Action Replay code for US v1.02 Plus) */
extern const int settings_pad_map_default[GC_INPUTS];  /* the original layout (A = A, Z = R, L / R = ZL / ZR, ...) */
const char* settings_gc_input_label(int in);   /* "A", "START", "D-pad up" */
const char* settings_sw_button_label(int sw);  /* "ZR", "+ (Plus)", "None" */
int settings_wide_k_fixed(void);
const char* settings_resolution_name(int res);
const char* settings_framerate_name(int mode);
float settings_internal_scale(void);  /* 1, 1.25, 1.5 or 2 */

#ifdef __cplusplus
}
#endif
