/* 3DS port: platform layer implementation on libctru. See plat.h. */
#include <3ds.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "plat.h"

struct PlatThread { Thread handle; };
struct PlatSem    { LightSemaphore sem; };

static LightLock s_lock;
static int       s_lockReady;

static void ensureLock(void)
{
    if (!s_lockReady)
    {
        LightLock_Init(&s_lock);
        s_lockReady = 1;
    }
}

/* Game thread host priorities: rank 0 (lowest) .. 5 map to boot+6 .. boot+1.
   All are below the boot thread, which becomes the interrupt thread and must
   stay above them so retrace and timer events arrive on time (lower number =
   higher priority). The first thread is created from the boot thread. */
static s32 s_bootPriority = -1;

PlatThread *plat_thread_create(void (*entry)(void *), void *arg, unsigned stack_size, int rank)
{
    PlatThread *t = malloc(sizeof(*t));

    if (s_bootPriority < 0)
    {
        s_bootPriority = 0x30;
        svcGetThreadPriority(&s_bootPriority, CUR_THREAD_HANDLE);
    }
    /* Core 0 is the application core: game threads never run in parallel. */
    t->handle = threadCreate(entry, arg, stack_size, s_bootPriority + 6 - rank, 0, true);
    if (t->handle == NULL)
        plat_panic("Could not create a game thread (out of memory?)");
    return t;
}

void plat_thread_set_rank(PlatThread *t, int rank)
{
    if (rank < 0) rank = 0;
    if (rank > 5) rank = 5;
    if (s_bootPriority >= 0)
        svcSetThreadPriority(threadGetHandle(t->handle), s_bootPriority + 6 - rank);
}

PlatSem *plat_sem_create(int initial)
{
    PlatSem *s = malloc(sizeof(*s));
    LightSemaphore_Init(&s->sem, initial, 0x7FFF);
    return s;
}

void plat_sem_wait(PlatSem *s) { LightSemaphore_Acquire(&s->sem, 1); }
void plat_sem_post(PlatSem *s) { LightSemaphore_Release(&s->sem, 1); }

void plat_lock(void)   { ensureLock(); LightLock_Lock(&s_lock); }
void plat_unlock(void) { LightLock_Unlock(&s_lock); }

unsigned long long plat_time_ns(void)
{
    /* SYSCLOCK_ARM11 ticks per second (~268 MHz). Split to avoid 64-bit overflow. */
    u64 ticks = svcGetSystemTick();
    u64 secs  = ticks / SYSCLOCK_ARM11;
    u64 rem   = ticks % SYSCLOCK_ARM11;
    return secs * 1000000000ULL + rem * 1000000000ULL / SYSCLOCK_ARM11;
}

void plat_sleep_ns(unsigned long long ns) { svcSleepThread((s64)ns); }

void plat_debug(const char *msg)
{
    svcOutputDebugString(msg, strlen(msg));
}

void plat_panic(const char *msg)
{
    printf("\x1b[31mGoldenEye port error\x1b[0m\n\n%s\n\nPress START to exit.\n", msg);
    while (aptMainLoop())
    {
        hidScanInput();
        if (hidKeysDown() & KEY_START)
            break;
        gspWaitForVBlank();
    }
    exit(1);
}

/* ------------------------------------------------------------------------ */
/* Controls                                                                 */
/* ------------------------------------------------------------------------ */

/* N64 controller bits (PR/os.h); repeated here because this file can't include it. */
enum
{
    N64_A = 0x8000, N64_B = 0x4000, N64_Z = 0x2000, N64_START = 0x1000,
    N64_DUP = 0x0800, N64_DDOWN = 0x0400, N64_DLEFT = 0x0200, N64_DRIGHT = 0x0100,
    N64_L = 0x0020, N64_R = 0x0010,
    N64_CUP = 0x0008, N64_CDOWN = 0x0004, N64_CLEFT = 0x0002, N64_CRIGHT = 0x0001,
};

/*
 * Original 3DS layout (no C-stick, no ZL/ZR):
 *   Circle Pad = stick (move/turn)   D-Pad = C buttons (look up/down, strafe)
 *   L = Z (fire)    R = R (aim)      A = A    B = B    START = START
 *   X / Y = C-up / C-down as well, for easier aiming with the right hand.
 * New 3DS extras: C-stick = C buttons, ZL = Z, ZR = R.
 */
void plat_read_pad(unsigned short *buttons, signed char *stick_x, signed char *stick_y)
{
    u32 held;
    circlePosition cp;
    unsigned short b = 0;
    int x, y;

    hidScanInput();
    held = hidKeysHeld();
    hidCircleRead(&cp);

    if (held & KEY_A)      b |= N64_A;
    if (held & KEY_B)      b |= N64_B;
    if (held & KEY_START)  b |= N64_START;
    if (held & KEY_SELECT) b |= N64_L;
    if (held & (KEY_L | KEY_ZL)) b |= N64_Z;
    if (held & (KEY_R | KEY_ZR)) b |= N64_R;
    if (held & (KEY_DUP    | KEY_CSTICK_UP    | KEY_X)) b |= N64_CUP;
    if (held & (KEY_DDOWN  | KEY_CSTICK_DOWN  | KEY_Y)) b |= N64_CDOWN;
    if (held & (KEY_DLEFT  | KEY_CSTICK_LEFT))  b |= N64_CLEFT;
    if (held & (KEY_DRIGHT | KEY_CSTICK_RIGHT)) b |= N64_CRIGHT;

    /* Circle Pad reads about +-156; the N64 stick about +-80. Small dead zone. */
    x = cp.dx * 80 / 150;
    y = cp.dy * 80 / 150;
    if (x > -6 && x < 6) x = 0;
    if (y > -6 && y < 6) y = 0;
    if (x > 80)  x = 80;
    if (x < -80) x = -80;
    if (y > 80)  y = 80;
    if (y < -80) y = -80;

#ifdef PORT_AUTOPLAY
    /* Emulator testing only: tap A once a second to go through the menus,
       then walk forward, turn now and then and fire. */
    {
        u64 ms = svcGetSystemTick() / (SYSCLOCK_ARM11 / 1000);
        u32 sec = (u32)(ms / 1000), sub = (u32)(ms % 1000);
        if (sec >= 20 && sec < PORT_AUTOPLAY && sub < 120)
            b |= N64_A;
#ifdef PORT_AUTOPLAY_WATCH
        /* Then press START once at that second and stay in the watch menu. */
        if (sec == PORT_AUTOPLAY_WATCH && sub < 150)
            b |= N64_START;
        else if (sec >= PORT_AUTOPLAY_WATCH)
            ;
        else
#endif
        if (sec >= PORT_AUTOPLAY)
        {
            y = 70;
            if ((sec % 6) == 0) x = 60;
            if (sub < 100 && (sec % 3) == 0) b |= N64_Z;
        }
    }
#endif
    *buttons = b;
    *stick_x = (signed char)x;
    *stick_y = (signed char)y;
}

/* ------------------------------------------------------------------------ */
/* Save data                                                                */
/* ------------------------------------------------------------------------ */

#define SAVE_DIR  "sdmc:/3ds/GoldenEye007"
#define SAVE_PATH SAVE_DIR "/eeprom.bin"

#include <sys/stat.h>

void plat_save_load(void *buf, unsigned size)
{
    FILE *f = fopen(SAVE_PATH, "rb");
    if (f)
    {
        fread(buf, 1, size, f);
        fclose(f);
    }
}

void plat_save_store(const void *buf, unsigned size)
{
    FILE *f;
    mkdir("sdmc:/3ds", 0777);
    mkdir(SAVE_DIR, 0777);
    f = fopen(SAVE_PATH, "wb");
    if (f)
    {
        fwrite(buf, 1, size, f);
        fclose(f);
    }
}

/* ------------------------------------------------------------------------ */
/* Audio (NDSP; needs the DSP firmware dump at sdmc:/3ds/dspfirm.cdc)        */
/* ------------------------------------------------------------------------ */

#define AUDIO_BUFS      8
#define AUDIO_BUF_BYTES 8192

static ndspWaveBuf s_wave[AUDIO_BUFS];
static s16        *s_audioMem;
static int         s_audioOk, s_audioNext;
static unsigned    s_audioRate;

static void audioInit(void)
{
    float mix[12];
    int i;

    if (R_FAILED(ndspInit()))
        return;   /* no DSP firmware: run silently */
    s_audioMem = linearAlloc(AUDIO_BUFS * AUDIO_BUF_BYTES);
    if (!s_audioMem)
        return;
    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    ndspChnReset(0);
    ndspChnSetInterp(0, NDSP_INTERP_LINEAR);
    ndspChnSetFormat(0, NDSP_FORMAT_STEREO_PCM16);
    ndspChnSetRate(0, 22050);
    s_audioRate = 22050;
    memset(mix, 0, sizeof(mix));
    mix[0] = mix[1] = 1.0f;
    ndspChnSetMix(0, mix);
    memset(s_wave, 0, sizeof(s_wave));
    for (i = 0; i < AUDIO_BUFS; i++)
    {
        s_wave[i].data_vaddr = s_audioMem + i * (AUDIO_BUF_BYTES / 2);
        s_wave[i].status = NDSP_WBUF_DONE;
    }
    s_audioOk = 1;
}

void plat_audio_queue_be16(const void *samples, unsigned bytes, unsigned frequency)
{
    ndspWaveBuf *wb;
    const u8 *src = samples;
    s16 *dst;
    unsigned i;

    if (!s_audioOk || bytes < 4)
        return;
    wb = &s_wave[s_audioNext];
    if (wb->status != NDSP_WBUF_DONE && wb->status != NDSP_WBUF_FREE)
        return;   /* all buffers still queued: drop this one */
    if (bytes > AUDIO_BUF_BYTES)
        bytes = AUDIO_BUF_BYTES;
    if (frequency && frequency != s_audioRate)
    {
        ndspChnSetRate(0, frequency);
        s_audioRate = frequency;
    }
    dst = (s16 *)wb->data_vaddr;
    for (i = 0; i < bytes / 2; i++)
        dst[i] = (s16)((src[i * 2] << 8) | src[i * 2 + 1]);
    DSP_FlushDataCache(dst, bytes);
    wb->nsamples = bytes / 4;
    ndspChnWaveBufAdd(0, wb);
    s_audioNext = (s_audioNext + 1) % AUDIO_BUFS;
}

unsigned plat_audio_pending_bytes(void)
{
    unsigned total = 0;
    int i;
    if (!s_audioOk)
        return 0;
    for (i = 0; i < AUDIO_BUFS; i++)
        if (s_wave[i].status == NDSP_WBUF_QUEUED || s_wave[i].status == NDSP_WBUF_PLAYING)
            total += s_wave[i].nsamples * 4;
    i = ndspChnGetSamplePos(0) * 4;   /* already played of the current buffer */
    return total > (unsigned)i ? total - i : 0;
}

/* ------------------------------------------------------------------------ */
/* Startup                                                                  */
/* ------------------------------------------------------------------------ */

void plat_init(void)
{
    osSetSpeedupEnable(true);   /* New 3DS: 804 MHz + L2 cache */
    romfsInit();
    gfxInitDefault();
    consoleInit(GFX_BOTTOM, NULL);   /* status text (test builds) */
    audioInit();
    printf("GoldenEye 007 - 3DS port (test build)\n\n");
}

/* Status on the bottom screen, refreshed about once a second: frame rate
   (frames shown per second, and the lowest second of the last 30), CPU time
   in graphics and sound, and whether sound is on. */
extern u32 __ctru_heap_size;
static unsigned s_heapLowKB = ~0u, s_linearLowKB = ~0u;

void plat_status(unsigned fps, unsigned fpsLow, unsigned gfxPct, unsigned audioPct, const char *gfx)
{
    static unsigned ticks;
    struct mallinfo mi = mallinfo();
    unsigned heapFreeKB = (unsigned)((__ctru_heap_size - mi.uordblks) / 1024);
    unsigned linearFreeKB = (unsigned)(linearSpaceFree() / 1024);
    if (heapFreeKB < s_heapLowKB) s_heapLowKB = heapFreeKB;
    if (linearFreeKB < s_linearLowKB) s_linearLowKB = linearFreeKB;
    if (++ticks % 10 == 0)
    {
        char msg[120];
        snprintf(msg, sizeof(msg), "mem: heap free %u KB (low %u) of %u KB, linear free %u KB (low %u)",
                 heapFreeKB, s_heapLowKB, (unsigned)(__ctru_heap_size / 1024), linearFreeKB, s_linearLowKB);
        plat_debug(msg);
    }
    printf("\x1b[4;0Hfps: %-3u  lowest in last 30 s: %-3u     \n"
           "CPU: graphics %3u%%  sound %3u%%        \n"
           "free memory: %5u KB  GPU: %5u KB  \n"
           "%-40s\n\n%-80s\n",
           fps, fpsLow, gfxPct, audioPct, heapFreeKB, linearFreeKB,
           s_audioOk ? "sound: on" : "sound: OFF (no sdmc:/3ds/dspfirm.cdc)", gfx);
    /* Bottom screen only: the top screen belongs to the renderer. */
    gfxFlushBuffers();
    gfxScreenSwapBuffers(GFX_BOTTOM, false);
}

int plat_keep_running(void) { return aptMainLoop(); }

/* Load the whole ROM into memory: from RomFS (inside the .cia) or the SD card.
   Accepts .z64 (big-endian) and converts .v64 (byte-swapped) on the fly. */
int plat_load_rom(unsigned char **data, unsigned int *size)
{
    static const char *paths[] = { "romfs:/rom/game.z64", "sdmc:/3ds/GoldenEye007/game.z64" };
    unsigned i;

    for (i = 0; i < sizeof(paths) / sizeof(paths[0]); i++)
    {
        FILE *f = fopen(paths[i], "rb");
        long len;
        unsigned char *buf;

        if (!f)
            continue;
        fseek(f, 0, SEEK_END);
        len = ftell(f);
        fseek(f, 0, SEEK_SET);
        buf = malloc(len);
        if (!buf || fread(buf, 1, len, f) != (size_t)len)
            plat_panic("Not enough memory to load the ROM.");
        fclose(f);

        if (buf[0] == 0x37 && buf[1] == 0x80)   /* .v64: swap byte pairs */
        {
            long j;
            for (j = 0; j + 1 < len; j += 2)
            {
                unsigned char t = buf[j]; buf[j] = buf[j + 1]; buf[j + 1] = t;
            }
        }
        *data = buf;
        *size = (unsigned)len;
        return 1;
    }
    return 0;
}
