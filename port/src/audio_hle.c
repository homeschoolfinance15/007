/*
 * 3DS port: the RSP's audio microcode (libultra "ABI 1"), run on the CPU.
 *
 * The game's synthesizer (libultra alAudioFrame) writes a list of audio
 * commands each frame: load samples, decode ADPCM, resample, apply volume
 * envelopes, mix, filter, interleave and save the result. This file carries
 * those commands out on an emulated 4 KB DMEM.
 *
 * Byte order:
 *   - DMEM is kept in N64 (big-endian) order, so loads and saves are plain
 *     copies: wave data from ROM, reverb delay lines and the final mix all
 *     stay big-endian in RAM (the audio output swaps the final mix).
 *   - Structures the CPU or the bank converter also touch are host order:
 *     ADPCM codebooks and loop states (converted by asset_swap.c), filter
 *     coefficients. The RSP-private state blocks (ADPCM, resampler,
 *     envelope, filter) are also kept host order, as only this file uses them.
 *
 * The command semantics follow the libultra audio microcode as documented by
 * the N64 developer manuals and existing HLE implementations.
 */
#include <ultra64.h>
#include <PR/abi.h>
#include "plat.h"
#include "port.h"

u32 port_heap_start(void);
u32 port_heap_size(void);

#define DMEM_BASE 0x5C0
#define DMEM_SIZE 0x1000

/* DMEM as host-order halfwords: the N64 byte at address a lives at byte
   a ^ 1, so 16-bit samples are plain loads. DMA in and out swaps. */
static s16 s_dmem16[DMEM_SIZE / 2];
#define s_dmem ((u8 *)s_dmem16)
#define DB(a) s_dmem[((a) & (DMEM_SIZE - 1)) ^ 1]
static u32 s_segments[64];

/* SETBUFF / SETVOL / LOADADPCM / SETLOOP registers */
static u16 s_in, s_out, s_count;
static u16 s_dryRight, s_wetLeft, s_wetRight;
static s16 s_vol[2], s_target[2], s_dry, s_wet;
static s32 s_rate[2];
static s16 s_table[16 * 8];
static u32 s_loop;

static s16 s_resampleLut[64 * 4];

static inline s16 clamp16(s32 v)
{
#if defined(__arm__) && !defined(__thumb__)
    __asm__("ssat %0, #16, %1" : "=r"(v) : "r"(v));   /* one instruction on ARMv6 */
    return (s16)v;
#else
    return v < -32768 ? -32768 : v > 32767 ? 32767 : (s16)v;
#endif
}

static int s_noFast;   /* self-test: force the original per-sample paths */

/* Direct pointer to n bytes of DMEM at a, or NULL if the range wraps. */
static inline s16 *dmemSpan(u32 a, u32 n)
{
    if (s_noFast)
        return NULL;
    a &= DMEM_SIZE - 1;
    if ((a & 1) || a + n > DMEM_SIZE)
        return NULL;
    return &s_dmem16[a >> 1];
}

static inline s16 rd16(u32 a)
{
    return s_dmem16[(a & (DMEM_SIZE - 1)) >> 1];
}

static inline void wr16(u32 a, s16 v)
{
    s_dmem16[(a & (DMEM_SIZE - 1)) >> 1] = v;
}

static inline u32 align(u32 v, u32 a) { return (v + a - 1) & ~(a - 1); }

static u32 ramAddr(u32 so)
{
    return s_segments[(so >> 24) & 0x3F] + (so & 0x00FFFFFF);
}

/* Host-memory sanity check, shared with the renderer's idea of valid RAM. */
extern char __end__[];
extern u32 __ctru_heap, __ctru_heap_size, __ctru_linear_heap, __ctru_linear_heap_size;
static int ramOk(u32 a, u32 n)
{
    if (a >= 0x00100000 && a + n <= (u32)__end__) return 1;
    if (a >= __ctru_heap && a + n <= __ctru_heap + __ctru_heap_size) return 1;
    if (a >= __ctru_linear_heap && a + n <= __ctru_linear_heap + __ctru_linear_heap_size) return 1;
    return 0;
}

static u32 s_audioErrors;
static int s_cmdIndex, s_cmdOp, s_badWrites;

/* Debug: audio writes should land in the game's memory pool. */
static void checkWrite(u32 ram, u32 n, const char *what)
{
    u32 lo = port_heap_start(), hi = lo + port_heap_size();
    if ((ram < lo || ram + n > hi) && s_badWrites < 8)
    {
        char msg[128];
        s_badWrites++;
        __builtin_snprintf(msg, sizeof(msg), "audio: %s writes %lu bytes at %08lx (outside pool), cmd %d op %d",
                           what, (unsigned long)n, (unsigned long)ram, s_cmdIndex, s_cmdOp);
        plat_debug(msg);
    }
}

static void dmemToRam(u32 ram, u16 dmem, u32 n)
{
    u32 i;
    if (!ramOk(ram, n)) { s_audioErrors++; return; }
    checkWrite(ram, n, "SAVEBUFF");
    if (((ram | dmem | n) & 1) == 0)
    {
        u16 *d = (u16 *)ram;
        for (i = 0; i < n; i += 2)
            *d++ = __builtin_bswap16((u16)rd16(dmem + i));
        return;
    }
    for (i = 0; i < n; i++)
        ((u8 *)ram)[i] = DB(dmem + i);
}

static void ramToDmem(u16 dmem, u32 ram, u32 n)
{
    u32 i;
    if (!ramOk(ram, n)) { s_audioErrors++; return; }
    if (((ram | dmem | n) & 1) == 0)
    {
        const u16 *src = (const u16 *)ram;
        for (i = 0; i < n; i += 2)
            wr16(dmem + i, (s16)__builtin_bswap16(*src++));
        return;
    }
    for (i = 0; i < n; i++)
        DB(dmem + i) = ((const u8 *)ram)[i];
}

/* Host-order s16 state blocks in RAM */
static void stateLoad(s16 *dst, u32 ram, int n)
{
    if (!ramOk(ram, n * 2)) { __builtin_memset(dst, 0, n * 2); s_audioErrors++; return; }
    __builtin_memcpy(dst, (const void *)ram, n * 2);
}

static void stateStore(u32 ram, const s16 *src, int n)
{
    if (!ramOk(ram, n * 2)) { s_audioErrors++; return; }
    checkWrite(ram, n * 2, "state");
    __builtin_memcpy((void *)ram, src, n * 2);
}

/* ------------------------------------------------------------------------ */

static void cmdClearBuff(u32 w0, u32 w1)
{
    u16 dmem = (u16)(w0 + DMEM_BASE);
    u32 count = align(w1 & 0xFFF, 16), i;
    for (i = 0; i < count; i++)
        DB(dmem + i) = 0;
}

static void cmdSetBuff(u32 w0, u32 w1)
{
    if ((w0 >> 16) & A_AUX)
    {
        s_dryRight = (u16)(w0 + DMEM_BASE);
        s_wetLeft  = (u16)((w1 >> 16) + DMEM_BASE);
        s_wetRight = (u16)(w1 + DMEM_BASE);
    }
    else
    {
        s_in    = (u16)(w0 + DMEM_BASE);
        s_out   = (u16)((w1 >> 16) + DMEM_BASE);
        s_count = (u16)w1;
    }
}

static void cmdSetVol(u32 w0, u32 w1)
{
    u32 flags = (w0 >> 16) & 0xFF;
    if (flags & A_AUX)
    {
        s_dry = (s16)w0;
        s_wet = (s16)w1;
    }
    else
    {
        int lr = (flags & A_LEFT) ? 0 : 1;
        if (flags & A_VOL)
            s_vol[lr] = (s16)w0;
        else
        {
            s_target[lr] = (s16)w0;
            s_rate[lr] = (s32)w1;
        }
    }
}

static void cmdDmemMove(u32 w0, u32 w1)
{
    u16 src = (u16)(w0 + DMEM_BASE), dst = (u16)((w1 >> 16) + DMEM_BASE);
    u32 count = align((u16)w1, 16), i;
    u8 tmp[DMEM_SIZE];
    if (count == 0 || count > DMEM_SIZE)
        return;
    for (i = 0; i < count; i++)
        tmp[i] = DB(src + i);
    for (i = 0; i < count; i++)
        DB(dst + i) = tmp[i];
}

static void cmdLoadAdpcm(u32 w0, u32 w1)
{
    u32 count = align(w0 & 0xFFFF, 8) >> 1;
    if (count > 16 * 8) count = 16 * 8;
    stateLoad(s_table, ramAddr(w1), count);
}

static void cmdMixer(u32 w0, u32 w1)
{
    s16 gain = (s16)w0;
    u16 in = (u16)((w1 >> 16) + DMEM_BASE), out = (u16)(w1 + DMEM_BASE);
    u32 n = align(s_count, 32) >> 1, i;
    s16 *pi = dmemSpan(in, n * 2), *po = dmemSpan(out, n * 2);
    if (pi && po)
    {
        for (i = 0; i < n; i++)
            po[i] = clamp16(po[i] + ((pi[i] * gain) >> 15));
        return;
    }
    for (i = 0; i < n; i++, in += 2, out += 2)
        wr16(out, clamp16(rd16(out) + ((rd16(in) * gain) >> 15)));
}

static void cmdInterleave(u32 w0, u32 w1)
{
    u16 left = (u16)((w1 >> 16) + DMEM_BASE), right = (u16)(w1 + DMEM_BASE);
    u16 out = s_out;
    u32 n = s_count >> 1, i;   /* samples per channel */
    s16 tmp[DMEM_SIZE / 2];
    if (n == 0 || n > DMEM_SIZE / 4)
        return;
    for (i = 0; i < n; i++)
    {
        tmp[i * 2]     = rd16(left + i * 2);
        tmp[i * 2 + 1] = rd16(right + i * 2);
    }
    for (i = 0; i < n * 2; i++)
        wr16(out + i * 2, tmp[i]);
}

/* Dot product of x[0..n) with y reversed, used by ADPCM and the pole filter. */
static s32 rdot(int n, const s16 *x, const s16 *y)
{
    s32 acc = 0;
    y += n;
    while (n-- > 0)
        acc += *x++ * *--y;
    return acc;
}

static void cmdAdpcm(u32 w0, u32 w1)
{
    u32 flags = (w0 >> 16) & 0xFF;
    u32 stateAddr = ramAddr(w1);
    u16 in = s_in, out = s_out;
    s32 count = align(s_count, 32);
    s16 last[16];
    int i;

    if (flags & A_INIT)
        __builtin_memset(last, 0, sizeof(last));
    else
        stateLoad(last, (flags & A_LOOP) ? s_loop : stateAddr, 16);

    for (i = 0; i < 16; i++, out += 2)
        wr16(out, last[i]);

    while (count > 0)
    {
        u8 code = DB(in); in++;
        int scale = code >> 4;
        const s16 *book1 = s_table + ((code & 0xF) << 4), *book2 = book1 + 8;
        int rshift = scale < 12 ? 12 - scale : 0;
        s16 frame[16];

        for (i = 0; i < 8; i++)
        {
            u8 b = DB(in); in++;
            frame[i * 2]     = (s16)((u16)(b & 0xF0) << 8) >> rshift;
            frame[i * 2 + 1] = (s16)((u16)(b & 0x0F) << 12) >> rshift;
        }
        /* two halves of 8, each predicted from the previous two samples */
        {
            s16 l1 = last[14], l2 = last[15];
            for (i = 0; i < 8; i++)
            {
                s32 acc = (s32)frame[i] << 11;
                acc += book1[i] * l1 + book2[i] * l2 + rdot(i, book2, frame);
                last[i] = clamp16(acc >> 11);
            }
            l1 = last[6]; l2 = last[7];
            for (i = 0; i < 8; i++)
            {
                s32 acc = (s32)frame[8 + i] << 11;
                acc += book1[i] * l1 + book2[i] * l2 + rdot(i, book2, frame + 8);
                last[8 + i] = clamp16(acc >> 11);
            }
        }
        for (i = 0; i < 16; i++, out += 2)
            wr16(out, last[i]);
        count -= 32;
    }
    stateStore(stateAddr, last, 16);
}

static void cmdResample(u32 w0, u32 w1)
{
    u32 flags = (w0 >> 16) & 0xFF;
    u32 pitch = ((u32)(u16)w0) << 1;   /* Q16.16 */
    u32 stateAddr = ramAddr(w1);
    u32 ipos = (s_in >> 1) - 4, opos = s_out >> 1;
    u32 count = align(s_count, 16) >> 1;
    u32 accu;
    s16 state[5];
    int k;

    if (flags & A_INIT)
    {
        for (k = 0; k < 4; k++)
            wr16((ipos + k) * 2, 0);
        accu = 0;
    }
    else
    {
        stateLoad(state, stateAddr, 5);
        for (k = 0; k < 4; k++)
            wr16((ipos + k) * 2, state[k]);
        accu = (u16)state[4];
    }

    {
        /* Fast path: the whole input window and output are inside DMEM. The
           input advances at most pitch*count/65536 + 4 samples. */
        u32 inSpan = (u32)(((unsigned long long)pitch * count + accu) >> 16) + 5;
        const s16 *pi = dmemSpan(ipos * 2, inSpan * 2);
        s16 *po = dmemSpan(opos * 2, count * 2);
        if (pi && po)
        {
            u32 base = ipos, j = 0;
            while (count-- > 0)
            {
                const s16 *lut = s_resampleLut + ((accu & 0xFC00) >> 8);
                const s16 *x = pi + (ipos - base);
                po[j++] = clamp16((x[0] * lut[0] + x[1] * lut[1] + x[2] * lut[2] + x[3] * lut[3]) >> 15);
                accu += pitch;
                ipos += accu >> 16;
                accu &= 0xFFFF;
            }
            count = 0;
        }
    }
    while (count-- > 0)
    {
        const s16 *lut = s_resampleLut + ((accu & 0xFC00) >> 8);
        s32 acc = rd16(ipos * 2) * lut[0] + rd16((ipos + 1) * 2) * lut[1] +
                  rd16((ipos + 2) * 2) * lut[2] + rd16((ipos + 3) * 2) * lut[3];
        wr16(opos++ * 2, clamp16(acc >> 15));
        accu += pitch;
        ipos += accu >> 16;
        accu &= 0xFFFF;
    }

    for (k = 0; k < 4; k++)
        state[k] = rd16((ipos + k) * 2);
    state[4] = (s16)accu;
    stateStore(stateAddr, state, 5);
}

/* Volume envelope and dry/wet send. The state block (40 halfwords) holds the
   ramps between calls. */
typedef struct { s32 value, target, step; } Ramp;

static s16 rampStep(Ramp *r)
{
    int reached;
    r->value += r->step;
    reached = (r->step <= 0) ? (r->value <= r->target) : (r->value >= r->target);
    if (reached)
    {
        r->value = r->target;
        r->step = 0;
    }
    return (s16)(r->value >> 16);
}

static void cmdEnvMixer(u32 w0, u32 w1)
{
    u32 flags = (w0 >> 16) & 0xFF;
    u32 stateAddr = ramAddr(w1);
    int aux = (flags & A_AUX) != 0;
    u16 in = s_in;
    u16 dst[4];
    Ramp ramps[2];
    s32 expSeq[2], expRate[2];
    s16 dry = s_dry, wet = s_wet;
    s32 save[20];   /* 40 halfwords */
    u32 y, x;

    dst[0] = s_out; dst[1] = s_dryRight; dst[2] = s_wetLeft; dst[3] = s_wetRight;

    if (flags & A_INIT)
    {
        ramps[0].value = s_vol[0] << 16;
        ramps[1].value = s_vol[1] << 16;
        ramps[0].target = s_target[0] << 16;
        ramps[1].target = s_target[1] << 16;
        expRate[0] = s_rate[0];
        expRate[1] = s_rate[1];
        expSeq[0] = s_vol[0] * s_rate[0];
        expSeq[1] = s_vol[1] * s_rate[1];
    }
    else
    {
        stateLoad((s16 *)save, stateAddr, 40);
        wet = (s16)save[0];
        dry = (s16)save[1];
        ramps[0].target = save[2];
        ramps[1].target = save[3];
        expRate[0] = save[4];
        expRate[1] = save[5];
        expSeq[0] = save[6];
        expSeq[1] = save[7];
        ramps[0].value = save[8];
        ramps[1].value = save[9];
    }
    ramps[0].step = ramps[0].target - ramps[0].value;
    ramps[1].step = ramps[1].target - ramps[1].value;

    {
        u32 bytes = align(s_count, 16);
        s16 *pin = dmemSpan(in, bytes);
        s16 *pd0 = dmemSpan(dst[0], bytes), *pd1 = dmemSpan(dst[1], bytes);
        s16 *pd2 = aux ? dmemSpan(dst[2], bytes) : pd0, *pd3 = aux ? dmemSpan(dst[3], bytes) : pd0;
        if (pin && pd0 && pd1 && pd2 && pd3)
        {
            for (y = 0; y < s_count; y += 16)
            {
                int c;
                s16 g0, g1, g2, g3;
                for (c = 0; c < 2; c++)
                    if (ramps[c].step != 0)
                    {
                        expSeq[c] = (s32)(((s64)expSeq[c] * expRate[c]) >> 16);
                        ramps[c].step = (expSeq[c] - ramps[c].value) >> 3;
                    }
                if (ramps[0].step == 0 && ramps[1].step == 0)
                {
                    /* No ramp: rampStep() can only snap value to target once
                       (when value <= target), then the gains are constant. */
                    s16 lv, rv;
                    for (c = 0; c < 2; c++)
                        if (ramps[c].value <= ramps[c].target)
                            ramps[c].value = ramps[c].target;
                    lv = (s16)(ramps[0].value >> 16);
                    rv = (s16)(ramps[1].value >> 16);
                    g0 = clamp16((lv * dry + 0x4000) >> 15);
                    g1 = clamp16((rv * dry + 0x4000) >> 15);
                    g2 = clamp16((lv * wet + 0x4000) >> 15);
                    g3 = clamp16((rv * wet + 0x4000) >> 15);
                    if (aux)
                        for (x = 0; x < 8; x++)
                        {
                            s32 sm = pin[x];
                            pd0[x] = clamp16(pd0[x] + ((sm * g0) >> 15));
                            pd1[x] = clamp16(pd1[x] + ((sm * g1) >> 15));
                            pd2[x] = clamp16(pd2[x] + ((sm * g2) >> 15));
                            pd3[x] = clamp16(pd3[x] + ((sm * g3) >> 15));
                        }
                    else
                        for (x = 0; x < 8; x++)
                        {
                            s32 sm = pin[x];
                            pd0[x] = clamp16(pd0[x] + ((sm * g0) >> 15));
                            pd1[x] = clamp16(pd1[x] + ((sm * g1) >> 15));
                        }
                }
                else
                {
                    for (x = 0; x < 8; x++)
                    {
                        s16 lv = rampStep(&ramps[0]), rv = rampStep(&ramps[1]);
                        s32 sm = pin[x];
                        g0 = clamp16((lv * dry + 0x4000) >> 15);
                        g1 = clamp16((rv * dry + 0x4000) >> 15);
                        pd0[x] = clamp16(pd0[x] + ((sm * g0) >> 15));
                        pd1[x] = clamp16(pd1[x] + ((sm * g1) >> 15));
                        if (aux)
                        {
                            g2 = clamp16((lv * wet + 0x4000) >> 15);
                            g3 = clamp16((rv * wet + 0x4000) >> 15);
                            pd2[x] = clamp16(pd2[x] + ((sm * g2) >> 15));
                            pd3[x] = clamp16(pd3[x] + ((sm * g3) >> 15));
                        }
                    }
                }
                pin += 8; pd0 += 8; pd1 += 8; pd2 += 8; pd3 += 8;
            }
            goto saveState;
        }
    }

    for (y = 0; y < s_count; y += 16)
    {
        int c;
        for (c = 0; c < 2; c++)
            if (ramps[c].step != 0)
            {
                expSeq[c] = (s32)(((s64)expSeq[c] * expRate[c]) >> 16);
                ramps[c].step = (expSeq[c] - ramps[c].value) >> 3;
            }

        for (x = 0; x < 8; x++)
        {
            s16 lv = rampStep(&ramps[0]), rv = rampStep(&ramps[1]);
            s16 gains[4];
            s16 s = rd16(in);
            int i, n = aux ? 4 : 2;
            gains[0] = clamp16((lv * dry + 0x4000) >> 15);
            gains[1] = clamp16((rv * dry + 0x4000) >> 15);
            gains[2] = clamp16((lv * wet + 0x4000) >> 15);
            gains[3] = clamp16((rv * wet + 0x4000) >> 15);
            for (i = 0; i < n; i++)
                wr16(dst[i], clamp16(rd16(dst[i]) + ((s * gains[i]) >> 15)));
            in += 2;
            for (i = 0; i < 4; i++)
                dst[i] += 2;
        }
    }

saveState:
    __builtin_memset(save, 0, sizeof(save));
    save[0] = wet; save[1] = dry;
    save[2] = ramps[0].target; save[3] = ramps[1].target;
    save[4] = expRate[0]; save[5] = expRate[1];
    save[6] = expSeq[0]; save[7] = expSeq[1];
    save[8] = ramps[0].value; save[9] = ramps[1].value;
    stateStore(stateAddr, (const s16 *)save, 40);
}

static void cmdPoleFilter(u32 w0, u32 w1)
{
    u32 flags = (w0 >> 16) & 0xFF;
    u16 gain = (u16)w0;
    u32 stateAddr = ramAddr(w1);
    u16 in = s_in, out = s_out;
    s32 count = align(s_count, 16);
    s16 *h1 = s_table, *h2 = s_table + 8;
    s16 h2before[8], l1, l2, state[4];
    int i;

    if (s_count == 0)
        return;
    if (flags & A_INIT)
        l1 = l2 = 0;
    else
    {
        stateLoad(state, stateAddr, 4);
        l1 = state[2];
        l2 = state[3];
    }
    for (i = 0; i < 8; i++)
    {
        h2before[i] = h2[i];
        h2[i] = (s16)(((s32)h2[i] * (s16)gain) >> 14);
    }
    do
    {
        s16 frame[8], res[8];
        for (i = 0; i < 8; i++, in += 2)
            frame[i] = rd16(in);
        for (i = 0; i < 8; i++)
        {
            s32 acc = frame[i] * (s16)gain;
            acc += h1[i] * l1 + h2before[i] * l2 + rdot(i, h2, frame);
            res[i] = clamp16(acc >> 14);
        }
        for (i = 0; i < 8; i++, out += 2)
            wr16(out, res[i]);
        l1 = res[6];
        l2 = res[7];
        state[0] = res[4]; state[1] = res[5]; state[2] = res[6]; state[3] = res[7];
        count -= 16;
    } while (count > 0);
    stateStore(stateAddr, state, 4);
}

/* ------------------------------------------------------------------------ */

static void initResampleLut(void)
{
    /* 4-tap Catmull-Rom interpolation, 64 phases, Q15. Tap 1 is the current
       sample (the N64 table has the same layout with a slightly softer
       filter). */
    int p;
    for (p = 0; p < 64; p++)
    {
        float t = p / 64.0f, t2 = t * t, t3 = t2 * t;
        float w[4];
        int k, sum = 0;
        w[0] = (-t3 + 2 * t2 - t) * 0.5f;
        w[1] = (3 * t3 - 5 * t2 + 2) * 0.5f;
        w[2] = (-3 * t3 + 4 * t2 + t) * 0.5f;
        w[3] = (t3 - t2) * 0.5f;
        for (k = 0; k < 4; k++)
        {
            float v = w[k] * 32767.0f;
            s_resampleLut[p * 4 + k] = (s16)(v < 0 ? v - 0.5f : v + 0.5f);
            sum += s_resampleLut[p * 4 + k];
        }
        s_resampleLut[p * 4 + 1] += 32767 - sum;   /* exact unity gain */
    }
}

#ifdef PORT_AUDIO_SELFTEST
/* Run random commands through the fast paths and the original per-sample
   paths and compare DMEM and the state blocks byte for byte. */
static u32 s_rng = 12345;
static u32 rnd(void) { s_rng = s_rng * 1103515245u + 12345u; return s_rng >> 8; }
static void audioSelfTest(void)
{
    static s16 dmemA[DMEM_SIZE / 2], dmemIn[DMEM_SIZE / 2];
    static s16 stateA[64], stateIn[64], stateRam[64];
    int trial, bad = 0, k;
    char msg[96];
    for (trial = 0; trial < 3000; trial++)
    {
        int op = trial % 3;
        u32 w0, w1, flags;
        for (k = 0; k < DMEM_SIZE / 2; k++) dmemIn[k] = (s16)rnd();
        for (k = 0; k < 64; k++) stateIn[k] = (s16)rnd();
        s_count = (u16)(((rnd() % 23) + 1) * 16);
        s_in = (u16)((rnd() % 0x400) * 2); s_out = (u16)((rnd() % 0x400) * 2);
        s_dryRight = (u16)((rnd() % 0x400) * 2); s_wetLeft = (u16)((rnd() % 0x400) * 2); s_wetRight = (u16)((rnd() % 0x400) * 2);
        s_vol[0] = (s16)rnd(); s_vol[1] = (s16)rnd(); s_target[0] = (s16)rnd(); s_target[1] = (s16)rnd();
        s_rate[0] = (s32)(rnd() % 0x20000); s_rate[1] = (s32)(rnd() % 0x20000);
        s_dry = (s16)rnd(); s_wet = (s16)rnd();
        if (trial % 7 == 0) { s_target[0] = s_vol[0]; s_target[1] = s_vol[1]; }   /* no-ramp case */
        flags = rnd() & (A_INIT | A_AUX);
        if (op == 0) { w0 = (A_ENVMIXER << 24) | (flags << 16); }
        else if (op == 1) { w0 = (A_MIXER << 24) | (rnd() & 0xFFFF); }
        else { w0 = (A_RESAMPLE << 24) | ((flags & A_INIT) << 16) | (rnd() % 0x6000); }
        w1 = (op == 1) ? (((rnd() % 0x400) * 2) << 16) | ((rnd() % 0x400) * 2) : 0x01000000;
        if (op == 2) stateIn[4] &= 0x7FFF;
        s_segments[1] = (u32)stateRam;
        for (k = 0; k < 2; k++)
        {
            s16 vol0 = s_vol[0], vol1 = s_vol[1];
            __builtin_memcpy(s_dmem16, dmemIn, sizeof(dmemIn));
            __builtin_memcpy(stateRam, stateIn, sizeof(stateIn));
            s_noFast = k;
            if (op == 0) cmdEnvMixer(w0, w1);
            else if (op == 1) cmdMixer(w0, w1);
            else cmdResample(w0, w1);
            s_vol[0] = vol0; s_vol[1] = vol1;
            if (k == 0)
            {
                __builtin_memcpy(dmemA, s_dmem16, sizeof(dmemA));
                __builtin_memcpy(stateA, stateRam, sizeof(stateA));
            }
        }
        s_noFast = 0;
        if (__builtin_memcmp(dmemA, s_dmem16, sizeof(dmemA)) || __builtin_memcmp(stateA, stateRam, sizeof(stateA)))
        {
            if (bad < 4)
            {
                __builtin_snprintf(msg, sizeof(msg), "audio selftest: mismatch trial %d op %d flags %lx count %u", trial, op, (unsigned long)flags, s_count);
                plat_debug(msg);
            }
            bad++;
        }
    }
    __builtin_snprintf(msg, sizeof(msg), "audio selftest: %d trials, %d mismatches", trial, bad);
    plat_debug(msg);
}
#endif

void port_run_audio_task(void *task)
{
    static int ready;
    OSTask *t = task;
    const u32 *cmd = (const u32 *)t->t.data_ptr;
    u32 n = t->t.data_size / 8, i;

    if (!ready)
    {
        initResampleLut();
#ifdef PORT_AUDIO_SELFTEST
        audioSelfTest();
#endif
        ready = 1;
        plat_debug("audio: first task");
    }
    if (!ramOk((u32)cmd, n * 8))
    {
        s_audioErrors++;
        return;
    }

#ifdef PORT_AUDIO_PROF
    static unsigned long long s_opNs[32], s_t0;
    static u32 s_opN[32], s_tasks;
#endif
    for (i = 0; i < n; i++)
    {
        u32 w0 = cmd[i * 2], w1 = cmd[i * 2 + 1];
#ifdef PORT_AUDIO_PROF
        unsigned long long t0 = plat_time_ns();
#endif
        s_cmdIndex = i;
        s_cmdOp = w0 >> 24;
        switch (w0 >> 24)
        {
        case A_SPNOOP:     break;
        case A_ADPCM:      cmdAdpcm(w0, w1); break;
        case A_CLEARBUFF:  cmdClearBuff(w0, w1); break;
        case A_ENVMIXER:   cmdEnvMixer(w0, w1); break;
        case A_LOADBUFF:   ramToDmem(s_in, ramAddr(w1), align(s_count, 8)); break;
        case A_RESAMPLE:   cmdResample(w0, w1); break;
        case A_SAVEBUFF:   dmemToRam(ramAddr(w1), s_out, align(s_count, 8)); break;
        case A_SEGMENT:    s_segments[(w1 >> 24) & 0x3F] = w1 & 0x00FFFFFF; break;
        case A_SETBUFF:    cmdSetBuff(w0, w1); break;
        case A_SETVOL:     cmdSetVol(w0, w1); break;
        case A_DMEMMOVE:   cmdDmemMove(w0, w1); break;
        case A_LOADADPCM:  cmdLoadAdpcm(w0, w1); break;
        case A_MIXER:      cmdMixer(w0, w1); break;
        case A_INTERLEAVE: cmdInterleave(w0, w1); break;
        case A_POLEF:      cmdPoleFilter(w0, w1); break;
        case A_SETLOOP:    s_loop = ramAddr(w1); break;
        default:           s_audioErrors++; break;
        }
#ifdef PORT_AUDIO_PROF
        s_opNs[(w0 >> 24) & 31] += plat_time_ns() - t0;
        s_opN[(w0 >> 24) & 31]++;
#endif
    }
#ifdef PORT_AUDIO_PROF
    if (++s_tasks % 300 == 0)
    {
        char msg[200];
        int len = 0, k;
        unsigned long long now = plat_time_ns();
        len += __builtin_snprintf(msg, sizeof(msg), "aprof %lums:", (unsigned long)((now - s_t0) / 1000000));
        for (k = 0; k < 32 && len < 180; k++)
            if (s_opN[k])
                len += __builtin_snprintf(msg + len, sizeof(msg) - len, " %d:%lu/%lu", k, (unsigned long)(s_opNs[k] / 1000000), (unsigned long)s_opN[k]);
        plat_debug(msg);
        __builtin_memset(s_opNs, 0, sizeof(s_opNs));
        __builtin_memset(s_opN, 0, sizeof(s_opN));
        s_t0 = now;
    }
#endif
}

unsigned port_audio_errors(void) { return s_audioErrors; }
