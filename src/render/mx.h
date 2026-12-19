/* Mode X renderer (see mx.c). */
#ifndef MX_H
#define MX_H

#include <stdint.h>
#include "cpu.h"            /* ROMDATA */

/* Display: Mode X narrowed to 256x240 (the NES picture; same timing as
   320x240). Lines in VRAM are 72 bytes (288 pixels) although 256 are
   shown, so a scrolling page can hold tiles just off-screen without them
   aliasing visible ones (pixels 288 apart share memory a line apart).

   VRAM (64 KB per plane): the status bar area at 0, shown below the VGA
   line-compare split; the tile cache (decoded tiles, 16 bytes each, drawn
   by latch copies); the sprite cache (decoded sprite rows, 48 bytes a
   sprite, drawn by masked latch copies); then two pages. A widescreen mode
   would show 320 pixels and fill the extra columns from Tile_Mem. */
#define MX_PITCH        72u         /* bytes per line in VRAM */
#define MX_STATUS       0u          /* the status bar area */
#define MX_STATUS_LINES 48u
#define MX_CACHE        (MX_STATUS_LINES * MX_PITCH)    /* 3456 */
#define MX_CACHE_TILES  512u
#define MX_SPRITES      (MX_CACHE + MX_CACHE_TILES * 16u)     /* 11648 */
#define MX_SPRITE_SLOTS 64u
#define MX_REGION       25408u      /* bytes per page: (65536 - 11648 - 3072) / 2, a multiple of 8 */
#define MX_PAGE(n)      (MX_SPRITES + MX_SPRITE_SLOTS * 48u + (unsigned) (n) * MX_REGION)
#define MX_BLACK        32          /* palette slot of black (cleared memory) */

/* CHR data: bank (1 KB, 0-127) as raw 2-bit pattern data. The PC tools
   point into the ROM; the DOS build loads banks into a cache. */
typedef const uint8_t ROMDATA *chrptr;
chrptr chr_bank(unsigned bank);
extern unsigned long chr_misses;        /* banks loaded: a pointer chr_bank gave stays valid while this is unchanged */
void chr_set_rom(const uint8_t *chr, unsigned long size);   /* PC tools: chr_pc.c */

/* What to show: CRTC start address, pel panning (0-3), and the line from
   which the status bar area (MX_STATUS) is shown (240: no split). */
struct mx_view {
    unsigned start;
    unsigned pan;
    int split;
};

/* Draw the frame frame_after_nmi() described into page pg (0 or 1),
   scrolling in hardware and drawing only what changed since that page was
   last drawn; fills in what to show. */
void mx_frame(int pg, struct mx_view *view);
/* The first version, for comparison: redraw the whole picture into page
   pg without scrolling. */
void mx_draw(int pg, struct mx_view *view);
/* Clear all of VRAM to black and forget what the pages hold */
void mx_reset(void);
/* Something else drew on page pg (and on the status area): draw it again
   next time (from the other page, if that one can be copied) */
void mx_forget(int pg);
/* The VGA palette for the game's palette: slots 0-31, slot 32 black,
   6-bit DAC values (99 bytes). Returns 1 if it changed since last time. */
int mx_dac(uint8_t *dac99);
/* For the last mx_frame: tiles drawn; 1 if the page was redrawn from
   scratch (new origin); 1 if it was copied from the other page instead */
extern unsigned mx_tiles_drawn, mx_rebased, mx_copied;
extern unsigned long mx_status_full[4];
extern unsigned long mx_cache_misses;      /* tiles decoded into the tile cache */
extern unsigned long mx_behind_runs;       /* sprite runs drawn behind the background */
extern unsigned long mx_sprites_kept;      /* sprites left on the page as they were drawn */
extern unsigned long mx_sprite_misses;     /* sprites decoded into the sprite cache */
/* Profiling (SMB3 -P): if set, mx_frame adds the clock ticks of its stages
   to mx_prof: 0 setup, 1 playfield tiles, 2 drawn over (clip, bands),
   3 status bar, 4 sprites */
extern unsigned long (*mx_clock)(void);
extern unsigned long mx_prof[8];          /* 5-7: parts of setup */

extern const uint8_t nes_rgb[64][3];      /* nespal.c */

#endif
