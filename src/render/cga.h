/* CGA renderer (see cga.c): the game in 320x200, 4 colours. */
#ifndef CGA_H
#define CGA_H

#include <stdint.h>
#include "mx.h"                 /* chrptr, chr_bank, nes_rgb */

#if defined(__I86__) || defined(_M_I86)
#define CGA_FAR __far           /* (the renderer's buffers: not in the near data) */
#else
#define CGA_FAR
#endif

/* The picture: 256 pixels of each line, from CGA_X0 bytes in (32
   pixels); the playfield's NES lines 24-191 on lines 0-167, then 32 lines
   of the status bar (from 4 lines below its split) */
#define CGA_W       64          /* bytes of a line's picture (4 pixels a byte) */
#define CGA_LINES   200
#define CGA_X0      8
#define CGA_PF      168         /* playfield lines shown */
#define CGA_PF_TOP  24          /* the NES line shown first */

/* The CGA's 4 colours: pixel value 0 black, then 2, 1, 3 from the darkest
   (the front end's palettes: by default 1 cyan, 2 red, 3 white) */

/* Start: the colour tables; everything to be drawn and written */
void cga_reset(void);

/* Draw the frame frame_after_nmi() described: the background (again where
   it changed), the sprites over it, and write the bytes that differ from
   what the card shows. */
void cga_frame(void);

/* Something else drew on lines y0..y1-1 (the cheat menu): write them
   whole next time */
void cga_forget(int y0, int y1);

/* What the card shows (the renderer's copy): line y's 64 bytes */
const uint8_t CGA_FAR *cga_line(int y);

/* The NES line shown on picture line y */
extern uint8_t cga_nes_line[CGA_LINES];

/* Statistics: bytes written to the card, background lines composed
   whole, frames whose playfield strip was composed whole, tiles decoded,
   tile cells composed in the strip (new columns, cells changed) */
extern unsigned long cga_bytes, cga_bglines, cga_bgframes, cga_misses, cga_cells;
/* Counts for the profile: copies of strip lines derived, sprite rows
   drawn, cells recomposed for nametable bytes written and for CHR banks
   or palettes changed, other lines composed, other lines' tiles looked
   at after a bank switch, strip lines composed, strip column rows */
extern unsigned long cga_stat[8];

/* DOS: the time (PIT clocks) of the parts of cga_frame, when cga_prof_on:
   0 palette, bands, camera; 1 the strip (5 its window moving, 6 cells
   written, 7 CHR banks and palettes changed); 2 the other lines; 3 the
   sprites' lines; 4 the lines put together and written */
#define CGA_PROF_N 12              /* (and within 4: 10 the comparing and writing) */
#if defined(__I86__) || defined(_M_I86)
extern unsigned long cga_prof[CGA_PROF_N];
extern int cga_prof_on;
#endif

/* Write a byte to the card at offset a (B800:a on DOS; the PC tools keep
   a copy, cgasim_mem) */
#if defined(__I86__) || defined(_M_I86)
#include <i86.h>
#define CGA_PUT(a, v) (*(unsigned char __far *) MK_FP(0xB800, (unsigned) (a)) = (unsigned char) (v))
#else
extern uint8_t cgasim_mem[0x4000];
#define CGA_PUT(a, v) (cgasim_mem[(unsigned) (a) & 0x3FFF] = (uint8_t) (v))
/* The PC tools: the NES colour of each pixel drawn (before the CGA's
   colours), to compare with the reference renderer */
extern uint8_t cga_nes[CGA_LINES][256];
#endif

/* After cga_frame, a check: every line composed whole from the PPU state
   (the PC tools: filling cga_nes); the number of lines whose bytes differ
   from what cga_frame left the card showing (DOS: or from the card) */
int cga_check_frame(void);

#endif
