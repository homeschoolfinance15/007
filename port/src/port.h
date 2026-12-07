/* 3DS port: hooks between the OS replacement layer and the rest of the port. */
#ifndef PORT_H
#define PORT_H

/* The game's ROM image, loaded at startup. PI DMA reads copy from here. */
extern unsigned char *g_portRom;
extern unsigned int   g_portRomSize;

/* OS layer (os_thread.c) */
void port_raise_event(unsigned int event);
void port_run_interrupts(int (*keep_running)(void));

/* Called on every emulated retrace, with the scheduler lock held: present
   the frame the game last passed to osViSwapBuffer. (renderer) */
void port_on_retrace(void);

/* Run an RSP task (display list or audio command list) synchronously. (renderer/audio) */

void port_run_sp_task(void *task);      /* graphics; an OSTask * */
void port_run_audio_task(void *task);   /* audio (audio_hle.c) */

/* Debug: check the guard bytes around the game's memory pool (port_boot.c). */
void port_check_guards(const char *where);

/* Renderer (gfx_f3d.c): set up at boot, show the finished frame when the
   game swaps buffers, and a status line for test builds. */
void port_gfx_init(void);
void port_gfx_present(void);
void port_gfx_status(char *buf, int size);

/* Audio output: queue one buffer of 16-bit stereo samples. (audio) */
void port_audio_queue(const void *samples, unsigned int bytes, unsigned int frequency);

#endif
