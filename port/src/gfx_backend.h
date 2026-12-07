/*
 * 3DS port: interface between the display-list interpreter (gfx_f3d.c, which
 * sees N64 types) and the citro3d backend (gfx_c3d.c, which sees libctru
 * types). Only plain C types here, because the two type systems clash.
 */
#ifndef PORT_GFX_BACKEND_H
#define PORT_GFX_BACKEND_H

/* One vertex as the GPU reads it. Position is already in the 3DS clip space
   (screen rotation and depth range applied), colour is 0..255 per channel. */
typedef struct
{
    float x, y, z, w;
    unsigned char r, g, b, a;
    float u, v;
} GfxVtx;

/* Texture-combiner sources, operands and functions. The values equal
   citro3d's GPU_TEVSRC / GPU_TEVOP_* / GPU_COMBINEFUNC (checked in gfx_c3d.c). */
enum
{
    GB_SRC_SHADE    = 0x00,   /* GPU_PRIMARY_COLOR (vertex colour) */
    GB_SRC_TEXEL    = 0x03,   /* GPU_TEXTURE0 */
    GB_SRC_BUFFER   = 0x0D,   /* GPU_PREVIOUS_BUFFER: holds the N64 ENV colour */
    GB_SRC_CONSTANT = 0x0E,   /* GPU_CONSTANT: per-stage colour */
    GB_SRC_PREVIOUS = 0x0F,   /* GPU_PREVIOUS */

    GB_OP_COLOR = 0, GB_OP_ONE_MINUS_COLOR = 1, GB_OP_ALPHA = 2, GB_OP_ONE_MINUS_ALPHA = 3,
    GB_AOP_ALPHA = 0, GB_AOP_ONE_MINUS_ALPHA = 1,

    GB_FN_REPLACE = 0, GB_FN_MODULATE = 1, GB_FN_ADD = 2, GB_FN_INTERPOLATE = 4,
    GB_FN_SUBTRACT = 5, GB_FN_MULTIPLY_ADD = 8,
};

#define GB_MAX_STAGES 6

typedef struct
{
    unsigned char srcRgb[3], opRgb[3], fnRgb;
    unsigned char srcA[3], opA[3], fnA;
    unsigned int  constant;          /* 0xAABBGGRR */
} GfxStage;

enum { GB_BLEND_NONE, GB_BLEND_ALPHA, GB_BLEND_CONST_ALPHA, GB_BLEND_ADD, GB_BLEND_KEEP_DEST };

typedef struct
{
    int          numStages;
    GfxStage     stage[GB_MAX_STAGES];
    unsigned int bufferColor;        /* 0xAABBGGRR */

    void *texture;                   /* from gfxb_tex_create, or NULL */
    int   texLinear;                 /* bilinear filtering */
    int   texWrapS, texWrapT;        /* 0 repeat, 1 mirror, 2 clamp */

    int          blend;              /* GB_BLEND_* */
    unsigned int blendColor;         /* 0xAABBGGRR, for GB_BLEND_CONST_ALPHA */
    int          alphaTestRef;       /* 0 = off, else pass when alpha >= ref */
    int          depthTest, depthWrite, depthAlways, decal;
    int          colorWrite;

    /* Scissor in 3DS screen pixels (400x240, origin top-left), exclusive. */
    int scissorX0, scissorY0, scissorX1, scissorY1;
} GfxDrawState;

/* Set up citro3d (called once, from the boot thread). */
void gfxb_init(void);

/* Start drawing a frame, if not already started. */
void gfxb_frame_begin(void);

/* Finish the frame and show it. */
void gfxb_frame_end(void);

/* Space for vertices in GPU-visible memory; *room receives how many fit. */
GfxVtx *gfxb_vertices(int *room);

/* Draw `count` triangle vertices written at gfxb_vertices() with `state`. */
void gfxb_draw(const GfxDrawState *state, int count);

/* Textures from RGBA8 pixels (one u32 = 0xRRGGBBAA per texel, row-major,
   first row = texture coordinate t = 0). Width/height must be powers of two
   from 8 to 1024. Deleting is deferred until the GPU is done with the frame. */
void *gfxb_tex_create(const unsigned int *rgba, int width, int height);
void  gfxb_tex_delete(void *tex);
/* Free GPU-visible memory in bytes, and a way to get deleted textures' memory
   back right away (ends the current frame early if one is being drawn). */
unsigned long gfxb_free_bytes(void);
void  gfxb_reclaim(void);

/* Bottom-screen counters for test builds. */
void gfxb_stats(unsigned *drawCalls, unsigned *vertices);

#endif
