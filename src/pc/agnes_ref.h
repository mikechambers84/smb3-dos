/* Reference emulator access for the PC test tools (see agnes_ref.c). */
#ifndef AGNES_REF_H
#define AGNES_REF_H

#include <stdint.h>

struct agnes;

struct agnes *ref_make(const void *ines, unsigned long size);
void ref_set_buttons(struct agnes *a, uint8_t buttons);   /* A B s S U D L R = bits 0-7 */
int ref_step(struct agnes *a, int *new_frame);            /* one CPU instruction */
uint16_t ref_pc(const struct agnes *a);
uint8_t ref_sp(const struct agnes *a);
uint8_t ref_reg(const struct agnes *a, int r);            /* 0 A, 1 X, 2 Y, 3 S */
uint8_t ref_p(const struct agnes *a);                     /* status flags, as PHP pushes them (B clear) */
uint8_t *ref_ram(struct agnes *a);                        /* 2 KB */
uint8_t *ref_wram(struct agnes *a);                       /* 8 KB at $6000 */
int ref_pending(const struct agnes *a);                   /* interrupt to be taken next: 0, 1 NMI, 2 IRQ */
int ref_nmi_enabled(const struct agnes *a);               /* PPU control bit 7 */
uint8_t ref_mmc3(const struct agnes *a, int r);           /* R0-R7; 8 = bank select ($8000: mode bits 6-7, register 0-2) */
uint8_t *ref_vram(struct agnes *a);                       /* nametable RAM (first 2 KB used with MMC3 mirroring) */
uint8_t *ref_palette(struct agnes *a);                    /* 32 bytes, $3F10/14/18/1C stored at $3F00/04/08/0C */
int ref_bank(const struct agnes *a, int window);          /* PRG bank in $8000/$A000/$C000/$E000 (window 0-3) */
int ref_mirror(const struct agnes *a);                    /* 1 horizontal, 0 vertical (MMC3 $A000 bit 0) */
const uint8_t *ref_screen(const struct agnes *a);         /* 256x240 NES colour indices, last frame drawn */

#endif
