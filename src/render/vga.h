/* Mode X access for the renderer: real VGA in the DOS build, a simulated
 * one (four 64 KB planes, vgasim.c) in the PC test tools, so the same
 * drawing code can be checked pixel for pixel on the PC.
 *
 * VGA_MASK(m): planes the next writes go to (sequencer map mask; the
 *              sequencer index must be 2, see VGA_BEGIN)
 * VGA_PUT(a, v): write v at address a in the masked planes
 * VGA_PUT2(a, v): v & 255 at a and v >> 8 at a + 1 (one 16-bit write)
 * VGA_GET(a, p): read plane p at address a
 */
#ifndef VGA_H
#define VGA_H

#include <stdint.h>

#if defined(__I86__) || defined(_M_I86)
#include <conio.h>
#include <i86.h>
extern unsigned char __far *vga_mem;          /* A000:0000 */
#define VGA_BEGIN()        outp(0x3C4, 2)
#define VGA_MASK(m)        outp(0x3C5, (m))
/* a constant segment, so the compiler need not reload a far pointer */
#define VGA_PUT(a, v)      (*(unsigned char __far *) MK_FP(0xA000, (unsigned) (a)) = (unsigned char) (v))
#define VGA_PUT2(a, v)     (*(unsigned short __far *) MK_FP(0xA000, (unsigned) (a)) = (unsigned short) (v))
#define VGA_GET(a, p)      (outpw(0x3CE, ((p) << 8) | 4), *(unsigned char __far *) MK_FP(0xA000, (unsigned) (a)))
#else
extern uint8_t vgasim_mem[4][65536];
extern uint8_t vgasim_mask;
void vgasim_put(uint16_t a, uint8_t v);
void vgasim_latch_copy(uint16_t b, uint16_t a);   /* write mode 1: a to b, in the masked planes */
#define VGA_BEGIN()        ((void) 0)
#define VGA_MASK(m)        (vgasim_mask = (uint8_t) (m))
#define VGA_PUT(a, v)      vgasim_put((uint16_t) (a), (uint8_t) (v))
#define VGA_PUT2(a, v)     (vgasim_put((uint16_t) (a), (uint8_t) (v)), vgasim_put((uint16_t) ((a) + 1), (uint8_t) ((v) >> 8)))
#define VGA_GET(a, p)      (vgasim_mem[p][(uint16_t) (a)])
/* The picture the VGA shows, as 256x240 NES colour indices (through the
   palette slots the renderer stored): from 'start' with pel panning 'pan'
   down to line 'split', then from the status area (address 0). */
void vgasim_picture(unsigned start, unsigned pan, int split, uint8_t *out);
#endif

#endif
