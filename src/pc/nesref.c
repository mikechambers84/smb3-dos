/* Reference renderer for the PC test tools: draws a frame from the PPU
 * memory the stub keeps (nametables, palette, sprite memory) and the bands
 * frame.c recorded (scroll, CHR banks per band), pixel by pixel, into a
 * 256x240 picture of NES colour indices. It defines what the DOS renderer
 * must show, and lockstep compares it with agnes's picture. Not for DOS:
 * the DOS renderer draws tiles with hardware scrolling. */
#include <string.h>
#include "cpu.h"
#include "hw_stub.h"
#include "frame.h"
#include "nesref.h"

static const uint8_t *chr_rom;
static unsigned chr_banks_1k;

void nesref_set_chr(const uint8_t *chr, unsigned long size)
{
    chr_rom = chr;
    chr_banks_1k = (unsigned) (size / 1024);
}

/* A CHR byte at pattern address a ($0000-$1FFF) under a band's MMC3 banks */
static uint8_t chr_byte(const struct band *b, unsigned a)
{
    unsigned slot = (a >> 10) & 7, bank;
    if (b->chr_mode)
        slot ^= 4;                          /* mode 1: 2 KB banks at $1000 */
    if (slot < 4)
        bank = (b->chr[slot >> 1] & 0xFE) | (slot & 1);
    else
        bank = b->chr[2 + (slot - 4)];
    return chr_rom[(bank % chr_banks_1k) * 1024u + (a & 0x3FF)];
}

static uint8_t nt_byte(unsigned a)          /* nametable byte, $2000-$2FFF */
{
    if (mmc3_mirror)
        return hw_vram[((a >> 1) & 0x400) | (a & 0x3FF)];
    return hw_vram[a & 0x7FF];
}

/* v advanced to the next line (fine Y, coarse Y, nametable Y) */
static uint16_t next_line(uint16_t v)
{
    if ((v & 0x7000) != 0x7000)
        return (uint16_t) (v + 0x1000);
    v &= 0x0FFF;
    if ((v & 0x03E0) == 29 << 5)
        return (uint16_t) ((v & ~0x03E0) ^ 0x0800);
    if ((v & 0x03E0) == 31 << 5)
        return (uint16_t) (v & ~0x03E0);
    return (uint16_t) (v + 0x20);
}

void nesref_render(uint8_t *out, int sprite_limit)
{
    int y, bi = 0;
    uint16_t v = frame_bands[0].v;

    for (y = 0; y < 240; y++) {
        const struct band *b;
        uint8_t bgpix[256], line[256];
        int x, tall, n, i;
        unsigned fine_y, bg_table;

        while (bi + 1 < frame_nbands && frame_bands[bi + 1].y0 <= y) {
            bi++;
            if (frame_bands[bi].keep_y)
                v = (uint16_t) ((v & 0x7BE0) | (frame_bands[bi].v & 0x041F));
            else
                v = frame_bands[bi].v;
        }
        b = &frame_bands[bi];
        fine_y = (v >> 12) & 7;
        bg_table = (b->ctrl & 0x10) ? 0x1000 : 0;

        /* background */
        for (x = 0; x < 256; x++) {
            unsigned px = (v & 0x1F) * 8 + b->x + x;           /* pixel across both nametables */
            unsigned ntx = ((v >> 10) & 1) ^ ((px >> 8) & 1);
            unsigned tx = (px >> 3) & 31, cy = (v >> 5) & 31;
            unsigned base = 0x2000 | ((v & 0x0800)) | (ntx << 10);
            unsigned tile = nt_byte(base | (cy << 5) | tx);
            unsigned attr = nt_byte(base | 0x3C0 | ((cy >> 2) << 3) | (tx >> 2));
            unsigned a = bg_table + tile * 16 + fine_y, bit = 7 - (px & 7);
            unsigned c = ((chr_byte(b, a) >> bit) & 1) | (((chr_byte(b, a + 8) >> bit) & 1) << 1);
            unsigned pal = (attr >> (((cy & 2) << 1) | (tx & 2))) & 3;
            if (!(b->mask & 0x08) || (x < 8 && !(b->mask & 0x02)))
                c = 0;
            bgpix[x] = (uint8_t) c;
            line[x] = (uint8_t) (c ? hw_palette[pal * 4 + c] : hw_palette[0]);
        }

        /* sprites: OAM order is priority; optionally the NES limit of 8 */
        tall = (b->ctrl & 0x20) != 0;
        if (b->mask & 0x10) {
            uint8_t done[256];
            memset(done, 0, sizeof done);
            for (i = 0, n = 0; i < 64; i++) {
                const uint8_t *s = &hw_oam[i * 4];
                int row = y - (s[0] + 1), h = tall ? 16 : 8;
                unsigned a, lo, hi;
                if (row < 0 || row >= h)
                    continue;
                if (sprite_limit && ++n > 8)
                    break;
                if (s[2] & 0x80)
                    row = h - 1 - row;
                if (tall)
                    a = ((s[1] & 1) ? 0x1000 : 0) + ((s[1] & 0xFE) + (row >> 3)) * 16 + (row & 7);
                else
                    a = ((b->ctrl & 0x08) ? 0x1000 : 0) + s[1] * 16 + row;
                lo = chr_byte(b, a);
                hi = chr_byte(b, a + 8);
                for (x = 0; x < 8; x++) {
                    int sx = s[3] + x, bit = (s[2] & 0x40) ? x : 7 - x;
                    unsigned c = ((lo >> bit) & 1) | (((hi >> bit) & 1) << 1);
                    if (sx > 255 || !c || done[sx] || (sx < 8 && !(b->mask & 0x04)))
                        continue;
                    done[sx] = 1;                   /* first sprite pixel wins, even behind BG */
                    if (!(s[2] & 0x20) || !bgpix[sx])
                        line[sx] = hw_palette[16 + (s[2] & 3) * 4 + c];
                }
            }
        }
        for (x = 0; x < 256; x++)
            out[y * 256 + x] = (uint8_t) (line[x] & 0x3F);
        v = next_line(v);
    }
}
