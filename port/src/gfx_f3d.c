/*
 * 3DS port: N64 graphics, interpreted on the CPU and drawn with citro3d.
 *
 * The game builds Fast3D display lists (plus GoldenEye's TRI4 command) and
 * hands them to the RSP. Here those lists are walked directly:
 *
 *   - geometry (the RSP's job): matrices, the 16-vertex buffer, lighting,
 *     fog, texture coordinates and triangle culling are done on the CPU;
 *     vertices leave already in the 3DS's clip space;
 *   - pixels (the RDP's job): the colour combiner becomes texture-combiner
 *     stages, the blender becomes GPU blending, depth and alpha test;
 *     textures are read straight from RAM (where the game loaded them in N64
 *     byte order), converted to RGBA8 and cached.
 *
 * The N64 image (320x240) is drawn 1:1 in the middle of the 400x240 top
 * screen. Byte order: commands, vertices, matrices, lights and viewports are
 * host-order (the game writes them natively, asset_swap.c converts files);
 * texels and palettes are in N64 order.
 */
#include <ultra64.h>
#include "plat.h"
#include "port.h"
#include "gfx_backend.h"

#define N64_WIDTH   320
#define N64_HEIGHT  240

/* N64 frame-buffer pixels to 3DS top-screen pixels. The game draws into a
   4:3 frame buffer (GoldenEye uses 440x330); it is scaled to 240 lines and
   centred on the 400-pixel-wide screen. Set from G_SETCIMG. */
static float s_pxScale = 1.0f, s_pxOffX = (400 - N64_WIDTH) / 2;
#define SX(px) ((float)(px) * s_pxScale + s_pxOffX)
#define SY(py) ((float)(py) * s_pxScale)

/* ------------------------------------------------------------------------ */
/* Memory checks: a bad pointer in a display list must not crash the game.  */
/* ------------------------------------------------------------------------ */

extern char __end__[];
extern u32 __ctru_heap, __ctru_heap_size, __ctru_linear_heap, __ctru_linear_heap_size;

static u32 s_errors;          /* bad commands skipped (shown on the bottom screen) */
static const char *s_lastError = "";

static int memOk(u32 addr, u32 size)
{
    if (addr >= 0x00100000 && addr + size <= (u32)__end__ && addr + size >= addr)
        return 1;
    if (addr >= __ctru_heap && addr + size <= __ctru_heap + __ctru_heap_size)
        return 1;
    if (addr >= __ctru_linear_heap && addr + size <= __ctru_linear_heap + __ctru_linear_heap_size)
        return 1;
    return 0;
}

static u32 s_curW0, s_curW1, s_curPc;
static u32 s_tasks;

static void gfxError(const char *what)
{
    s_errors++;
    s_lastError = what;
    if (s_errors <= 12)
    {
        char msg[128];
        __builtin_snprintf(msg, sizeof(msg), "gfx error: %s at %08lx: %08lx %08lx", what,
                           (unsigned long)s_curPc, (unsigned long)s_curW0, (unsigned long)s_curW1);
        plat_debug(msg);
    }
}

/* ------------------------------------------------------------------------ */
/* RSP state                                                                */
/* ------------------------------------------------------------------------ */

typedef float Mat4[4][4];

typedef struct
{
    float cx, cy, cz, cw;      /* N64 clip space (for culling) */
    float x, y, z, w;          /* 3DS clip space */
    float s, t;                /* texture coordinate, in 1/32 texel (s10.5) */
    u8    r, g, b, a;
    u8    clip;                /* outside-plane bits, for G_CULLDL */
} RVtx;

#define MV_STACK 10

static u32   s_segments[16];
static Mat4  s_mv[MV_STACK];
static int   s_mvTop;
static Mat4  s_proj;
static Mat4  s_mvp;
static int   s_mvpDirty = 1;
static RVtx  s_vtx[16];
static u32   s_geom;

/* Lights: colours 0..255 and directions in world space; directions in model
   space are recomputed when the modelview matrix or a light changes. */
static int   s_numLights = 1;
static float s_lightCol[9][3];
static float s_lightDir[9][3];
static float s_lightDirModel[9][3];
static float s_lookat[2][3] = { { 0, 127, 0 }, { 127, 0, 0 } };   /* y, x */
static float s_lookatModel[2][3];
static int   s_lightsDirty = 1;

static s16   s_fogMul, s_fogOff;
static float s_vpScale[3] = { 160, 120, 511 }, s_vpTrans[3] = { 160, 120, 511 };

static int   s_texOn, s_texTile;
static float s_texScaleS = 1, s_texScaleT = 1;

/* ------------------------------------------------------------------------ */
/* RDP state                                                                */
/* ------------------------------------------------------------------------ */

typedef struct
{
    u8  fmt, siz, palette, cms, cmt, masks, maskt, shifts, shiftt;
    u16 line, tmem;            /* in 64-bit TMEM words */
    u16 uls, ult, lrs, lrt;    /* 10.2 fixed point */
} Tile;

/* A texture load: which RAM went where in TMEM. */
typedef struct
{
    int tmem, tmemEnd;         /* 64-bit words */
    u32 ram;
    int ramStride;             /* bytes per row in RAM (LOADTILE), 0 for LOADBLOCK */
    int tmemLine;              /* TMEM words per row (LOADTILE) */
    int swapOdd;               /* odd rows have their 32-bit words swapped in RAM */
} TexLoad;

#define MAX_LOADS 8

static u32   s_omH, s_omL;
static u32   s_cc0, s_cc1;
static u32   s_prim, s_env, s_fogColor, s_blendColor, s_fillColor;
static u8    s_primLodFrac;
static u16   s_primDepth;
static Tile  s_tiles[8];
static TexLoad s_loads[MAX_LOADS];
static int   s_numLoads;
static u32   s_palRam[256];     /* RAM address of each TLUT entry (0 = not loaded) */
static struct { u8 fmt, siz; u16 width; u32 addr; } s_timg;
static u32   s_cimg, s_zimg;
static u8    s_cimgSiz;
static int   s_scissor[4] = { 0, 0, N64_WIDTH, N64_HEIGHT };   /* pixels, exclusive */

/* Any command that changes how triangles are drawn sets this; the next
   triangle then flushes the batch and rebuilds the GPU state. */
static int   s_stateDirty = 1;
#define DIRTY() (s_stateDirty = 1)

/* ------------------------------------------------------------------------ */
/* Matrices                                                                 */
/* ------------------------------------------------------------------------ */

/* N64 fixed-point matrix: 16 integer halves then 16 fraction halves, packed
   two per 32-bit word (the game writes whole words, so read by words). */
static void mtxDecode(Mat4 out, const u32 *w)
{
    int i;
    for (i = 0; i < 16; i++)
    {
        u32 iw = w[i >> 1], fw = w[8 + (i >> 1)];
        u32 ip = (i & 1) ? (iw & 0xFFFF) : (iw >> 16);
        u32 fp = (i & 1) ? (fw & 0xFFFF) : (fw >> 16);
        out[i >> 2][i & 3] = (float)(s32)((ip << 16) | fp) * (1.0f / 65536.0f);
    }
}

/* out = a * b (N64 matrices act on row vectors: v' = v * M) */
static void mtxMul(Mat4 out, Mat4 a, Mat4 b)
{
    Mat4 t;
    int i, j;
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++)
            t[i][j] = a[i][0] * b[0][j] + a[i][1] * b[1][j] + a[i][2] * b[2][j] + a[i][3] * b[3][j];
    __builtin_memcpy(out, t, sizeof(Mat4));
}

static void cmdMatrix(u32 w0, u32 addr)
{
    u32 p = (w0 >> 16) & 0xFF;
    Mat4 m;

    if (!memOk(addr, 64)) { gfxError("matrix address"); return; }
    mtxDecode(m, (const u32 *)addr);

    if (p & 0x01)   /* G_MTX_PROJECTION */
    {
        if (p & 0x02) __builtin_memcpy(s_proj, m, sizeof(Mat4));
        else          mtxMul(s_proj, m, s_proj);
    }
    else
    {
        if ((p & 0x04) && s_mvTop < MV_STACK - 1)   /* G_MTX_PUSH */
        {
            __builtin_memcpy(s_mv[s_mvTop + 1], s_mv[s_mvTop], sizeof(Mat4));
            s_mvTop++;
        }
        if (p & 0x02) __builtin_memcpy(s_mv[s_mvTop], m, sizeof(Mat4));
        else          mtxMul(s_mv[s_mvTop], m, s_mv[s_mvTop]);
        s_lightsDirty = 1;
    }
    s_mvpDirty = 1;
}

/* ------------------------------------------------------------------------ */
/* Vertices                                                                 */
/* ------------------------------------------------------------------------ */

static void normalize3(float *v)
{
    float l = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
    if (l > 0.000001f)
    {
        l = 1.0f / __builtin_sqrtf(l);
        v[0] *= l; v[1] *= l; v[2] *= l;
    }
}

/* Light direction into model space: (M * L), the transpose of v * M. */
static void toModelSpace(float *out, const float *dir)
{
    Mat4 *m = &s_mv[s_mvTop];
    int i;
    for (i = 0; i < 3; i++)
        out[i] = (*m)[i][0] * dir[0] + (*m)[i][1] * dir[1] + (*m)[i][2] * dir[2];
    normalize3(out);
}

static void updateLights(void)
{
    int i;
    for (i = 0; i < s_numLights; i++)
        toModelSpace(s_lightDirModel[i], s_lightDir[i]);
    toModelSpace(s_lookatModel[0], s_lookat[0]);
    toModelSpace(s_lookatModel[1], s_lookat[1]);
    s_lightsDirty = 0;
}

static u8 clampByte(float v)
{
    return v <= 0 ? 0 : v >= 255 ? 255 : (u8)v;
}

static void cmdVertex(u32 w0, u32 addr)
{
    int n  = ((w0 >> 20) & 0xF) + 1;
    int v0 = (w0 >> 16) & 0xF;
    const Vtx_t *src;
    int i;

    if (v0 + n > 16) n = 16 - v0;
    if (!memOk(addr, n * 16)) { gfxError("vertex address"); return; }
    src = (const Vtx_t *)addr;

    if (s_mvpDirty)
    {
        mtxMul(s_mvp, s_mv[s_mvTop], s_proj);
        s_mvpDirty = 0;
    }
    if ((s_geom & (G_LIGHTING | G_TEXTURE_GEN)) && s_lightsDirty)
        updateLights();

    for (i = 0; i < n; i++)
    {
        const Vtx_t *in = &src[i];
        RVtx *v = &s_vtx[v0 + i];
        float x = in->ob[0], y = in->ob[1], z = in->ob[2];
        float xs, ys, ws;

        v->cx = x * s_mvp[0][0] + y * s_mvp[1][0] + z * s_mvp[2][0] + s_mvp[3][0];
        v->cy = x * s_mvp[0][1] + y * s_mvp[1][1] + z * s_mvp[2][1] + s_mvp[3][1];
        v->cz = x * s_mvp[0][2] + y * s_mvp[1][2] + z * s_mvp[2][2] + s_mvp[3][2];
        v->cw = x * s_mvp[0][3] + y * s_mvp[1][3] + z * s_mvp[2][3] + s_mvp[3][3];

        v->clip = (v->cx < -v->cw ? 1 : 0) | (v->cx > v->cw ? 2 : 0) |
                  (v->cy < -v->cw ? 4 : 0) | (v->cy > v->cw ? 8 : 0) | (v->cw <= 0 ? 16 : 0);

        /* N64 viewport to 3DS landscape clip space (screen y runs down on
           the N64 and up on the 3DS), then rotated for the portrait LCD. */
        xs = v->cx * (s_vpScale[0] * s_pxScale / 200.0f) + v->cw * (SX(s_vpTrans[0]) / 200.0f - 1.0f);
        ys = v->cy * (s_vpScale[1] * s_pxScale / 120.0f) + v->cw * (1.0f - SY(s_vpTrans[1]) / 120.0f);
        ws = v->cw;
        v->x = ys;
        v->y = -xs;
        v->z = 0.5f * v->cz - 0.5f * ws;   /* depth range: near 1, far 0 */
        v->w = ws;

        if (s_geom & G_LIGHTING)
        {
            float nrm[3], col[3];
            int l;
            nrm[0] = (s8)in->cn[0]; nrm[1] = (s8)in->cn[1]; nrm[2] = (s8)in->cn[2];
            normalize3(nrm);
            col[0] = s_lightCol[s_numLights][0];
            col[1] = s_lightCol[s_numLights][1];
            col[2] = s_lightCol[s_numLights][2];
            for (l = 0; l < s_numLights; l++)
            {
                float d = nrm[0] * s_lightDirModel[l][0] + nrm[1] * s_lightDirModel[l][1] + nrm[2] * s_lightDirModel[l][2];
                if (d > 0)
                {
                    col[0] += d * s_lightCol[l][0];
                    col[1] += d * s_lightCol[l][1];
                    col[2] += d * s_lightCol[l][2];
                }
            }
            v->r = clampByte(col[0]); v->g = clampByte(col[1]); v->b = clampByte(col[2]);

            if (s_geom & G_TEXTURE_GEN)
            {
                float dx = nrm[0] * s_lookatModel[1][0] + nrm[1] * s_lookatModel[1][1] + nrm[2] * s_lookatModel[1][2];
                float dy = nrm[0] * s_lookatModel[0][0] + nrm[1] * s_lookatModel[0][1] + nrm[2] * s_lookatModel[0][2];
                v->s = (dx + 1.0f) * 0.25f * (s_texScaleS * 65536.0f);
                v->t = (dy + 1.0f) * 0.25f * (s_texScaleT * 65536.0f);
            }
        }
        else
        {
            v->r = in->cn[0]; v->g = in->cn[1]; v->b = in->cn[2];
        }
        v->a = in->cn[3];

        if (!((s_geom & G_LIGHTING) && (s_geom & G_TEXTURE_GEN)))
        {
            v->s = in->tc[0] * s_texScaleS;
            v->t = in->tc[1] * s_texScaleT;
        }

        /* Fog: the RSP puts the fog factor in the shade alpha. */
        if (s_geom & G_FOG)
        {
            float w = v->cw != 0 ? v->cw : 0.0001f;
            float f = (v->cz / w) * s_fogMul + s_fogOff;
            if (w < 0) f = 255;
            v->a = clampByte(f);
        }
    }
}

/* ------------------------------------------------------------------------ */
/* Textures: read from RAM, convert to RGBA8, cache                         */
/* ------------------------------------------------------------------------ */

typedef struct TexEntry
{
    struct TexEntry *next;
    u32   ram, pal, hash;
    u8    fmt, siz, tlut, palette, maskS, maskT, mirS, mirT, swapOdd;
    u16   w, h, stride;
    u16   pw, ph;
    void *gpu;
    u32   lastFrame, checkedFrame;
} TexEntry;

#define TEX_BUCKETS 1024
#define TEX_MAX     1200
#define TEX_MAXDIM  256

static TexEntry  s_texPool[TEX_MAX];
static TexEntry *s_texBuckets[TEX_BUCKETS];
static TexEntry *s_texFree;
static int       s_texCount;
static u32       s_frame = 1;
static u32       s_rgba[TEX_MAXDIM * TEX_MAXDIM];
static void     *s_whiteTex;

static inline u32 rgba5551(u32 v)
{
    u32 r = (v >> 11) & 31, g = (v >> 6) & 31, b = (v >> 1) & 31;
    return (((r << 3) | (r >> 2)) << 24) | (((g << 3) | (g >> 2)) << 16) |
           (((b << 3) | (b >> 2)) << 8) | ((v & 1) ? 0xFF : 0);
}

static inline u32 ia16(u32 v)
{
    u32 i = v >> 8;
    return (i << 24) | (i << 16) | (i << 8) | (v & 0xFF);
}

static u32 s_statNewTex, s_statHashed, s_lastNewTex, s_lastHashed;

static u32 hashBytes(const u8 *p, int rows, int rowBytes, int stride)
{
    s_statHashed += rows * rowBytes;
    u32 h = 2166136261u;
    int y, x;
    for (y = 0; y < rows; y++, p += stride)
    {
        if (((u32)p & 3) == 0 && (rowBytes & 3) == 0)
        {
            const u32 *q = (const u32 *)p;
            for (x = 0; x < rowBytes / 4; x++)
                h = (h ^ q[x]) * 16777619u;
        }
        else
        {
            for (x = 0; x < rowBytes; x++)
                h = (h ^ p[x]) * 16777619u;
        }
    }
    return h;
}

/* Where the texels of a tile live in RAM: TMEM address -> the load that put
   them there. Returns 0 if no load covers it. */
static u32 tileRam(const Tile *t, int *stride, int *swapOdd)
{
    int i;
    for (i = s_numLoads - 1; i >= 0; i--)
    {
        const TexLoad *l = &s_loads[i];
        if (t->tmem >= l->tmem && t->tmem < l->tmemEnd)
        {
            int off = t->tmem - l->tmem;
            *swapOdd = l->swapOdd;
            if (l->ramStride)
            {
                *stride = l->ramStride;
                return l->ram + (off / l->tmemLine) * l->ramStride + (off % l->tmemLine) * 8;
            }
            /* 32-bit texels are split over both halves of TMEM, so a tile
               line (in 64-bit words) covers twice as many bytes of RAM. */
            if (t->siz == G_IM_SIZ_32b)
            {
                *stride = t->line * 16;
                return l->ram + off * 16;
            }
            *stride = t->line * 8;
            return l->ram + off * 8;
        }
    }
    return 0;
}

static u32 lookupTexel(u32 idx, int tlutIA)
{
    u32 a = s_palRam[idx & 0xFF];
    u32 v;
    if (!a)
        return 0xFFFFFFFF;
    v = (((const u8 *)a)[0] << 8) | ((const u8 *)a)[1];
    return tlutIA ? ia16(v) : rgba5551(v);
}

/* Decode w x h texels (wrapped by the masks) into s_rgba, row pitch pw. */
static void decodeTexture(const TexEntry *e, int pw)
{
    int x, y;
    u32 swap;
    int tlut = e->tlut;   /* 0 none, 2 RGBA16, 3 IA16 */
    u32 mx = e->maskS ? (1u << e->maskS) - 1 : 0xFFFF;
    u32 my = e->maskT ? (1u << e->maskT) - 1 : 0xFFFF;

    for (y = 0; y < e->h; y++)
    {
        u32 sy = (u32)y & my;
        const u8 *row;
        u32 *out = s_rgba + y * pw;
        if (e->mirT && e->maskT && ((u32)y >> e->maskT) & 1) sy = my - sy;
        row = (const u8 *)e->ram + sy * e->stride;
        /* TMEM reads odd rows with the two 32-bit halves of each 64-bit word
           swapped; data loaded without that swap (LOADBLOCK, dxt 0) is
           stored pre-swapped, so undo it here. */
        swap = (e->swapOdd && (sy & 1)) ? 4 : 0;

        for (x = 0; x < e->w; x++)
        {
            u32 sx = (u32)x & mx, v, c;
            if (e->mirS && e->maskS && ((u32)x >> e->maskS) & 1) sx = mx - sx;

            switch (e->siz)
            {
            case G_IM_SIZ_4b:
                v = row[(sx >> 1) ^ swap];
                v = (sx & 1) ? (v & 0xF) : (v >> 4);
                if (tlut)                      c = lookupTexel((e->palette << 4) | v, tlut == 3);
                else if (e->fmt == G_IM_FMT_IA) { u32 i = (v >> 1) * 255 / 7; c = (i << 24) | (i << 16) | (i << 8) | ((v & 1) ? 0xFF : 0); }
                else                           { u32 i = v * 17; c = (i << 24) | (i << 16) | (i << 8) | i; }
                break;
            case G_IM_SIZ_8b:
                v = row[sx ^ swap];
                if (tlut)                      c = lookupTexel(v, tlut == 3);
                else if (e->fmt == G_IM_FMT_IA) { u32 i = (v >> 4) * 17; c = (i << 24) | (i << 16) | (i << 8) | ((v & 0xF) * 17); }
                else                           c = (v << 24) | (v << 16) | (v << 8) | v;
                break;
            case G_IM_SIZ_16b:
                v = (row[(sx * 2) ^ swap] << 8) | row[(sx * 2 + 1) ^ swap];
                c = (e->fmt == G_IM_FMT_IA) ? ia16(v) : rgba5551(v);
                break;
            default:
                c = (row[sx * 4] << 24) | (row[sx * 4 + 1] << 16) | (row[sx * 4 + 2] << 8) | row[sx * 4 + 3];
                break;
            }
            out[x] = c;
        }
        /* Pad to the power-of-two width by repeating the last column, so
           clamping at the edge looks the same as on the N64. */
        for (; x < pw; x++)
            out[x] = out[e->w - 1];
    }
}

static int pow2(int v)
{
    int p = 8;
    while (p < v && p < 1024)
        p <<= 1;
    return p;
}

#define TEX_RESERVE (4ul * 1024 * 1024)   /* GPU memory kept free for new textures */
static unsigned long s_pendingFree;      /* bytes of evicted textures not yet freed */

static void texEvictOldest(void)
{
    TexEntry *oldest = NULL, **link = NULL;
    int b;
    for (b = 0; b < TEX_BUCKETS; b++)
    {
        TexEntry **pp;
        for (pp = &s_texBuckets[b]; *pp; pp = &(*pp)->next)
            if (!oldest || (*pp)->lastFrame < oldest->lastFrame)
            {
                oldest = *pp;
                link = pp;
            }
    }
    if (!oldest || oldest->lastFrame == s_frame)
        return;
    *link = oldest->next;
    gfxb_tex_delete(oldest->gpu);
    s_pendingFree += (unsigned long)oldest->pw * oldest->ph * 4;
    oldest->next = s_texFree;
    s_texFree = oldest;
    s_texCount--;
}

static void flushBatch(void);

/* Texture for a tile, or NULL. Also returns the size used for UVs. */
static TexEntry *texGet(int tileIdx)
{
    const Tile *t = &s_tiles[tileIdx];
    TexEntry key, *e;
    int stride, swapOdd = 0, tlutMode, bytesPerRow, rowBytes;
    u32 ram, bucket;

    __builtin_memset(&key, 0, sizeof(key));
    ram = tileRam(t, &stride, &swapOdd);
    if (!ram)
        return NULL;

    key.w = ((t->lrs - t->uls) >> 2) + 1;
    key.h = ((t->lrt - t->ult) >> 2) + 1;
    if (key.w <= 0 || key.w > 1024) key.w = t->masks ? 1 << t->masks : 32;
    if (key.h <= 0 || key.h > 1024) key.h = t->maskt ? 1 << t->maskt : 32;
    /* Wrapping (not clamping) repeats every 2^mask texels. */
    if (t->masks && !(t->cms & G_TX_CLAMP)) key.w = 1 << t->masks;
    if (t->maskt && !(t->cmt & G_TX_CLAMP)) key.h = 1 << t->maskt;
    if (key.w > TEX_MAXDIM) key.w = TEX_MAXDIM;
    if (key.h > TEX_MAXDIM) key.h = TEX_MAXDIM;

    tlutMode = (s_omH >> G_MDSFT_TEXTLUT) & 3;
    key.ram = ram;
    key.fmt = t->fmt;
    key.siz = t->siz;
    key.stride = stride;
    key.maskS = t->masks; key.maskT = t->maskt;
    key.mirS = (t->cms & G_TX_MIRROR) != 0;
    key.mirT = (t->cmt & G_TX_MIRROR) != 0;
    key.swapOdd = swapOdd && t->siz != G_IM_SIZ_32b;
    key.tlut = (t->siz <= G_IM_SIZ_8b && tlutMode >= 2) ? tlutMode : 0;
    key.palette = (t->siz == G_IM_SIZ_4b) ? t->palette : 0;
    key.pal = key.tlut ? s_palRam[key.palette << 4] : 0;

    bucket = ((ram >> 3) ^ (ram >> 13) ^ (key.fmt << 4) ^ key.palette) & (TEX_BUCKETS - 1);

    /* Already checked this frame: skip hashing the texels again. */
    for (e = s_texBuckets[bucket]; e; e = e->next)
    {
        if (e->checkedFrame == s_frame && e->ram == key.ram && e->fmt == key.fmt && e->siz == key.siz &&
            e->w == key.w && e->h == key.h && e->stride == key.stride && e->tlut == key.tlut &&
            e->palette == key.palette && e->pal == key.pal && e->maskS == key.maskS && e->maskT == key.maskT &&
            e->mirS == key.mirS && e->mirT == key.mirT && e->swapOdd == key.swapOdd)
            return e;
    }

    /* Bytes the texture reads per row (up to the mask period). */
    {
        int cols = (t->masks && (1 << t->masks) < key.w) ? (1 << t->masks) : key.w;
        int rows = (t->maskt && (1 << t->maskt) < key.h) ? (1 << t->maskt) : key.h;
        bytesPerRow = t->siz == G_IM_SIZ_4b ? (cols + 1) / 2 : cols << (t->siz - 1);
        if (t->siz == G_IM_SIZ_32b) bytesPerRow = cols * 4;
        rowBytes = bytesPerRow;
        if (!memOk(ram, (rows - 1) * stride + rowBytes))
        {
            gfxError("texture address");
            return NULL;
        }
        key.hash = hashBytes((const u8 *)ram, rows, rowBytes, stride);
        if (key.tlut && key.pal && memOk(key.pal, 2))
            key.hash ^= hashBytes((const u8 *)key.pal, 1, (t->siz == G_IM_SIZ_4b ? 16 : 256) * 2, 0) * 31;
    }

    for (e = s_texBuckets[bucket]; e; e = e->next)
    {
        if (e->ram == key.ram && e->fmt == key.fmt && e->siz == key.siz && e->w == key.w && e->h == key.h &&
            e->stride == key.stride && e->tlut == key.tlut && e->palette == key.palette && e->pal == key.pal &&
            e->maskS == key.maskS && e->maskT == key.maskT && e->mirS == key.mirS && e->mirT == key.mirT &&
            e->swapOdd == key.swapOdd &&
            e->hash == key.hash)
        {
            e->lastFrame = e->checkedFrame = s_frame;
            return e;
        }
    }

    /* New texture. */
    if (s_texCount >= TEX_MAX - 1 || !s_texFree)
    {
        flushBatch();
        texEvictOldest();
        if (!s_texFree)
            return NULL;
    }
    key.pw = pow2(key.w);
    key.ph = pow2(key.h);
    decodeTexture(&key, key.pw);
    {
        int y;
        for (y = key.h; y < key.ph; y++)   /* pad rows by repeating the last one */
            __builtin_memcpy(s_rgba + y * key.pw, s_rgba + (key.h - 1) * key.pw, key.pw * 4);
    }
    key.gpu = gfxb_tex_create(s_rgba, key.pw, key.ph);
    s_statNewTex++;
    while (!key.gpu && s_texCount > 0)
    {
        u32 before = s_texCount;
        flushBatch();
        texEvictOldest();
        if (s_texCount == before)
            break;
        key.gpu = gfxb_tex_create(s_rgba, key.pw, key.ph);
    }
    if (!key.gpu)
    {
        /* Evicted textures are only freed once the GPU is done with them. */
        gfxb_reclaim();
        s_pendingFree = 0;
        key.gpu = gfxb_tex_create(s_rgba, key.pw, key.ph);
    }
    if (!key.gpu)
    {
        static int s_reported;
        if (s_reported++ < 4)
        {
            char msg[120];
            __builtin_snprintf(msg, sizeof(msg), "gfx: texture %dx%d (%dx%d) failed, %d cached, %lu linear free",
                               key.w, key.h, key.pw, key.ph, s_texCount, gfxb_free_bytes());
            plat_debug(msg);
        }
        gfxError("out of texture memory");
        return NULL;
    }

    e = s_texFree;
    s_texFree = e->next;
    *e = key;
    e->lastFrame = e->checkedFrame = s_frame;
    e->next = s_texBuckets[bucket];
    s_texBuckets[bucket] = e;
    s_texCount++;
    return e;
}

static void texInit(void)
{
    static u32 white[64];
    int i;
    for (i = 0; i < TEX_MAX; i++)
    {
        s_texPool[i].next = s_texFree;
        s_texFree = &s_texPool[i];
    }
    for (i = 0; i < 64; i++)
        white[i] = 0xFFFFFFFF;
    s_whiteTex = gfxb_tex_create(white, 8, 8);
}

/* ------------------------------------------------------------------------ */
/* Colour combiner -> texture combiner stages                               */
/* ------------------------------------------------------------------------ */

/* Inputs after decoding the N64 mux values. IN_A_FLAG selects the alpha of
   a colour input (e.g. TEXEL0_ALPHA in the colour C slot). */
enum { IN_COMB, IN_TEX, IN_PRIM, IN_SHADE, IN_ENV, IN_ONE, IN_ZERO, IN_PRIMLOD, IN_FOGC };
#define IN_A_FLAG 0x10
#define IN_INV    0x20   /* 1 - input */

static int ccA(u32 v) { static const s8 m[8] = { IN_COMB, IN_TEX, IN_TEX, IN_PRIM, IN_SHADE, IN_ENV, IN_ONE, IN_ZERO }; return v < 8 ? m[v] : IN_ZERO; }
static int ccB(u32 v) { static const s8 m[8] = { IN_COMB, IN_TEX, IN_TEX, IN_PRIM, IN_SHADE, IN_ENV, IN_ZERO, IN_ZERO }; return v < 8 ? m[v] : IN_ZERO; }
static int ccC(u32 v)
{
    static const s8 m[16] = { IN_COMB, IN_TEX, IN_TEX, IN_PRIM, IN_SHADE, IN_ENV, IN_ZERO,
                              IN_COMB | IN_A_FLAG, IN_TEX | IN_A_FLAG, IN_TEX | IN_A_FLAG, IN_PRIM | IN_A_FLAG,
                              IN_SHADE | IN_A_FLAG, IN_ENV | IN_A_FLAG, IN_ZERO, IN_PRIMLOD, IN_ZERO };
    return v < 16 ? m[v] : IN_ZERO;
}
static int ccD(u32 v)  { static const s8 m[8] = { IN_COMB, IN_TEX, IN_TEX, IN_PRIM, IN_SHADE, IN_ENV, IN_ONE, IN_ZERO }; return m[v & 7]; }
static int acABD(u32 v) { static const s8 m[8] = { IN_COMB, IN_TEX, IN_TEX, IN_PRIM, IN_SHADE, IN_ENV, IN_ONE, IN_ZERO }; return m[v & 7]; }
static int acC(u32 v)   { static const s8 m[8] = { IN_ZERO, IN_TEX, IN_TEX, IN_PRIM, IN_SHADE, IN_ENV, IN_PRIMLOD, IN_ZERO }; return m[v & 7]; }

typedef struct { u8 fn, n; s8 in[3]; } ChanOp;

static ChanOp op1(int fn, int a) { ChanOp o = { fn, 1, { a, IN_ZERO, IN_ZERO } }; return o; }
static ChanOp op2(int fn, int a, int b) { ChanOp o = { fn, 2, { a, b, IN_ZERO } }; return o; }
static ChanOp op3(int fn, int a, int b, int c) { ChanOp o = { fn, 3, { a, b, c } }; return o; }

#define BASE(x) ((x) & 0x0F)

/* (a - b) * c + d with the GPU's functions; up to two operations. The second
   operation's IN_COMB means the first operation's result. */
static int compileChan(int a, int b, int c, int d, ChanOp *out)
{
    if (BASE(c) == IN_ZERO || a == b)
    {
        out[0] = op1(GB_FN_REPLACE, d);
        return 1;
    }
    if (b == IN_ZERO)
    {
        if (d == IN_ZERO)
        {
            if (a == IN_ONE)  { out[0] = op1(GB_FN_REPLACE, c); return 1; }
            if (c == IN_ONE)  { out[0] = op1(GB_FN_REPLACE, a); return 1; }
            out[0] = op2(GB_FN_MODULATE, a, c);
            return 1;
        }
        if (a == IN_ONE) { out[0] = op2(GB_FN_ADD, c, d); return 1; }
        if (c == IN_ONE) { out[0] = op2(GB_FN_ADD, a, d); return 1; }
        out[0] = op3(GB_FN_MULTIPLY_ADD, a, c, d);
        return 1;
    }
    if (d == b)   /* interpolation: a * c + b * (1 - c) */
    {
        if (c == IN_ONE)   { out[0] = op1(GB_FN_REPLACE, a); return 1; }
        if (a == IN_ONE)   { out[0] = op3(GB_FN_MULTIPLY_ADD, b, c | IN_INV, c); return 1; }
        if (a == IN_ZERO)  { out[0] = op2(GB_FN_MODULATE, b, c | IN_INV); return 1; }
        out[0] = op3(GB_FN_INTERPOLATE, a, b, c);
        return 1;
    }
    if (a == IN_ONE)   /* (1 - b) * c + d */
    {
        if (d == IN_ZERO)
        {
            if (c == IN_ONE) { out[0] = op1(GB_FN_REPLACE, b | IN_INV); return 1; }
            out[0] = op2(GB_FN_MODULATE, b | IN_INV, c);
            return 1;
        }
        out[0] = op3(GB_FN_MULTIPLY_ADD, b | IN_INV, c, d);
        return 1;
    }
    if (a == IN_ZERO)  /* d - b * c */
    {
        if (c == IN_ONE) { out[0] = op2(GB_FN_SUBTRACT, d, b); return 1; }
        out[0] = op2(GB_FN_MODULATE, b, c);
        out[1] = op2(GB_FN_SUBTRACT, d, IN_COMB);
        return 2;
    }
    /* General case; a negative (a - b) is clamped to 0 by the GPU. */
    out[0] = op2(GB_FN_SUBTRACT, a, b);
    if (c == IN_ONE)
    {
        if (d == IN_ZERO) return 1;
        out[1] = op2(GB_FN_ADD, IN_COMB, d);
        return 2;
    }
    out[1] = (d == IN_ZERO) ? op2(GB_FN_MODULATE, IN_COMB, c) : op3(GB_FN_MULTIPLY_ADD, IN_COMB, c, d);
    return 2;
}

/* Constant colour wanted by an input (0xAABBGGRR), or -1 for none. */
static s64 inputConstant(int base)
{
    switch (base)
    {
    case IN_PRIM:    return __builtin_bswap32(s_prim);
    case IN_ONE:     return 0xFFFFFFFF;
    case IN_ZERO:    return 0;
    case IN_PRIMLOD: return s_primLodFrac * 0x01010101u;
    case IN_FOGC:    return __builtin_bswap32(s_fogColor);
    default:         return -1;
    }
}

/* Map one channel's inputs onto GPU sources; returns the constant it needs
   (only the RGB bytes or only the alpha byte matter to the caller). */
static void mapInputs(const ChanOp *o, int isAlpha, int combIsPrev, int envConstRgb, int envConstA,
                      u8 *src, u8 *op, s64 *needRgb, s64 *needA)
{
    int i;
    for (i = 0; i < 3; i++)
    {
        int in = o->in[i], base = BASE(in);
        int wantAlpha = isAlpha || (in & IN_A_FLAG);
        int inv = (in & IN_INV) != 0;
        s64 k = -1;

        if (i >= o->n)
        {
            src[i] = GB_SRC_PREVIOUS;
            op[i] = 0;
            continue;
        }
        switch (base)
        {
        case IN_COMB:  src[i] = combIsPrev ? GB_SRC_PREVIOUS : GB_SRC_CONSTANT; if (!combIsPrev) k = 0; break;
        case IN_TEX:   src[i] = GB_SRC_TEXEL; break;
        case IN_SHADE: src[i] = GB_SRC_SHADE; break;
        case IN_ENV:
            /* ENV goes in the stage constant when nothing else in the stage
               needs that part of it; otherwise the combiner buffer. */
            if (wantAlpha ? envConstA : envConstRgb)
            {
                src[i] = GB_SRC_CONSTANT;
                k = __builtin_bswap32(s_env);
            }
            else
                src[i] = GB_SRC_BUFFER;
            break;
        default:       src[i] = GB_SRC_CONSTANT; k = inputConstant(base); break;
        }
        if (k >= 0)
        {
            if (wantAlpha) { if (*needA < 0) *needA = k; }
            else           { if (*needRgb < 0) *needRgb = k; }
        }
        if (isAlpha)
            op[i] = inv ? GB_AOP_ONE_MINUS_ALPHA : GB_AOP_ALPHA;
        else if (wantAlpha)
            op[i] = inv ? GB_OP_ONE_MINUS_ALPHA : GB_OP_ALPHA;
        else
            op[i] = inv ? GB_OP_ONE_MINUS_COLOR : GB_OP_COLOR;
    }
}

/* Note which parts (colour / alpha) of the stage constant an operation's
   inputs other than ENV need. */
static void constantUse(const ChanOp *o, int isAlpha, int combIsPrev, int *rgb, int *a)
{
    int i;
    for (i = 0; i < o->n; i++)
    {
        int in = o->in[i], base = BASE(in);
        int wantAlpha = isAlpha || (in & IN_A_FLAG);
        int usesConst = (base == IN_COMB) ? !combIsPrev
                      : !(base == IN_TEX || base == IN_SHADE || base == IN_ENV);
        if (usesConst)
        {
            if (wantAlpha) *a = 1;
            else           *rgb = 1;
        }
    }
}

/* Append one combiner cycle. `first` = no earlier result (COMBINED is 0). */
static void addCycle(GfxDrawState *st, int a, int b, int c, int d, int aa, int ab, int ac, int ad, int first)
{
    ChanOp rgb[2], al[2];
    int nr = compileChan(a, b, c, d, rgb);
    int na = compileChan(aa, ab, ac, ad, al);
    int n = nr > na ? nr : na, i;

    for (i = 0; i < n && st->numStages < GB_MAX_STAGES; i++)
    {
        GfxStage *s = &st->stage[st->numStages++];
        ChanOp r = i < nr ? rgb[i] : op1(GB_FN_REPLACE, IN_COMB);
        ChanOp q = i < na ? al[i] : op1(GB_FN_REPLACE, IN_COMB);
        s64 needRgb = -1, needA = -1;
        int combIsPrev = !(first && i == 0);
        int otherRgb = 0, otherA = 0;

        /* Which parts of the stage constant other inputs need. */
        constantUse(&r, 0, combIsPrev, &otherRgb, &otherA);
        constantUse(&q, 1, combIsPrev, &otherRgb, &otherA);
        mapInputs(&r, 0, combIsPrev, !otherRgb, !otherA, s->srcRgb, s->opRgb, &needRgb, &needA);
        mapInputs(&q, 1, combIsPrev, !otherRgb, !otherA, s->srcA, s->opA, &needRgb, &needA);
        s->fnRgb = r.fn;
        s->fnA = q.fn;
        s->constant = (u32)((needRgb >= 0 ? needRgb : 0) & 0x00FFFFFF) |
                      (u32)((needA >= 0 ? needA : (needRgb >= 0 ? needRgb : 0)) & 0xFF000000);
    }
}

/* ------------------------------------------------------------------------ */
/* Building the GPU state                                                   */
/* ------------------------------------------------------------------------ */

static GfxDrawState s_state;     /* state of the current batch */
static TexEntry    *s_stateTex;  /* texture of the current batch */
static float        s_uvScale[2], s_uvOff[2];
static GfxVtx      *s_batch;
static int          s_batchCount, s_batchRoom;

static void flushBatch(void)
{
    if (s_batch && s_batchCount)
        gfxb_draw(&s_state, s_batchCount);
    s_batch = NULL;
    s_batchCount = 0;
}

static int stagesUseTexel(const GfxDrawState *st)
{
    int i, k;
    for (i = 0; i < st->numStages; i++)
        for (k = 0; k < 3; k++)
            if (st->stage[i].srcRgb[k] == GB_SRC_TEXEL || st->stage[i].srcA[k] == GB_SRC_TEXEL)
                return 1;
    return 0;
}

/* The N64 scissor box in 3DS screen pixels (rounded outwards). */
static void setScissor(GfxDrawState *st)
{
    st->scissorX0 = (int)__builtin_floorf(SX(s_scissor[0]));
    st->scissorY0 = (int)__builtin_floorf(SY(s_scissor[1]));
    st->scissorX1 = (int)__builtin_ceilf(SX(s_scissor[2]));
    st->scissorY1 = (int)__builtin_ceilf(SY(s_scissor[3]));
}

/* kind: 0 triangle, 1 texture rectangle, 2 fill rectangle (1/2-cycle) */
static void buildState(int kind, int tile)
{
    GfxDrawState *st = &s_state;
    u32 cycle = (s_omH >> G_MDSFT_CYCLETYPE) & 3;
    u32 rm = s_omL;
    int twoCycle = (cycle == 1);
    int fog = 0, fogFactorIsShade = 1;
    u32 m1a, m1b, m2a, m2b;
    int zSrcPrim = (rm & G_ZS_PRIM) != 0;
    int useTex;

    __builtin_memset(st, 0, sizeof(*st));
    st->bufferColor = __builtin_bswap32(s_env);
    st->colorWrite = 1;

    if (cycle == 2)   /* copy mode: texels straight to the screen */
    {
        GfxStage *s = &st->stage[0];
        st->numStages = 1;
        s->srcRgb[0] = s->srcA[0] = GB_SRC_TEXEL;
        s->srcRgb[1] = s->srcRgb[2] = s->srcA[1] = s->srcA[2] = GB_SRC_PREVIOUS;
        s->fnRgb = s->fnA = GB_FN_REPLACE;
        useTex = 1;
        if (rm & 3)
            st->alphaTestRef = 1;
    }
    else
    {
        u32 c0 = s_cc0, c1 = s_cc1;

        addCycle(st, ccA((c0 >> 20) & 15), ccB((c1 >> 28) & 15), ccC((c0 >> 15) & 31), ccD((c1 >> 15) & 7),
                 acABD((c0 >> 12) & 7), acABD((c1 >> 12) & 7), acC((c0 >> 9) & 7), acABD((c1 >> 9) & 7), 1);
        if (twoCycle)
            addCycle(st, ccA((c0 >> 5) & 15), ccB((c1 >> 24) & 15), ccC(c0 & 31), ccD((c1 >> 6) & 7),
                     acABD((c1 >> 21) & 7), acABD((c1 >> 3) & 7), acC((c1 >> 18) & 7), acABD(c1 & 7), 0);
        useTex = stagesUseTexel(st);

        /* Blender: cycle 1 fields at bits 30/26/22/18, cycle 2 at 28/24/20/16. */
        m1a = (rm >> 30) & 3; m1b = (rm >> 26) & 3; m2a = (rm >> 22) & 3; m2b = (rm >> 18) & 3;
        if (m1a == G_BL_CLR_FOG && m2a == G_BL_CLR_IN)
        {
            fog = 1;
            fogFactorIsShade = (m1b == G_BL_A_SHADE);
            if (twoCycle)
            {
                m1a = (rm >> 28) & 3; m1b = (rm >> 24) & 3; m2a = (rm >> 20) & 3; m2b = (rm >> 16) & 3;
            }
            else
                m1a = G_BL_CLR_IN, m1b = G_BL_0, m2a = G_BL_CLR_IN, m2b = G_BL_1;
        }
        else if (twoCycle)
        {
            m1a = (rm >> 28) & 3; m1b = (rm >> 24) & 3; m2a = (rm >> 20) & 3; m2b = (rm >> 16) & 3;
        }

        if (fog && st->numStages < GB_MAX_STAGES)
        {
            GfxStage *s = &st->stage[st->numStages++];
            /* fog colour * factor + previous * (1 - factor) */
            s->srcRgb[0] = GB_SRC_CONSTANT; s->srcRgb[1] = GB_SRC_PREVIOUS;
            s->srcRgb[2] = fogFactorIsShade ? GB_SRC_SHADE : GB_SRC_CONSTANT;
            s->opRgb[0] = GB_OP_COLOR; s->opRgb[1] = GB_OP_COLOR; s->opRgb[2] = GB_OP_ALPHA;
            s->fnRgb = GB_FN_INTERPOLATE;
            s->srcA[0] = s->srcA[1] = s->srcA[2] = GB_SRC_PREVIOUS;
            s->fnA = GB_FN_REPLACE;
            s->constant = __builtin_bswap32(s_fogColor);
        }

        if (m2a == G_BL_CLR_MEM && (rm & FORCE_BL) && !(rm & ALPHA_CVG_SEL))
        {
            if (m1a == G_BL_CLR_IN && m1b == G_BL_A_IN && m2b == G_BL_1MA)
                st->blend = GB_BLEND_ALPHA;
            else if (m1a == G_BL_CLR_IN && m1b == G_BL_A_FOG && m2b == G_BL_1MA)
            {
                st->blend = GB_BLEND_CONST_ALPHA;
                st->blendColor = __builtin_bswap32(s_fogColor);
            }
            else if (m1a == G_BL_CLR_IN && m2b == G_BL_1)
                st->blend = GB_BLEND_ADD;
        }
        if (m1a == G_BL_CLR_IN && m1b == G_BL_0 && m2a == G_BL_CLR_MEM && m2b == G_BL_1)
            st->blend = GB_BLEND_KEEP_DEST;

        /* Alpha test: threshold against the blend colour alpha, or the
           coverage-times-alpha cutout used by "TEX_EDGE" render modes. */
        if ((rm & 3) == G_AC_THRESHOLD)
        {
            /* passes when alpha > blend alpha */
            st->alphaTestRef = (s_blendColor & 0xFF) + 1;
            if (st->alphaTestRef > 255) st->alphaTestRef = 255;
        }
        else if ((rm & 3) == G_AC_DITHER)
            st->alphaTestRef = 128;
        if ((rm & CVG_X_ALPHA) && (rm & ALPHA_CVG_SEL))
            st->alphaTestRef = 128;
    }

    /* Depth */
    if (kind == 0)
    {
        int z = (s_geom & G_ZBUFFER) != 0;
        st->depthTest  = z && (rm & Z_CMP);
        st->depthWrite = z && (rm & Z_UPD);
        st->decal = ((rm & ZMODE_DEC) == ZMODE_DEC);
    }
    else if (cycle != 2)
    {
        st->depthTest  = zSrcPrim && (rm & Z_CMP);
        st->depthWrite = zSrcPrim && (rm & Z_UPD);
    }

    /* Texture */
    s_stateTex = NULL;
    if (useTex && (kind == 1 || s_texOn))
    {
        const Tile *t = &s_tiles[tile];
        TexEntry *e = texGet(tile);
        if (e)
        {
            u32 filt = (s_omH >> G_MDSFT_TEXTFILT) & 3;
            float sh;
            s_stateTex = e;
            st->texture = e->gpu;
            st->texLinear = (filt != 0) && cycle != 2;
            st->texWrapS = (t->cms & G_TX_CLAMP) || !t->masks || e->pw != e->w ? 2 : (t->cms & G_TX_MIRROR) ? 1 : 0;
            st->texWrapT = (t->cmt & G_TX_CLAMP) || !t->maskt || e->ph != e->h ? 2 : (t->cmt & G_TX_MIRROR) ? 1 : 0;
            /* u = (s / 32 * shift - uls / 4) / width */
            sh = t->shifts <= 10 ? 1.0f / (1 << t->shifts) : (float)(1 << (16 - t->shifts));
            s_uvScale[0] = sh / (32.0f * e->pw);
            s_uvOff[0]   = -(t->uls / 4.0f) / e->pw;
            sh = t->shiftt <= 10 ? 1.0f / (1 << t->shiftt) : (float)(1 << (16 - t->shiftt));
            s_uvScale[1] = sh / (32.0f * e->ph);
            s_uvOff[1]   = -(t->ult / 4.0f) / e->ph;
        }
    }
    if (!st->texture)
    {
        st->texture = s_whiteTex;
        s_uvScale[0] = s_uvScale[1] = s_uvOff[0] = s_uvOff[1] = 0;
    }

    /* Scissor, in 3DS screen pixels */
    setScissor(st);
}

/* Make room for `n` vertices in the batch, with the GPU state up to date. */
static GfxVtx *batchReserve(int n, int kind, int tile)
{
    if (s_stateDirty || kind != 0)
    {
        flushBatch();
        buildState(kind, tile);
        s_stateDirty = (kind != 0);   /* rectangles change state: rebuild after */
    }
    if (s_batch && s_batchCount + n > s_batchRoom)
        flushBatch();
    if (!s_batch)
    {
        s_batch = gfxb_vertices(&s_batchRoom);
        s_batchCount = 0;
        if (s_batchRoom < n)
        {
            s_batch = NULL;
            gfxError("too many vertices in one frame");
            return NULL;
        }
    }
    s_batchCount += n;
    return s_batch + s_batchCount - n;
}

/* ------------------------------------------------------------------------ */
/* Triangles and rectangles                                                 */
/* ------------------------------------------------------------------------ */

static void emitVertex(GfxVtx *o, const RVtx *v, const RVtx *colorFrom)
{
    o->x = v->x; o->y = v->y; o->z = v->z; o->w = v->w;
    o->r = colorFrom->r; o->g = colorFrom->g; o->b = colorFrom->b; o->a = colorFrom->a;
    o->u = v->s * s_uvScale[0] + s_uvOff[0];
    o->v = v->t * s_uvScale[1] + s_uvOff[1];
}

static void triangle(int i0, int i1, int i2)
{
    const RVtx *v1 = &s_vtx[i0], *v2 = &s_vtx[i1], *v3 = &s_vtx[i2];
    u32 cull = s_geom & G_CULL_BOTH;
    GfxVtx *o;

    /* All three outside the same plane: nothing to draw. */
    if (v1->clip & v2->clip & v3->clip & 15)
        return;

    if (cull)
    {
        float cross, dx1, dy1, dx2, dy2;
        if (cull == G_CULL_BOTH)
            return;
        if (v1->cw != 0 && v2->cw != 0 && v3->cw != 0)
        {
            dx1 = v1->cx / v1->cw - v2->cx / v2->cw;
            dy1 = v1->cy / v1->cw - v2->cy / v2->cw;
            dx2 = v3->cx / v3->cw - v2->cx / v2->cw;
            dy2 = v3->cy / v3->cw - v2->cy / v2->cw;
            cross = dx1 * dy2 - dy1 * dx2;
            if ((v1->cw < 0) ^ (v2->cw < 0) ^ (v3->cw < 0))
                cross = -cross;
            if (cull == G_CULL_FRONT && cross <= 0) return;
            if (cull == G_CULL_BACK && cross >= 0) return;
        }
    }

    o = batchReserve(3, 0, s_texTile);
    if (!o)
        return;
    if (s_geom & G_SHADING_SMOOTH)
    {
        emitVertex(&o[0], v1, v1);
        emitVertex(&o[1], v2, v2);
        emitVertex(&o[2], v3, v3);
    }
    else
    {
        emitVertex(&o[0], v1, v1);
        emitVertex(&o[1], v2, v1);
        emitVertex(&o[2], v3, v1);
    }
}

/* A screen-space rectangle (N64 pixels), as two triangles. */
static void rectangle(int kind, int tile, float x0, float y0, float x1, float y1,
                      float u0, float v0, float u1, float v1, int flip, u32 rgba, float zNdc)
{
    GfxVtx *o;
    float X0 = SX(x0) / 200.0f - 1.0f, X1 = SX(x1) / 200.0f - 1.0f;
    float Y0 = 1.0f - SY(y0) / 120.0f, Y1 = 1.0f - SY(y1) / 120.0f;
    float z = 0.5f * zNdc - 0.5f;
    float px[4], py[4], pu[4], pv[4];
    int i;
    static const int order[6] = { 0, 1, 2, 0, 2, 3 };

    if (x1 <= x0 || y1 <= y0)
        return;
    o = batchReserve(6, kind, tile);
    if (!o)
        return;

    /* corners: top-left, top-right, bottom-right, bottom-left */
    px[0] = X0; py[0] = Y0; px[1] = X1; py[1] = Y0; px[2] = X1; py[2] = Y1; px[3] = X0; py[3] = Y1;
    if (!flip)
    {
        pu[0] = u0; pv[0] = v0; pu[1] = u1; pv[1] = v0; pu[2] = u1; pv[2] = v1; pu[3] = u0; pv[3] = v1;
    }
    else   /* G_TEXRECTFLIP: s runs down, t runs across */
    {
        pu[0] = u0; pv[0] = v0; pu[1] = u0; pv[1] = v1; pu[2] = u1; pv[2] = v1; pu[3] = u1; pv[3] = v0;
    }
    for (i = 0; i < 6; i++)
    {
        int c = order[i];
        o[i].x = py[c];
        o[i].y = -px[c];
        o[i].z = z;
        o[i].w = 1.0f;
        o[i].r = rgba >> 24; o[i].g = rgba >> 16; o[i].b = rgba >> 8; o[i].a = rgba;
        o[i].u = pu[c] * s_uvScale[0] * 32.0f + s_uvOff[0];
        o[i].v = pv[c] * s_uvScale[1] * 32.0f + s_uvOff[1];
    }
}

static void cmdTexRect(u32 w0, u32 w1, u32 w2, u32 w3, int flip)
{
    u32 cycle = (s_omH >> G_MDSFT_CYCLETYPE) & 3;
    float xh = ((w0 >> 12) & 0xFFF) / 4.0f, yh = (w0 & 0xFFF) / 4.0f;
    float xl = ((w1 >> 12) & 0xFFF) / 4.0f, yl = (w1 & 0xFFF) / 4.0f;
    int tile = (w1 >> 24) & 7;
    float s = (s16)(w2 >> 16) / 32.0f, t = (s16)(w2 & 0xFFFF) / 32.0f;
    float dsdx = (s16)(w3 >> 16) / 1024.0f, dtdy = (s16)(w3 & 0xFFFF) / 1024.0f;
    float zNdc = (s_omL & G_ZS_PRIM) ? s_primDepth / 32767.0f * 2.0f - 1.0f : -1.0f;

    if (cycle >= 2)   /* copy/fill: lower-right is inclusive, copy steps 4 texels */
    {
        xh += 1; yh += 1;
        if (cycle == 2) dsdx /= 4.0f;
    }
    else   /* 1/2-cycle: the edge is exclusive but covers any partly crossed pixel row */
    {
        xh = __builtin_ceilf(xh); yh = __builtin_ceilf(yh);
    }
    /* texture coordinates in texels at the corners (rectangle() scales them) */
    /* texture coordinates (texels) at the corners; with FLIP, s runs down */
    rectangle(1, tile, xl, yl, xh, yh,
              s, t, s + dsdx * (flip ? yh - yl : xh - xl), t + dtdy * (flip ? xh - xl : yh - yl),
              flip, 0xFFFFFFFF, zNdc);
}

static void cmdFillRect(u32 w0, u32 w1)
{
    u32 cycle = (s_omH >> G_MDSFT_CYCLETYPE) & 3;
    float x1 = ((w0 >> 12) & 0xFFF) / 4.0f, y1 = (w0 & 0xFFF) / 4.0f;
    float x0 = ((w1 >> 12) & 0xFFF) / 4.0f, y0 = (w1 & 0xFFF) / 4.0f;

    if (cycle == 3)
    {
        GfxDrawState *st = &s_state;
        GfxVtx *o;
        u32 c;
        int depthClear;

        x1 += 1; y1 += 1;
        /* The game clears the depth buffer by filling it with the far value
           (GPACK_ZDZ(G_MAXFBZ, 0) twice); the colour image then points at or
           near the depth buffer. */
        depthClear = (s_fillColor == 0xFFFCFFFC) && s_cimg != 0 &&
                     (s_cimg + 0x40000 > s_zimg && s_cimg < s_zimg + 0x40000);

        flushBatch();
        __builtin_memset(st, 0, sizeof(*st));
        st->numStages = 1;
        st->stage[0].srcRgb[0] = st->stage[0].srcA[0] = GB_SRC_SHADE;
        st->stage[0].srcRgb[1] = st->stage[0].srcRgb[2] = GB_SRC_PREVIOUS;
        st->stage[0].srcA[1] = st->stage[0].srcA[2] = GB_SRC_PREVIOUS;
        st->texture = s_whiteTex;
        setScissor(st);
        if (depthClear)
        {
            st->depthAlways = 1;
            st->depthWrite = 1;
        }
        else
            st->colorWrite = 1;
        s_uvScale[0] = s_uvScale[1] = s_uvOff[0] = s_uvOff[1] = 0;

        if (s_cimgSiz == G_IM_SIZ_32b)
            c = s_fillColor;
        else
            c = rgba5551(s_fillColor >> 16) | 0xFF;

        s_batch = gfxb_vertices(&s_batchRoom);
        s_batchCount = 0;
        if (s_batchRoom < 6)
        {
            s_batch = NULL;
            return;
        }
        o = s_batch;
        s_batch = NULL;   /* drawn right away, not batched */
        {
            float X0 = SX(x0) / 200.0f - 1.0f, X1 = SX(x1) / 200.0f - 1.0f;
            float Y0 = 1.0f - SY(y0) / 120.0f, Y1 = 1.0f - SY(y1) / 120.0f;
            float px[4] = { X0, X1, X1, X0 }, py[4] = { Y0, Y0, Y1, Y1 };
            static const int order[6] = { 0, 1, 2, 0, 2, 3 };
            int i;
            for (i = 0; i < 6; i++)
            {
                int k = order[i];
                o[i].x = py[k]; o[i].y = -px[k];
                o[i].z = depthClear ? -0.000001f : -0.5f;   /* depth ~0 = far */
                o[i].w = 1.0f;
                o[i].r = c >> 24; o[i].g = c >> 16; o[i].b = c >> 8; o[i].a = c;
                o[i].u = o[i].v = 0;
            }
        }
        gfxb_draw(st, 6);
        DIRTY();
        return;
    }

    /* 1/2-cycle: an ordinary primitive through the combiner (fades etc.) */
    x1 = __builtin_ceilf(x1); y1 = __builtin_ceilf(y1);
    rectangle(2, s_texTile, x0, y0, x1, y1, 0, 0, 0, 0, 0, 0xFFFFFFFF,
              (s_omL & G_ZS_PRIM) ? s_primDepth / 32767.0f * 2.0f - 1.0f : -1.0f);
}

/* ------------------------------------------------------------------------ */
/* Display-list interpreter                                                 */
/* ------------------------------------------------------------------------ */

static u32 segAddr(u32 a)
{
    return s_segments[(a >> 24) & 0x0F] + (a & 0x00FFFFFF);
}

static void cmdMoveMem(u32 w0, u32 addr)
{
    u32 index = (w0 >> 16) & 0xFF;
    const u8 *p = (const u8 *)addr;

    if (!memOk(addr, 16)) { gfxError("movemem address"); return; }

    if (index == G_MV_VIEWPORT)
    {
        const Vp_t *vp = (const Vp_t *)addr;
        s_vpScale[0] = vp->vscale[0] / 4.0f; s_vpScale[1] = vp->vscale[1] / 4.0f; s_vpScale[2] = vp->vscale[2] / 4.0f;
        s_vpTrans[0] = vp->vtrans[0] / 4.0f; s_vpTrans[1] = vp->vtrans[1] / 4.0f; s_vpTrans[2] = vp->vtrans[2] / 4.0f;
    }
    else if (index == G_MV_LOOKATY || index == G_MV_LOOKATX)
    {
        int i = (index == G_MV_LOOKATY) ? 0 : 1;
        s_lookat[i][0] = (s8)p[8]; s_lookat[i][1] = (s8)p[9]; s_lookat[i][2] = (s8)p[10];
        s_lightsDirty = 1;
    }
    else if (index >= G_MV_L0 && index <= G_MV_L7)
    {
        int l = (index - G_MV_L0) / 2;
        s_lightCol[l][0] = p[0]; s_lightCol[l][1] = p[1]; s_lightCol[l][2] = p[2];
        s_lightDir[l][0] = (s8)p[8]; s_lightDir[l][1] = (s8)p[9]; s_lightDir[l][2] = (s8)p[10];
        s_lightsDirty = 1;
    }
}

static void cmdMoveWord(u32 w0, u32 w1)
{
    u32 index = w0 & 0xFF, offset = (w0 >> 8) & 0xFFFF;
    switch (index)
    {
    case G_MW_SEGMENT:
        s_segments[(offset >> 2) & 15] = w1;
        break;
    case G_MW_NUMLIGHT:
    {
        int n = (int)(((w1 - 0x80000000u) >> 5)) - 1;
        if (n < 0) n = 0;
        if (n > 7) n = 7;
        s_numLights = n;
        s_lightsDirty = 1;
        break;
    }
    case G_MW_FOG:
        s_fogMul = (s16)(w1 >> 16);
        s_fogOff = (s16)(w1 & 0xFFFF);
        break;
    case G_MW_LIGHTCOL:
    {
        int l = (offset >> 5) & 7;
        s_lightCol[l][0] = (w1 >> 24) & 0xFF;
        s_lightCol[l][1] = (w1 >> 16) & 0xFF;
        s_lightCol[l][2] = (w1 >> 8) & 0xFF;
        break;
    }
    default:
        break;
    }
}

static void recordLoad(int tmem, int words, u32 ram, int ramStride, int tmemLine, int swapOdd)
{
    int i, j;
    /* Forget earlier loads that this one overwrites. */
    for (i = j = 0; i < s_numLoads; i++)
        if (s_loads[i].tmemEnd <= tmem || s_loads[i].tmem >= tmem + words)
            s_loads[j++] = s_loads[i];
    s_numLoads = j;
    if (s_numLoads == MAX_LOADS)
    {
        for (i = 1; i < MAX_LOADS; i++)
            s_loads[i - 1] = s_loads[i];
        s_numLoads--;
    }
    s_loads[s_numLoads].tmem = tmem;
    s_loads[s_numLoads].tmemEnd = tmem + (words > 0 ? words : 1);
    s_loads[s_numLoads].ram = ram;
    s_loads[s_numLoads].ramStride = ramStride;
    s_loads[s_numLoads].tmemLine = tmemLine > 0 ? tmemLine : 1;
    s_loads[s_numLoads].swapOdd = swapOdd;
    s_numLoads++;
}

static int bytesFor(int texels, int siz)
{
    return siz == G_IM_SIZ_4b ? texels / 2 : texels << (siz - 1);
}

#define MAX_DL_DEPTH 18
#define MAX_COMMANDS 400000

static void runDisplayList(u32 start)
{
    const u32 *stack[MAX_DL_DEPTH];
    int sp = 0;
    const u32 *pc;
    u32 count = 0;

    start = segAddr(start);
    if (!memOk(start, 8)) { gfxError("display list address"); return; }
    pc = (const u32 *)start;

    for (;;)
    {
        u32 w0, w1, op;

        if (++count > MAX_COMMANDS) { gfxError("display list too long"); return; }
        if (!memOk((u32)pc, 8)) { gfxError("display list ran off memory"); return; }
        w0 = pc[0];
        w1 = pc[1];
        s_curW0 = w0; s_curW1 = w1; s_curPc = (u32)pc;
        pc += 2;
        op = w0 >> 24;

        switch (op)
        {
        case 0x00:                 /* G_SPNOOP (GoldenEye keeps texture numbers here) */
        case 0xC0:                 /* G_NOOP */
            break;

        case G_MTX:
            cmdMatrix(w0, segAddr(w1));
            break;

        case G_MOVEMEM:
            cmdMoveMem(w0, segAddr(w1));
            break;

        case G_VTX:
            cmdVertex(w0, segAddr(w1));
            break;

        case G_DL:
        {
            u32 target = segAddr(w1);
            if (!memOk(target, 8)) { gfxError("display list call"); break; }
            if (((w0 >> 16) & 0xFF) == G_DL_PUSH)
            {
                if (sp == MAX_DL_DEPTH) { gfxError("display list nesting"); return; }
                stack[sp++] = pc;
            }
            pc = (const u32 *)target;
            break;
        }

        case 0xBF:                 /* G_TRI1 */
            triangle(((w1 >> 16) & 0xFF) / 10 & 15, ((w1 >> 8) & 0xFF) / 10 & 15, (w1 & 0xFF) / 10 & 15);
            break;

        case 0xB1:                 /* G_TRI4 (GoldenEye) */
        {
            int i;
            for (i = 0; i < 4; i++)
            {
                int x = (w1 >> (i * 8)) & 15, y = (w1 >> (i * 8 + 4)) & 15, z = (w0 >> (i * 4)) & 15;
                if (x == 0 && y == 0 && z == 0)
                    continue;
                triangle(x, y, z);
            }
            break;
        }

        case 0xBE:                 /* G_CULLDL */
        {
            u32 v0 = (w0 & 0xFFFF) / 40, v1 = w1 / 40, i, all = 0x1F;
            if (v1 > 16) v1 = 16;
            for (i = v0; i < v1; i++)
                all &= s_vtx[i].clip;
            if (v1 > v0 && (all & 15))
                goto end_dl;
            break;
        }

        case 0xBD:                 /* G_POPMTX */
            if (s_mvTop > 0)
            {
                s_mvTop--;
                s_mvpDirty = 1;
                s_lightsDirty = 1;
            }
            break;

        case 0xBC:                 /* G_MOVEWORD */
            cmdMoveWord(w0, w1);
            break;

        case 0xBB:                 /* G_TEXTURE */
        {
            int on = w0 & 0xFF;
            s_texTile = (w0 >> 8) & 7;
            s_texOn = on;
            s_texScaleS = (w1 >> 16) / 65536.0f;
            s_texScaleT = (w1 & 0xFFFF) / 65536.0f;
            DIRTY();
            break;
        }

        case 0xBA:                 /* G_SETOTHERMODE_H */
        case 0xB9:                 /* G_SETOTHERMODE_L */
        {
            u32 sft = (w0 >> 8) & 0xFF, len = w0 & 0xFF;
            u32 mask = (len >= 32 ? 0xFFFFFFFFu : ((1u << len) - 1)) << sft;
            if (op == 0xBA) s_omH = (s_omH & ~mask) | (w1 & mask);
            else            s_omL = (s_omL & ~mask) | (w1 & mask);
            DIRTY();
            break;
        }

        case 0xB8:                 /* G_ENDDL */
        end_dl:
            if (sp == 0)
                return;
            pc = stack[--sp];
            break;

        case 0xB7:                 /* G_SETGEOMETRYMODE */
            s_geom |= w1;
            DIRTY();
            break;

        case 0xB6:                 /* G_CLEARGEOMETRYMODE */
            s_geom &= ~w1;
            DIRTY();
            break;

        case 0xB5:                 /* G_LINE3D */
        case 0xB4:                 /* G_RDPHALF_1 */
        case 0xB3:                 /* G_RDPHALF_2 */
        case 0xB2:                 /* G_RDPHALF_CONT */
            break;

        case G_TEXRECT:
        case G_TEXRECTFLIP:
        {
            u32 w2 = 0, w3 = 0;
            /* followed by RDPHALF_2 (s, t) and RDPHALF_CONT (dsdx, dtdy) */
            if (memOk((u32)pc, 16))
            {
                w2 = pc[1];
                w3 = pc[3];
                pc += 4;
            }
            cmdTexRect(w0, w1, w2, w3, op == G_TEXRECTFLIP);
            break;
        }

        case G_SETCIMG:
            s_cimg = segAddr(w1);
            s_cimgSiz = (w0 >> 19) & 3;
            {
                int width = (int)(w0 & 0xFFF) + 1;
                if (width >= 160 && width <= 1024)
                {
                    float scale = 240.0f / (width * 0.75f);
                    if (scale != s_pxScale)
                    {
                        flushBatch();
                        s_pxScale = scale;
                        s_pxOffX = (400.0f - width * scale) * 0.5f;
                        DIRTY();
                    }
                }
            }
            break;

        case G_SETZIMG:
            s_zimg = segAddr(w1);
            break;

        case G_SETTIMG:
            s_timg.fmt = (w0 >> 21) & 7;
            s_timg.siz = (w0 >> 19) & 3;
            s_timg.width = (w0 & 0xFFF) + 1;
            s_timg.addr = segAddr(w1);
            break;

        case G_SETCOMBINE:
            s_cc0 = w0 & 0x00FFFFFF;
            s_cc1 = w1;
            DIRTY();
            break;

        case G_SETENVCOLOR:   s_env = w1;        DIRTY(); break;
        case G_SETPRIMCOLOR:  s_prim = w1; s_primLodFrac = w0 & 0xFF; DIRTY(); break;
        case G_SETBLENDCOLOR: s_blendColor = w1; DIRTY(); break;
        case G_SETFOGCOLOR:   s_fogColor = w1;   DIRTY(); break;
        case G_SETFILLCOLOR:  s_fillColor = w1;  break;
        case G_SETPRIMDEPTH:  s_primDepth = w1 >> 16; DIRTY(); break;

        case G_FILLRECT:
            cmdFillRect(w0, w1);
            break;

        case G_SETTILE:
        {
            Tile *t = &s_tiles[(w1 >> 24) & 7];
            t->fmt = (w0 >> 21) & 7;
            t->siz = (w0 >> 19) & 3;
            t->line = (w0 >> 9) & 0x1FF;
            t->tmem = w0 & 0x1FF;
            t->palette = (w1 >> 20) & 15;
            t->cmt = (w1 >> 18) & 3;
            t->maskt = (w1 >> 14) & 15;
            t->shiftt = (w1 >> 10) & 15;
            t->cms = (w1 >> 8) & 3;
            t->masks = (w1 >> 4) & 15;
            t->shifts = w1 & 15;
            DIRTY();
            break;
        }

        case G_SETTILESIZE:
        case G_LOADTILE:
        {
            Tile *t = &s_tiles[(w1 >> 24) & 7];
            t->uls = (w0 >> 12) & 0xFFF;
            t->ult = w0 & 0xFFF;
            t->lrs = (w1 >> 12) & 0xFFF;
            t->lrt = w1 & 0xFFF;
            if (op == G_LOADTILE)
            {
                int bpr = bytesFor(s_timg.width, s_timg.siz);   /* RAM row */
                int x0 = t->uls >> 2, y0 = t->ult >> 2;
                int rows = (t->lrt >> 2) - y0 + 1;
                int line = t->line ? t->line : 1;
                u32 ram = s_timg.addr + y0 * bpr + bytesFor(x0, s_timg.siz);
                recordLoad(t->tmem, rows * line, ram, bpr, line, 0);
            }
            DIRTY();
            break;
        }

        case G_LOADBLOCK:
        {
            Tile *t = &s_tiles[(w1 >> 24) & 7];
            int uls = (w0 >> 12) & 0xFFF, ult = w0 & 0xFFF;
            int texels = ((w1 >> 12) & 0xFFF) + 1;
            int bytes = texels << (s_timg.siz == G_IM_SIZ_32b ? 2 : s_timg.siz == G_IM_SIZ_16b ? 1 : 0);
            u32 ram = s_timg.addr + bytesFor(ult * s_timg.width + uls, s_timg.siz);
            if (s_timg.siz < G_IM_SIZ_16b) bytes = bytesFor(texels, s_timg.siz);
            recordLoad(t->tmem, (bytes + 7) / 8, ram, 0, 0, (w1 & 0xFFF) == 0);
            DIRTY();
            break;
        }

        case G_LOADTLUT:
        {
            Tile *t = &s_tiles[(w1 >> 24) & 7];
            int uls = ((w0 >> 12) & 0xFFF) >> 2;
            int ult = (w0 & 0xFFF) >> 2;
            int count = (((w1 >> 12) & 0xFFF) >> 2) - uls + 1;
            int first = t->tmem - 256, i;
            /* GoldenEye splits a long offset into rows (ult) of a 1-texel-wide
               image for its large paletted textures (skins, faces). */
            u32 ram = s_timg.addr + (ult * s_timg.width + uls) * 2;
            for (i = 0; i < count; i++)
                if (first + i >= 0 && first + i < 256)
                    s_palRam[first + i] = ram + i * 2;
            DIRTY();
            break;
        }

        case G_RDPSETOTHERMODE:
            s_omH = w0 & 0x00FFFFFF;
            s_omL = w1;
            DIRTY();
            break;

        case G_SETSCISSOR:
            s_scissor[0] = ((w0 >> 12) & 0xFFF) >> 2;
            s_scissor[1] = (w0 & 0xFFF) >> 2;
            s_scissor[2] = ((w1 >> 12) & 0xFFF) >> 2;
            s_scissor[3] = (w1 & 0xFFF) >> 2;
            DIRTY();
            break;

        case G_SETCONVERT: case G_SETKEYR: case G_SETKEYGB:
        case G_RDPFULLSYNC: case G_RDPTILESYNC: case G_RDPPIPESYNC: case G_RDPLOADSYNC:
            break;

        default:
            gfxError("unknown command");
            break;
        }
    }
}

/* ------------------------------------------------------------------------ */
/* Hooks                                                                    */
/* ------------------------------------------------------------------------ */

static int s_ready;

void port_gfx_init(void)
{
    int i;
    gfxb_init();
    texInit();
    for (i = 0; i < MV_STACK; i++)
    {
        __builtin_memset(s_mv[i], 0, sizeof(Mat4));
        s_mv[i][0][0] = s_mv[i][1][1] = s_mv[i][2][2] = s_mv[i][3][3] = 1;
    }
    __builtin_memcpy(s_proj, s_mv[0], sizeof(Mat4));
    s_ready = 1;
}

static u32 s_presented;

/* osSpTaskStartGo: draw a graphics task's display list right away. */
void port_run_sp_task(void *task)
{
    OSTask *t = task;
    if (!s_ready || t->t.type != M_GFXTASK)
        return;
    s_tasks++;
    if (s_tasks <= 10)
    {
        char msg[64];
        __builtin_snprintf(msg, sizeof(msg), "gfx: task %lu start, list %08lx", (unsigned long)s_tasks, (unsigned long)(u32)t->t.data_ptr);
        plat_debug(msg);
    }
    gfxb_frame_begin();
    s_mvTop = 0;
    s_stateDirty = 1;
    runDisplayList((u32)t->t.data_ptr);
    flushBatch();

}

/* osViSwapBuffer: the frame is complete. */
void port_gfx_present(void)
{
    if (!s_ready)
        return;
    flushBatch();
    if (s_presented < 10)
    {
        char msg[96];
        unsigned calls, verts;
        gfxb_stats(&calls, &verts);
        __builtin_snprintf(msg, sizeof(msg), "gfx: present %lu (draws %u, verts %u, tex %d, err %lu %s)",
                           (unsigned long)s_presented, calls, verts, s_texCount, (unsigned long)s_errors, s_lastError);
        plat_debug(msg);
    }
    gfxb_frame_end();
    if (s_presented < 10)
        plat_debug("gfx: present done");
    /* Keep GPU memory in check: drop textures not used for a while, and keep
       some GPU memory free for new ones (deleted textures are freed when the
       next frame begins). */
    while (s_texCount > 700 || (s_texCount > 0 && gfxb_free_bytes() + s_pendingFree < TEX_RESERVE))
    {
        int before = s_texCount;
        texEvictOldest();
        if (s_texCount == before)
            break;
    }
    s_frame++;
    s_pendingFree = 0;   /* freed when the next frame begins */
    s_lastNewTex = s_statNewTex; s_lastHashed = s_statHashed;
    s_statNewTex = s_statHashed = 0;
    s_presented++;
}

/* For the bottom-screen status line. */
unsigned long port_gfx_presented(void) { return (unsigned long)s_presented; }

void port_gfx_status(char *buf, int size)
{
    unsigned calls, verts;
    gfxb_stats(&calls, &verts);
    __builtin_snprintf(buf, size, "frames %lu  draws %u  verts %u  tex %d (+%lu, %lu KB hashed)  err %lu %s",
                       (unsigned long)s_presented, calls, verts, s_texCount, (unsigned long)s_lastNewTex,
                       (unsigned long)(s_lastHashed >> 10), (unsigned long)s_errors, s_lastError);
}
