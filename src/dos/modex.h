/* Mode X: 320x240, 256 colours, unchained (4 planes), 60 Hz.
 *
 * Works on any VGA with an 8086 or later. A VRAM address is a byte offset
 * into the A000 segment and selects the same byte in all four planes: one
 * address holds 4 horizontally adjacent pixels, pixel x in plane x & 3.
 */
#ifndef MODEX_H
#define MODEX_H

#define VGA_SEG       0xA000u
#define SC_INDEX      0x3C4
#define GC_INDEX      0x3CE
#define CRTC_INDEX    0x3D4
#define INPUT_STATUS  0x3DA
#define MAP_MASK      2

void modex_init(void);                      /* set the mode, clear all VRAM */
void modex_exit(void);                      /* back to 80x25 text */
void modex_planes(unsigned mask);           /* map mask: planes CPU writes go to */
void modex_pitch(unsigned bytes);           /* bytes per line (even), default 80 */
void modex_split_no_pan(void);              /* the area below the split line ignores pel panning */

#endif
