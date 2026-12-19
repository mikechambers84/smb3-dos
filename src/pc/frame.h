/* What the PPU shows in the coming frame, as bands of lines with their own
 * scroll and CHR banks (see frame.c). */
#ifndef FRAME_H
#define FRAME_H

#include <stdint.h>

#define FRAME_MAX_BANDS 9

struct band {
    int y0;                 /* first line of the band */
    uint16_t v;             /* PPU address at y0: scroll (see hw_stub.h) */
    uint8_t keep_y;         /* 1: the vertical position carries on from the band
                               before (the IRQ set no address), only the
                               horizontal bits of v apply */
    uint8_t x;              /* fine X scroll */
    uint8_t ctrl, mask;     /* $2000, $2001 */
    uint8_t chr_mode;       /* MMC3 $8000 bit 7 */
    uint8_t chr[6];         /* MMC3 R0-R5 */
};

extern struct band frame_bands[FRAME_MAX_BANDS];
extern int frame_nbands;

/* Call right after the NMI: records the frame's bands, running the game's
   IRQ handler at each MMC3 scanline IRQ (as the NES would mid-frame). */
void frame_after_nmi(void);

/* Added to the calibrated IRQ line offsets (for calibration: lockstep -O) */
extern int frame_irq_offset;
extern int frame_in_irq;            /* set while the IRQ handler runs */
extern int frame_rearm_offset;      /* calibration: added to the re-armed IRQ delay */

#endif
