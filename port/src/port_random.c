/*
 * 3DS port: C versions of the game's random-number generators, which the N64
 * build implements in MIPS assembly (src/random.s, src/game/chrObjRandom.s,
 * src/tlb_random.s). All share one 64-bit shift/xor generator; the results
 * must match the N64 exactly so AI and gameplay behave the same.
 */
#include <ultra64.h>

u64 g_randomSeed       = 0xAB8D9F7781280783ULL;
u64 g_chrObjRandomSeed = 0xAB8D9F7781280783ULL;

/* One step of the generator. Updates *seed and returns its low 32 bits. */
static u32 stepSeed(u64 *seed)
{
    u64 x = *seed;
    u64 next;

    next  = (x << 63) >> 31;   /* bit 0 moved to bit 32 */
    next |= (x << 31) >> 32;   /* bits 1..32 moved to bits 0..31 */
    next ^= (x << 44) >> 32;   /* bits 0..19 moved to bits 12..31 */
    next ^= (next >> 20) & 0xFFF;

    *seed = next;
    return (u32)next;
}

/* The N64 passes a 32-bit argument sign-extended into a 64-bit register. */
static u64 seedFrom(u32 value)
{
    return (u64)(s64)(s32)value + 1;
}

u32  randomGetNext(void)          { return stepSeed(&g_randomSeed); }
u32  randomGetNextFrom(u64 *seed) { return stepSeed(seed); }
void randomSetSeed(u32 value)     { g_randomSeed = seedFrom(value); }

u32  chrObjRandomGetNext(void)       { return stepSeed(&g_chrObjRandomSeed); }
void chrObjRandomSetSeed(u32 value)  { g_chrObjRandomSeed = seedFrom(value); }
