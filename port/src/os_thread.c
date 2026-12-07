/*
 * 3DS port: replacement for the N64 operating system's threads, message
 * queues, events, timers and video-retrace signal.
 *
 * Model: like the N64, exactly one game thread runs at a time, and the
 * highest-priority runnable thread is chosen whenever the running thread
 * blocks, yields, starts another thread, or sends a message. Each game thread
 * is a real 3DS thread parked on its own semaphore until it is chosen.
 *
 * The boot thread becomes the "interrupt" thread (port_run_interrupts): it
 * delivers retrace and timer events. Unlike real N64 interrupts it does not
 * preempt a running thread; it only wakes threads when nothing is running.
 * N64 games block on the retrace every frame, so this keeps them in step.
 */
#include <ultra64.h>
#include "plat.h"
#include "port.h"
static unsigned s_statusFps, s_statusLow, s_statusGfx, s_statusAudio;   /* bottom-screen readout */

#define MAX_THREADS 16
#define GAME_THREAD_STACK (64 * 1024)

typedef struct
{
    OSThread    *thread;
    void       (*entry)(void *);
    void        *arg;
    PlatSem     *sem;
    PlatThread  *host;
    OSMesgQueue *waitingOn;   /* queue this thread is blocked on, or NULL */
    int          onSem;       /* parked on `sem`, waiting to be chosen */
} ThreadSlot;

static ThreadSlot s_slots[MAX_THREADS];
static OSThread  *s_running;   /* game thread holding the CPU, or NULL when idle */
static __thread ThreadSlot *t_self;   /* slot of the calling game thread (NULL elsewhere) */

/* 3DS thread priority rank for an N64 priority (0 = lowest). A higher-ranked
   game thread runs at a higher host priority, so when it is chosen while a
   lower one is running, the 3DS kernel pauses the lower one: preemption, as
   on the N64 (games rely on it, e.g. busy-waiting for the audio thread). */
static int rankOf(OSPri pri)
{
    int r = (pri + 9) / 10;
    return r < 0 ? 0 : r > 5 ? 5 : r;
}

typedef struct { OSMesgQueue *mq; OSMesg msg; } EventSlot;
static EventSlot s_events[OS_NUM_EVENTS];

/* ------------------------------------------------------------------------ */
/* Scheduler (all functions ending in _locked need plat_lock held)          */
/* ------------------------------------------------------------------------ */

static ThreadSlot *slotOf(OSThread *t)
{
    int i;
    for (i = 0; i < MAX_THREADS; i++)
        if (s_slots[i].thread == t)
            return &s_slots[i];
    return NULL;
}

/* Highest-priority thread that is ready (or already running). */
static OSThread *pickNext_locked(void)
{
    OSThread *best = NULL;
    int i;
    for (i = 0; i < MAX_THREADS; i++)
    {
        OSThread *t = s_slots[i].thread;
        if (t && (t->state == OS_STATE_RUNNABLE || t->state == OS_STATE_RUNNING)
            && (best == NULL || t->priority > best->priority))
            best = t;
    }
    return best;
}

/* Hand the CPU to the best thread. `self` is the calling game thread, or NULL
   from the interrupt thread, which takes the CPU from a running thread only
   for a thread of higher priority (preemption). A preempted thread is not
   parked: its host thread just stops running because the new one has a
   higher host priority, and it carries on when chosen again. */
static void dispatch_locked(OSThread *self)
{
    OSThread *next = pickNext_locked();
    ThreadSlot *slot;

    if (next == s_running)
        return;
    if (self == NULL && s_running != NULL && (next == NULL || next->priority <= s_running->priority))
        return;

    if (s_running && s_running->state == OS_STATE_RUNNING)
        s_running->state = OS_STATE_RUNNABLE;

    s_running = next;
    if (next)
    {
        next->state = OS_STATE_RUNNING;
        slot = slotOf(next);
        if (slot->onSem)
        {
            slot->onSem = 0;
            plat_sem_post(slot->sem);
        }
    }
}

/* Park the calling game thread until it is chosen. */
static void waitForCpu_locked(ThreadSlot *slot)
{
    while (s_running != slot->thread)
    {
        slot->onSem = 1;
        plat_unlock();
        plat_sem_wait(slot->sem);
        plat_lock();
    }
}

/* Start of every OS call made with the lock held: the calling game thread,
   after waiting for the CPU if it was preempted, or NULL outside game threads. */
static OSThread *self_locked(void)
{
    if (t_self == NULL || t_self->thread == NULL)
        return NULL;
    waitForCpu_locked(t_self);
    return t_self->thread;
}

/* Called by the running thread at a scheduling point. Returns once `self`
   holds the CPU again. */
static void reschedule_locked(OSThread *self)
{
    if (self == NULL)
    {
        dispatch_locked(NULL);
        return;
    }
    dispatch_locked(self);
    waitForCpu_locked(slotOf(self));
}

static void threadMain(void *arg)
{
    ThreadSlot *slot = arg;

    t_self = slot;
    plat_lock();
    waitForCpu_locked(slot);            /* wait until first chosen */
    plat_unlock();
    slot->entry(slot->arg);

    /* The thread function returned: the thread stops, as on the N64. */
    plat_lock();
    slot->thread->state = OS_STATE_STOPPED;
    if (s_running == slot->thread)
        s_running = NULL;
    dispatch_locked(NULL);   /* give the CPU to the next ready thread */
    plat_unlock();
}

/* ------------------------------------------------------------------------ */
/* Threads                                                                  */
/* ------------------------------------------------------------------------ */

void osCreateThread(OSThread *t, OSId id, void (*entry)(void *), void *arg, void *sp, OSPri pri)
{
    ThreadSlot *slot;
    int i;

    plat_lock();
    slot = slotOf(t);
    for (i = 0; slot == NULL && i < MAX_THREADS; i++)
        if (s_slots[i].thread == NULL)
            slot = &s_slots[i];
    if (slot == NULL)
        plat_panic("Too many game threads");

    slot->thread    = t;
    slot->entry     = entry;
    slot->arg       = arg;
    slot->waitingOn = NULL;
    slot->onSem     = 0;
    if (slot->sem == NULL)
        slot->sem = plat_sem_create(0);

    t->id       = id;
    t->priority = pri;
    t->state    = OS_STATE_STOPPED;
    plat_unlock();
}

void osStartThread(OSThread *t)
{
    ThreadSlot *slot;
    OSThread   *self;

    plat_lock();
    slot = slotOf(t);
    if (slot == NULL || t->state != OS_STATE_STOPPED)
    {
        plat_unlock();
        return;
    }
    self = self_locked();
    t->state = OS_STATE_RUNNABLE;
    if (slot->host == NULL)
        slot->host = plat_thread_create(threadMain, slot, GAME_THREAD_STACK, rankOf(t->priority));

    reschedule_locked(self);   /* from the boot thread: start the first thread */
    plat_unlock();
}

void osStopThread(OSThread *t)
{
    OSThread *self;

    plat_lock();
    self = self_locked();
    if (t == NULL)
        t = self;
    if (t)
        t->state = OS_STATE_STOPPED;
    if (t == self)
        reschedule_locked(self);   /* blocks until someone restarts us */
    plat_unlock();
}

void osDestroyThread(OSThread *t)
{
    ThreadSlot *slot;

    plat_lock();
    if (t == NULL)
        t = self_locked();
    slot = slotOf(t);
    if (slot)
        slot->thread->state = OS_STATE_STOPPED;
    plat_unlock();
}

void osYieldThread(void)
{
    plat_lock();
    reschedule_locked(self_locked());
    plat_unlock();
}

void osSetThreadPri(OSThread *t, OSPri pri)
{
    OSThread *self;
    ThreadSlot *slot;

    plat_lock();
    self = self_locked();
    if (t == NULL)
        t = self;
    if (t)
    {
        t->priority = pri;
        slot = slotOf(t);
        if (slot && slot->host)
            plat_thread_set_rank(slot->host, rankOf(pri));
    }
    reschedule_locked(self);
    plat_unlock();
}

static OSThread *currentThread(void) { return t_self ? t_self->thread : s_running; }
OSPri osGetThreadPri(OSThread *t) { return (t ? t : currentThread())->priority; }
OSId  osGetThreadId(OSThread *t)  { return (t ? t : currentThread())->id; }

/* ------------------------------------------------------------------------ */
/* Message queues                                                           */
/* ------------------------------------------------------------------------ */

void osCreateMesgQueue(OSMesgQueue *mq, OSMesg *msg, s32 count)
{
    mq->mtqueue    = NULL;
    mq->fullqueue  = NULL;
    mq->validCount = 0;
    mq->first      = 0;
    mq->msgCount   = count;
    mq->msg        = msg;
}

/* Make every thread blocked on `mq` runnable again; they re-check the queue. */
static void wakeWaiters_locked(OSMesgQueue *mq)
{
    int i;
    for (i = 0; i < MAX_THREADS; i++)
        if (s_slots[i].thread && s_slots[i].waitingOn == mq)
        {
            s_slots[i].waitingOn     = NULL;
            s_slots[i].thread->state = OS_STATE_RUNNABLE;
        }
}

/* Block the running thread until something happens on `mq`. */
static void waitOn_locked(OSThread *self, OSMesgQueue *mq)
{
    if (self == NULL)
        plat_panic("A blocking message call was made outside a game thread");
    slotOf(self)->waitingOn = mq;
    self->state = OS_STATE_WAITING;
    reschedule_locked(self);
}

static s32 put_locked(OSThread *self, OSMesgQueue *mq, OSMesg msg, s32 flag, int jam)
{

    while (mq->validCount >= mq->msgCount)
    {
        if (flag == OS_MESG_NOBLOCK)
            return -1;
        waitOn_locked(self, mq);
    }

    if (jam)
    {
        mq->first = (mq->first + mq->msgCount - 1) % mq->msgCount;
        mq->msg[mq->first] = msg;
    }
    else
    {
        mq->msg[(mq->first + mq->validCount) % mq->msgCount] = msg;
    }
    mq->validCount++;
    wakeWaiters_locked(mq);
    return 0;
}

s32 osSendMesg(OSMesgQueue *mq, OSMesg msg, s32 flag)
{
    s32 ret;
    OSThread *self;
    plat_lock();
    self = self_locked();
    ret = put_locked(self, mq, msg, flag, 0);
    reschedule_locked(self);
    plat_unlock();
    return ret;
}

s32 osJamMesg(OSMesgQueue *mq, OSMesg msg, s32 flag)
{
    s32 ret;
    OSThread *self;
    plat_lock();
    self = self_locked();
    ret = put_locked(self, mq, msg, flag, 1);
    reschedule_locked(self);
    plat_unlock();
    return ret;
}

s32 osRecvMesg(OSMesgQueue *mq, OSMesg *msg, s32 flag)
{
    OSThread *self;

    plat_lock();
    self = self_locked();
    while (mq->validCount == 0)
    {
        if (flag == OS_MESG_NOBLOCK)
        {
            plat_unlock();
            return -1;
        }
        waitOn_locked(self, mq);
    }

    if (msg)
        *msg = mq->msg[mq->first];
    mq->first = (mq->first + 1) % mq->msgCount;
    mq->validCount--;
    wakeWaiters_locked(mq);   /* senders blocked on a full queue */
    reschedule_locked(self);
    plat_unlock();
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Events, retrace and timers                                               */
/* ------------------------------------------------------------------------ */

void osSetEventMesg(OSEvent e, OSMesgQueue *mq, OSMesg msg)
{
    plat_lock();
    if (e < OS_NUM_EVENTS)
    {
        s_events[e].mq  = mq;
        s_events[e].msg = msg;
    }
    plat_unlock();
}

/* Deliver an event message. Safe from game threads and the interrupt thread. */
void port_raise_event(u32 e)
{
    plat_lock();
    if (e < OS_NUM_EVENTS && s_events[e].mq)
        put_locked(NULL, s_events[e].mq, s_events[e].msg, OS_MESG_NOBLOCK, 0);
    reschedule_locked(self_locked());
    plat_unlock();
}

static OSMesgQueue *s_viQueue;
static OSMesg       s_viMsg;
static u32          s_viEvery = 1, s_viCount;

void osViSetEvent(OSMesgQueue *mq, OSMesg msg, u32 retraceCount)
{
    plat_lock();
    s_viQueue = mq;
    s_viMsg   = msg;
    s_viEvery = retraceCount ? retraceCount : 1;
    plat_unlock();
}

static OSTimer *s_timers;
static unsigned s_retraces;

/* N64 CPU count register runs at 46.875 MHz (OS_CPU_COUNTER). */
OSTime osGetTime(void)
{
    unsigned long long ns = plat_time_ns();
    return (OSTime)(ns / 1000ULL) * (OS_CPU_COUNTER / 1000000ULL)
         + (ns % 1000ULL) * (OS_CPU_COUNTER / 1000000ULL) / 1000ULL;
}

u32 osGetCount(void) { return (u32)osGetTime(); }

int osSetTimer(OSTimer *t, OSTime countdown, OSTime interval, OSMesgQueue *mq, OSMesg msg)
{
    plat_lock();
    t->interval = interval;
    t->value    = osGetTime() + (countdown ? countdown : interval);
    t->mq       = mq;
    t->msg      = msg;
    t->prev     = NULL;
    t->next     = s_timers;
    if (s_timers)
        s_timers->prev = t;
    s_timers = t;
    plat_unlock();
    return 0;
}

int osStopTimer(OSTimer *t)
{
    OSTimer *it;
    plat_lock();
    for (it = s_timers; it; it = it->next)
        if (it == t)
        {
            if (t->prev) t->prev->next = t->next; else s_timers = t->next;
            if (t->next) t->next->prev = t->prev;
            break;
        }
    plat_unlock();
    return it ? 0 : -1;
}

static void fireTimers_locked(OSTime now)
{
    OSTimer *t = s_timers, *next;
    for (; t; t = next)
    {
        next = t->next;
        if (now < t->value)
            continue;
        if (t->mq)
            put_locked(NULL, t->mq, t->msg, OS_MESG_NOBLOCK, 0);
        if (t->interval)
        {
            t->value += t->interval;
        }
        else
        {
            if (t->prev) t->prev->next = t->next; else s_timers = t->next;
            if (t->next) t->next->prev = t->prev;
        }
    }
}

/* Runs forever on the boot thread after the game has started its threads.
   `keep_running` is polled each millisecond (HOME menu / power button). */
void port_run_interrupts(int (*keep_running)(void))
{
    const unsigned long long retrace_ns = 16683350ULL;   /* NTSC 59.94 Hz */
    unsigned long long next_retrace = plat_time_ns() + retrace_ns;

    while (keep_running())
    {
        unsigned long long now = plat_time_ns();

        plat_lock();
        fireTimers_locked(osGetTime());
        if (now >= next_retrace)
        {
            next_retrace += retrace_ns;
            if (now > next_retrace)          /* fell far behind: resync */
                next_retrace = now + retrace_ns;

            port_on_retrace();
            if (++s_retraces % 60 == 0)
            {
                unsigned ready = 0, i;
                for (i = 0; i < MAX_THREADS; i++)
                    if (s_slots[i].thread && s_slots[i].thread->state != OS_STATE_STOPPED
                        && s_slots[i].thread->state != OS_STATE_WAITING)
                        ready++;
                {
                    char gfx[96];
                    port_gfx_status(gfx, sizeof(gfx));
                    {
                        char line[160];
                        extern unsigned long long g_portGfxNs, g_portAudioNs;
                        static unsigned long long lastNs, lastGfx, lastAudio;
                        unsigned long long nowNs = plat_time_ns(), span = nowNs - lastNs;
                        __builtin_snprintf(line, sizeof(line), "status: retraces %u ready %u %s %d | gfx %u%% audio %u%% | %s",
                                           s_retraces, ready, s_running ? "running" : "idle",
                                           s_running ? (int)s_running->id : -1,
                                           span ? (unsigned)((g_portGfxNs - lastGfx) * 100 / span) : 0,
                                           span ? (unsigned)((g_portAudioNs - lastAudio) * 100 / span) : 0, gfx);
                        {
                            /* Bottom-screen readout: frames shown in the last second, and
                               the lowest of the last 30 seconds. */
                            unsigned long port_gfx_presented(void);
                            static unsigned long lastShown;
                            static unsigned char hist[30];
                            static unsigned histN;
                            unsigned long shown = port_gfx_presented();
                            unsigned fps = (unsigned)(shown - lastShown), low = 999, k;
                            lastShown = shown;
                            hist[histN++ % 30] = fps > 255 ? 255 : (unsigned char)fps;
                            for (k = 0; k < 30 && k < histN; k++)
                                if (hist[k] && hist[k] < low)   /* 0 = loading, not a slow frame */
                                    low = hist[k];
                            if (low == 999)
                                low = 0;
                            s_statusFps = fps; s_statusLow = low;
                            s_statusGfx = span ? (unsigned)((g_portGfxNs - lastGfx) * 100 / span) : 0;
                            s_statusAudio = span ? (unsigned)((g_portAudioNs - lastAudio) * 100 / span) : 0;
                        }
                        lastNs = nowNs; lastGfx = g_portGfxNs; lastAudio = g_portAudioNs;
                        plat_debug(line);
                        {
                            /* Frames stopped while a game thread runs: show where. */
                            unsigned long port_gfx_presented(void);
                            void port_dump_call_ring(void);
                            static unsigned long lastPresented;
                            static int stalls;
                            unsigned long presented = port_gfx_presented();
                            if (s_running && presented == lastPresented && stalls < 3)
                            {
                                stalls++;
                                port_dump_call_ring();
                            }
                            lastPresented = presented;
                        }
                        port_check_guards("status tick");
                        if (!s_running)
                        {
                            {
                                extern u8 os_scheduler[];
                                const u32 *w = (const u32 *)(os_scheduler + 0x40 + 2 * (0x18 + 8 * 4));
                                __builtin_snprintf(line, sizeof(line), "  sched: clients %08lx audio %08lx gfx %08lx curRSP %08lx curRDP %08lx frame %lu doAudio %ld",
                                                   (unsigned long)w[1], (unsigned long)w[2], (unsigned long)w[3],
                                                   (unsigned long)w[6], (unsigned long)w[7], (unsigned long)w[8], (long)w[9]);
                                plat_debug(line);
                            }
                            for (i = 0; i < MAX_THREADS; i++)
                                if (s_slots[i].thread)
                                {
                                    OSMesgQueue *q = s_slots[i].waitingOn;
                                    __builtin_snprintf(line, sizeof(line), "  thread %d pri %d state %d waits %08lx (%d/%d)",
                                                       (int)s_slots[i].thread->id, (int)s_slots[i].thread->priority,
                                                       (int)s_slots[i].thread->state, (unsigned long)(u32)q,
                                                       q ? (int)q->validCount : 0, q ? (int)q->msgCount : 0);
                                    plat_debug(line);
                                }
                        }
                    }
                    plat_status(s_statusFps, s_statusLow, s_statusGfx, s_statusAudio, gfx);
                }
            }
            /* Retrace messages never take the last two places in the queue:
               those are for the SP and DP "task done" events, which the
               scheduler waits for. A long task (run synchronously by the
               scheduler thread) would otherwise fill the queue with
               retraces and the done events would be lost, hanging it. */
            if (s_viQueue && ++s_viCount >= s_viEvery)
            {
                s_viCount = 0;
                if (s_viQueue->validCount < s_viQueue->msgCount - 2)
                    put_locked(NULL, s_viQueue, s_viMsg, OS_MESG_NOBLOCK, 0);
            }
            if (s_events[OS_EVENT_VI].mq)
                put_locked(NULL, s_events[OS_EVENT_VI].mq, s_events[OS_EVENT_VI].msg, OS_MESG_NOBLOCK, 0);
        }
        dispatch_locked(NULL);
        plat_unlock();

        plat_sleep_ns(1000000ULL);
    }
}
