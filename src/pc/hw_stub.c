/* Stub NES hardware for the PC test programs (smb3pc, lockstep): no PPU
 * rendering and no sound. The PPU's memory (nametables and palette) is kept
 * as the game writes it through $2006/$2007, because the game reads some of
 * it back (the map reads attributes into Scroll_ColorStrip). The vblank flag
 * is set by the caller's platform_wait(); controller 1 is served from
 * hw_buttons. */
#include <stddef.h>
#include <string.h>
#include "cpu.h"
#include "hw_stub.h"

uint8_t hw_ppu_ctrl, hw_ppu_mask, hw_ppu_status, hw_buttons;
uint8_t hw_vram[0x800], hw_palette[32], hw_oam[256];
uint8_t hw_nt_dirty[0x100];         /* 1 bit per hw_vram byte written (the renderer clears it) */
uint8_t hw_nt_any;                  /* any of them set */
uint16_t hw_v, hw_t;                /* VRAM address and its latch (scroll: see hw_stub.h) */
uint8_t hw_x, hw_w;                 /* fine X scroll; $2005/$2006 write toggle */
unsigned hw_v_loads;                /* times $2006 loaded v */
unsigned hw_blank_writes;           /* $2001 writes that turned BG and sprites off */
unsigned long hw_ppu_writes, hw_apu_writes, hw_pad_reads, hw_pad_nonzero;

static uint8_t ppu_buffer;              /* $2007 read buffer */
uint8_t hw_oam_addr;                    /* $2003 */

uint8_t hw_pad_latch, hw_pad_shift, hw_pad_bit;

static uint8_t *vram_cell(uint16_t a)
{
    a &= 0x3FFF;
    if (a >= 0x3F00) {
        a &= 0x1F;
        if ((a & 0x13) == 0x10)
            a &= 0x0F;              /* sprite palette entry 0 = background entry */
        return &hw_palette[a];
    }
    if (a < 0x2000)
        return NULL;                /* CHR ROM: not stored */
    if (mmc3_mirror)                /* horizontal: $2000 = $2400, $2800 = $2C00 */
        return &hw_vram[((a >> 1) & 0x400) | (a & 0x3FF)];
    return &hw_vram[a & 0x7FF];     /* vertical: $2000 = $2800, $2400 = $2C00 */
}

uint8_t hw_r2002(void)
{
    uint8_t v = hw_ppu_status;
    hw_ppu_status &= 0x7F;
    hw_w = 0;
    return v;
}

uint8_t hw_r2007(void)
{
    uint8_t v, *c = vram_cell(hw_v);
    if ((hw_v & 0x3FFF) >= 0x3F00) {
        v = *c;
        c = vram_cell((uint16_t) (hw_v - 0x1000));
        ppu_buffer = c ? *c : 0;
    } else {
        v = ppu_buffer;
        ppu_buffer = c ? *c : 0;
    }
    hw_v += (hw_ppu_ctrl & 4) ? 32 : 1;
    return v;
}

uint8_t hw_read(uint16_t a)
{
    PROF_RT(PROF_HWREAD);
    if (a < 0x4000) {
        switch (a & 7) {
        case 2:
            return hw_r2002();
        case 7:
            return hw_r2007();
        }
        return 0;
    }
    if (a == 0x4016)                        /* controller 1, one bit per read */
        return HW_R4016();
    return 0;
}

void hw_w2005(uint8_t v)
{
    if (!hw_w) {
        hw_t = (uint16_t) ((hw_t & 0xFFE0) | (v >> 3));
        hw_x = v & 7;
    } else
        hw_t = (uint16_t) ((hw_t & 0x8C1F) | ((v & 7) << 12) | ((v & 0xF8) << 2));
    hw_w ^= 1;
}

void hw_w2006(uint8_t v)
{
    if (!hw_w)
        hw_t = (uint16_t) ((hw_t & 0x00FF) | ((v & 0x3F) << 8));
    else {
        hw_v = hw_t = (uint16_t) ((hw_t & 0xFF00) | v);
        hw_v_loads++;
    }
    hw_w ^= 1;
}

static const uint8_t bit8[8] = {1, 2, 4, 8, 16, 32, 64, 128};      /* 1 << n (a variable shift is slow on a 286) */

void hw_w2007(uint8_t v)
{
    uint16_t a = hw_v & 0x3FFF;
    hw_v += (hw_ppu_ctrl & 4) ? 32 : 1;
    if ((uint16_t) (a - 0x2000) < 0x1F00) {
        /* a nametable byte (as vram_cell, inline: the usual case) */
        unsigned i = mmc3_mirror ? (((a >> 1) & 0x400) | (a & 0x3FF)) : (a & 0x7FF);
        if (hw_vram[i] != v) {              /* (a write of the same value changes nothing on screen) */
            hw_vram[i] = v;
            hw_nt_dirty[i >> 3] |= bit8[i & 7];
            hw_nt_any = 1;
        }
    } else if (a >= 0x3F00)
        *vram_cell(a) = v;                  /* a palette entry */
}

void hw_dma(uint8_t v)                      /* sprite DMA from a RAM page */
{
    unsigned i;
    if (!hw_oam_addr)                       /* (as the game always does) */
        memcpy(hw_oam, &RAM[((unsigned) v << 8) & 0x7FF], 256);
    else
        for (i = 0; i < 256; i++)
            hw_oam[(uint8_t) (hw_oam_addr + i)] = RAM[((unsigned) v << 8 | i) & 0x7FF];
}

void hw_write(uint16_t a, uint8_t v)
{
    PROF_RT(PROF_HWWRITE);
    if (a < 0x4000) {
        switch (a & 7) {
        case 0: HW_W2000(v); break;
        case 1: HW_W2001(v); break;
        case 3: HW_W2003(v); break;
        case 4: HW_W2004(v); break;
        case 5: HW_W2005(v); break;
        case 6: HW_W2006(v); break;
        case 7: HW_W2007(v); break;
        default: HW_WPPU(v); break;
        }
    } else if (a == 0x4014)
        HW_W4014(v);
    else if (a == 0x4016)
        HW_W4016(v);                        /* strobe falling edge: latch buttons */
    else if (a < 0x4018)
        HW_WAPU(a, v);
}
