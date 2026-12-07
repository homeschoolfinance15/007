/*
 * 3DS port: convert game files from N64 byte order (big-endian) to 3DS byte
 * order (little-endian) right after they are loaded from the ROM.
 *
 * Every file the game loads by name passes through load_resource() in
 * src/game/ob.c, which calls port_fix_loaded_file() once the data is in RAM
 * and decompressed, and before the game converts any offsets to pointers.
 * The file name tells us the format:
 *
 *   L*      text bank       u32 offset table, then strings (bytes)
 *   C* P* G* model          chars / props / guns (port_fix_model)
 *   U*      stage setup (swapSetup)
 *   T*      stand tiles (collision) (swapStan)
 *   bg/...  level geometry: read in pieces by bg.c, which calls the
 *           port_fix_bg_* functions (not through this dispatcher)
 *
 * Files loaded outside the file table (fonts, sound banks, animations, image
 * table) have their own hooks next to their load code.
 */
#include <ultra64.h>
#include <bondtypes.h>
#include <PR/libaudio.h>
#include "plat.h"
#include "port.h"

/* ------------------------------------------------------------------------ */
/* Helpers                                                                  */
/* ------------------------------------------------------------------------ */

u32 port_bswap32(u32 v) { return __builtin_bswap32(v); }
u16 port_bswap16(u16 v) { return __builtin_bswap16(v); }

void port_swap32_array(void *data, u32 count)
{
    u32 *p = data;
    while (count--) { *p = __builtin_bswap32(*p); p++; }
}

void port_swap16_array(void *data, u32 count)
{
    u16 *p = data;
    while (count--) { *p = __builtin_bswap16(*p); p++; }
}

/* ------------------------------------------------------------------------ */
/* Text banks                                                               */
/* ------------------------------------------------------------------------ */

/* A text bank starts with a table of u32 offsets (0 = no string), followed by
   the strings. The table ends where the first string begins. */
static void swapTextBank(u8 *data, u32 size)
{
    u32 *table = (u32 *)data;
    u32  tableEnd = size;   /* bytes */
    u32  i;

    for (i = 0; i * 4 < tableEnd; i++)
    {
        u32 off = __builtin_bswap32(table[i]);
        table[i] = off;
        if (off != 0 && off < tableEnd)
            tableEnd = off;
    }
}

/* ------------------------------------------------------------------------ */
/* Fonts (loaded directly by textrelated.c)                                 */
/* ------------------------------------------------------------------------ */

/* struct font: s32 kerning[13*13], then 94 fontchar records of five s32
   fields and a pixel-data offset. Pixel data are bytes. */
void port_fix_font(void *font, u32 numChars)
{
    struct font *f = font;
    port_swap32_array(f->kerning, 13 * 13);
    port_swap32_array(f->chars, numChars * (sizeof(struct fontchar) / 4));
}

/* ------------------------------------------------------------------------ */
/* Animation data segment (loaded by initanitable.c)                        */
/* ------------------------------------------------------------------------ */

/*
 * Each animation record is: u32 offset of its joint data (in the separate
 * entries segment, read later as a byte-wise bit stream), u16 frame count,
 * two bytes, u32 offset of its 4 root-motion descriptors, u16 root-motion
 * bits per frame, u16 joint bits per frame, u32 offset of its root-motion bit
 * stream. Descriptors are {u16 bitOffset; u8 bitCount; u8 pad; u16 valueOffset}.
 * Bit streams are bytes and stay as they are.
 */
static const u32 s_animOffsets[] = {
#include "../gen/anim_offsets.inc"
};

void port_fix_anim_table(void *data, u32 size)
{
    u8 *seg = data;
    u32 i, k, done = 0;

    for (i = 0; i < sizeof(s_animOffsets) / sizeof(s_animOffsets[0]); i++)
    {
        u32 h = s_animOffsets[i];
        u32 desc, stream;

        if (h + 0x14 > size)
            continue;
        desc   = __builtin_bswap32(*(u32 *)(seg + h + 0x08));
        stream = __builtin_bswap32(*(u32 *)(seg + h + 0x10));
        /* Not an animation header (e.g. the leading descriptor block). */
        if (stream != desc + 24 || stream > size)
            continue;

        port_swap32_array(seg + h + 0x00, 1);
        port_swap16_array(seg + h + 0x04, 1);
        port_swap32_array(seg + h + 0x08, 1);
        port_swap16_array(seg + h + 0x0c, 2);
        port_swap32_array(seg + h + 0x10, 1);
        for (k = 0; k < 4; k++)
        {
            port_swap16_array(seg + desc + k * 6 + 0, 1);
            port_swap16_array(seg + desc + k * 6 + 4, 1);
        }
        done++;
    }
    osSyncPrintf("port: %u animations converted\n", (unsigned)done);
}

/* ------------------------------------------------------------------------ */
/* Models (C*, P*, G* files)                                                */
/* ------------------------------------------------------------------------ */

/*
 * A model file holds, in order: the switch table (numSwitches u32 offsets),
 * the texture table (numtextures 12-byte records), the node tree with each
 * node's data record, vertex arrays, and finally the display lists, which run
 * to the end of the file. Offsets inside the file are 0x05000000 + position.
 * numSwitches and numtextures live in the game's own header table, so the
 * model loader (objecthandler_2.c) calls port_fix_model() with them.
 *
 * Some data are reachable from more than one place (a vertex array used by two
 * records, an image record that is also in the texture table), so a bitmap of
 * already-converted halfwords makes sure nothing is swapped twice.
 */

#define MODEL_BASE      0x05000000
#define MODEL_MAX_SIZE  (1024 * 1024)

static u8  *s_m;          /* file being converted */
static u32  s_mSize;
static u8   s_done[MODEL_MAX_SIZE / 16];   /* one bit per halfword */

static void *s_lastModelData;
static u32   s_lastModelSize;

static int mInRange(u32 off, u32 len)
{
    return off < s_mSize && len <= s_mSize - off;
}

/* Mark the halfwords [off, off+len) done; returns 0 if any already were. */
static int mClaim(u32 off, u32 len)
{
    u32 i;
    for (i = off >> 1; i < (off + len) >> 1; i++)
        if (s_done[i >> 3] & (1 << (i & 7)))
            return 0;
    for (i = off >> 1; i < (off + len) >> 1; i++)
        s_done[i >> 3] |= 1 << (i & 7);
    return 1;
}

static void m16(u32 off)
{
    if ((off & 1) == 0 && mInRange(off, 2) && mClaim(off, 2))
        *(u16 *)(s_m + off) = __builtin_bswap16(*(u16 *)(s_m + off));
}

static void m32(u32 off)
{
    if ((off & 3) == 0 && mInRange(off, 4) && mClaim(off, 4))
        *(u32 *)(s_m + off) = __builtin_bswap32(*(u32 *)(s_m + off));
}

static void m32n(u32 off, u32 n) { while (n--) { m32(off); off += 4; } }
static void m16n(u32 off, u32 n) { while (n--) { m16(off); off += 2; } }

/* Read an already-converted u32 field. */
static u32 mGet32(u32 off) { return mInRange(off, 4) ? *(u32 *)(s_m + off) : 0; }
static u16 mGet16(u32 off) { return mInRange(off, 2) ? *(u16 *)(s_m + off) : 0; }

/* File offset of a model address, or ~0 if it does not point into the file. */
static u32 mOff(u32 addr)
{
    if (addr < MODEL_BASE || addr - MODEL_BASE >= s_mSize)
        return ~0u;
    return addr - MODEL_BASE;
}

/* Vtx: s16 x, y, z, flag, s, t, then u8 r, g, b, a. */
static void mVertices(u32 addr, s32 count)
{
    u32 off = mOff(addr);
    if (off == ~0u || count <= 0)
        return;
    while (count-- > 0 && mInRange(off, 16))
    {
        m16n(off, 6);
        off += 16;
    }
}

/* Collision vertices: s16 x, y, z, index, u32 LinkedTo, then 4 bytes. */
static void mCollisionVertices(u32 addr, s32 count)
{
    u32 off = mOff(addr);
    if (off == ~0u || count <= 0)
        return;
    while (count-- > 0 && mInRange(off, 16))
    {
        m16n(off, 4);
        m32(off + 8);
        off += 16;
    }
}

/* sImageTableEntry / ModelFileTextures: u32 id, then bytes. */
static void mImage(u32 addr)
{
    u32 off = mOff(addr);
    if (off != ~0u)
        m32(off);
}

static u32 s_firstGfx;

static void mNoteGfx(u32 addr)
{
    u32 off = mOff(addr);
    if (off != ~0u && off < s_firstGfx)
        s_firstGfx = off;
}

/* Convert one node and its data record. */
static void mNode(u32 node)
{
    u32 d;
    u32 op;

    if (!mInRange(node, 0x18))
        return;

    m16(node + 0x00);          /* Opcode */
    m32n(node + 0x04, 5);      /* Data, Parent, Next, Prev, Child */

    op = mGet16(node) & 0xff;
    d  = mOff(mGet32(node + 0x04));
    if (d == ~0u)
        return;

    switch (op)
    {
        case MODELNODE_OPCODE_HEADER:
        case MODELNODE_OPCODE_OP20:
            m16n(d + 0x00, 2);         /* AnimPart, MatrixIndex */
            m32(d + 0x04);             /* FirstGroup */
            m32(d + 0x08);             /* GroupsAsF32 (read as a float) */
            m16n(d + 0x0c, 2);         /* RwDataIndex, reserved */
            break;

        case MODELNODE_OPCODE_GROUP:
        case MODELNODE_OPCODE_OP03:
        case MODELNODE_OPCODE_OP17:
            m32n(d + 0x00, 3);         /* Origin */
            m16n(d + 0x0c, 4);         /* JointID, MatrixIDs[3] */
            m32n(d + 0x14, 2);         /* ChildGroup, BoundingVolumeRadius */
            break;

        case MODELNODE_OPCODE_DL:
            m32n(d + 0x00, 4);         /* Primary, Secondary, BaseAddr, Vertices */
            m16(d + 0x10);             /* numVertices; ModelType is a byte */
            mNoteGfx(mGet32(d + 0x00));
            mNoteGfx(mGet32(d + 0x04));
            mVertices(mGet32(d + 0x0c), mGet16(d + 0x10));
            break;

        case MODELNODE_OPCODE_DLCOLLISION:
            m32n(d + 0x00, 3);         /* Primary, Secondary, Vertices */
            m16n(d + 0x0c, 2);         /* numVertices, numCollisionVertices */
            m32n(d + 0x10, 2);         /* CollisionVertices, PointUsage */
            m16n(d + 0x18, 2);         /* ModelType, RwDataIndex */
            m32(d + 0x1c);             /* BaseAddr */
            mNoteGfx(mGet32(d + 0x00));
            mNoteGfx(mGet32(d + 0x04));
            mVertices(mGet32(d + 0x08), (s16)mGet16(d + 0x0c));
            mCollisionVertices(mGet32(d + 0x10), (s16)mGet16(d + 0x0e));
            if (mOff(mGet32(d + 0x14)) != ~0u)
                m16n(mOff(mGet32(d + 0x14)), (u16)(s16)mGet16(d + 0x0c));   /* PointUsage */
            break;

        case MODELNODE_OPCODE_DLPRIMARY:
            m32n(d + 0x00, 4);         /* numVertices, Vertices, Primary, BaseAddr */
            mNoteGfx(mGet32(d + 0x08));
            mVertices(mGet32(d + 0x04), (s32)mGet32(d + 0x00));
            break;

        case MODELNODE_OPCODE_LOD:
            m32n(d + 0x00, 3);         /* MinDistance, MaxDistance, Affects */
            m16n(d + 0x0c, 2);
            break;

        case MODELNODE_OPCODE_BSP:
            m32n(d + 0x00, 8);         /* Point, Vector, leftChild, rightChild */
            m16n(d + 0x20, 2);
            break;

        case MODELNODE_OPCODE_BBOX:
            m32n(d + 0x00, 7);         /* ModelNumber, Bounds */
            break;

        case MODELNODE_OPCODE_OP11:
            m32n(d + 0x00, 17);        /* unk0c[16], BoundingVolumeRadius */
            m16n(d + 0x44, 2);
            m32(d + 0x48);
            break;

        case MODELNODE_OPCODE_GUNFIRE:
            m32n(d + 0x00, 8);         /* Offset, Size, Image, Scale */
            m16n(d + 0x20, 2);
            m32(d + 0x24);             /* BaseAddr */
            mImage(mGet32(d + 0x18));
            break;

        case MODELNODE_OPCODE_SHADOW:
            m32n(d + 0x00, 8);         /* pos, size, image, Header, Scale, BaseAddr */
            mImage(mGet32(d + 0x10));
            break;

        case MODELNODE_OPCODE_OP14:
            m32n(d + 0x00, 4);
            break;

        case MODELNODE_OPCODE_INTERLINK:
            m32n(d + 0x00, 7);
            break;

        case MODELNODE_OPCODE_OP16:
            m32n(d + 0x00, 3);
            m16n(d + 0x0c, 4);
            m32(d + 0x14);
            break;

        case MODELNODE_OPCODE_SWITCH:
            m32(d + 0x00);             /* Controls */
            m16n(d + 0x04, 2);
            break;

        case MODELNODE_OPCODE_GROUPSIMPLE:
            m32n(d + 0x00, 3);         /* Origin */
            m16n(d + 0x0c, 2);         /* Group1, Group2 */
            m32(d + 0x10);             /* BoundingVolumeRadius */
            break;

        case MODELNODE_OPCODE_HEAD:
            m16(d + 0x00);
            break;

        default:
            /* OP05, OP06, OP07 and unknown kinds: not used by any GoldenEye
               model file. */
            {
                static int warned;
                if (!warned)
                {
                    warned = 1;
                    osSyncPrintf("port: model node type %d not converted\n", (int)op);
                }
            }
            break;
    }
}

/* Walk the tree the same way modelPromoteNodeOffsetsToPointers does, but
   with a work list so nodes only reachable through a record (switch targets,
   BSP children, LOD targets) are converted too. */
#define MODEL_MAX_WORK 4096
static u32 s_work[MODEL_MAX_WORK];

static void mWalk(u32 root)
{
    u32 n = 0;

    if (root == ~0u)
        return;
    s_work[n++] = root;

    while (n > 0)
    {
        u32 node = s_work[--n];
        u32 refs[5];
        u32 nrefs = 0;
        u32 d, op, i;

        if (!mInRange(node, 0x18) || (node & 3))
            continue;
        /* A node whose first word is already converted has been visited. */
        if (s_done[(node >> 1) >> 3] & (1 << ((node >> 1) & 7)))
            continue;

        mNode(node);

        op = mGet16(node) & 0xff;
        d  = mOff(mGet32(node + 0x04));

        refs[nrefs++] = mGet32(node + 0x14);     /* Child */
        refs[nrefs++] = mGet32(node + 0x0c);     /* Next */
        if (d != ~0u)
        {
            switch (op)
            {
                case MODELNODE_OPCODE_LOD:    refs[nrefs++] = mGet32(d + 0x08); break;
                case MODELNODE_OPCODE_SWITCH: refs[nrefs++] = mGet32(d + 0x00); break;
                case MODELNODE_OPCODE_BSP:
                    refs[nrefs++] = mGet32(d + 0x18);
                    refs[nrefs++] = mGet32(d + 0x1c);
                    break;
            }
        }

        for (i = 0; i < nrefs; i++)
        {
            u32 off = mOff(refs[i]);
            if (off != ~0u && n < MODEL_MAX_WORK)
                s_work[n++] = off;
        }
    }
}

void port_fix_model(void *data, s32 numSwitches, s32 numTextures)
{
    u32 i, off;

    if (data != s_lastModelData || s_lastModelSize == 0)
    {
        osSyncPrintf("port: model at %p was not seen by the loader\n", data);
        return;
    }
    if (s_lastModelSize > MODEL_MAX_SIZE)
    {
        osSyncPrintf("port: model too large (%u bytes)\n", (unsigned)s_lastModelSize);
        return;
    }

    s_m      = data;
    s_mSize  = s_lastModelSize & ~3u;
    s_lastModelData = NULL;
    s_firstGfx = s_mSize;
    __builtin_memset(s_done, 0, (s_mSize / 16) + 1);

    /* Switch table, then the texture table (u32 image id + bytes). */
    m32n(0, numSwitches);
    off = numSwitches * 4;
    for (i = 0; i < (u32)numTextures; i++)
        m32(off + i * 12);
    off += numTextures * 12;

    /* Nodes, records, vertex arrays. Switch targets are part of the tree. */
    mWalk(off);

    /* Display lists: two u32 words per command, from the first one to the
       end of the file. Vertex loads that point straight at the file (segment
       5) may reference arrays no record lists. */
    for (off = s_firstGfx & ~7u; off + 8 <= s_mSize; off += 8)
    {
        m32(off);
        m32(off + 4);
    }
    for (off = s_firstGfx & ~7u; off + 8 <= s_mSize; off += 8)
    {
        u32 w0 = *(u32 *)(s_m + off);
        u32 w1 = *(u32 *)(s_m + off + 4);
        if ((w0 >> 24) == 0x04 /* F3D G_VTX */ && (w1 >> 24) == 0x05)
            mVertices(w1, (w0 & 0xffff) / 16);
    }
}

/* ------------------------------------------------------------------------ */
/* Audio: instrument / sound-effect banks, sequence table, sequences        */
/* ------------------------------------------------------------------------ */

/* Uses the same halfword bitmap as the model converter, since instruments,
   sounds, envelopes and wave tables are shared between entries. Offsets in
   a bank file are relative to the start of the file. */

static u32 bOff(u32 v) { return (v && v < s_mSize) ? v : ~0u; }

static void bWaveTable(u32 w)
{
    u32 type, loop, book;
    if (w == ~0u || !mInRange(w, 0x14) || !mClaim(w, 2))
        return;
    /* Claimed the first halfword above as a visited marker; swap by hand. */
    *(u32 *)(s_m + w) = __builtin_bswap32(*(u32 *)(s_m + w));   /* base */
    s_done[((w + 2) >> 1) >> 3] |= 1 << (((w + 2) >> 1) & 7);
    m32(w + 0x04);                                             /* len */
    type = s_m[w + 0x08];
    m32n(w + 0x0c, 2);                                         /* loop, book */
    loop = bOff(mGet32(w + 0x0c));
    book = bOff(mGet32(w + 0x10));
    if (type == AL_ADPCM_WAVE)
    {
        if (loop != ~0u)
        {
            m32n(loop, 3);         /* start, end, count */
            m16n(loop + 12, 16);   /* state */
        }
        if (book != ~0u)
        {
            s32 order, npred;
            m32n(book, 2);
            order = (s32)mGet32(book);
            npred = (s32)mGet32(book + 4);
            if (order > 0 && npred > 0 && order * npred <= 256)
                m16n(book + 8, order * npred * 8);
        }
    }
    else if (loop != ~0u)
    {
        m32n(loop, 3);
    }
}

static void bSound(u32 snd)
{
    if (snd == ~0u || !mInRange(snd, 0x10))
        return;
    if (s_done[(snd >> 1) >> 3] & (1 << ((snd >> 1) & 7)))
        return;
    m32n(snd, 3);              /* envelope, keyMap, wavetable; rest bytes */
    {
        u32 env = bOff(mGet32(snd + 0));
        if (env != ~0u)
            m32n(env, 3);      /* attack, decay, release times; volumes bytes */
    }
    bWaveTable(bOff(mGet32(snd + 8)));
}

static void bInstrument(u32 inst)
{
    s32 n, i;
    if (inst == ~0u || !mInRange(inst, 0x10) || !mClaim(inst + 0x0c, 2))
        return;
    /* bendRange claimed above as the visited marker; swap it by hand. */
    *(u16 *)(s_m + inst + 0x0c) = __builtin_bswap16(*(u16 *)(s_m + inst + 0x0c));
    m16(inst + 0x0e);                          /* soundCount */
    n = (s16)mGet16(inst + 0x0e);
    for (i = 0; i < n; i++)
    {
        m32(inst + 0x10 + i * 4);
        bSound(bOff(mGet32(inst + 0x10 + i * 4)));
    }
}

static void bBank(u32 bank)
{
    s32 n, i;
    if (bank == ~0u || !mInRange(bank, 0x10) || !mClaim(bank, 2))
        return;
    *(u16 *)(s_m + bank) = __builtin_bswap16(*(u16 *)(s_m + bank));   /* instCount */
    m32n(bank + 4, 2);                         /* sampleRate, percussion */
    n = (s16)mGet16(bank);
    bInstrument(bOff(mGet32(bank + 8)));
    for (i = 0; i < n; i++)
    {
        m32(bank + 0x0c + i * 4);
        bInstrument(bOff(mGet32(bank + 0x0c + i * 4)));
    }
}

/* Called by musicSeqPlayerInit() before alBnkfNew(). */
void port_fix_bank_file(void *file, u32 size)
{
    s32 n, i;

    if (size > MODEL_MAX_SIZE)
    {
        osSyncPrintf("port: bank file too large (%u bytes)\n", (unsigned)size);
        return;
    }
    s_m = file;
    s_mSize = size & ~3u;
    __builtin_memset(s_done, 0, (s_mSize / 16) + 1);

    m16n(0, 2);                                /* revision, bankCount */
    n = (s16)mGet16(2);
    for (i = 0; i < n; i++)
    {
        m32(4 + i * 4);
        bBank(bOff(mGet32(4 + i * 4)));
    }
}

/* Rare sequence table: u16 seqCount, u16 unk, then {u32 address; u16
   uncompressed_len; u16 len} per sequence. With `count_only`, only the count
   is converted (the game first reads a 16-byte header to learn the size). */
void port_fix_seq_table(void *table, int count_only)
{
    u8 *t = table;
    u32 n, i;

    port_swap16_array(t, 2);
    if (count_only)
        return;
    n = *(u16 *)t;
    for (i = 0; i < n; i++)
    {
        port_swap32_array(t + 4 + i * 8, 1);
        port_swap16_array(t + 8 + i * 8, 2);
    }
}

/* Compact MIDI sequence header: s32 trackOffset[16], s32 division. Track data
   are bytes. Called by alCSeqNew(). */
void port_fix_cseq_header(void *seq)
{
    port_swap32_array(seq, 17);
}

/* ------------------------------------------------------------------------ */
/* Textures                                                                 */
/* ------------------------------------------------------------------------ */

/* Texture data in RAM stays in N64 byte order everywhere (the renderer reads
   it that way). The texture inflaters in image.c build 16- and 32-bit texels
   with host-order stores, so texLoad() calls this on their output. 4- and
   8-bit texels and palettes are already bytes in N64 order. */
void port_tex_to_n64_order(void *data, s32 bytes, s32 depth)
{
    if (bytes <= 0)
        return;
    if (depth == G_IM_SIZ_16b)
        port_swap16_array(data, (u32)bytes / 2);
    else if (depth == G_IM_SIZ_32b)
        port_swap32_array(data, (u32)bytes / 4);
}

/* The global image segment (loaded by texReset): display lists up to
   `imagesStart`, then 12-byte image records (u32 id, then bytes). */
void port_fix_global_images(void *data, u32 size, u32 imagesStart)
{
    u8 *p = data;
    u32 off;

    port_swap32_array(p, imagesStart / 4);
    for (off = imagesStart; off + 4 <= size; off += 12)
        port_swap32_array(p + off, 1);
}

/* ------------------------------------------------------------------------ */
/* Stage setups (U* files)                                                  */
/* ------------------------------------------------------------------------ */

/*
 * Header: ten u32 file offsets (pathwaypoints, waypointgroups, intro,
 * propDefs, patrolpaths, ailists, pads, boundpads, padnames, boundpadnames).
 * Every section is walked the way prop.c walks it. Prop records use halfword
 * maps generated from the game's struct layouts by port/tools/gen_layouts.py.
 * Strings (pad names) and AI scripts are bytes and stay as they are.
 */
#include "../gen/setup_layouts.inc"

s32 sizepropdef(PropDefHeaderRecord *pdef);

static void sMap(u32 off, const char *map, u32 halfwords)
{
    u32 h;
    for (h = 0; h < halfwords; h++)
    {
        char c = (map && map[h]) ? map[h] : '4';
        if (c == '4')
        {
            if ((h & 1) == 0)
                m32(off + h * 2);
        }
        else if (c == '2')
        {
            m16(off + h * 2);
        }
        if (map && !map[h])
            map = NULL;
    }
}

/* s32 list ending in -1 (shared lists are converted once). */
static void sIdList(u32 addr)
{
    u32 off = bOff(addr);
    if (off == ~0u)
        return;
    while (mInRange(off, 4))
    {
        m32(off);
        if ((s32)mGet32(off) < 0)
            break;
        off += 4;
    }
}

static void sPropDefs(u32 off)
{
    while (mInRange(off, 4))
    {
        u32 type, words;

        m16(off);                               /* extrascale */
        type = s_m[off + 3];
        if (type == PROPDEF_END)
            break;
        words = sizepropdef((PropDefHeaderRecord *)(s_m + off));
        if (words == 0)
            words = 1;
        sMap(off, type < PROPDEF_MAX ? s_propdefMaps[type] : NULL, words * 2);
        off += words * 4;
    }
}

static void sIntro(u32 off)
{
    static const u8 sizes[] = { 12, 16, 16, 32, 8, 8, 40, 12, 8 };
    while (mInRange(off, 4))
    {
        s32 type;
        m32(off);
        type = (s32)mGet32(off);
        if (type < 0 || type >= (s32)sizeof(sizes))
            break;   /* INTROTYPE_END (9) or bad data */
        sMap(off, s_introMaps[type], sizes[type] / 2);
        if (type == 8)
        {
            /* Credits: offset of CreditsEntry records (six u16 fields),
               ending with TextId1 == TextId2 == 0. */
            u32 c = bOff(mGet32(off + 4));
            while (c != ~0u && mInRange(c, 12))
            {
                m16n(c, 6);
                if (mGet16(c) == 0 && mGet16(c + 2) == 0)
                    break;
                c += 12;
            }
        }
        off += sizes[type];
    }
}

static void swapSetup(u8 *data, u32 size)
{
    u32 hdr[10];
    u32 i, off;

    if (size > MODEL_MAX_SIZE)
    {
        osSyncPrintf("port: setup file too large (%u bytes)\n", (unsigned)size);
        return;
    }
    s_m = data;
    s_mSize = size & ~3u;
    __builtin_memset(s_done, 0, (s_mSize / 16) + 1);

    m32n(0, 10);
    for (i = 0; i < 10; i++)
        hdr[i] = bOff(mGet32(i * 4));

    /* pathwaypoints: {padID, neighbours*, groupNum, dist} until padID < 0 */
    for (off = hdr[0]; off != ~0u && mInRange(off, 16); off += 16)
    {
        m32n(off, 4);
        if ((s32)mGet32(off) < 0)
            break;
        sIdList(mGet32(off + 4));
    }

    /* waypointgroups: {neighbours*, waypoints*, dist} until neighbours == 0 */
    for (off = hdr[1]; off != ~0u && mInRange(off, 12); off += 12)
    {
        m32n(off, 3);
        if (mGet32(off) == 0)
            break;
        sIdList(mGet32(off));
        sIdList(mGet32(off + 4));
    }

    if (hdr[2] != ~0u)
        sIntro(hdr[2]);
    if (hdr[3] != ~0u)
        sPropDefs(hdr[3]);

    /* patrolpaths: {waypoints*, u8 id, u8 isLoop, u16 len} until waypoints == 0 */
    for (off = hdr[4]; off != ~0u && mInRange(off, 8); off += 8)
    {
        m32(off);
        m16(off + 6);
        if (mGet32(off) == 0)
            break;
        sIdList(mGet32(off));
    }

    /* ailists: {ailist*, id} until ailist == 0; scripts are bytes */
    for (off = hdr[5]; off != ~0u && mInRange(off, 8); off += 8)
    {
        m32n(off, 2);
        if (mGet32(off) == 0)
            break;
    }

    /* pads (44 bytes) and bound pads (68 bytes): all words, until plink == 0 */
    for (off = hdr[6]; off != ~0u && mInRange(off, 44); off += 44)
    {
        m32n(off, 11);
        if (mGet32(off + 0x24) == 0)
            break;
    }
    for (off = hdr[7]; off != ~0u && mInRange(off, 68); off += 68)
    {
        m32n(off, 17);
        if (mGet32(off + 0x24) == 0)
            break;
    }

    /* pad name tables: u32 string offsets ending with 0 (strings stay bytes) */
    for (i = 8; i < 10; i++)
    {
        for (off = hdr[i]; off != ~0u && mInRange(off, 4); off += 4)
        {
            m32(off);
            if (mGet32(off) == 0)
                break;
        }
    }
}

/* ------------------------------------------------------------------------ */
/* Stand tiles (T* files, collision floors)                                 */
/* ------------------------------------------------------------------------ */

/*
 * u32 0, then u32 room offsets ending with 0, then tiles until a zero word.
 * Tile: {u32 id:24; u8 room;} s16 mid; s16 tail; then points of
 * {s16 x, y, z; u16 link}. The point count is the top nibble of `tail`; the
 * tile size comes from the same table stan.c uses. The id bytes are reversed
 * so the little-endian 24-bit bit-field reads the N64 value and `room` stays
 * the fourth byte.
 */
static const u8 s_tileSizes[16] = {
    0x20, 0x20, 0x20, 0x20, 0x28, 0x30, 0x38, 0x40,
    0x48, 0x50, 0x58, 0x00, 0x00, 0x00, 0x00, 0x00,
};

static void swapStan(u8 *data, u32 size)
{
    u32 off = 4;

    size &= ~3u;
    if (size < 8)
        return;
    port_swap32_array(data, 1);
    while (off + 4 <= size)
    {
        port_swap32_array(data + off, 1);
        off += 4;
        if (*(u32 *)(data + off - 4) == 0)
            break;
    }
    while (off + 8 <= size)
    {
        u8 *t = data + off;
        u8 tmp;
        u32 n, tileSize;

        if (*(u32 *)t == 0)
            break;
        tmp = t[0]; t[0] = t[2]; t[2] = tmp;    /* id: 24-bit, room stays */
        port_swap16_array(t + 4, 2);            /* mid, tail */
        tileSize = s_tileSizes[(*(u16 *)(t + 6) >> 12) & 0xf];
        if (tileSize == 0 || off + tileSize > size)
        {
            osSyncPrintf("port: bad stand tile at 0x%x\n", (unsigned)off);
            break;
        }
        n = (tileSize - 8) / 8;
        port_swap16_array(t + 8, n * 4);
        off += tileSize;
    }
    /* The footer (a name and unused pointers) is not read by the game. */
}

/* ------------------------------------------------------------------------ */
/* Level geometry (bg files, read in pieces by bg.c)                        */
/* ------------------------------------------------------------------------ */

/*
 * The start of a bg file is uncompressed: a header of five u32 (0, room
 * table, portal table, visibility commands, 0), the room table (three
 * offsets and three floats per room), the portal table ({offset; u8 room1;
 * u8 room2; u16 control} ending with a zero offset), the portals ({u8 count;
 * 3 pad bytes; coord3d points[count]}) and the visibility commands ({u8
 * type; 3 pad bytes; s32 data} ending with type 0). Offsets carry the 0x0F
 * segment in their top byte. The rest of the file is compressed room data,
 * converted after each room is decompressed.
 */
static u32 bgOff(u32 v)
{
    v = (v + 0xF1000000u) & 0xffffffffu;   /* strip segment 0x0F */
    return v < s_mSize ? v : ~0u;
}

/* The first 0x40 bytes, read on their own: header and the first room entries. */
void port_fix_bg_header(void *data, u32 size)
{
    port_swap32_array(data, size / 4);
}

void port_fix_bg_primary(void *data, u32 size)
{
    u32 hdr[5], off, i;

    if (size > MODEL_MAX_SIZE)
    {
        osSyncPrintf("port: bg header section too large (%u bytes)\n", (unsigned)size);
        return;
    }
    s_m = data;
    s_mSize = size & ~3u;
    __builtin_memset(s_done, 0, (s_mSize / 16) + 1);

    m32n(0, 5);
    for (i = 0; i < 5; i++)
        hdr[i] = mGet32(i * 4) ? bgOff(mGet32(i * 4)) : ~0u;

    /* Rooms: entry 0 is unused; the list ends at an entry (from 1) without
       a primary display list. */
    for (i = 0, off = hdr[1]; off != ~0u && mInRange(off, 24); i++, off += 24)
    {
        m32n(off, 6);
        if (i >= 1 && mGet32(off + 4) == 0)
            break;
    }

    for (off = hdr[2]; off != ~0u && mInRange(off, 8); off += 8)
    {
        u32 portal;
        m32(off);
        m16(off + 6);
        if (mGet32(off) == 0)
            break;
        portal = bgOff(mGet32(off));
        if (portal != ~0u && mInRange(portal, 4))
            m32n(portal + 4, s_m[portal] * 3);
    }

    for (off = hdr[3]; off != ~0u && mInRange(off, 8); off += 8)
    {
        if (s_m[off] == 0)
            break;
        m32(off + 4);
    }
}

/* A room's vertex table after decompression: Vtx records. */
void port_fix_bg_vertices(void *data, s32 bytes)
{
    u8 *p = data;
    s32 i;
    for (i = 0; i + 16 <= bytes; i += 16)
        port_swap16_array(p + i, 6);
}

/* A room's display list after decompression: pairs of u32 words. */
void port_fix_bg_gdl(void *data, s32 bytes)
{
    if (bytes > 0)
        port_swap32_array(data, (u32)bytes / 4);
}

/* ------------------------------------------------------------------------ */
/* Dispatcher                                                               */
/* ------------------------------------------------------------------------ */

static const char *baseName(const char *name)
{
    const char *slash = name;
    const char *p;
    for (p = name; *p; p++)
        if (*p == '/')
            slash = p + 1;
    return slash;
}

static int s_warned[128];

static void notConverted(const char *name)
{
    unsigned char kind = (unsigned char)baseName(name)[0];
    if (kind < 128 && !s_warned[kind])
    {
        s_warned[kind] = 1;
        osSyncPrintf("port: no byte-order converter yet for files like %s\n", name);
    }
}

void port_fix_loaded_file(const char *name, void *data, u32 size)
{
    const char *base = baseName(name);

    osSyncPrintf("file: %s (%u bytes) at %08x", name, (unsigned)size, (unsigned)data);
    port_check_guards("file load");

    if (name[0] == 'b' && name[1] == 'g' && name[2] == '/')
        return;   /* level geometry: converted by the port_fix_bg_* hooks */

    switch (base[0])
    {
        case 'L':
            swapTextBank(data, size);
            break;
        case 'C':
        case 'P':
        case 'G':
            /* Converted by port_fix_model(), which also needs the header. */
            s_lastModelData = data;
            s_lastModelSize = size;
            break;
        case 'U':
            if (base[1] == 'b' && base[2] == 'r' && base[3] == 'i' && base[4] == 'e' && base[5] == 'f')
                port_swap16_array(data, size / 2);   /* briefing: u16 text ids and difficulties only */
            else
                swapSetup(data, size);
            break;
        case 'T':
            swapStan(data, size);
            break;
        default:
            notConverted(name);
            break;
    }
}
