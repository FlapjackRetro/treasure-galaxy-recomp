/* Sound Blaster 2.0 DSP + 8237 DMA + 8259 PIC mask (see sb.c). */
#ifndef TGX_SB_H
#define TGX_SB_H
#include <stdint.h>
int sb_port_in(uint16_t port, uint8_t *v);    /* 1 = handled */
int sb_port_out(uint16_t port, uint8_t v);    /* 1 = handled */
int sb_tick(uint8_t *mem);
extern int sb_present;                        /* 0 = no Sound Blaster in the machine */                    /* guest thread: run DMA; returns an interrupt vector to raise, or -1 */
#endif
