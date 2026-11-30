/* Renderer interface: the guest side (gx_render.c, on whichever thread writes the GX FIFO) turns the
 * GX command stream into per-frame command lists; a backend (render_gl.c on the desktop, deko3d on the
 * Switch) executes them on its own render thread. Shading is done by one "ubershader" pair that reads
 * the raw XF/BP register state (GxUniforms), so the backend stays thin and the GLSL is shared. */
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EFB_WIDTH 640
#define EFB_HEIGHT 528

/* Wide screen modes (settings_wide_k): two unused XF registers of each state carry the frame's EFB
 * width factor k (float bits; 0 or 1 = the original 640) and flags, for the backends (viewport,
 * scissor and copy X times k) and the vertex shader (gx.vert: 2D kept at 4:3 in the middle). A third
 * carries the field of view setting. The game's writes to them are ignored (gx_fifo.c). */
#define GX_XR_ASPECT 0x7C     /* game camera k / this screen's k (float bits; 0 or 1 = none): gx.vert narrows the
                               * perspective views when the room's camera is wider than this screen (online) */
#define GX_XR_FOV 0x7D        /* field of view scale (float bits; 0 or 1 = the game's): gx.vert */
#define GX_XR_WIDE_K 0x7E
#define GX_XR_WIDE_FLAGS 0x7F
#define GX_WIDE_HUD_43 1u     /* orthographic draws placed per draw (gx_render.c wide_anchor), not stretched */
#define GX_WIDE_HUD_EDGES 2u  /* ... and those left or right of the middle moved to that screen edge */
/* PSO 16:9 (pso_wide.h): this draw is a perspective draw placed like 2D (the game's HUD goes through its
 * perspective projection with a screen space matrix): gx.vert applies the vertex's anchor code to it as
 * to orthographic draws and leaves out the field of view setting; the backends map its viewport and
 * scissor X around the 4:3 middle (x + 320 (k - 1)) instead of times k, unless the scissor spans the width */
#define GX_WIDE_HUD_PERSP 4u
/* PSO 16:9, build B (pso_hud.h): this HUD draw's window was pinned to the left / right screen edge. Set on the
 * frame's states after the frame is complete (gx_render.c wide_units_finish); the backends shift the scissor by
 * -320 (k - 1) / +320 (k - 1) (gx.vert moves the vertices by the anchor code GX_ANCHOR_LEFT / RIGHT). Bits 8-15
 * name the window within the frame (0: none), so no state is shared by two windows. */
#define GX_WIDE_PIN_LEFT 8u
#define GX_WIDE_PIN_RIGHT 16u
#define GX_WIDE_UNIT_SHIFT 8
#define GX_WIDE_UNIT_MASK 0xFF00u
/* per draw, in every vertex's nrm[3] (gx.vert): 4:3 in the middle, moved to the left / right edge, or
 * stretched to the width (draws spanning the whole width: fades, backgrounds, screen effects).
 * GX_ANCHOR_FOLLOW + c (c = the piece's middle in clip X, -8..8): its middle kept, k times narrower about it */
enum { GX_ANCHOR_MIDDLE, GX_ANCHOR_LEFT, GX_ANCHOR_RIGHT, GX_ANCHOR_STRETCH };
#define GX_ANCHOR_FOLLOW 16.0f

/* one decoded vertex (the XF stage runs in the vertex shader). The shader reads every attribute as vec4 of
 * floats with the same values as before the compact storage: the colours are the 0..255 channel values read as
 * unorm8 (n / 255, what the decoder's tables gave), the texture matrix indices bytes read as uscaled (the same
 * whole number as a float). Two layouts, each draw in one (GxCmd.layout), in arrays of their own (GxFrame.vtx):
 *   common (64 bytes): pos, nrm, col, tmtx, tex[0] and tex[1]; the shader's a_tex23, a_tex45, a_tex67 read 0
 *   full  (112 bytes): everything, for draws with any of texture coordinates 2..7 in their vertex format
 * The common layout is the first 64 bytes of the full one, so the fields up to tex[1] are at the same offsets
 * in both and a GxVertex pointer into either array can read them (gx_vtx); tex[2..7] only in the full one. */
typedef struct GxVertex {
    float pos[4];        /*  0: xyz, w = position/normal matrix index (row address / 4... see gx_render.c) */
    float nrm[4];        /* 16: xyz, w = the wide screen anchor code (GX_ANCHOR_*, gx.vert) */
    uint8_t col[2][4];   /* 32: color0, color1 (RGBA 0..255); white when the vertex has none */
    uint8_t tmtx[8];     /* 40: texture matrix index per coordinate */
    float tex[8][2];     /* 48: texture coordinates 0..7 (the common layout ends after tex[1]) */
} GxVertex;
enum { GX_VL_COMMON, GX_VL_FULL, GX_VLAYOUTS };
#define GX_VSTRIDE_COMMON 64u
#define GX_VSTRIDE_FULL 112u
static inline uint32_t gx_vstride(int layout) { return layout == GX_VL_FULL ? GX_VSTRIDE_FULL : GX_VSTRIDE_COMMON; }
/* the layout a vertex format needs: full when any of texture coordinates 2..7 is present (VCD high word) */
static inline int gx_vlayout_for(uint32_t vcd_hi) { return (vcd_hi >> 4) & 0xFFF ? GX_VL_FULL : GX_VL_COMMON; }

/* XF memory 0x000-0x67F (matrices, lights) as chunks of 64 words: each frame keeps a pool of chunk
 * copies (GxFrame.xchunks); a state names the pool entry of each chunk (GxUniforms.xtab), so a state
 * change copies only the chunks the game rewrote. */
#define GX_XFM_CHUNK 64
#define GX_XFM_CHUNKS 26

/* the register state the shaders read, std140-compatible (uniform buffer binding 0); a new one only
 * when a BP or XF register changed */
typedef struct GxUniforms {
    uint32_t bp[256];         /* BP registers */
    uint32_t xfr[128];        /* XF registers 0x1000-0x107F */
    uint32_t konst[8];        /* TEV konstant colors (raw BP values) */
} GxUniforms;

/* the XF memory chunk table (uniform buffer binding 1, vertex stage): pool index of chunk i; a new one
 * whenever the game loaded matrices or lights, typically once per object */
typedef struct GxXTab {
    uint32_t xtab[32];        /* GX_XFM_CHUNKS used */
} GxXTab;

/* GXC_TEXBLIT: copy[0] source texture (an EFB copy), copy[1] destination (an EFB-copy texture of the size
 * the game samples it at), copy[2]/copy[3] the source's size in EFB pixels: into the destination's top
 * left corner (gx_texture.c gx_texture_lookup) */
enum { GXC_STATE, GXC_DRAW, GXC_COPY, GXC_PRESENT, GXC_TEXBLIT };
enum { GXP_TRIANGLES, GXP_LINES, GXP_POINTS };

typedef struct GxCmd {
    uint8_t type;
    uint8_t prim;             /* GXC_DRAW: GXP_* */
    uint8_t layout;           /* GXC_DRAW: GX_VL_*, the vertex array its indices refer to */
    uint8_t pad;
    uint32_t a, b;            /* DRAW: first index, index count. STATE: uniforms index, chunk table index */
    int32_t tex[8];           /* DRAW: texture ids per texmap (-1: none) */
    uint32_t copy[12];        /* COPY: see gx_render.c efb_copy */
} GxCmd;

/* a decoded texture, created on the guest side, uploaded by the backend */
typedef struct GxTexture {
    int id;
    uint32_t width, height;
    uint8_t* rgba;            /* width*height*4, owned by the cache; NULL for EFB-copy targets */
    int is_copy;              /* render target filled by an EFB copy */
    uint32_t gen;             /* bumped when the pixels change (backend re-uploads) */
} GxTexture;

typedef struct GxFrame {
    GxCmd* cmds; uint32_t ncmds, cap_cmds;
    uint8_t* vtx[GX_VLAYOUTS];                       /* each decoded vertex once, per layout (gx_vstride bytes each) */
    uint32_t nvtx[GX_VLAYOUTS], cap_vtx[GX_VLAYOUTS];
    uint32_t* idx; uint32_t nidx, cap_idx;           /* triangle/line/point lists (quads, strips, fans expanded) */
    GxUniforms* unis; uint32_t nunis, cap_unis;
    uint32_t* xchunks; uint32_t nxchunks, cap_xchunks;  /* XF memory chunk copies (GX_XFM_CHUNK words) */
    GxXTab* xtabs; uint32_t nxtabs, cap_xtabs;
    int* retired; uint32_t nretired, cap_retired;  /* texture ids to free after this frame */
    float wide_k;                                  /* EFB width factor of this frame (settings_wide_k) */
    int in_race;                                   /* the game is in a race (PC bloom: races only) */
} GxFrame;

/* vertex i of a layout's array (only the fields up to tex[1] for the common layout) */
static inline GxVertex* gx_vtx(const GxFrame* f, int layout, uint32_t i) {
    return (GxVertex*)(f->vtx[layout] + (size_t)i * gx_vstride(layout));
}

/* backend (render_gl.c / render_deko.c) */
extern volatile int g_render_counts_fps;      /* the backend shows the presented rate (PC in-between pictures) */
void render_start(void);                      /* creates the window and the render thread */
void render_submit(GxFrame* f);               /* hands a finished frame over; blocks while the
                                                 previous one is still being drawn */
GxFrame* render_take_free_frame(void);        /* an empty frame to fill */
GxTexture* gx_texture_get(int id);            /* backend side lookup */
void gx_texture_free(int id);                 /* backend: a retired texture is no longer in use */
int render_poll_quit(void);

#ifdef __cplusplus
}
#endif
