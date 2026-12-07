/*
 * 3DS port: thin platform layer.
 *
 * The N64-facing code (os_*.c) includes <ultra64.h>, whose u8/u32/... typedefs
 * clash with libctru's. So everything that needs <3ds.h> lives behind this
 * header, which only uses plain C types.
 */
#ifndef PORT_PLAT_H
#define PORT_PLAT_H

typedef struct PlatThread PlatThread;
typedef struct PlatSem    PlatSem;

/* A host thread on the application core. `entry(arg)` runs once it is created. */
/* Game threads: rank 0 (lowest) .. 5 sets the host priority, so a thread of
   higher rank preempts one of lower rank. */
PlatThread *plat_thread_create(void (*entry)(void *), void *arg, unsigned stack_size, int rank);
void        plat_thread_set_rank(PlatThread *t, int rank);

/* Counting semaphores, used to hand the CPU from one game thread to another. */
PlatSem *plat_sem_create(int initial);
void     plat_sem_wait(PlatSem *sem);
void     plat_sem_post(PlatSem *sem);

/* One global lock that guards the emulated scheduler's state. */
void plat_lock(void);
void plat_unlock(void);

/* Time since boot in nanoseconds, and a sleep for the interrupt thread. */
unsigned long long plat_time_ns(void);
void               plat_sleep_ns(unsigned long long ns);

/* Controller: N64-format button bits and stick (-80..80) from the 3DS controls. */
void plat_read_pad(unsigned short *buttons, signed char *stick_x, signed char *stick_y);

/* Save data (EEPROM image) on the SD card. Load leaves `buf` untouched if no save exists. */
void plat_save_load(void *buf, unsigned size);
void plat_save_store(const void *buf, unsigned size);

/* Audio: queue one buffer of big-endian 16-bit stereo samples (the N64 AI
   format), and report how many bytes are queued but not yet played. */
void     plat_audio_queue_be16(const void *samples, unsigned bytes, unsigned frequency);
unsigned plat_audio_pending_bytes(void);

/* Bottom-screen status line (test builds). */
void plat_status(unsigned fps, unsigned fpsLow, unsigned gfxPct, unsigned audioPct, const char *gfx);

/* Debug text to the system debug log (emulators print it). */
void plat_debug(const char *msg);

/* Fatal error: show a message and stop. */
void plat_panic(const char *msg) __attribute__((noreturn));

#endif
