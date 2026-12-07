/*
 * 3DS port: replacement for the N64 operating system's hardware access:
 * cartridge reads (PI), controller and EEPROM (SI), audio output (AI),
 * RSP tasks (SP/DP), video (VI) and CPU cache/TLB calls.
 */
#include <ultra64.h>
#include "plat.h"
#include "port.h"

unsigned char *g_portRom;
unsigned int   g_portRomSize;

u32      osTvType    = 1;          /* NTSC */
u32      osRomBase   = 0x10000000;
u64      osClockRate = 62500000;
OSViMode osViModeTable[56];
OSThread *__osRunQueue;
u8       __osContLastCmd;

/* ------------------------------------------------------------------------ */
/* Cartridge (PI): copy straight from the ROM image                         */
/* ------------------------------------------------------------------------ */

static void romCopy(u32 devAddr, void *dst, u32 size)
{
    u32 offset = devAddr & 0x0FFFFFFF;   /* accept both offsets and PI bus addresses */
    if (offset + size > g_portRomSize)
        plat_panic("Game tried to read past the end of the ROM");
    __builtin_memcpy(dst, g_portRom + offset, size);
}

void osCreatePiManager(OSPri pri, OSMesgQueue *cmdQ, OSMesg *cmdBuf, s32 cmdMsgCnt) {}

s32 osPiStartDma(OSIoMesg *mb, s32 pri, s32 direction, u32 devAddr, void *dramAddr, u32 size, OSMesgQueue *mq)
{
    if (direction == OS_READ)
        romCopy(devAddr, dramAddr, size);
    mb->hdr.retQueue = mq;
    mb->dramAddr     = dramAddr;
    mb->devAddr      = devAddr;
    mb->size         = size;
    if (mq)
        osSendMesg(mq, (OSMesg)mb, OS_MESG_NOBLOCK);
    return 0;
}

s32 osPiRawStartDma(s32 direction, u32 devAddr, void *dramAddr, u32 size)
{
    if (direction == OS_READ)
        romCopy(devAddr, dramAddr, size);
    return 0;
}

s32 osPiReadIo(u32 devAddr, u32 *data)
{
    const unsigned char *p;
    u32 offset = devAddr & 0x0FFFFFFF;
    if (offset + 4 > g_portRomSize)
        return -1;
    p = g_portRom + offset;   /* ROM words are big-endian */
    *data = ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
    return 0;
}

s32 osPiWriteIo(u32 devAddr, u32 data) { return 0; }
u32 osPiGetStatus(void)                { return 0; }

/* ------------------------------------------------------------------------ */
/* Controller (SI)                                                          */
/* ------------------------------------------------------------------------ */

s32 osContInit(OSMesgQueue *mq, u8 *bitpattern, OSContStatus *status)
{
    int i;
#ifdef PORT_BOOT_MP
    const int present = PORT_BOOT_MP;   /* debug: idle extra controllers */
#else
    const int present = 1;              /* one controller, in port 1 */
#endif
    *bitpattern = (u8)((1 << present) - 1);
    for (i = 0; i < MAXCONTROLLERS; i++)
    {
        status[i].type   = (i < present) ? (CONT_ABSOLUTE | CONT_JOYPORT) : 0;
        status[i].status = 0;
        status[i].errno  = (i < present) ? 0 : CONT_NO_RESPONSE_ERROR;
    }
    return 0;
}

s32 osContStartQuery(OSMesgQueue *mq)
{
    port_raise_event(OS_EVENT_SI);
    if (mq) osSendMesg(mq, NULL, OS_MESG_NOBLOCK);
    return 0;
}

void osContGetQuery(OSContStatus *status)
{
    u8 bits;
    osContInit(NULL, &bits, status);
}

s32 osContStartReadData(OSMesgQueue *mq)
{
    if (mq) osSendMesg(mq, NULL, OS_MESG_NOBLOCK);
    return 0;
}

void osContGetReadData(OSContPad *pad)
{
    int i;
    unsigned short buttons;
    signed char x, y;

    plat_read_pad(&buttons, &x, &y);
    pad[0].button  = buttons;
    pad[0].stick_x = x;
    pad[0].stick_y = y;
    pad[0].errno   = 0;
    for (i = 1; i < MAXCONTROLLERS; i++)
    {
        pad[i].button = 0;
        pad[i].stick_x = pad[i].stick_y = 0;
#ifdef PORT_BOOT_MP
        pad[i].errno = (i < PORT_BOOT_MP) ? 0 : CONT_NO_RESPONSE_ERROR;
#else
        pad[i].errno = CONT_NO_RESPONSE_ERROR;
#endif
    }
}

/* No Controller Pak on the 3DS. */
s32 osPfsInit(OSMesgQueue *mq, OSPfs *pfs, int channel)       { return PFS_ERR_NOPACK; }
s32 __osContRamRead(OSMesgQueue *mq, int channel, u16 address, u8 *buffer)  { return PFS_ERR_NOPACK; }
s32 __osContRamWrite(OSMesgQueue *mq, int channel, u16 address, u8 *buffer, int force) { return PFS_ERR_NOPACK; }
u16 __osContAddressCrc(u16 addr) { return 0; }
s32 __osSiRawStartDma(s32 direction, void *dramAddr) { return 0; }
void __osSiGetAccess(void) {}
void __osSiRelAccess(void) {}
u8  __osPfsPifRam[64];

/* ------------------------------------------------------------------------ */
/* EEPROM saves (4 Kbit = 512 bytes), kept in a file on the SD card         */
/* ------------------------------------------------------------------------ */

#define EEPROM_SIZE 512
static u8  s_eeprom[EEPROM_SIZE];
static int s_eepromLoaded;

static void eepromLoad(void)
{
    if (!s_eepromLoaded)
    {
        __builtin_memset(s_eeprom, 0, sizeof(s_eeprom));
        plat_save_load(s_eeprom, EEPROM_SIZE);
        s_eepromLoaded = 1;
    }
}

s32 osEepromProbe(OSMesgQueue *mq) { return EEPROM_TYPE_4K; }

s32 osEepromLongRead(OSMesgQueue *mq, u8 address, u8 *buffer, int nbytes)
{
    eepromLoad();
    if (address * 8 + nbytes > EEPROM_SIZE)
        return -1;
    __builtin_memcpy(buffer, s_eeprom + address * 8, nbytes);
    return 0;
}

s32 osEepromLongWrite(OSMesgQueue *mq, u8 address, u8 *buffer, int nbytes)
{
    eepromLoad();
    if (address * 8 + nbytes > EEPROM_SIZE)
        return -1;
    __builtin_memcpy(s_eeprom + address * 8, buffer, nbytes);
    plat_save_store(s_eeprom, EEPROM_SIZE);
    return 0;
}

s32 osEepromRead(OSMesgQueue *mq, u8 address, u8 *buffer)  { return osEepromLongRead(mq, address, buffer, 8); }
s32 osEepromWrite(OSMesgQueue *mq, u8 address, u8 *buffer) { return osEepromLongWrite(mq, address, buffer, 8); }

/* ------------------------------------------------------------------------ */
/* Audio (AI)                                                               */
/* ------------------------------------------------------------------------ */

static u32 s_aiFrequency = 22050;

s32 osAiSetFrequency(u32 frequency) { s_aiFrequency = frequency; return frequency; }
u32 osAiGetLength(void)             { return plat_audio_pending_bytes(); }

s32 osAiSetNextBuffer(void *buf, u32 size)
{
    plat_audio_queue_be16(buf, size, s_aiFrequency);   /* the mix is big-endian, like the N64's */
    return 0;
}

/* ------------------------------------------------------------------------ */
/* RSP / RDP tasks: run them right away, then report completion             */
/* ------------------------------------------------------------------------ */

void osSpTaskLoad(OSTask *task) {}

/* CPU time spent in RSP tasks (graphics / audio), for the status line. */
unsigned long long g_portGfxNs, g_portAudioNs;

void osSpTaskStartGo(OSTask *task)
{
    unsigned long long t0 = plat_time_ns();
    if (task->t.type == M_AUDTASK)
    {
        port_run_audio_task(task);
        g_portAudioNs += plat_time_ns() - t0;
    }
    else
    {
        port_run_sp_task(task);
        g_portGfxNs += plat_time_ns() - t0;
    }
    port_raise_event(OS_EVENT_SP);
    if (task->t.type == M_GFXTASK)
        port_raise_event(OS_EVENT_DP);
}

void osSpTaskYield(void)            {}
OSYieldResult osSpTaskYielded(OSTask *task) { return 0; }

void osDpGetCounters(u32 *counters) { counters[0] = counters[1] = counters[2] = counters[3] = 0; }
s32  osDpSetNextBuffer(void *buf, u64 size) { return 0; }
void osDpSetStatus(u32 status) {}

/* ------------------------------------------------------------------------ */
/* Video (VI)                                                               */
/* ------------------------------------------------------------------------ */

static void *s_curFramebuffer, *s_nextFramebuffer;

void  osCreateViManager(OSPri pri) {}
void  osViSetMode(OSViMode *mode) {}
void  osViBlack(u8 active) {}
void  osViSetSpecialFeatures(u32 func) {}
void  osViSetXScale(f32 scale) {}
void  osViSetYScale(f32 scale) {}
void  osViRepeatLine(u8 active) {}
void  osViSwapBuffer(void *fb)           { port_gfx_present(); s_nextFramebuffer = fb; }
void *osViGetCurrentFramebuffer(void)    { return s_curFramebuffer; }
void *osViGetNextFramebuffer(void)       { return s_nextFramebuffer; }

/* Called by the interrupt thread each retrace: the swap takes effect. */
void port_vi_retrace(void) { s_curFramebuffer = s_nextFramebuffer; }

/* ------------------------------------------------------------------------ */
/* CPU, caches, TLB: nothing to do on the 3DS                               */
/* ------------------------------------------------------------------------ */

void osInitialize(void) {}
void osInvalDCache(void *p, s32 n) {}
void osInvalICache(void *p, s32 n) {}
void osWritebackDCache(void *p, s32 n) {}
void osWritebackDCacheAll(void) {}
void osUnmapTLB(s32 index) {}
u32  __osGetTLBHi(s32 index) { return 0; }

static OSIntMask s_intMask = OS_IM_ALL;
OSIntMask osSetIntMask(OSIntMask mask) { OSIntMask old = s_intMask; s_intMask = mask; return old; }

static u32 s_fpcCsr;
u32 __osGetFpcCsr(void)      { return s_fpcCsr; }
u32 __osSetFpcCsr(u32 value) { u32 old = s_fpcCsr; s_fpcCsr = value; return old; }

/* Addresses are used directly; the renderer reads game memory as-is. */
u32 osVirtualToPhysical(void *addr) { return (u32)addr; }

OSThread *__osGetCurrFaultedThread(void) { return NULL; }
void __osEnqueueThread(OSThread **queue, OSThread *t) {}
