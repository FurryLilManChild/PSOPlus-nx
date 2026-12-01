/* The port's menu and frame rate counter drawn over the game's picture (runtime/src/menu.cpp: Dear
 * ImGui). Hold Minus (Switch) / Back or F1 (desktop) for half a second to open it; while it is open the
 * game sees no buttons. L / R switch pages, the D-pad moves, A chooses, B closes.
 * The image is drawn in software (menu_raster.cpp) and composited by the backend over the presented
 * picture, scaled to the whole screen. Everything here runs on the render thread (which also pumps
 * input), except overlay_set_fps and overlay_set_banner. On the Switch the menu has no Quit Game (HOME closes games). */
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OVERLAY_W 1280
#define OVERLAY_H 720

enum { OV_UP = 1, OV_DOWN = 2, OV_LEFT = 4, OV_RIGHT = 8, OV_ACCEPT = 16, OV_BACK = 32, OV_MENU = 64, OV_TAB_L = 128, OV_TAB_R = 256 };

/* each input poll, with the OV_* buttons held: 1 while the game must see a neutral controller */
int overlay_input(unsigned held);
/* each input poll: player 1's right stick up/down (-100..100, up positive), scrolls the open menu's page */
void overlay_scroll_stick(int y);
/* the overlay image (OVERLAY_W x OVERLAY_H RGBA, premultiplied alpha) or NULL when there is nothing to
 * show; *version changes whenever the pixels do. box (may be NULL) gets the rectangle x0, y0, x1, y1
 * outside which the image is transparent (all 0: nothing to draw) */
const uint8_t* overlay_image(unsigned* version, int box[4]);
void overlay_set_fps(float fps);  /* any thread: the frame rate counter's figure (gx_render.c, every 30 frames) */
/* a message across the top of the screen until replaced; NULL or "" removes it (any thread) */
void overlay_set_banner(const char* text);
/* the menu's "Save screenshot": 1 once after it was chosen (the backend saves the next picture) */
int overlay_take_screenshot_request(void);
void overlay_request_screenshot(void);
/* the menu's "Controllers": 1 once after it was chosen (Switch: show the system's controller screen) */
int overlay_take_controllers_request(void);
/* the menu's "Quit game" (PC): 1 once after it was confirmed (the platform exits as when the window closes) */
int overlay_take_quit_request(void);
/* quit as if the window closed: the render thread exits at the end of its frame, never while it draws */
void overlay_request_quit(void);
/* Render thread only, after its last overlay call: stop the raster helper before ImGui/SDL teardown. */
void overlay_shutdown(void);
int overlay_menu_open(void);
/* the menu's cost since the last call, for the [pace] lines (any thread): pictures drawn by the helper
 * thread (wall ms in all and the longest; CPU ms when cpu_known), ImGui frames run on the render thread */
typedef struct OverlayStats {
    unsigned pictures, ui_frames;
    double draw_ms, draw_max_ms, draw_cpu_ms, ui_ms, ui_max_ms;
    int cpu_known, open;
} OverlayStats;
void overlay_take_stats(OverlayStats* s);
void overlay_menu_toggle(void);                    /* touch controls: open/close the menu at once */
void overlay_pointer(float x, float y, int down);  /* touch on the open menu (overlay pixels) */
/* PC mouse on the open menu (overlay pixels; button 0 left, 1 right, 2 middle; wheel in lines, + = up) */
void overlay_mouse_pos(float x, float y);
void overlay_mouse_button(int button, int down);
void overlay_mouse_wheel(float dx, float dy);

#ifdef __cplusplus
}
#endif
