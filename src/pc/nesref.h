/* Reference renderer for the PC test tools (see nesref.c). */
#ifndef NESREF_H
#define NESREF_H

#include <stdint.h>

void nesref_set_chr(const uint8_t *chr, unsigned long size);   /* CHR ROM */
/* Draw the frame frame_after_nmi() described: 256x240 NES colour indices.
   sprite_limit: drop sprites past 8 on a line, as the NES (and agnes) do. */
void nesref_render(uint8_t *out, int sprite_limit);

#endif
