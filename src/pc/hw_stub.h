/* Stub NES hardware shared by the PC test programs (see hw_stub.c). */
#ifndef HW_STUB_H
#define HW_STUB_H

#include "apu.h"

#include <stdint.h>

extern uint8_t hw_ppu_ctrl;         /* last $2000 write */
extern uint8_t hw_ppu_mask;         /* last $2001 write */
extern uint8_t hw_ppu_status;       /* bit 7: vblank flag, cleared by reading $2002 */
extern uint8_t hw_buttons;          /* controller 1, latched at the strobe; A B s S U D L R = bits 0-7 */
extern uint8_t hw_vram[0x800];      /* nametable RAM, laid out as the MMC3 mirroring maps it */
extern uint8_t hw_palette[32];      /* $3F10/14/18/1C stored at $3F00/04/08/0C */
extern uint8_t hw_oam[256];         /* sprite memory, from the $4014 DMA */
extern uint8_t hw_nt_dirty[0x100];  /* 1 bit per hw_vram byte written since the renderer last looked */
extern uint8_t hw_nt_any;           /* 1 if any bit of hw_nt_dirty is set */
/* Scroll, as the PPU keeps it: t is the address latch (yyy NN YYYYY XXXXX:
   fine Y, nametable, coarse Y, coarse X), v the current address, x the
   fine X scroll, w the $2005/$2006 write toggle. */
extern uint16_t hw_v, hw_t;
extern uint8_t hw_x, hw_w;
extern unsigned hw_v_loads;         /* times a second $2006 write loaded v */
extern unsigned hw_blank_writes;    /* $2001 writes with BG and sprites off */
extern unsigned long hw_ppu_writes, hw_apu_writes, hw_pad_reads, hw_pad_nonzero;

/* The access counts (hw_blank_writes, hw_ppu_writes, hw_apu_writes,
   hw_pad_reads, hw_pad_nonzero) are for the test tools' reports; the game
   (SMB3.EXE, built with -dHW_NO_COUNTS) leaves them out, which saves code */
#ifdef HW_NO_COUNTS
#define HW_COUNT(c)         ((void) 0)
#define HW_COUNT_ADD(c, n)  ((void) 0)
#else
#define HW_COUNT(c)         ((void) (c)++)
#define HW_COUNT_ADD(c, n)  ((void) ((c) += (n)))
#endif

/* Register accesses at addresses known when the game was translated:
   tools/xlat/gen_c.py emits these instead of hw_read/hw_write (which do
   the same for any address): the short ones inline, the others straight
   to their function. */
extern uint8_t hw_oam_addr, hw_pad_latch, hw_pad_shift, hw_pad_bit;
uint8_t hw_r2002(void);
uint8_t hw_r2007(void);
void hw_w2005(uint8_t v);
void hw_w2006(uint8_t v);
void hw_w2007(uint8_t v);
void hw_dma(uint8_t page);
#define HW_W2000(v) do { HW_COUNT(hw_ppu_writes); hw_ppu_ctrl = (v); \
                         hw_t = (uint16_t) ((hw_t & 0xF3FF) | ((hw_ppu_ctrl & 3) << 10)); } while (0)
#define HW_W2001(v) do { HW_COUNT(hw_ppu_writes); hw_ppu_mask = (v); \
                         if (!(hw_ppu_mask & 0x18)) HW_COUNT(hw_blank_writes); } while (0)
#define HW_W2003(v) do { HW_COUNT(hw_ppu_writes); hw_oam_addr = (v); } while (0)
#define HW_W2004(v) do { HW_COUNT(hw_ppu_writes); hw_oam[hw_oam_addr++] = (v); } while (0)
#define HW_W2005(v) (HW_COUNT(hw_ppu_writes), hw_w2005(v))
#define HW_W2006(v) (HW_COUNT(hw_ppu_writes), hw_w2006(v))
#define HW_W2007(v) (HW_COUNT(hw_ppu_writes), hw_w2007(v))
#define HW_WPPU(v)  HW_COUNT(hw_ppu_writes)             /* $2002: read only */
#define HW_W4014(v) hw_dma(v)
#define HW_W4016(v) do { uint8_t s_ = (v); if (hw_pad_latch && !(s_ & 1)) hw_pad_shift = hw_buttons; \
                         hw_pad_latch = s_ & 1; } while (0)
#define HW_WAPU(a, v) (HW_COUNT(hw_apu_writes), apu_write((a), (v)))     /* the sound registers (apu.c) */
#define HW_R2002()  hw_r2002()
#define HW_R2007()  hw_r2007()
#define HW_R4016()  (HW_COUNT(hw_pad_reads), hw_pad_bit = hw_pad_shift & 1, \
                     HW_COUNT_ADD(hw_pad_nonzero, hw_pad_bit), \
                     hw_pad_shift = (uint8_t) ((hw_pad_shift >> 1) | 0x80), hw_pad_bit)
#define HW_RNONE()  0                                   /* registers that read as 0 here */

#endif
