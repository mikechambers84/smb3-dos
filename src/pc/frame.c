/* The frame's picture state without emulating the PPU.
 *
 * The NES changes what it shows mid-frame with MMC3 scanline IRQs: SMB3's
 * IRQ handler switches to the status bar (scroll, CHR banks, sprites
 * hidden) and, in some modes, makes several splits (the 32-pixel
 * partition, the title screen, the bonus games). Instead of rewriting each
 * mode, the platform runs the game's own (translated) IRQ handler right
 * after the NMI, once per IRQ line, and records what it left in the PPU
 * registers and CHR banks as a band of lines. The renderer then draws each
 * band with its own state. The handler's only RAM effect, Raster_State,
 * changes as it does on the NES (reset by the NMI, advanced by each IRQ).
 * The APU state (apu.c) is stepped here too, after the sound engine's run
 * in the NMI.
 */
#include "cpu.h"
#include "hw_stub.h"
#include "frame.h"

extern uint8_t mmc3_irq_latch, mmc3_irq_enabled, mmc3_irq_reload;   /* cpu.c */

struct band frame_bands[FRAME_MAX_BANDS];
int frame_nbands;
int frame_irq_offset = 0;   /* added to the calibrated offsets (lockstep -O) */
int frame_in_irq;
int frame_rearm_offset = 0;     /* added to irq_rearm_delay() (lockstep -P) */

static void snap(struct band *b, int y0, uint16_t v)
{
    int i;
    b->y0 = y0;
    b->v = v;
    b->x = hw_x;
    b->ctrl = hw_ppu_ctrl;
    b->mask = hw_ppu_mask;
    b->chr_mode = (uint8_t) (mmc3_cmd >> 7);
    for (i = 0; i < 6; i++)
        b->chr[i] = mmc3_reg[i];
}

/* The line from which an IRQ's changes show, after the IRQ counter's value.
   The PPU address changes when the handler writes $2006, so this depends on
   how far into the handler that is: calibrated per raster mode
   (Raster_Effect, $0101) against agnes with lockstep -V. */
static int irq_line_offset(void)
{
    switch (RAM[0x101]) {
    case 0x20: return 1;        /* title screen and ending: IntIRQ_TitleEnding */
    default:   return 2;        /* status bar: IntIRQ_Vertical, IntIRQ_Standard */
    }
}

/* A re-armed IRQ (the handler reloads the counter for another split) fires
   this many lines later than the new counter value alone gives, depending
   on where in its run the handler reloads it. Calibrated against agnes:
   the 32-pixel partition (World 3-3's water line) and the spade game. */
static int irq_rearm_delay(void)
{
    switch (RAM[0x101]) {       /* Raster_Effect */
    case 0x60: return 0;        /* spade game: IntIRQ_SpadeGame */
    default:   return 4;        /* 32-pixel partition and the rest */
    }
}

void frame_after_nmi(void)
{
    int n = 1, line;

    /* the frame starts with v = t */
    snap(&frame_bands[0], 0, hw_t);
    frame_bands[0].keep_y = 0;
    /* the MMC3 counts lines only while the PPU is drawing */
    if (mmc3_irq_enabled && (hw_ppu_mask & 0x18)) {
        line = mmc3_irq_latch;          /* the line the IRQ fires on */
        while (line < 240 && n < FRAME_MAX_BANDS) {
            unsigned loads = hw_v_loads;
            int offset = irq_line_offset();
            mmc3_irq_reload = 0;
            frame_in_irq = 1;
            cpu_irq();
            frame_in_irq = 0;
            /* If the handler set an address ($2006), the vertical position
               comes from it; otherwise it carries on. From the next line the
               PPU takes the horizontal bits from t either way. */
            snap(&frame_bands[n], 0, (uint16_t) ((hw_v & 0x7BE0) | (hw_t & 0x041F)));
            frame_bands[n].keep_y = (uint8_t) (hw_v_loads == loads);
            /* only horizontal changes (no $2006): they show from the next line */
            frame_bands[n].y0 = line + (frame_bands[n].keep_y ? 1 : offset) + frame_irq_offset;
            n++;
            if (!mmc3_irq_enabled)
                break;
            line += mmc3_irq_latch + 1 + irq_rearm_delay() + frame_rearm_offset;   /* re-armed */
        }
    }
    frame_nbands = n;
    apu_frame();                        /* the sound state for this frame (apu.c) */
}
