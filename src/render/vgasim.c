/* Simulated Mode X memory for the PC test tools (see vga.h). */
#include "vga.h"
#include "mx.h"
#include "hw_stub.h"

uint8_t vgasim_mem[4][65536];
uint8_t vgasim_mask = 15;

void vgasim_put(uint16_t a, uint8_t v)
{
    int p;
    for (p = 0; p < 4; p++)
        if (vgasim_mask & (1 << p))
            vgasim_mem[p][a] = v;
}

/* A byte moved in write mode 1: the latches carry the four planes from a
   to b, written to the planes the map mask enables */
void vgasim_latch_copy(uint16_t b, uint16_t a)
{
    int p;
    for (p = 0; p < 4; p++)
        if (vgasim_mask & (1 << p))
            vgasim_mem[p][b] = vgasim_mem[p][a];
}

void vgasim_picture(unsigned start, unsigned pan, int split, uint8_t *out)
{
    int x, y;
    for (y = 0; y < 240; y++)
        for (x = 0; x < 256; x++) {
            unsigned sx = y < split ? pan + x : (unsigned) x;
            unsigned line = y < split ? start + y * MX_PITCH : MX_STATUS + (y - split) * MX_PITCH;
            uint8_t v = vgasim_mem[sx & 3][(uint16_t) (line + (sx >> 2))];
            out[y * 256 + x] = (uint8_t) (v < 32 ? hw_palette[v] & 0x3F : 0x0F);
        }
}
