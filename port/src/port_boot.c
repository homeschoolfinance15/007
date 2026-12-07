/*
 * 3DS port: startup.
 *
 * On the N64, init() decompresses the game's data segment into RAM, sets up
 * the TLB so code can run from ROM-mapped addresses, and starts the main
 * thread. On the 3DS the code and data are already part of this program, so
 * startup only has to load the ROM image (for assets), give the game its
 * memory pool, start the main thread and then deliver retraces and timers.
 */
#include <ultra64.h>
#include "init.h"
#include "thread_config.h"
#include "random.h"
#include "plat.h"
#include "port.h"

void mainproc(void *args);

/* The game's main memory pool. On the N64 it is the RAM between the end of
   BSS and the TLB block (about 3.3 MB of 4 MB); a little more is harmless. */
#define GAME_HEAP_SIZE (4 * 1024 * 1024)
#define GUARD_SIZE     (16 * 1024)

/* Guard bytes on both sides catch the game writing outside its pool
   (which would otherwise silently corrupt libctru and citro3d state). */
static struct
{
    u8 before[GUARD_SIZE];
    u8 heap[GAME_HEAP_SIZE];
    u8 after[GUARD_SIZE];
} s_pool __attribute__((aligned(64)));

#define GUARD_BYTE 0xA5

u32 port_heap_start(void) { return (u32)s_pool.heap; }
u32 port_heap_size(void)  { return GAME_HEAP_SIZE; }

static int s_guardBroken;

/* Debug builds with -fstack-protector: report the function whose stack frame
   was overrun. */
unsigned long __stack_chk_guard = 0x5A3C9E17;
void __attribute__((noreturn)) __stack_chk_fail(void)
{
    char msg[80];
    __builtin_snprintf(msg, sizeof(msg), "STACK SMASHED in function returning to %08lx",
                       (unsigned long)(u32)__builtin_return_address(0));
    plat_debug(msg);
    plat_panic(msg);
    for (;;) {}
}

void port_check_guards(const char *where)
{
    int i;
    char msg[128];
    if (s_guardBroken)
        return;
    for (i = 0; i < GUARD_SIZE; i++)
    {
        if (s_pool.before[i] != GUARD_BYTE || s_pool.after[i] != GUARD_BYTE)
        {
            int after = s_pool.after[i] != GUARD_BYTE;
            s_guardBroken = 1;
            __builtin_snprintf(msg, sizeof(msg), "GUARD BROKEN %s pool, offset %d, value %02x, seen at: %s",
                               after ? "after" : "before", after ? i : i - GUARD_SIZE,
                               after ? s_pool.after[i] : s_pool.before[i], where);
            plat_debug(msg);
            return;
        }
    }
}

/* N64 boot-only routines (assembly in the N64 build). init() is never called
   on the 3DS, so these only have to exist. */
void initTLBPrepareContext(void) {}
void resolve_TLBaddress_for_InvalidHit(void) {}
u32  jump_decompressfile(u32 source, u32 target, u32 buffer) { return 0; }
u8  *get_csegmentSegmentStart(void)  { return NULL; }
u8  *get_cdataSegmentRomStart(void)  { return NULL; }
u8  *get_cdataSegmentRomEnd(void)    { return NULL; }
u8  *get_inflateSegmentRomStart(void) { return NULL; }
u8  *get_inflateSegmentRomEnd(void)   { return NULL; }

/* src/tlb_random.s: only used by TLB code, which never runs here. */
u32 tlbRandomGetNext(void) { return randomGetNext(); }

/* Host side (plat_3ds.c): load the ROM file and report whether to keep running. */
int  plat_load_rom(unsigned char **data, unsigned int *size);
int  plat_keep_running(void);
void plat_init(void);

int main(int argc, char **argv)
{
    plat_init();
    __builtin_memset(s_pool.before, GUARD_BYTE, GUARD_SIZE);
    __builtin_memset(s_pool.after, GUARD_BYTE, GUARD_SIZE);

    if (!plat_load_rom(&g_portRom, &g_portRomSize))
        plat_panic("GoldenEye ROM not found.\n\nExpected romfs:/rom/game.z64 inside the .cia,\n"
                   "or sdmc:/3ds/GoldenEye007/game.z64 on the SD card.");

    {
        char msg[96];
        __builtin_snprintf(msg, sizeof(msg), "boot: rom at %08lx size %x, pool %08lx", (unsigned long)(u32)g_portRom,
                           g_portRomSize, (unsigned long)(u32)s_pool.heap);
        plat_debug(msg);
    }
    osInitialize();
    port_gfx_init();
#ifdef PORT_BOOT_LEVEL
    /* Debug builds: start a stage directly, like the N64 debug boot argument
       "-level_NN" (the retail boot path replaces that argument). */
    {
        extern s32 g_StageNum;
        g_StageNum = PORT_BOOT_LEVEL;
    }
#endif

    /* Same as the end of init(): start the main game thread. */
    osCreateThread(&mainThread, MAIN_THREAD_ID, mainproc, NULL, NULL, MAIN_THREAD_PRIORITY);
    osStartThread(&mainThread);

    /* This thread now plays the part of the N64's interrupts. */
    port_run_interrupts(plat_keep_running);
    return 0;
}

/* Debug builds (game code built with -DPORT_BOOT_MP_HOOK): players for a
   multiplayer match on the boot stage, or 0. */
s32 port_boot_mp_players(s32 stage)
{
#if defined(PORT_BOOT_MP) && defined(PORT_BOOT_LEVEL)
    return stage == PORT_BOOT_LEVEL ? PORT_BOOT_MP : 0;
#else
    return 0;
#endif
}

/* Rough check that a game pointer is in memory the game can use: the program
   image (code, data, BSS with the game pool) or the heap that holds the ROM. */
int port_bad_ptr(const void *p)
{
    u32 a = (u32)p;
    if (a >= 0x00100000 && a < 0x01000000) return 0;
    if (a >= 0x08000000 && a < 0x10000000) return 0;
    if (a >= 0x14000000 && a < 0x1C000000) return 0;
    return 1;
}

/* Debug builds (-DPORT_TRACE in game code): printf-style log line. */
#include <stdarg.h>
int vsnprintf(char *, unsigned int, const char *, va_list);
void port_tracef(const char *fmt, ...)
{
    char msg[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    plat_debug(msg);
}

/* Debug builds with -finstrument-functions on the game code: remember the
   last functions entered, so a stalled game can show where it spins. */
#define CALL_RING 16
volatile unsigned long g_portCallRing[CALL_RING];
volatile unsigned g_portCallIndex;
/* Memory watch: report the first instrumented call after a watched word changes. */
static volatile unsigned *s_watchAddr[2];
static unsigned s_watchVal[2], s_watchReports;
static int s_inWatch;
void port_dump_call_ring(void);
void __attribute__((no_instrument_function)) port_watch(int slot, void *addr)
{
    s_watchAddr[slot] = (volatile unsigned *)addr;
    s_watchVal[slot]  = *(volatile unsigned *)addr;
}
void __attribute__((no_instrument_function)) __cyg_profile_func_enter(void *fn, void *site)
{
    int i;
    g_portCallRing[g_portCallIndex++ & (CALL_RING - 1)] = (unsigned long)fn;
    if (s_inWatch)
        return;
    for (i = 0; i < 2; i++)
    {
        if (s_watchAddr[i] && *s_watchAddr[i] != s_watchVal[i] && s_watchReports < 6)
        {
            s_inWatch = 1;
            s_watchReports++;
            port_tracef("watch %d: %08x %08x -> %08x entering %08x from %08x", i, (unsigned)s_watchAddr[i],
                        s_watchVal[i], *s_watchAddr[i], (unsigned)fn, (unsigned)site);
            s_watchVal[i] = *s_watchAddr[i];
            port_dump_call_ring();
            s_inWatch = 0;
        }
    }
}
void __attribute__((no_instrument_function)) __cyg_profile_func_exit(void *fn, void *site) {}

void port_dump_call_ring(void)
{
    char msg[200];
    unsigned i, n = g_portCallIndex;
    int len = __builtin_snprintf(msg, sizeof(msg), "stall: last calls");
    for (i = 0; i < CALL_RING && len < (int)sizeof(msg) - 10; i++)
        len += __builtin_snprintf(msg + len, sizeof(msg) - len, " %08lx",
                                  g_portCallRing[(n - CALL_RING + i) & (CALL_RING - 1)]);
    plat_debug(msg);
}
