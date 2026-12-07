/*
 * 3DS port: citro3d backend for the N64 display-list interpreter.
 *
 * gfx_f3d.c turns display lists into triangles that are already transformed,
 * lit and in the 3DS's clip space, plus a description of the fragment state
 * (texture combiner stages, blending, depth). This file only hands those to
 * the GPU: one vertex buffer per frame, a pass-through vertex shader, and
 * textures converted to the GPU's tiled RGBA8 layout.
 */
#include <3ds.h>
#include <citro3d.h>
#include <stdlib.h>
#include <string.h>
#include "gfx_backend.h"
#include "plat.h"

#include "n64_shbin.h"   /* from port/shaders/n64.v.pica (picasso + bin2s) */

_Static_assert((int)GB_SRC_SHADE == (int)GPU_PRIMARY_COLOR && (int)GB_SRC_TEXEL == (int)GPU_TEXTURE0 &&
               (int)GB_SRC_BUFFER == (int)GPU_PREVIOUS_BUFFER && (int)GB_SRC_CONSTANT == (int)GPU_CONSTANT &&
               (int)GB_SRC_PREVIOUS == (int)GPU_PREVIOUS, "TEV source values");
_Static_assert((int)GB_OP_ONE_MINUS_ALPHA == (int)GPU_TEVOP_RGB_ONE_MINUS_SRC_ALPHA &&
               (int)GB_AOP_ONE_MINUS_ALPHA == (int)GPU_TEVOP_A_ONE_MINUS_SRC_ALPHA, "TEV operand values");
_Static_assert((int)GB_FN_INTERPOLATE == (int)GPU_INTERPOLATE && (int)GB_FN_MULTIPLY_ADD == (int)GPU_MULTIPLY_ADD &&
               (int)GB_FN_SUBTRACT == (int)GPU_SUBTRACT && (int)GB_FN_MODULATE == (int)GPU_MODULATE, "TEV function values");

#define DISPLAY_TRANSFER_FLAGS \
    (GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) | \
     GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) | \
     GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))

#define MAX_VERTICES 65536

static C3D_RenderTarget *s_target;
static DVLB_s           *s_dvlb;
static shaderProgram_s   s_program;
static GfxVtx           *s_vbo;
static int               s_vboFirst;     /* first vertex not yet drawn */
static int               s_vboFlushed;   /* vertices already flushed from the CPU cache */
static int               s_inFrame;
static unsigned          s_drawCalls, s_vertexCount;

/* Deleted textures are freed at the next frame begin, once the GPU is idle. */
#define MAX_DEFERRED 512
static C3D_Tex *s_deferred[MAX_DEFERRED];
static int      s_deferredCount;

void gfxb_init(void)
{
    C3D_AttrInfo *attr;
    C3D_BufInfo  *buf;

    if (!C3D_Init(C3D_DEFAULT_CMDBUF_SIZE * 4))
        plat_panic("Could not start the 3D graphics library.");

    s_target = C3D_RenderTargetCreate(240, 400, GPU_RB_RGBA8, GPU_RB_DEPTH24_STENCIL8);
    if (!s_target)
        plat_panic("Could not create the screen render target.");
    C3D_RenderTargetSetOutput(s_target, GFX_TOP, GFX_LEFT, DISPLAY_TRANSFER_FLAGS);

    s_dvlb = DVLB_ParseFile((u32 *)n64_shbin, n64_shbin_size);
    shaderProgramInit(&s_program);
    shaderProgramSetVsh(&s_program, &s_dvlb->DVLE[0]);
    C3D_BindProgram(&s_program);

    attr = C3D_GetAttrInfo();
    AttrInfo_Init(attr);
    AttrInfo_AddLoader(attr, 0, GPU_FLOAT, 4);          /* v0: position */
    AttrInfo_AddLoader(attr, 1, GPU_UNSIGNED_BYTE, 4);  /* v1: colour (0..255) */
    AttrInfo_AddLoader(attr, 2, GPU_FLOAT, 2);          /* v2: texture coordinate */

    s_vbo = linearAlloc(MAX_VERTICES * sizeof(GfxVtx));
    if (!s_vbo)
        plat_panic("Not enough GPU memory for the vertex buffer.");
    buf = C3D_GetBufInfo();
    BufInfo_Init(buf);
    BufInfo_Add(buf, s_vbo, sizeof(GfxVtx), 3, 0x210);

    C3D_CullFace(GPU_CULL_NONE);          /* gfx_f3d.c culls on the CPU */
    C3D_TexEnvBufUpdate(C3D_Both, 0);     /* the buffer only ever holds its initial colour */
}

static void freeDeferred(void)
{
    int i;
    for (i = 0; i < s_deferredCount; i++)
    {
        C3D_TexDelete(s_deferred[i]);
        free(s_deferred[i]);
    }
    s_deferredCount = 0;
}

void gfxb_frame_begin(void)
{
    if (s_inFrame)
        return;
    C3D_FrameBegin(0);   /* waits until the GPU has finished the previous frame */
    s_inFrame = 1;

    freeDeferred();   /* the GPU no longer uses them */

#ifdef PORT_GFX_SOLID
    C3D_RenderTargetClear(s_target, C3D_CLEAR_ALL, 0x802000FF, 0);   /* debug: dark blue */
#else
    C3D_RenderTargetClear(s_target, C3D_CLEAR_ALL, 0x000000FF, 0);
#endif
    C3D_FrameDrawOn(s_target);
    s_vboFirst = s_vboFlushed = 0;
    s_drawCalls = s_vertexCount = 0;
}

static void flushVertices(void)
{
    if (s_vboFirst > s_vboFlushed)
    {
        GSPGPU_FlushDataCache(s_vbo + s_vboFlushed, (s_vboFirst - s_vboFlushed) * sizeof(GfxVtx));
        s_vboFlushed = s_vboFirst;
    }
}

void gfxb_frame_end(void)
{
    if (!s_inFrame)
        return;
    flushVertices();
    C3D_FrameEnd(0);
    s_inFrame = 0;
}

GfxVtx *gfxb_vertices(int *room)
{
    gfxb_frame_begin();
    *room = MAX_VERTICES - s_vboFirst;
    return s_vbo + s_vboFirst;
}

static u32 blendFactor(int b, int src)
{
    switch (b)
    {
    case GB_BLEND_ALPHA:       return src ? GPU_SRC_ALPHA : GPU_ONE_MINUS_SRC_ALPHA;
    case GB_BLEND_CONST_ALPHA: return src ? GPU_CONSTANT_ALPHA : GPU_ONE_MINUS_CONSTANT_ALPHA;
    case GB_BLEND_ADD:         return GPU_ONE;
    case GB_BLEND_KEEP_DEST:   return src ? GPU_ZERO : GPU_ONE;
    default:                   return src ? GPU_ONE : GPU_ZERO;
    }
}

void gfxb_draw(const GfxDrawState *st, int count)
{
    int i;
    GPU_WRITEMASK mask;

    if (count <= 0)
        return;
#ifdef PORT_GFX_SOLID
    {
        /* Debug: every draw as plain vertex colour + red tint, no depth, blend or scissor. */
        static GfxDrawState dbg;
        static int n;
        dbg = *st;
        dbg.numStages = 1;
        __builtin_memset(&dbg.stage[0], 0, sizeof(dbg.stage[0]));
        dbg.stage[0].srcRgb[0] = GB_SRC_CONSTANT; dbg.stage[0].fnRgb = GB_FN_REPLACE;
        dbg.stage[0].srcA[0] = GB_SRC_CONSTANT; dbg.stage[0].fnA = GB_FN_REPLACE;
        dbg.stage[0].constant = 0xFF000000u | (0x40u + ((n++ * 37u) & 0xBF));
        dbg.texture = 0; dbg.blend = GB_BLEND_NONE; dbg.alphaTestRef = 0;
        dbg.depthTest = dbg.depthWrite = dbg.depthAlways = 0; dbg.colorWrite = 1;
        dbg.scissorX0 = 0; dbg.scissorY0 = 0; dbg.scissorX1 = 400; dbg.scissorY1 = 240;
        st = &dbg;
    }
#endif

    for (i = 0; i < GB_MAX_STAGES; i++)
    {
        C3D_TexEnv *env = C3D_GetTexEnv(i);
        C3D_TexEnvInit(env);
        if (i < st->numStages)
        {
            const GfxStage *s = &st->stage[i];
            C3D_TexEnvSrc(env, C3D_RGB, s->srcRgb[0], s->srcRgb[1], s->srcRgb[2]);
            C3D_TexEnvOpRgb(env, s->opRgb[0], s->opRgb[1], s->opRgb[2]);
            C3D_TexEnvFunc(env, C3D_RGB, s->fnRgb);
            C3D_TexEnvSrc(env, C3D_Alpha, s->srcA[0], s->srcA[1], s->srcA[2]);
            C3D_TexEnvOpAlpha(env, s->opA[0], s->opA[1], s->opA[2]);
            C3D_TexEnvFunc(env, C3D_Alpha, s->fnA);
            C3D_TexEnvColor(env, s->constant);
        }
    }
    C3D_TexEnvBufColor(st->bufferColor);

    if (st->texture)
    {
        static const GPU_TEXTURE_WRAP_PARAM wraps[3] = { GPU_REPEAT, GPU_MIRRORED_REPEAT, GPU_CLAMP_TO_EDGE };
        C3D_Tex *tex = st->texture;
        GPU_TEXTURE_FILTER_PARAM f = st->texLinear ? GPU_LINEAR : GPU_NEAREST;
        C3D_TexSetFilter(tex, f, f);
        C3D_TexSetWrap(tex, wraps[st->texWrapS], wraps[st->texWrapT]);
        C3D_TexBind(0, tex);
    }

    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD,
                   blendFactor(st->blend, 1), blendFactor(st->blend, 0),
                   blendFactor(st->blend, 1), blendFactor(st->blend, 0));
    if (st->blend == GB_BLEND_CONST_ALPHA)
        C3D_BlendingColor(st->blendColor);
    C3D_AlphaTest(st->alphaTestRef > 0, GPU_GEQUAL, st->alphaTestRef);

    mask = (st->colorWrite ? GPU_WRITE_COLOR : 0) | (st->depthWrite ? GPU_WRITE_DEPTH : 0);
    if (st->depthAlways || (!st->depthTest && st->depthWrite))
        C3D_DepthTest(true, GPU_ALWAYS, mask);
    else if (st->depthTest)
        C3D_DepthTest(true, GPU_GEQUAL, mask);
    else
        C3D_DepthTest(false, GPU_ALWAYS, mask);
    /* Near is depth 1 and far 0; decals move slightly towards the viewer. */
    C3D_DepthMap(true, -1.0f, st->decal ? 1.0f / 8192 : 0.0f);

    /* The top screen is a 240x400 portrait buffer: screen x runs along the
       buffer's y axis (reversed) and screen y along its x axis (reversed). */
    {
        int l = 240 - st->scissorY1, r = 240 - st->scissorY0;
        int t = 400 - st->scissorX1, b = 400 - st->scissorX0;
        if (l < 0) l = 0;
        if (t < 0) t = 0;
        if (r > 240) r = 240;
        if (b > 400) b = 400;
        if (r <= l || b <= t)
        {
            s_vboFirst += count;   /* fully clipped: skip, but keep the slot */
            return;
        }
        C3D_SetScissor(GPU_SCISSOR_NORMAL, l, t, r, b);
    }

    C3D_DrawArrays(GPU_TRIANGLES, s_vboFirst, count);
    s_vboFirst += count;
    s_drawCalls++;
    s_vertexCount += count;

    /* A full command buffer would overflow: send what we have to the GPU. */
    if (C3D_GetCmdBufUsage() > 0.8f)
    {
        flushVertices();
        C3D_FrameSplit(0);
    }
}

/* Offset of texel (x, y) inside an 8x8 tile: x and y bits interleaved. */
static inline u32 morton(u32 x, u32 y)
{
    return (x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3);
}

void *gfxb_tex_create(const unsigned int *rgba, int width, int height)
{
    C3D_Tex *tex = malloc(sizeof(*tex));
    u32 *dst;
    int x, y;

    if (!tex)
        return NULL;
    if (!C3D_TexInit(tex, width, height, GPU_RGBA8))
    {
        free(tex);
        return NULL;
    }
    dst = tex->data;
    /* The GPU's t = 0 is the last stored row, so rows go in bottom-up. */
    for (y = 0; y < height; y++)
    {
        const unsigned int *row = rgba + (height - 1 - y) * width;
        u32 tileRow = (y >> 3) * (width >> 3) * 64;
        for (x = 0; x < width; x++)
            dst[tileRow + (x >> 3) * 64 + morton(x & 7, y & 7)] = row[x];
    }
    C3D_TexFlush(tex);
    return tex;
}

unsigned long gfxb_free_bytes(void)
{
    return linearSpaceFree();
}

void gfxb_reclaim(void)
{
    if (s_inFrame)
    {
        gfxb_frame_end();
        gfxb_frame_begin();   /* waits for the GPU, then frees deleted textures */
    }
    else
        freeDeferred();
}

void gfxb_tex_delete(void *tex)
{
    if (!tex)
        return;
    if (s_deferredCount == MAX_DEFERRED)
    {
        /* Rare: show what is drawn so far, which waits for the GPU and frees them. */
        gfxb_frame_end();
        gfxb_frame_begin();
    }
    s_deferred[s_deferredCount++] = tex;
}

void gfxb_stats(unsigned *drawCalls, unsigned *vertices)
{
    *drawCalls = s_drawCalls;
    *vertices  = s_vertexCount;
}
