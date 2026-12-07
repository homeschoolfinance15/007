/*
 * 3DS port: placeholder hooks until the renderer (step 4) and audio (step 5)
 * exist. Each is weak, so the real implementation replaces it when linked.
 */
#include <ultra64.h>
#include "port.h"

void port_vi_retrace(void);

__attribute__((weak)) void port_on_retrace(void)                 { port_vi_retrace(); }
__attribute__((weak)) void port_run_sp_task(void *task) {}
__attribute__((weak)) void port_gfx_init(void) {}
__attribute__((weak)) void port_gfx_present(void) {}
__attribute__((weak)) void port_gfx_status(char *buf, int size) { if (size) buf[0] = 0; }
__attribute__((weak)) void port_audio_queue(const void *samples, unsigned int bytes, unsigned int frequency) {}
