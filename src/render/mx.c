/* Mode X renderer.
 *
 * Draws the frame's bands (frame.c) from the PPU memory the stub keeps
 * (nametables, palette, sprite memory) by tiles, never per pixel of the
 * whole screen. Pixel values are palette slots: background pal*4+colour (0
 * for the backdrop), sprites 16+pal*4+colour, so the VGA palette follows
 * the game's palette (mx_dac) and colour changes cost nothing.
 *
 * mx_frame scrolls in hardware. The first band (the playfield) is drawn
 * into a page as a sliding window over an unwrapped "world" (the NES scroll
 * position followed across nametable wraps): the display start address
 * moves with the camera, and only tiles that scroll in, whose nametable
 * bytes or attributes were written, or whose CHR bank changed are drawn.
 * The last band (the status bar) lives at VRAM address 0 and shows through
 * the VGA line-compare split; it is redrawn only when it changes. Whatever
 * is drawn over the playfield in screen space (sprites, the clipped left
 * 8 pixels, bands between the first and the status bar) is noted, and that
 * page redraws the tiles under it the next time it is drawn. A page is
 * redrawn from scratch (rebased) only when the camera leaves its region.
 *
 * mx_draw is the first version: the whole picture each frame, no scrolling.
 *
 * The same code draws into real VGA memory on DOS and into simulated planes
 * on the PC (vga.h), where lockstep -X compares it with nesref.
 */
#include <string.h>
#include "cpu.h"
#include "hw_stub.h"
#include "frame.h"
#include "vga.h"
#include "mx.h"

unsigned mx_tiles_drawn, mx_rebased, mx_copied;
unsigned long mx_status_full[4];    /* full status redraws: first, area written, band changed, other */
unsigned long (*mx_clock)(void);
unsigned long mx_prof[8];
static unsigned long prof_last;

static void prof(int stage)
{
    if (mx_clock) {
        unsigned long now = mx_clock();
        if (stage >= 0)
            mx_prof[stage] += now - prof_last;
        prof_last = now;
    }
}

/* Functions called per tile: near calls in the 16-bit build (this file's
   code is one resident segment) */
#if defined(__I86__) || defined(_M_I86)
#define HOT __near
#else
#define HOT
#endif

static void HOT cached_tile(unsigned dst, unsigned key);
static void ck_flush(void);
static void ck_forget(void);
static void sc_forget(void);

/* The tile cache (see "the tile cache" below) */
#define CK_SETS  (MX_CACHE_TILES / 4)
#define CK_LIST  128
#define CK_EMPTY 0xFFFFu
static uint16_t ck_key[MX_CACHE_TILES];     /* bank << 8 | tile << 2 | palette, or CK_EMPTY */
static uint16_t ck_batch[MX_CACHE_TILES];   /* ck_batchno when last queued */
static uint8_t ck_next[CK_SETS];            /* the way of a set replaced next (round robin) */
static uint16_t ck_batchno = 1;
static uint16_t ck_list[CK_LIST][2];        /* queued copies: slot address, destination */
static unsigned ck_n;

/* Draw the tile with cache key 'key' (CK_KEY) at VRAM address dst, its
   first pixel in plane 0: a cached tile is queued here, inline; a tile not
   cached yet goes to cached_tile */
#define CACHED_TILE(dst, key) do { \
        unsigned k_ = (key), w_ = ((k_ ^ (k_ >> 7)) & (CK_SETS - 1)) * 4; \
        if (ck_key[w_] == k_ || ck_key[++w_] == k_ || ck_key[++w_] == k_ || ck_key[++w_] == k_) { \
            ck_batch[w_] = ck_batchno; \
            ck_list[ck_n][0] = (uint16_t) (MX_CACHE + w_ * 16); \
            ck_list[ck_n][1] = (uint16_t) (dst); \
            mx_tiles_drawn++; \
            if (++ck_n == CK_LIST) \
                ck_flush(); \
        } else \
            cached_tile((dst), k_); \
    } while (0)

/* A run of consecutive nametable cells in one row, drawn from the tile
   cache by cells() (on DOS mx_cells in mxa.asm, which reads this layout:
   24 bytes): a cell is drawn if tchg[its tile number] or its redo byte is
   nonzero; its cached tile is latch-copied at once, in write mode 1, which
   the caller sets around its runs (latch_on, latch_off). cells() stops at
   a tile not cached yet (returns 1 with the fields at that cell and its
   key in 'key'); run_cells decodes it and carries on. */
struct cell_run {
    const uint8_t *nt;          /* the cells' nametable bytes (hw_vram) */
    const uint8_t *rd;          /* their redo bytes */
    const uint8_t *tchg;        /* 256 bytes: tile numbers whose CHR bank's pixels changed; NULL: none */
    unsigned n;                 /* cells */
    const uint8_t *arow;        /* the attribute bytes of their row of 4x4-cell blocks */
    unsigned shrow;             /* 0 or 4: the attribute bits' row half */
    unsigned cx;                /* nametable column of the first cell */
    const uint8_t *bankt;       /* 4 bytes: the CHR bank of each 1 KB slot of the background table */
    unsigned dst;               /* VRAM address of the first cell (+2 a cell) */
    const uint16_t *keys;       /* ck_key */
    unsigned key;               /* out: the key of the cell not cached */
    unsigned drawn;             /* cells drawn */
};
static uint8_t tzero[256];      /* no tile number changed */
static const uint8_t ones[33] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                                 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};    /* every cell */

#if defined(__I86__) || defined(_M_I86)
#define latch_on()  (outpw(0x3CE, 0x4105), outpw(0x3C4, 0x0F02))    /* write mode 1, all planes */
#define latch_off() outpw(0x3CE, 0x4005)                            /* write mode 0 */
#else
#define latch_on()  VGA_MASK(15)
#define latch_off() VGA_MASK(15)
#endif

#if defined(__I86__) || defined(_M_I86)
typedef char cell_run_layout[sizeof(struct cell_run) == 24 ? 1 : -1];
unsigned mx_cells(struct cell_run *cr);
#pragma aux mx_cells "*" parm [bx] value [ax] modify [ax bx cx dx si di es];
#define cells mx_cells
#else
static unsigned cells(struct cell_run *cr)
{
    VGA_MASK(15);
    for (; cr->n; cr->n--, cr->nt++, cr->rd++, cr->cx++, cr->dst += 2) {
        unsigned t = *cr->nt, key, w, r;
        if (!((cr->tchg ? cr->tchg[t] : 0) | *cr->rd))
            continue;
        key = (unsigned) cr->bankt[t >> 6] << 8 | (t & 63) << 2 |
              ((cr->arow[cr->cx >> 2] >> (cr->shrow | (cr->cx & 2))) & 3);
        w = ((key ^ (key >> 7)) & (CK_SETS - 1)) * 4;
        if (cr->keys[w] != key && cr->keys[++w] != key && cr->keys[++w] != key && cr->keys[++w] != key) {
            cr->key = key;
            return 1;
        }
        for (r = 0; r < 8; r++) {
            vgasim_latch_copy((uint16_t) (cr->dst + r * MX_PITCH), (uint16_t) (MX_CACHE + w * 16 + r * 2));
            vgasim_latch_copy((uint16_t) (cr->dst + r * MX_PITCH + 1), (uint16_t) (MX_CACHE + w * 16 + r * 2 + 1));
        }
        cr->drawn++;
    }
    VGA_MASK(15);
    return 0;
}
#endif

/* n cells from hw_vram index ni (one nametable row) at VRAM address dst.
   Write mode 1 must be on (latch_on) and nothing queued (ck_flush). */
static void run_cells(unsigned ni, unsigned n, unsigned dst, const uint8_t *rd, const uint8_t *tchg,
                      const uint8_t *bankt)
{
    struct cell_run cr;
    cr.nt = &hw_vram[ni];
    cr.rd = rd;
    cr.tchg = tchg;
    cr.n = n;
    cr.arow = &hw_vram[(ni & 0x400) | 0x3C0 | ((ni >> 4) & 0x38)];
    cr.shrow = (ni >> 4) & 4;
    cr.cx = ni & 31;
    cr.bankt = bankt;
    cr.dst = dst;
    cr.keys = ck_key;
    cr.drawn = 0;
    while (cr.n && cells(&cr)) {
        latch_off();
        cached_tile(cr.dst, cr.key);    /* decoded into the cache */
        ck_flush();
        latch_on();
        cr.n--;
        cr.nt++;
        cr.rd++;
        cr.cx++;
        cr.dst += 2;
    }
    mx_tiles_drawn += cr.drawn;
}

/* Pattern decoding: the 8 pixels of a pattern byte (pixel 0 = bit 7), as
   colour bit 0 (lo_bits) and bit 1 (hi_bits), so a pixel is two lookups
   and an OR instead of variable shifts (slow on an 8086 or 286) */
#if defined(__I86__) || defined(_M_I86)
#define BITS_FAR __far
#else
#define BITS_FAR
#endif
/* (hi_bits is far data: near data was nearly full, and the C library's
   near heap after it holds the argument strings and the stdio buffers;
   with 384 bytes left the program stopped at start, exit code 1 and no
   output, when its command line was long. One table out leaves about
   2.4 KB. Each 2 KB moved out took 2 KB from the overlay area.) */
static uint8_t lo_bits[256][8];             /* (read through far pointers, as hi_bits) */
static uint8_t BITS_FAR hi_bits[256][8];
static uint8_t rev_bits[256];               /* a byte's bits reversed (sprites flipped horizontally) */
static int bits_ready;

static void init_bits(void)
{
    int b, k;
    if (bits_ready)
        return;
    for (b = 0; b < 256; b++)
        for (k = 0; k < 8; k++) {
            lo_bits[b][k] = (uint8_t) ((b >> (7 - k)) & 1);
            hi_bits[b][k] = (uint8_t) (((b >> (7 - k)) & 1) << 1);
            if (b & (1 << k))
                rev_bits[b] |= (uint8_t) (0x80 >> k);
        }
    bits_ready = 1;
    ck_forget();
    sc_forget();
}

/* ---- PPU memory --------------------------------------------------------- */

/* The 1 KB CHR bank a band maps at pattern address a (MMC3, both modes) */
static unsigned chr_for(const struct band *b, unsigned a)
{
    unsigned slot = (a >> 10) & 7;
    if (b->chr_mode)
        slot ^= 4;
    if (slot < 4)
        return (b->chr[slot >> 1] & 0xFE) | (slot & 1);
    return b->chr[2 + (slot - 4)];
}

static chrptr pattern(const struct band *b, unsigned a)    /* 16 bytes of a tile */
{
    return chr_bank(chr_for(b, a)) + (a & 0x3F0);
}

static unsigned nt_index(unsigned a)        /* nametable address -> hw_vram index */
{
    if (mmc3_mirror)
        return ((a >> 1) & 0x400) | (a & 0x3FF);
    return a & 0x7FF;
}

/* Inline, for the per-tile loops: nt_index; the address of a nametable
   cell's attribute byte; the palette base (0, 4, 8, 12) of the cell at
   hw_vram index ni (its attribute byte is in the same nametable) */
#define NT_INDEX(a)  (mmc3_mirror ? ((((a) >> 1) & 0x400) | ((a) & 0x3FF)) : ((a) & 0x7FF))
#define ATTR_ADDR(a) (0x23C0 | ((a) & 0x0C00) | ((((a) >> 7) & 7) << 3) | (((a) & 31) >> 2))
static const uint8_t bit8[8] = {1, 2, 4, 8, 16, 32, 64, 128};      /* 1 << n (a variable shift is slow on a 286) */
#define NI_PAL4(ni)  (((hw_vram[((ni) & 0x400) | 0x3C0 | (((ni) >> 4) & 0x38) | (((ni) >> 2) & 7)] \
                        >> ((((ni) >> 4) & 4) | ((ni) & 2))) & 3) << 2)
/* Tile cache key (see cached_tile) of pattern address pa with palette base
   pal4, bank_of[] holding the CHR bank of each 1 KB slot */
#define CK_KEY(bank_of, pa, pal4) \
    ((unsigned) (bank_of)[((pa) >> 10) & 7] << 8 | (((pa) >> 2) & 0xFC) | ((pal4) >> 2))

/* Which of the 64 tiles of 1 KB CHR banks a and b differ (out[t] = 1). A
   CHR bank animation changes few tiles' pixels (the map's bushes and
   water, the ? blocks and coins); the others need not be drawn again. The
   last pairs looked at are remembered (an animation cycles through a few
   banks). */
#if defined(__I86__) || defined(_M_I86)
#define chr_memcmp _fmemcmp
#else
#define chr_memcmp memcmp
#endif
static struct { uint8_t a, b, ok, m[8]; } td_cache[8];
static unsigned td_next;
static void tile_diff(unsigned a, unsigned b, uint8_t *out)
{
    unsigned i, t;
    for (i = 0; i < 8; i++)
        if (td_cache[i].ok && td_cache[i].a == a && td_cache[i].b == b)
            break;
    if (i == 8) {
        chrptr pa = chr_bank(a), pb = chr_bank(b);      /* (b's load cannot evict a: a was just used) */
        i = td_next;
        td_next = (td_next + 1) & 7;
        memset(td_cache[i].m, 0, sizeof td_cache[i].m);
        for (t = 0; t < 64; t++)
            if (chr_memcmp(pa + t * 16, pb + t * 16, 16))
                td_cache[i].m[t >> 3] |= (uint8_t) (1 << (t & 7));
        td_cache[i].a = (uint8_t) a;
        td_cache[i].b = (uint8_t) b;
        td_cache[i].ok = 1;
    }
    for (t = 0; t < 8; t++, out += 8) {
        /* (shifts by 1: a variable shift is slow on an 8086 or 286) */
        unsigned m = td_cache[i].m[t];
        out[0] = (uint8_t) (m & 1); m >>= 1;
        out[1] = (uint8_t) (m & 1); m >>= 1;
        out[2] = (uint8_t) (m & 1); m >>= 1;
        out[3] = (uint8_t) (m & 1); m >>= 1;
        out[4] = (uint8_t) (m & 1); m >>= 1;
        out[5] = (uint8_t) (m & 1); m >>= 1;
        out[6] = (uint8_t) (m & 1); m >>= 1;
        out[7] = (uint8_t) m;
    }
}

static void banks_of(const struct band *b, unsigned *bank_of)
{
    /* (chr_for for each slot, in one loop) */
    unsigned i, x = b->chr_mode ? 4 : 0;
    for (i = 0; i < 8; i++) {
        unsigned slot = i ^ x;
        bank_of[i] = slot < 4 ? (unsigned) ((b->chr[slot >> 1] & 0xFE) | (slot & 1)) : b->chr[slot - 2];
    }
}

static uint16_t next_line(uint16_t v)       /* as the PPU steps v each line */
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

/* v after n lines, a tile row at a time */
static uint16_t advance(uint16_t v, int n)
{
    while (n > 0) {
        unsigned fy = (v >> 12) & 7, cy = (v >> 5) & 31;
        if ((int) fy + n < 8)
            return (uint16_t) (v + n * 0x1000);
        n -= 8 - (int) fy;
        v &= 0x0FFF;                        /* fine Y 0, then the next row */
        if (cy == 29)
            v = (uint16_t) ((v & ~0x03E0) ^ 0x0800);
        else if (cy == 31)
            v &= ~0x03E0;
        else
            v += 0x20;
    }
    return v;
}

/* The PPU address at the first line of each band */
static void band_starts(uint16_t *vs)
{
    int bi, y = 0;
    uint16_t v = frame_bands[0].v;
    vs[0] = v;
    for (bi = 1; bi < frame_nbands; bi++) {
        const struct band *b = &frame_bands[bi];
        int y0 = b->y0 < 240 ? b->y0 : 240;
        if (y0 > y) {
            v = advance(v, y0 - y);
            y = y0;
        }
        v = b->keep_y ? (uint16_t) ((v & 0x7BE0) | (b->v & 0x041F)) : b->v;
        vs[bi] = v;
    }
}

/* ---- drawing in screen space ------------------------------------------------
   Picture pixel (x, y) is at VRAM address base + y * MX_PITCH + ((xofs + x)
   >> 2), plane (xofs + x) & 3: base and xofs are a page's start address and
   pel panning, or the status area's origin. */

/* Pixels x0..x1-1 of lines y0..y1-1 set to c: four pixels a byte, the
   partial bytes at the ends with only their planes enabled */
static void fill(unsigned base, unsigned xofs, int x0, int x1, int y0, int y1, uint8_t c)
{
    unsigned s0, s1, b0, b1, a, m0, m1;
    int y;
    if (x1 <= x0 || y1 <= y0)
        return;
    s0 = xofs + (unsigned) x0;                  /* first and last pixel */
    s1 = xofs + (unsigned) x1 - 1;
    b0 = s0 >> 2;
    b1 = s1 >> 2;
    base += (unsigned) y0 * MX_PITCH;
    m0 = (0xFu << (s0 & 3)) & 0xF;              /* planes of the first byte */
    m1 = 0xFu >> (3 - (s1 & 3));                /* of the last */
    if (b0 == b1)
        m0 &= m1;
    if (m0 != 15) {
        VGA_MASK(m0);
        for (y = y0, a = base + b0; y < y1; y++, a += MX_PITCH)
            VGA_PUT(a, c);
        if (b0 == b1)
            return;
        b0++;
    }
    if (m1 != 15) {
        VGA_MASK(m1);
        for (y = y0, a = base + b1; y < y1; y++, a += MX_PITCH)
            VGA_PUT(a, c);
        b1--;
    }
    if (b0 <= b1) {
        VGA_MASK(15);
#if defined(__I86__) || defined(_M_I86)
        if (b1 - b0 < 4) {
            /* a few bytes a line (the left strip: one or two): written
               here, not by a call a line */
            uint8_t __far *q = (uint8_t __far *) MK_FP(0xA000, base + b0);
            unsigned w = b1 - b0 + 1, b;
            for (y = y0; y < y1; y++, q += MX_PITCH)
                for (b = 0; b < w; b++)
                    q[b] = c;
        } else
            for (y = y0, a = base + b0; y < y1; y++, a += MX_PITCH)
                _fmemset(MK_FP(0xA000, a), c, b1 - b0 + 1);
#else
        for (y = y0, a = base + b0; y < y1; y++, a += MX_PITCH) {
            unsigned b;
            for (b = 0; b <= b1 - b0; b++)
                VGA_PUT(a + b, c);
        }
#endif
    }
}

/* Rows r0..r1-1 of a background tile at picture x sx, from line y; pixels
   left of xmin or right of 255 are not drawn. */
static void bg_tile(unsigned base, unsigned xofs, int sx, int y, chrptr p, int r0, int r1, unsigned pal, int xmin)
{
    int plane;
    for (plane = 0; plane < 4; plane++) {
        int k = (plane - (int) (xofs + sx)) & 3;
        VGA_MASK(1 << plane);
        for (; k < 8; k += 4) {
            int x = sx + k, r;
            unsigned a;
            if (x < xmin || x > 255)
                continue;
            a = base + y * MX_PITCH + ((xofs + x) >> 2);
            for (r = r0; r < r1; r++, a += MX_PITCH) {
                unsigned c = lo_bits[p[r]][k] | hi_bits[p[r + 8]][k];
                VGA_PUT(a, c ? pal | c : 0);
            }
        }
    }
}

/* Background of lines y0..y1-1 of band b, starting at PPU address v, the
   tiles that cover columns xa..xb-1 */
static void band_bg_cols(unsigned base, unsigned xofs, const struct band *b, uint16_t v, int y0, int y1,
                         int xa, int xb)
{
    unsigned table = (b->ctrl & 0x10) ? 0x1000 : 0, bank_of[8];
    int xmin = (b->mask & 0x02) ? 0 : 8, y = y0, i;
    uint8_t bankt[4];

    banks_of(b, bank_of);
    for (i = 0; i < 4; i++)
        bankt[i] = (uint8_t) bank_of[(table >> 10) + i];
    if (!(b->mask & 0x08) || xmin) {
        int f1 = (b->mask & 0x08) ? 8 : 256;
        if (f1 > xb)
            f1 = xb;
        if (f1 > xa)
            fill(base, xofs, xa, f1, y0, y1, 0);
    }
    while (y < y1) {
        unsigned fine = (v >> 12) & 7, cy = (v >> 5) & 31;
        unsigned px0 = (v & 0x1F) * 8 + b->x;           /* first pixel, across both nametables */
        int n = 8 - (int) fine, k, whole;
        unsigned rowbase = base + y * MX_PITCH;
        if (n > y1 - y)
            n = y1 - y;
        /* whole tiles in plane-0 alignment come from the tile cache: cells
           ka..kb-1, as runs within a nametable */
        whole = fine == 0 && n == 8 && !((xofs - (px0 & 7)) & 3);
        if (b->mask & 0x08) {
            int f = (int) (px0 & 7), lo = xmin > xa ? xmin : xa, hi = xb < 256 ? xb : 256, ka = 33, kb = 0;
            if (whole) {
                ka = (lo + f + 7) >> 3;
                kb = hi - 8 + f >= 0 ? ((hi - 8 + f) >> 3) + 1 : 0;
            }
            for (k = 0; k <= 32; k++) {
                unsigned px = (px0 & ~7u) + k * 8;
                unsigned ntx = ((v >> 10) & 1) ^ ((px >> 8) & 1), tx = (px >> 3) & 31;
                unsigned a = 0x2000 | (v & 0x0800) | (ntx << 10) | (cy << 5) | tx, ni, pa, pal4;
                int sx = k * 8 - f;
                if (sx + 8 <= xa || sx >= xb)
                    continue;
                ni = NT_INDEX(a);
                if (k >= ka && k < kb) {
                    unsigned len = (unsigned) (kb - k);
                    if (len > 32 - tx)
                        len = 32 - tx;
                    ck_flush();
                    latch_on();
                    run_cells(ni, len, rowbase + ((xofs + (unsigned) sx) >> 2), ones, tzero, bankt);
                    latch_off();
                    k += (int) len - 1;
                    continue;
                }
                pa = table + hw_vram[ni] * 16;
                pal4 = NI_PAL4(ni);
                {
                    bg_tile(base, xofs, sx, y, chr_bank(bank_of[(pa >> 10) & 7]) + (pa & 0x3F0), (int) fine,
                            (int) fine + n, pal4, xmin);
                    mx_tiles_drawn++;
                }
            }
        }
        y += n;
        while (n--)
            v = next_line(v);
    }
    ck_flush();
}

/* Background of lines y0..y1-1 of band b, all 256 columns */
static void band_bg(unsigned base, unsigned xofs, const struct band *b, uint16_t v, int y0, int y1)
{
    band_bg_cols(base, xofs, b, v, y0, y1, 0, 256);
}

uint8_t line_band[240];                    /* band of each line, for sprites (and mx_sprites, mxa.asm) */

static void set_line_bands(void)
{
    static int last_n = -1;
    static int last_y0[FRAME_MAX_BANDS];
    int i, y = 0;
    if (frame_nbands == last_n) {
        for (i = 1; i < frame_nbands && frame_bands[i].y0 == last_y0[i]; i++)
            ;
        if (i == frame_nbands)
            return;                     /* (as last frame) */
    }
    last_n = frame_nbands;
    for (i = 1; i < frame_nbands; i++)
        last_y0[i] = frame_bands[i].y0;
    for (i = 0; i < frame_nbands && y < 240; i++) {
        int y1 = i + 1 < frame_nbands ? frame_bands[i + 1].y0 : 240;
        if (y1 > 240)
            y1 = 240;
        if (y1 > y) {
            memset(line_band + y, i, (size_t) (y1 - y));
            y = y1;
        }
    }
}

#define band_at(y) (&frame_bands[line_band[y]])

/* Sprites, as the NES resolves them: in OAM order (0
   first), the first sprite with a pixel at a spot claims it; it shows
   unless it is behind the background and the background pixel there is not
   the backdrop (then the background shows, and no later sprite does
   either). No limit of 8 per line. Each line uses the CHR banks and mask of
   its band. The screen rectangle of each sprite drawn goes to spr_rect. */
/* (these and the sprite cache's arrays are global for mx_sprites in mxa.asm) */
uint8_t claim[240][32];                     /* 1 bit per pixel; all clear between frames */
uint8_t *clr_claim[128];                    /* the runs drawn this frame, to clear their claims */
uint8_t clr_n[128], clr_two[128];
int nclr;
int spr_rect[64][4], nspr;
uint8_t spr_idx[64];                        /* the sprite (OAM index) of each spr_rect */
uint8_t spr_keep[64];                       /* this frame: left on the page as it was drawn there */
unsigned long mx_sprites_kept;
static int spr_status;                      /* drew into the status area */
static int st_rect[64][4], nst;             /* sprites' rectangles in the status area */

/* Lines from 'split' on are drawn into the status area (sbase: its origin
   minus split lines), the rest at base/xofs. */
/* Behind-background sprites: whether the background is opaque, worked out
   from PPU memory as the PPU does (VRAM holds the same pixels, but reading
   it back costs a plane select and a read per pixel) */
static uint16_t line_v[240];                /* v at each line */
static int line_v_ready;

static void set_line_v(const uint16_t *vs)
{
    int bi, y;
    for (bi = 0; bi < frame_nbands; bi++) {
        int y0 = bi ? frame_bands[bi].y0 : 0, y1 = bi + 1 < frame_nbands ? frame_bands[bi + 1].y0 : 240;
        uint16_t v = vs[bi];
        if (y1 > 240)
            y1 = 240;
        for (y = y0; y < y1; y++) {
            line_v[y] = v;
            v = next_line(v);
        }
    }
    line_v_ready = 1;
}

/* The opaque background pixels among x..x+7 of line y: bit 7 for x */
static unsigned bg_opaque(int y, int x)
{
    const struct band *b = band_at(y);
    uint16_t v = line_v[y];
    unsigned table = (b->ctrl & 0x10) ? 0x1000 : 0, fine = (v >> 12) & 7, cy = (v >> 5) & 31;
    unsigned px = (v & 0x1F) * 8 + b->x + (unsigned) x, m = 0, k;     /* across both nametables */
    if (!(b->mask & 0x08))
        return 0;
    for (k = 0; k < 2; k++) {               /* the two tiles the 8 pixels touch */
        unsigned q = px + k * 8;
        unsigned a = 0x2000 | (v & 0x0800) | ((((v >> 10) & 1) ^ ((q >> 8) & 1)) << 10) | (cy << 5) | ((q >> 3) & 31);
        chrptr pt = pattern(b, table + hw_vram[nt_index(a)] * 16);
        m = (m << 8) | pt[fine] | pt[fine + 8];
    }
    m = (m >> (8 - (px & 7))) & 0xFF;
    if (x < 8 && !(b->mask & 0x02))
        m &= (1u << x) - 1;                 /* the left 8 pixels clipped */
    return m;
}

/* A run of a sprite's rows in one band and on one side of the split,
   prepared by sprites() and drawn by sprite_run (mx_sprite_run in mxa.asm
   on DOS, which reads this layout: 28 bytes of 16-bit words; the run's
   fields are changed while it is drawn). The rows come from the sprite
   cache: three bytes a row in VRAM, decoded with the sprite's palette,
   horizontal flip and plane phase, so a row is at most three latch copies
   with the map mask set to the pixels that show (in Mode X a plane of a
   byte is one pixel). */
struct spr_run {
    unsigned src;               /* VRAM: the cached row of the run's first row */
    int sstep;                  /* to the next row's: +3, or -3 flipped vertically */
    const uint8_t *om;          /* the opaque pixels of that row (bit 7: the leftmost) */
    int ostep;                  /* +1 or -1 */
    unsigned n;                 /* rows */
    unsigned clip;              /* the pixels allowed (bit 7: the leftmost): clipped at the left or right edge */
    uint8_t *claim;             /* the claim bitmap's byte of the first pixel, first row (rows 32 bytes apart) */
    unsigned sh;                /* x & 7 */
    unsigned two;               /* the pixels reach a second claim byte (x < 248) */
    const uint8_t *behind;      /* behind the background: its opaque pixels, a byte a row; or NULL */
    unsigned vram;              /* VRAM address of the first row's byte holding the sprite's first pixel */
    unsigned ph;                /* the plane of that pixel */
    const uint8_t *rev;         /* rev_bits */
    unsigned drawn;             /* set nonzero by mx_sprite_run if a row was drawn */
};

#if defined(__I86__) || defined(_M_I86)
typedef char spr_run_layout[sizeof(struct spr_run) == 28 ? 1 : -1];
unsigned mx_sprite_run(struct spr_run *r);
#pragma aux mx_sprite_run "*" parm [bx] value [ax] modify [ax bx cx dx si di es];
#define sprite_run mx_sprite_run
#else
/* Draw a run (the reference for mx_sprite_run), in write mode 1: each
   row's pixels that show, as bit masks (bit 7: the leftmost): opaque and
   allowed (o), then of those not claimed by an earlier sprite (all of o is
   claimed, even behind the background) and not behind the background;
   then each of the row's three bytes whose pixels show, copied from the
   cache with the map mask set to them. Returns the rows drawn. */
static unsigned sprite_run(struct spr_run *sr)
{
    unsigned i, drawn = 0;
    for (i = 0; i < sr->n; i++, sr->om += sr->ostep, sr->src += sr->sstep, sr->claim += 32, sr->vram += MX_PITCH) {
        unsigned o = *sr->om & sr->clip, w, cw, vis, m, j;
        if (!o)
            continue;
        w = (o << 8) >> sr->sh;
        cw = (unsigned) sr->claim[0] << 8 | (sr->two ? sr->claim[1] : 0);
        sr->claim[0] |= (uint8_t) (w >> 8);
        if (sr->two)
            sr->claim[1] |= (uint8_t) w;
        vis = (((w & ~cw) << sr->sh) >> 8) & 0xFF;
        if (sr->behind)
            vis &= ~(unsigned) sr->behind[i];
        if (!vis)
            continue;
        m = (unsigned) sr->rev[vis] << sr->ph;      /* bit ph + k: pixel k shows */
        for (j = 0; j < 3; j++, m >>= 4)
            if (m & 15) {
                VGA_MASK(m & 15);
                vgasim_latch_copy((uint16_t) (sr->vram + j), (uint16_t) (sr->src + j));
            }
        drawn++;
    }
    VGA_MASK(15);
    return drawn;
}
#endif

/* ---- the sprite cache -------------------------------------------------------
   A sprite's rows decoded into VRAM (MX_SPRITES: 48 bytes a slot, three a
   row): pixel k of a row in plane (ph + k) & 3 of byte (ph + k) >> 2, as a
   sprite at that plane phase shows it, with its palette and horizontal
   flip; transparent pixels 0 (never copied). Vertical flip reads the rows
   backwards. Each slot also keeps its rows' opaque pixels (sc_om) for the
   claims. The key, in 16-bit parts for the 8086: CHR bank and tile (kb:
   not the data's address, which moves when banks are loaded); height,
   palette, flip and phase (kv). 16 sets of 4 slots, replaced in turn. */
#define SC_SETS (MX_SPRITE_SLOTS / 4)
uint16_t sc_kb[MX_SPRITE_SLOTS];            /* bank << 6 | tile */
uint8_t sc_kv[MX_SPRITE_SLOTS];             /* 64 | 8x16 << 5 | palette << 3 | flip << 2 | phase; 0: empty */
static uint8_t sc_next[SC_SETS];
uint8_t sc_om[MX_SPRITE_SLOTS][16];
unsigned long mx_sprite_misses;

static void sc_forget(void)
{
    memset(sc_kv, 0, sizeof sc_kv);
}

/* What sprites() works out once a frame, shared with mx_sprites (mxa.asm):
   each band's sprite height, sprites on, left 8 pixels clipped, 8x8
   sprites' pattern table, first line after it (8 bytes a band, as mxa.asm
   reads them); each band's CHR bank in each 1 KB slot (spr_bankt, for
   mx_sprites); the C's own look-ups: the bank and its data (spr_cbank,
   spr_cdata) for the band spr_cbi (0xFF: none yet) while chr_misses is as
   it was then. */
struct spr_bandf { uint8_t h, on, clipl, pad; unsigned tab8; int end; };
struct spr_bandf spr_band[FRAME_MAX_BANDS];
uint8_t spr_bankt[FRAME_MAX_BANDS][8];
static uint8_t spr_cbi[8];
static unsigned spr_cbank[8];
static chrptr spr_cdata[8];

/* mx_sprites (mxa.asm, 16-bit words at the SF_ offsets there): the
   frame's split, base and pel panning; two words unused; its own
   scratch; the run it sets up for mx_sprite_run */
struct spr_fast {
    unsigned split, base, xofs;
    unsigned unused[2];
    unsigned i, top, h, bi, spare;
    struct spr_run run;
};
static struct spr_fast sf;

#if defined(__I86__) || defined(_M_I86)
typedef char spr_bandf_layout[sizeof(struct spr_bandf) == 8 ? 1 : -1];
typedef char spr_fast_layout[sizeof(struct spr_fast) == 48 ? 1 : -1];
/* the sprites from i while each is the usual case (sprites() does the
   rest): returns the first left to the C, or 64 */
unsigned mx_sprites(struct spr_fast *f, unsigned i);
#pragma aux mx_sprites "*" parm [bx] [ax] value [ax] modify [ax bx cx dx si di es];
void mx_clear_claims(void);
#pragma aux mx_clear_claims "*" modify [ax bx cx dx si di es];
#endif

/* The slot holding the sprite with this key (pattern data pat, h rows,
   pixel value pal + colour, flipped horizontally or not, plane phase ph),
   decoded into it if it is not there yet. The sprites are drawn in write
   mode 1 (latch_on): a decode switches to write mode 0 and back. */
static unsigned sprite_slot(unsigned kb, unsigned kv, chrptr pat, unsigned h, unsigned pal, int hflip,
                            unsigned ph)
{
    unsigned set = (kb ^ (kb >> 4) ^ kv) & (SC_SETS - 1), w = set * 4;
    unsigned r, k, plane, base;
    uint8_t px[16][8];
    if ((sc_kv[w] == kv && sc_kb[w] == kb) || (sc_kv[++w] == kv && sc_kb[w] == kb) ||
        (sc_kv[++w] == kv && sc_kb[w] == kb) || (sc_kv[++w] == kv && sc_kb[w] == kb))
        return w;
    w = set * 4 + sc_next[set];
    sc_next[set] = (uint8_t) ((sc_next[set] + 1) & 3);
    sc_kb[w] = (uint16_t) kb;
    sc_kv[w] = (uint8_t) kv;
    mx_sprite_misses++;
    base = MX_SPRITES + w * 48;
    latch_off();
    for (r = 0; r < h; r++) {
        unsigned off = (r & 7) | ((r & 8) << 1), lo = pat[off], hi = pat[off + 8];
        const uint8_t BITS_FAR *lb;
        const uint8_t BITS_FAR *hb;
        if (hflip) {
            lo = rev_bits[lo];
            hi = rev_bits[hi];
        }
        sc_om[w][r] = (uint8_t) (lo | hi);
        lb = lo_bits[lo];               /* (the colours by table: no variable shifts) */
        hb = hi_bits[hi];
        for (k = 0; k < 8; k++) {
            unsigned c = lb[k] | hb[k];
            px[r][k] = (uint8_t) (c ? pal + c : 0);
        }
    }
    for (plane = 0; plane < 4; plane++) {
        VGA_MASK(1 << plane);
        for (k = (plane - ph) & 3; k < 8; k += 4) {
            unsigned ad = base + ((ph + k) >> 2);
            const uint8_t *pp = &px[0][k];
#if defined(__I86__) || defined(_M_I86)
            uint8_t __far *q = (uint8_t __far *) MK_FP(0xA000, ad);
            for (r = 0; r < h; r++, q += 3, pp += 8)
                *q = *pp;
#else
            for (r = 0; r < h; r++, ad += 3, pp += 8)
                VGA_PUT(ad, *pp);
#endif
        }
    }
    latch_on();
    return w;
}

static void sprites(unsigned base, unsigned xofs, int split, unsigned sbase, const uint16_t *vs)
{
    int i;
    struct spr_run *rn = &sf.run;
    uint8_t behind[16];
    unsigned long cmiss = chr_misses;
    struct spr_bandf *sb = spr_band;
    ck_flush();
    line_v_ready = 0;
    nclr = 0;
    for (i = 0; i < 8; i++)
        spr_cbi[i] = 0xFF;
    nspr = 0;
    nst = 0;
    spr_status = 0;
    sf.run.rev = rev_bits;
    sf.split = (unsigned) split;
    sf.base = base;
    sf.xofs = xofs;
    for (i = 0; i < frame_nbands; i++) {
        const struct band *b = &frame_bands[i];
        unsigned bank_of[8], j;
        banks_of(b, bank_of);
        for (j = 0; j < 8; j++)
            spr_bankt[i][j] = (uint8_t) bank_of[j];
        sb[i].h = (uint8_t) ((b->ctrl & 0x20) ? 16 : 8);
        sb[i].on = (uint8_t) ((b->mask & 0x10) != 0);
        sb[i].clipl = (uint8_t) !(b->mask & 0x04);
        sb[i].tab8 = (b->ctrl & 0x08) ? 0x1000 : 0;
        sb[i].end = i + 1 < frame_nbands ? frame_bands[i + 1].y0 : 240;
    }
    latch_on();
    for (i = 0; i < 64; i++) {
        const uint8_t *s;
#if defined(__I86__) || defined(_M_I86)
        /* the usual sprites in 8086 code; the C below does the one it stops at */
        i = (int) mx_sprites(&sf, (unsigned) i);
        if (i >= 64)
            break;
#endif
        s = &hw_oam[i * 4];
        {
        int top = s[0] + 1, h, r = 0, drew = 0;
        unsigned x = s[3];
        if (top >= 240)
            continue;
        h = sb[line_band[top]].h;
        if (spr_keep[i]) {                  /* left on the page (keep_candidates): only noted */
            spr_rect[nspr][0] = s[3];
            spr_rect[nspr][1] = top;
            spr_rect[nspr][2] = s[3] + 8;
            spr_rect[nspr][3] = top + h;
            spr_idx[nspr++] = (uint8_t) i;
            mx_sprites_kept++;
            continue;
        }
        while (r < h && top + r < 240) {
            int y = top + r, below = y >= split, r1, k, bi = line_band[y];
            const struct band *b = &frame_bands[bi];
            unsigned a, clip = 0xFF, rx;
            if (!sb[bi].on) {               /* sprites off in this band */
                r++;
                continue;
            }
            {
                /* the run ends at the sprite's end, the next band or the split */
                int nb = sb[bi].end;
                r1 = h;
                if (top + r1 > 240)
                    r1 = 240 - top;
                if (top + r1 > nb)
                    r1 = nb - top;
                if (!below && top + r1 > split)
                    r1 = split - top;
            }
            if (h == 16)
                a = ((s[1] & 1) ? 0x1000 : 0) + (s[1] & 0xFE) * 16;
            else
                a = sb[bi].tab8 + s[1] * 16;
            if (x > 248)
                clip &= 0xFFu << (x - 248);         /* past the right edge */
            if (x < 8 && sb[bi].clipl)
                clip &= 0xFFu >> (8 - x);           /* the left 8 pixels clipped */
            k = (int) (a >> 10);
            if (spr_cbi[k] != bi || cmiss != chr_misses) {
                if (cmiss != chr_misses) {      /* a bank was loaded: the pointers may be stale */
                    int j;
                    for (j = 0; j < 8; j++)
                        spr_cbi[j] = 0xFF;
                }
                spr_cbank[k] = chr_for(b, a);
                spr_cdata[k] = chr_bank(spr_cbank[k]);
                spr_cbi[k] = (uint8_t) bi;
                cmiss = chr_misses;
            }
            rx = (below ? 0 : xofs) + x;
            {
                /* the cached rows: key bank, tile, height, palette, flip, phase */
                unsigned hflip = (s[2] & 0x40) != 0, vx = (s[2] & 0x80) ? (unsigned) h - 1 : 0, w;
                unsigned kb = spr_cbank[k] << 6 | (a & 0x3F0) >> 4;
                unsigned kv = 64 | (unsigned) (h == 16) << 5 | (s[2] & 3) << 3 | hflip << 2 | (rx & 3);
                /* (sprite_slot's lookup inline: it is called only to decode) */
                w = ((kb ^ (kb >> 4) ^ kv) & (SC_SETS - 1)) * 4;
                if (!((sc_kv[w] == kv && sc_kb[w] == kb) || (sc_kv[++w] == kv && sc_kb[w] == kb) ||
                      (sc_kv[++w] == kv && sc_kb[w] == kb) || (sc_kv[++w] == kv && sc_kb[w] == kb)))
                    w = sprite_slot(kb, kv, spr_cdata[k] + (a & 0x3FF), (unsigned) h, 16 + ((s[2] & 3) << 2),
                                    (int) hflip, rx & 3);
                rn->src = MX_SPRITES + w * 48 + 3 * ((unsigned) r ^ vx);
                rn->sstep = vx ? -3 : 3;
                rn->om = &sc_om[w][(unsigned) r ^ vx];
                rn->ostep = vx ? -1 : 1;
            }
            rn->n = (unsigned) (r1 - r);
            rn->clip = clip & 0xFF;
            rn->claim = &claim[y][x >> 3];
            rn->sh = x & 7;
            rn->two = (x >> 3) < 31;
            if (nclr < 128) {
                clr_claim[nclr] = rn->claim;
                clr_n[nclr] = (uint8_t) rn->n;
                clr_two[nclr] = (uint8_t) rn->two;
            }
            nclr++;                         /* (more than 128: all cleared) */
            rn->behind = NULL;
            if (s[2] & 0x20) {
                if (!line_v_ready)
                    set_line_v(vs);
                for (k = 0; k < r1 - r; k++)
                    behind[k] = (uint8_t) bg_opaque(y + k, (int) x);
                rn->behind = behind;
            }
            rn->vram = (below ? sbase : base) + (unsigned) y * MX_PITCH + (rx >> 2);
            rn->ph = rx & 3;
            rn->drawn = 0;
            rn->n = sprite_run(rn);
            if (rn->n) {
                drew = 1;
                if (rn->behind)
                    mx_behind_runs++;
                if (below)
                    spr_status = 1;
            }
            r = r1;
        }
        if (drew && top + h > split && nst < 64) {
            st_rect[nst][0] = s[3];
            st_rect[nst][1] = top > split ? top : split;
            st_rect[nst][2] = s[3] + 8;
            st_rect[nst][3] = top + h < 240 ? top + h : 240;
            nst++;
        }
        if (drew) {
            spr_rect[nspr][0] = s[3];
            spr_rect[nspr][1] = top;
            spr_rect[nspr][2] = s[3] + 8;
            spr_rect[nspr][3] = top + h;
            spr_idx[nspr++] = (uint8_t) i;
        }
        }
    }
    latch_off();
    VGA_MASK(15);
    /* the claims cleared for next time: the bytes the runs used */
#if defined(__I86__) || defined(_M_I86)
    mx_clear_claims();
#else
    if (nclr > 128)
        memset(claim, 0, sizeof claim);
    else
        for (i = 0; i < nclr; i++) {
            uint8_t *c = clr_claim[i];
            unsigned n = clr_n[i];
            if (clr_two[i])
                for (; n; n--, c += 32)
                    *(uint16_t *) c = 0;        /* (both bytes at once) */
            else
                for (; n; n--, c += 32)
                    *c = 0;
        }
#endif
}

/* ---- the first version: the whole picture --------------------------------------- */

struct wrect { long x0, y0, x1, y1; };      /* world pixels, x1 and y1 excluded */

static struct page {
    int valid;
    long ox, oy;                    /* world pixel at the region's first byte (ox: multiple of 8) */
    long tx0, tx1, ty0, ty1;        /* tiles drawn, if valid */
    uint8_t slotbank[8];            /* CHR bank of each 1 KB slot when drawn */
    unsigned table;                 /* background pattern table when drawn */
    uint8_t mirror;
    uint8_t dirty[0x100];           /* nametable bytes written since drawn */
    int any_dirty;                  /* any of them */
    struct wrect over[80];          /* drawn over in screen space since */
    signed char over_spr[80];       /* the sprite each is of (OAM index), or -1 */
    int nover;
    int blank, blank_top;           /* lines 0..blank_top-1 from the region's start are the
                                       backdrop, except the overdraw (screen coordinates) */
    unsigned last_tiles;            /* tiles drawn the last time */
    /* The backdrop strip over the clipped left 8 pixels (world
       coordinates): last filled at strip_x..strip_x+7, lines strip_y0 to
       strip_y1-1. Its tiles are drawn again only where it is uncovered (the
       camera moved left), not each time; so older strips can be left in the
       leftmost tile column held, out of sight: strip_lo..strip_x+7 may be
       backdrop where the tiles are not. */
    int strip_ok;
    long strip_x, strip_lo, strip_y0, strip_y1;
    /* the sprites as last drawn here, to leave those that did not change */
    int spr_ok;
    long spr_cx, spr_cy;            /* the camera */
    int spr_split, spr_nbands;
    struct band spr_bands[FRAME_MAX_BANDS];
    uint8_t spr_oam[256];
    uint8_t spr_drawn[8];           /* 1 bit a sprite: drawn (or left) */
    int spr_count;                  /* how many */
} pages[2];

void mx_draw(int pg, struct mx_view *view)
{
    unsigned base = MX_PAGE(pg);
    uint16_t vs[FRAME_MAX_BANDS];
    int bi;

    mx_tiles_drawn = 0;
    init_bits();
    VGA_BEGIN();
    band_starts(vs);
    set_line_bands();
    memset(spr_keep, 0, sizeof spr_keep);
    for (bi = 0; bi < frame_nbands; bi++) {
        int y0 = frame_bands[bi].y0, y1 = bi + 1 < frame_nbands ? frame_bands[bi + 1].y0 : 240;
        if (y1 > 240)
            y1 = 240;
        if (y1 > y0)
            band_bg(base, 0, &frame_bands[bi], vs[bi], y0, y1);
    }
    sprites(base, 0, 240, 0, vs);
    pages[pg].valid = 0;
    pages[pg].blank = 0;
    pages[pg].spr_ok = 0;
    view->start = base;
    view->pan = 0;
    view->split = 240;
}

/* ---- scrolling ------------------------------------------------------------------- */

static long cam_x, cam_y;           /* world position of the playfield's top left pixel */
static int cam_dy;                  /* its vertical movement since last frame */
static int cam_ok, last_nx, last_ny;
static uint8_t last_mirror;

static struct band status_band;     /* what the status area holds */
static uint16_t status_v;
static int status_ok;

static long floor8(long a)          /* a / 8, rounded down */
{
    return a >> 3;      /* (Watcom shifts signed numbers arithmetically: no long division) */
}

/* Follow band 0's scroll across wraps */
/* With v in rows 30-31 (the attribute bytes: the title intro scrolls
   through them) the PPU shows them above row 0 of the same nametable, and
   row 0 follows: the lines of those rows at the top */
static int attr_lines(uint16_t v)
{
    unsigned cy = (v >> 5) & 31;
    return cy >= 30 ? (int) ((32 - cy) * 8 - ((v >> 12) & 7)) : 0;
}

static void camera(const struct band *b, uint16_t v)
{
    int px = mmc3_mirror ? 256 : 512, py = mmc3_mirror ? 480 : 240, cy = (v >> 5) & 31;
    int nx = (int) (((v & 0x1F) * 8 + b->x + ((v >> 10) & 1) * 256) % px);
    int ny = (int) ((cy * 8 + ((v >> 12) & 7) + ((v >> 11) & 1) * 240) % py);
    if (cy >= 30)       /* in the attribute rows, shown above row 0 (see attr_lines in mx_frame) */
        ny = (((v >> 11) & 1) * 240 - attr_lines(v) + py) % py;
    if (!cam_ok || mmc3_mirror != last_mirror) {
        cam_x = nx;
        cam_y = ny;
        cam_ok = 1;
        last_mirror = mmc3_mirror;
        pages[0].valid = pages[1].valid = 0;
        cam_dy = 0;
    } else {
        cam_x += ((nx - last_nx) % px + px + px / 2) % px - px / 2;
        cam_dy = ((ny - last_ny) % py + py + py / 2) % py - py / 2;
        cam_y += cam_dy;
    }
    last_nx = nx;
    last_ny = ny;
}

static long offset_of(const struct page *p, long wx, long wy)
{
    long d = wy - p->oy;
    return (d << 6) + (d << 3) + ((wx - p->ox) >> 2);      /* (* MX_PITCH, 72, without a long multiply) */
}

static int fits(const struct page *p)
{
    return offset_of(p, cam_x - 16, cam_y - 8) >= 0 &&
           offset_of(p, cam_x + 280, cam_y + 248) < (long) MX_REGION;
}

/* Nametable writes since the last frame, to both pages; an attribute
   write dirties the 16 cells it colours */
static void merge_dirty(void)
{
    unsigned i, j;
    if (!hw_nt_any)
        return;
    pages[0].any_dirty = pages[1].any_dirty = 1;
    for (i = 0; i < 0x100; i++) {
        unsigned m = hw_nt_dirty[i];
        if (!m)
            continue;
        hw_nt_dirty[i] = 0;             /* (cleared here, not by a memset of all 256 after) */
        if ((i & 0x7F) < 0x78) {
            /* 8 nametable cells (bytes below $3C0 of their nametable): as they are */
            pages[0].dirty[i] |= (uint8_t) m;
            pages[1].dirty[i] |= (uint8_t) m;
            continue;
        }
        for (j = 0; j < 8; j++) {
            unsigned n = i * 8 + j, r, c;
            if (!(m & (1 << j)))
                continue;
            if ((n & 0x3FF) < 0x3C0) {
                pages[0].dirty[n >> 3] |= (uint8_t) (1 << (n & 7));
                pages[1].dirty[n >> 3] |= (uint8_t) (1 << (n & 7));
                continue;
            }
            for (r = 0; r < 4; r++)
                for (c = 0; c < 4; c++) {
                    unsigned row = (((n & 0x3F) - 0) >> 3) * 4 + r, col = (n & 7) * 4 + c, cell;
                    if (row >= 30)
                        continue;
                    cell = (n & 0x400) | (row << 5) | col;
                    pages[0].dirty[cell >> 3] |= (uint8_t) (1 << (cell & 7));
                    pages[1].dirty[cell >> 3] |= (uint8_t) (1 << (cell & 7));
                }
        }
    }
}

/* Were any nametable bytes the status band shows written since last frame? */
static int status_written(uint16_t v, int y0)
{
    unsigned rows = (((v >> 12) & 7) + (240 - y0) + 7) / 8, k, n;
    if (!hw_nt_any)
        return 0;
    for (k = 0; k < rows; k++) {
        unsigned cy = (((v >> 5) & 31) + k) % 32;
        for (n = 0; n < 2; n++) {           /* both nametables across */
            unsigned a = 0x2000 | (v & 0x0800) | ((((v >> 10) & 1) ^ n) << 10) | (cy << 5), aa = ATTR_ADDR(a);
            const uint8_t *row = &hw_nt_dirty[NT_INDEX(a) >> 3];      /* the row's 32 cells: 4 bytes */
            if (row[0] | row[1] | row[2] | row[3] | hw_nt_dirty[NT_INDEX(aa) >> 3])
                return 1;
        }
    }
    return 0;
}

/* Redraw the status band's cells written since last frame (and the cells
   of written attribute bytes) */
static void status_cells(unsigned sbase, const struct band *b, uint16_t v, int split)
{
    unsigned table = (b->ctrl & 0x10) ? 0x1000 : 0, bank_of[8];
    int xmin = (b->mask & 0x02) ? 0 : 8, y = split;
    banks_of(b, bank_of);
    while (y < 240) {
        unsigned fine = (v >> 12) & 7, cy = (v >> 5) & 31, px0 = (v & 0x1F) * 8 + b->x, h;
        int n = 8 - (int) fine, k, any = 0, whole;
        if (n > 240 - y)
            n = 240 - y;
        for (h = 0; h < 2 && !any; h++) {       /* anything written in this row? (4 + 1 bytes) */
            unsigned a = 0x2000 | (v & 0x0800) | ((((v >> 10) & 1) ^ h) << 10) | (cy << 5), aa = ATTR_ADDR(a);
            const uint8_t *row = &hw_nt_dirty[NT_INDEX(a) >> 3];
            any = row[0] | row[1] | row[2] | row[3] | hw_nt_dirty[NT_INDEX(aa) >> 3];
        }
        whole = fine == 0 && n == 8 && !(px0 & 3);     /* whole tiles in plane-0 alignment: cached */
        if (any && (b->mask & 0x08))
            for (k = 0; k <= 32; k++) {
                unsigned px = (px0 & ~7u) + k * 8;
                unsigned ntx = ((v >> 10) & 1) ^ ((px >> 8) & 1), tx = (px >> 3) & 31;
                unsigned a = 0x2000 | (v & 0x0800) | (ntx << 10) | (cy << 5) | tx;
                unsigned i = NT_INDEX(a), ai = (i & 0x400) | 0x3C0 | ((i >> 4) & 0x38) | ((i >> 2) & 7), pa, pal4;
                int sx = k * 8 - (int) (px0 & 7);
                if (!(hw_nt_dirty[i >> 3] & bit8[i & 7]) && !(hw_nt_dirty[ai >> 3] & bit8[ai & 7]))
                    continue;
                pa = table + hw_vram[i] * 16;
                pal4 = NI_PAL4(i);
                if (whole && sx >= xmin && sx + 8 <= 256)
                    CACHED_TILE(sbase + (unsigned) y * MX_PITCH + ((unsigned) sx >> 2), CK_KEY(bank_of, pa, pal4));
                else {
                    bg_tile(sbase, 0, sx, y, chr_bank(bank_of[(pa >> 10) & 7]) + (pa & 0x3F0), (int) fine,
                            (int) fine + n, pal4, xmin);
                    mx_tiles_drawn++;
                }
            }
        y += n;
        v = advance(v, n);
    }
    ck_flush();
}

/* Erase last frame's sprites from the status area (st_rect): the cells
   under them, one pass over the band (per sprite, the band's setup would
   be repeated each time) */
static void status_erase(unsigned sbase, const struct band *b, uint16_t v, int split)
{
    unsigned table = (b->ctrl & 0x10) ? 0x1000 : 0, bank_of[8];
    int xmin = (b->mask & 0x02) ? 0 : 8, y = split, i;
    banks_of(b, bank_of);
    while (y < 240) {
        unsigned fine = (v >> 12) & 7, cy = (v >> 5) & 31, px0 = (v & 0x1F) * 8 + b->x;
        int n = 8 - (int) fine, k, f = (int) (px0 & 7), whole, any = 0, clipped = 0;
        uint8_t mark[33];
        if (n > 240 - y)
            n = 240 - y;
        memset(mark, 0, sizeof mark);
        for (i = 0; i < nst; i++)
            if (st_rect[i][1] < y + n && st_rect[i][3] > y) {
                int ka = (st_rect[i][0] + f) >> 3, kb = (st_rect[i][2] - 1 + f) >> 3;
                if (kb > 32)
                    kb = 32;
                for (k = ka; k <= kb; k++)
                    mark[k] = 1;
                any = 1;
                if (st_rect[i][0] < xmin)
                    clipped = 1;
            }
        whole = fine == 0 && n == 8 && !(px0 & 3);
        if (any)
            for (k = 0; k <= 32; k++) {
                unsigned px = (px0 & ~7u) + k * 8;
                unsigned ntx = ((v >> 10) & 1) ^ ((px >> 8) & 1), tx = (px >> 3) & 31;
                unsigned a = 0x2000 | (v & 0x0800) | (ntx << 10) | (cy << 5) | tx;
                unsigned ni = NT_INDEX(a), pa, pal4;
                int sx = k * 8 - f;
                if (!mark[k])
                    continue;
                pa = table + hw_vram[ni] * 16;
                pal4 = NI_PAL4(ni);
                if (whole && sx >= xmin && sx + 8 <= 256)
                    CACHED_TILE(sbase + (unsigned) y * MX_PITCH + ((unsigned) sx >> 2), CK_KEY(bank_of, pa, pal4));
                else {
                    bg_tile(sbase, 0, sx, y, chr_bank(bank_of[(pa >> 10) & 7]) + (pa & 0x3F0), (int) fine,
                            (int) fine + n, pal4, xmin);
                    mx_tiles_drawn++;
                }
            }
        if (clipped) {
            ck_flush();
            fill(sbase, 0, 0, 8, y, y + n, 0);      /* the clipped column's backdrop */
        }
        y += n;
        v = advance(v, n);
    }
    ck_flush();
}

static uint8_t redo[32][34];                /* visible tiles to draw this frame */
static uint8_t redo_lo[32], redo_hi[32];    /* each row's first and last of them (lo > hi: none) */

/* Mark columns ca..cb-1 of row r of the work list (inline: it is done for
   each row of each rectangle; the call cost more than the work) */
#define mark_cols(r, ca, cb) do { \
        int r_ = (r), a_ = (ca), b_ = (cb); \
        if (a_ < b_) { \
            memset(&redo[r_][a_], 1, (size_t) (b_ - a_)); \
            if (a_ < redo_lo[r_]) \
                redo_lo[r_] = (uint8_t) a_; \
            if (b_ - 1 > redo_hi[r_]) \
                redo_hi[r_] = (uint8_t) (b_ - 1); \
        } \
    } while (0)
static uint8_t strip_rows[32];              /* tile rows drawn this frame under the strip */
static int strip_all;                       /* every tile there may have been drawn */

static int clamp8(int v, int n)             /* v / 8 rounded down, limited to 0..n */
{
    return v < 0 ? 0 : (v >>= 3) > n ? n : v;
}
static int clamp_int(long v, int n)         /* v limited to 0..n */
{
    return v < 0 ? 0 : v > n ? n : (int) v;
}

/* Put the nametable cells written since page p was drawn on the work list,
   at every visible position they show at (the nametables repeat every 64
   or 32 columns and 30 or 60 rows) */
static void mark_written(struct page *p, long tx0, long ty0, int ncols, int nrows)
{
    unsigned pc = mmc3_mirror ? 32 : 64, pr = mmc3_mirror ? 60 : 30, i, j;
    unsigned cbase, rbase;
    if (!p->any_dirty)
        return;
    cbase = (unsigned) (((tx0 % (long) pc) + pc) % pc);
    rbase = (unsigned) (((ty0 % (long) pr) + pr) % pr);
    for (i = 0; i < 0x100; i++) {
        unsigned m = p->dirty[i], ni = i * 8, off = ni & 0x3FF, cc, rr, r0;
        if (!m)
            continue;
        p->dirty[i] = 0;                /* (cleared here, not by a memset of all 256 after) */
        if ((i & 0x7F) >= 0x78)
            continue;                   /* (attribute writes were spread to their cells) */
        /* the byte's 8 cells: one row, consecutive columns */
        if (!mmc3_mirror) {
            cc = ((ni >> 10) << 5) | (off & 31);
            rr = off >> 5;
        } else {
            cc = off & 31;
            rr = (ni >> 10) * 30 + (off >> 5);
        }
        r0 = rr >= rbase ? rr - rbase : rr + pr - rbase;    /* ((rr - rbase) mod pr, without a division) */
        for (j = 0; j < 8; j++, cc++, m >>= 1) {
            int c, r;
            if (!(m & 1))
                continue;
            for (r = (int) r0; r < nrows; r += (int) pr)
                for (c = (int) (cc >= cbase ? cc - cbase : cc + pc - cbase); c < ncols; c += (int) pc) {
                    redo[r][c] = 1;
                    if (c < redo_lo[r])
                        redo_lo[r] = (uint8_t) c;
                    if (c > redo_hi[r])
                        redo_hi[r] = (uint8_t) c;
                }
        }
    }
}

static void add_over(struct page *p, long x0, long y0, long x1, long y1, int spr)
{
    if (p->nover < 80) {
        struct wrect *r = &p->over[p->nover];
        p->over_spr[p->nover++] = (signed char) spr;
        r->x0 = x0; r->y0 = y0; r->x1 = x1; r->y1 = y1;
    } else {
        p->valid = 0;               /* too much to track: redraw it all next time */
        p->blank = 0;
    }
}

/* ---- the tile cache ---------------------------------------------------------
   CHR is ROM, so a background tile's pixels depend only on its 1 KB bank,
   its number in the bank and its palette. Each such tile is decoded once
   into a cache slot in VRAM (MX_CACHE: 16 bytes, rows 2 bytes apart, so
   pixel k of a row is in plane k & 3 as in a page) and drawn from there by
   VGA latch copies: 16 byte moves in write mode 1, each copying all four
   planes, instead of decoding 64 pixels and writing each plane in turn.
   Nothing ever has to be invalidated. The copies are queued and done in
   batches (one mode switch per batch); a batch is flushed before anything
   else is drawn over the same pixels and before a queued slot is reused.
   128 sets of 4 slots, replaced in turn (no bookkeeping on a hit). */

unsigned long mx_cache_misses, mx_behind_runs;

#if defined(__I86__) || defined(_M_I86)
/* mxa.asm (tools/mxagen.py): decode_tile below for cache slots (pitch 2)
   in 8086 assembly; the latch copies of ck_flush; latch_block below */
void mx_tile8c(const uint8_t __far *pat, unsigned base, unsigned pal);
void mx_latch_batch(const uint16_t *list, unsigned n);
void mx_latch_block(unsigned src, unsigned dst, unsigned n);
#pragma aux mx_tile8c "*" parm [dx si] [di] [bx] modify [ax bx cx dx si di es];
#pragma aux mx_latch_batch "*" parm [si] [cx] modify [ax cx dx si di es];
#pragma aux mx_latch_block "*" parm [si] [di] [cx] modify [ax cx dx si di es];
#define latch_block mx_latch_block
#else
/* n bytes of VRAM from src to dst, all four planes (write mode 1) */
static void latch_block(unsigned src, unsigned dst, unsigned n)
{
    VGA_MASK(15);
    while (n--)
        vgasim_latch_copy((uint16_t) dst++, (uint16_t) src++);
    VGA_MASK(15);
}

/* Decode a whole tile into VRAM at base, its first pixel in plane 0, rows
   'pitch' bytes apart */
static void decode_tile(unsigned base, chrptr pat, unsigned pal, unsigned pitch)
{
    uint8_t px[8][8];
    int plane, k, r;
    for (r = 0; r < 8; r++) {
        const uint8_t BITS_FAR *lo = lo_bits[pat[r]];
        const uint8_t BITS_FAR *hi = hi_bits[pat[r + 8]];
        for (k = 0; k < 8; k++) {
            unsigned c = lo[k] | hi[k];
            px[k][r] = (uint8_t) (c ? pal | c : 0);
        }
    }
    for (plane = 0; plane < 4; plane++) {
        VGA_MASK(1 << plane);
        for (k = plane; k < 8; k += 4) {
            unsigned ad = base + (k >> 2);
            const uint8_t *col = px[k];
            for (r = 0; r < 8; r++, ad += pitch)
                VGA_PUT(ad, col[r]);
        }
    }
}
#endif

/* Empty the cache (VRAM was cleared, or on first use) */
static void ck_forget(void)
{
    memset(ck_key, 0xFF, sizeof ck_key);
    ck_n = 0;
}

/* Do the queued copies */
static void ck_flush(void)
{
    if (!ck_n)
        return;
#if defined(__I86__) || defined(_M_I86)
    mx_latch_batch(&ck_list[0][0], ck_n);
#else
    {
        unsigned i, r;
        VGA_MASK(15);
        for (i = 0; i < ck_n; i++)
            for (r = 0; r < 8; r++) {
                vgasim_latch_copy((uint16_t) (ck_list[i][1] + r * MX_PITCH), (uint16_t) (ck_list[i][0] + r * 2));
                vgasim_latch_copy((uint16_t) (ck_list[i][1] + r * MX_PITCH + 1), (uint16_t) (ck_list[i][0] + r * 2 + 1));
            }
        VGA_MASK(15);
    }
#endif
    ck_n = 0;
    ck_batchno++;
}

/* Draw the tile with key bank << 8 | tile << 2 | palette (CK_KEY: a CHR
   bank, a tile 0-63 in it, a palette 0-3) at VRAM address dst, its first
   pixel in plane 0 */
static void HOT cached_tile(unsigned dst, unsigned key)
{
    unsigned set = (key ^ (key >> 7)) & (CK_SETS - 1), w = set * 4;

    if (ck_key[w] != key && ck_key[++w] != key && ck_key[++w] != key && ck_key[++w] != key) {
        unsigned bank = key >> 8, t = (key >> 2) & 63, pal = (key & 3) << 2;
        /* not cached: replace the set's ways in turn */
        w = set * 4 + ck_next[set];
        ck_next[set] = (uint8_t) ((ck_next[set] + 1) & 3);
        if (ck_batch[w] == ck_batchno && ck_n)
            ck_flush();                 /* a queued copy still reads it */
#if defined(__I86__) || defined(_M_I86)
        mx_tile8c(chr_bank(bank) + t * 16, MX_CACHE + w * 16, pal);
#else
        decode_tile(MX_CACHE + w * 16, chr_bank(bank) + t * 16, pal, 2);
#endif
        ck_key[w] = key;
        mx_cache_misses++;
    }
    ck_batch[w] = ck_batchno;
    ck_list[ck_n][0] = (uint16_t) (MX_CACHE + w * 16);
    ck_list[ck_n][1] = (uint16_t) dst;
    if (++ck_n == CK_LIST)
        ck_flush();
    mx_tiles_drawn++;
}

/* Bands a and b draw the same background (given the same v): the rest of
   $2000 and $2001 (VRAM increment, NMI, sprites) does not matter; the
   status bar's band has the increment change every few frames on the map */
static int bg_same(const struct band *a, const struct band *b)
{
    int j;
    if (a->y0 != b->y0 || a->x != b->x || ((a->ctrl ^ b->ctrl) & 0x10) || ((a->mask ^ b->mask) & 0x0A) ||
        a->chr_mode != b->chr_mode)
        return 0;
    for (j = 0; j < 6; j++)
        if (a->chr[j] != b->chr[j])
            return 0;
    return 1;
}

static int bands_same(const struct band *a, int na)
{
    int i, j;
    if (na != frame_nbands)
        return 0;
    for (i = 0; i < na; i++) {
        const struct band *b = &frame_bands[i];
        if (a[i].y0 != b->y0 || a[i].v != b->v || a[i].keep_y != b->keep_y || a[i].x != b->x ||
            a[i].ctrl != b->ctrl || a[i].mask != b->mask || a[i].chr_mode != b->chr_mode)
            return 0;
        for (j = 0; j < 6; j++)
            if (a[i].chr[j] != b->chr[j])
                return 0;
    }
    return 1;
}

/* Sprites that can be left on page p as it last drew them (spr_keep):
   same camera, bands and split as then, the same OAM entry, drawn then,
   not behind the background, in band 0's lines above the split, clear of
   the clipped left column if it is filled, and overlapping no other
   sprite now or as drawn then (no claims between them). The playfield then
   checks the tiles under them. The overlap test goes by buckets of 8
   lines by 64 pixels. Only if the page drew KEEP_MIN sprites or more last
   time: with fewer, the test costs about what it saves. */
#define KEEP_MIN 16

static int keep_candidates(const struct page *p, int split, int top, int clipfill)
{
    int ey0[128], ey1[128], i, nk = 0;
    uint8_t ex[128], cnt[30][4], bk[30][4][8], same[64];
    /* (spr_keep: cleared by mx_frame) */
    /* (worth the test only with many sprites: the World map's border) */
    if (!p->spr_ok || p->spr_count < KEEP_MIN || p->spr_cx != cam_x || p->spr_cy != cam_y || p->spr_split != split ||
        !bands_same(p->spr_bands, p->spr_nbands))
        return 0;
    memset(cnt, 0, sizeof cnt);
    for (i = 0; i < 128; i++) {
        /* the sprites now (0-63), and those drawn then that changed (64-127) */
        int j = i & 63, t, h, yb, xb;
        const uint8_t *s;
        ey1[i] = 0;
        if (i < 64) {
            s = &hw_oam[j * 4];
            same[j] = ((const uint16_t *) s)[0] == ((const uint16_t *) p->spr_oam)[j * 2] &&
                      ((const uint16_t *) s)[1] == ((const uint16_t *) p->spr_oam)[j * 2 + 1];
        } else {
            if (!(p->spr_drawn[j >> 3] & (1 << (j & 7))) || (ey1[j] && same[j]))
                continue;
            s = &p->spr_oam[j * 4];
        }
        t = s[0] + 1;
        if (t >= 240)
            continue;
        h = (band_at(t)->ctrl & 0x20) ? 16 : 8;
        ey0[i] = t;
        ey1[i] = t + h < 240 ? t + h : 240;
        ex[i] = s[3];
        for (yb = t >> 3; yb <= (ey1[i] - 1) >> 3; yb++)
            for (xb = s[3] >> 6; xb <= ((s[3] + 7) >> 6) && xb < 4; xb++)
                if (cnt[yb][xb] < 8)
                    bk[yb][xb][cnt[yb][xb]++] = (uint8_t) i;
                else
                    cnt[yb][xb] = 9;            /* too many: no sprite here is left */
    }
    for (i = 0; i < 64; i++) {
        const uint8_t *s = &hw_oam[i * 4];
        int yb, xb, k, ok;
        if (!ey1[i] || !same[i] || !(p->spr_drawn[i >> 3] & (1 << (i & 7))) ||
            (s[2] & 0x20) || ey1[i] != ey0[i] + ((band_at(ey0[i])->ctrl & 0x20) ? 16 : 8) ||
            ey1[i] > top || ey1[i] > split || (clipfill && s[3] < 8))
            continue;
        ok = 1;
        for (yb = ey0[i] >> 3; ok && yb <= (ey1[i] - 1) >> 3; yb++)
            for (xb = s[3] >> 6; ok && xb <= ((s[3] + 7) >> 6) && xb < 4; xb++) {
                if (cnt[yb][xb] > 8)
                    ok = 0;
                for (k = 0; ok && k < cnt[yb][xb]; k++) {
                    int e = bk[yb][xb][k];
                    if (e != i && (ex[e] > ex[i] ? ex[e] - ex[i] : ex[i] - ex[e]) < 8 &&
                        ey0[e] < ey1[i] && ey0[i] < ey1[e])
                        ok = 0;
                }
            }
        if (ok) {
            spr_keep[i] = 1;
            nk++;
        }
    }
    return nk;
}

/* Band 0 into page p: the tiles that scrolled in or changed, and those
   drawn over last time; rebases the page if it cannot scroll there */
static void playfield(struct page *p, unsigned region, const struct band *b0, unsigned table, int top,
                      int split, int clipfill)
{
    uint8_t changed[8];
    long tx0, tx1, ty0, ty1;
    int i, rebase, stale = 0, q_ok, q_fresh = 1;
    const struct page *q = &pages[p == &pages[0]];
    unsigned bank_of[8];                /* the CHR bank of each 1 KB slot */

    p->blank = 0;
    banks_of(b0, bank_of);
    rebase = !p->valid || p->mirror != mmc3_mirror || p->table != table || !fits(p);
    q_ok = q->valid && q->mirror == mmc3_mirror && q->table == table && fits(q);
    for (i = 0; i < 4; i++) {           /* the background's CHR banks: changed since p, since q? */
        unsigned slot = (table >> 10) + i, bank = bank_of[slot];
        stale |= bank != p->slotbank[slot];
        q_fresh &= bank == q->slotbank[slot];
    }
    /* (copied for new CHR banks only if the other page drew most of the
       screen for them, a new scene: an animated bank is fewer tiles) */
    if (rebase || (stale && q_ok && q_fresh && q->last_tiles > 120)) {
        if (q_ok) {
            /* The other page holds this place, and was drawn since this
               page could scroll there or since the CHR banks changed (a new
               scene, say): copy what it drew, four pixels a byte, and take
               over what it knows. Below, the tiles under its overdraw, the
               cells written since it was drawn and those of changed CHR
               banks are drawn as usual. */
            unsigned qregion = MX_PAGE(p == &pages[0]);
            long a0 = offset_of(q, q->tx0 * 8, q->ty0 * 8), a1 = offset_of(q, q->tx0 * 8, q->ty1 * 8);
            if (a0 < 0)
                a0 = 0;
            if (a1 > (long) MX_REGION)
                a1 = MX_REGION;
            ck_flush();
            if (a1 > a0)
                latch_block(qregion + (unsigned) a0, region + (unsigned) a0, (unsigned) (a1 - a0));
            p->ox = q->ox;
            p->oy = q->oy;
            p->tx0 = q->tx0; p->tx1 = q->tx1; p->ty0 = q->ty0; p->ty1 = q->ty1;
            memcpy(p->slotbank, q->slotbank, sizeof p->slotbank);
            memcpy(p->dirty, q->dirty, sizeof p->dirty);
            p->any_dirty = q->any_dirty;
            memcpy(p->over, q->over, (size_t) q->nover * sizeof q->over[0]);
            memcpy(p->over_spr, q->over_spr, (size_t) q->nover);
            p->nover = q->nover;
            p->spr_ok = q->spr_ok;
            p->spr_cx = q->spr_cx;
            p->spr_cy = q->spr_cy;
            p->spr_split = q->spr_split;
            p->spr_nbands = q->spr_nbands;
            memcpy(p->spr_bands, q->spr_bands, sizeof p->spr_bands);
            memcpy(p->spr_oam, q->spr_oam, sizeof p->spr_oam);
            memcpy(p->spr_drawn, q->spr_drawn, sizeof p->spr_drawn);
            p->spr_count = q->spr_count;
            p->strip_ok = q->strip_ok;
            p->strip_x = q->strip_x;
            p->strip_lo = q->strip_lo;
            p->strip_y0 = q->strip_y0;
            p->strip_y1 = q->strip_y1;
            p->valid = 1;
            mx_copied = 1;
        } else {
            /* the new origin: room above the camera if it moves up (the
               title intro), below if it moves down, both if it is still
               (it can be 8 to about 120 lines above the camera) */
            p->ox = floor8(cam_x) * 8 - 16;
            p->oy = cam_y - (cam_dy < 0 ? (int) (MX_REGION / MX_PITCH) - 256 : cam_dy > 0 ? 16 : 64);
            p->tx0 = p->tx1 = p->ty0 = p->ty1 = 0;     /* nothing drawn */
            p->nover = 0;
            p->valid = 1;
            p->spr_ok = 0;
            p->strip_ok = 0;
            mx_rebased = 1;
        }
    }
    for (i = 0; i < 8; i++)
        changed[i] = (uint8_t) (bank_of[i] != p->slotbank[i]);

    prof(0);
    /* band 0: the tiles that scrolled in or changed, and those drawn over */
    tx0 = floor8(cam_x);
    tx1 = floor8(cam_x + 255) + 1;
    ty0 = floor8(cam_y);
    ty1 = top > 0 ? floor8(cam_y + top - 1) + 1 : ty0;
    {
        /* The tiles to draw, as a work list in redo[][] (16-bit arithmetic
           relative to the visible top left tile): outside what the page
           holds, under last time's overdraw, and the written cells. A
           changed CHR bank needs every visible tile looked at. */
        int ncols = (int) (tx1 - tx0), nrows = (int) (ty1 - ty0), r, c, any_changed = 0, nkeep;
        long bx = tx0 * 8, by = ty0 * 8;
        unsigned cmask = mmc3_mirror ? 31 : 63, pr = mmc3_mirror ? 60 : 30, col0 = (unsigned) (tx0 & cmask);
        unsigned rr0 = (unsigned) (((ty0 % (long) pr) + pr) % pr);  /* nametable row of world row ty0 */
        uint8_t tchg[256];                  /* with a changed CHR bank: whether a tile number's pixels changed */
        int c0 = clamp_int(p->tx0 - tx0, ncols), c1 = clamp_int(p->tx1 - tx0, ncols);  /* held before */
        int r0 = clamp_int(p->ty0 - ty0, nrows), r1 = clamp_int(p->ty1 - ty0, nrows);
        for (i = 0; i < 4; i++)
            if (changed[(table >> 10) + i])
                any_changed = 1;
        if (any_changed) {
            /* a background CHR bank changed: the tiles whose pixels differ
               (none, maybe) */
            any_changed = 0;
            for (i = 0; i < 4; i++) {
                unsigned slot = (table >> 10) + i;
                if (changed[slot]) {
                    tile_diff(p->slotbank[slot], bank_of[slot], tchg + i * 64);
                    if (memchr(tchg + i * 64, 1, 64))
                        any_changed = 1;
                } else
                    memset(tchg + i * 64, 0, 64);
            }
        }
        /* (redo is all 0 here: each row's marked range is cleared after it is drawn) */
        memset(redo_lo, 255, sizeof redo_lo);
        memset(redo_hi, 0, sizeof redo_hi);
        for (r = 0; r < nrows; r++)
            if (r < r0 || r >= r1)
                mark_cols(r, 0, ncols);
            else {
                mark_cols(r, 0, c0);
                mark_cols(r, c1, ncols);
            }
        nkeep = keep_candidates(p, split, top, clipfill);
        for (i = 0; i < p->nover; i++) {
            /* (in tiles from the top left visible one, 16-bit: the
               rectangles are near the camera) */
            const struct wrect *w = &p->over[i];
            int xa = clamp8((int) (w->x0 - bx), ncols), xb = clamp8((int) (w->x1 - 1 - bx) + 8, ncols);
            int ya = clamp8((int) (w->y0 - by), nrows), yb = clamp8((int) (w->y1 - 1 - by) + 8, nrows);
            if (p->over_spr[i] >= 0 && spr_keep[p->over_spr[i]])
                continue;                   /* (checked below) */
            for (r = ya; r < yb; r++)
                mark_cols(r, xa, xb);
        }
        if (p->strip_ok) {
            /* what may be backdrop of the strips, where it is uncovered:
               right of this frame's strip (the camera moved left); all of
               it if there is no strip now or its lines changed (this
               frame's strip then gets filled whole) */
            long sx0 = p->strip_lo, sx1 = p->strip_x + 8;
            if (clipfill && p->strip_y0 == cam_y && p->strip_y1 == cam_y + top && sx0 < cam_x + 8)
                sx0 = cam_x + 8;
            if (sx1 > sx0) {
                int xa = clamp8((int) (sx0 - bx), ncols), xb = clamp8((int) (sx1 - 1 - bx) + 8, ncols);
                int ya = clamp8((int) (p->strip_y0 - by), nrows), yb = clamp8((int) (p->strip_y1 - 1 - by) + 8, nrows);
                for (r = ya; r < yb; r++)
                    mark_cols(r, xa, xb);
            }
        }
        mark_written(p, tx0, ty0, ncols, nrows);
        if (nkeep) {
            /* A sprite is left only if none of the tiles under it is drawn
               for another reason; one that is not left has its tiles drawn
               too, which can stop a neighbour sharing a tile: again until
               none changes */
            int again = 1;
            while (again) {
                again = 0;
                for (i = 0; i < p->nover; i++) {
                    const struct wrect *w = &p->over[i];
                    int t = p->over_spr[i], xa, xb, ya, yb, bad = 0;
                    if (t < 0 || !spr_keep[t])
                        continue;
                    xa = clamp8((int) (w->x0 - bx), ncols); xb = clamp8((int) (w->x1 - 1 - bx) + 8, ncols);
                    ya = clamp8((int) (w->y0 - by), nrows); yb = clamp8((int) (w->y1 - 1 - by) + 8, nrows);
                    for (r = ya; r < yb && !bad; r++) {
                        unsigned rr = (rr0 + (unsigned) r) % pr;
                        unsigned rowni = rr < 30 ? rr << 5 : 0x400 | ((rr - 30) << 5);
                        for (c = xa; c < xb && !bad; c++) {
                            unsigned col = (col0 + (unsigned) c) & cmask;
                            bad = redo[r][c] ||
                                  (any_changed && tchg[hw_vram[rowni + (mmc3_mirror ? col : ((col & 32) << 5) | (col & 31))]]);
                        }
                    }
                    if (bad) {
                        spr_keep[t] = 0;
                        for (r = ya; r < yb; r++)
                            mark_cols(r, xa, xb);
                        again = 1;
                    }
                }
            }
        }
        prof(7);
        /* the tile rows drawn under this frame's strip (columns 0 and,
           unless the camera is on a tile boundary, 1), for mx_frame */
        strip_all = any_changed;
        for (r = 0; r < nrows; r++)
            strip_rows[r] = (uint8_t) (redo[r][0] | ((cam_x & 7) && ncols > 1 ? redo[r][1] : 0));
        {
            /* Rows stepped in 16-bit arithmetic: the nametable row rr of
               world row ty0 + r, and the VRAM address of its first tile.
               Without a changed CHR bank, memchr finds the tiles to draw;
               with one, every visible tile is looked at (tchg: whether a
               tile number's bank changed). */
            unsigned rr = rr0;
            unsigned vrow = region + (unsigned) offset_of(p, tx0 * 8, ty0 * 8);
            uint8_t bankt[4];               /* the CHR banks of the background table's 4 slots */
            struct cell_run cr;             /* (the fields that stay, set once) */
            int rd_clear;
            for (i = 0; i < 4; i++)
                bankt[i] = (uint8_t) bank_of[(table >> 10) + i];
            cr.tchg = any_changed ? tchg : NULL;     /* (NULL: mx_cells passes over unmarked cells fast) */
            cr.bankt = bankt;
            cr.keys = ck_key;
            ck_flush();
            latch_on();
            for (r = 0; r < nrows; r++, vrow += 8 * MX_PITCH, rr = rr + 1 == pr ? 0 : rr + 1) {
                const uint8_t *rd = redo[r];
                unsigned rowni = rr < 30 ? rr << 5 : 0x400 | ((rr - 30) << 5);
                int end;
                /* the row's cells are at most three runs of consecutive
                   nametable bytes (a nametable is 32 cells across); without a
                   changed bank only from its first marked cell to its last
                   (mx_cells passes over the others), and a row without any
                   is skipped */
                if (any_changed) {
                    c = 0;
                    end = ncols;
                } else {
                    if (redo_lo[r] > redo_hi[r])
                        continue;
                    c = redo_lo[r];
                    end = redo_hi[r] + 1;
                }
                rd_clear = redo_lo[r] <= redo_hi[r];
                while (c < end) {
                    unsigned col = (col0 + (unsigned) c) & cmask, ni, len;
                    ni = rowni + (mmc3_mirror ? col : ((col & 32) << 5) | (col & 31));
                    len = 32 - (col & 31);
                    if (len > (unsigned) (end - c))
                        len = (unsigned) (end - c);
                    /* (run_cells, inline) */
                    cr.nt = &hw_vram[ni];
                    cr.rd = rd + c;
                    cr.n = len;
                    cr.arow = &hw_vram[(ni & 0x400) | 0x3C0 | ((ni >> 4) & 0x38)];
                    cr.shrow = (ni >> 4) & 4;
                    cr.cx = ni & 31;
                    cr.dst = vrow + 2 * (unsigned) c;
                    cr.drawn = 0;
                    while (cr.n && cells(&cr)) {
                        latch_off();
                        cached_tile(cr.dst, cr.key);    /* decoded into the cache */
                        ck_flush();
                        latch_on();
                        cr.n--;
                        cr.nt++;
                        cr.rd++;
                        cr.cx++;
                        cr.dst += 2;
                    }
                    mx_tiles_drawn += cr.drawn;
                    c += (int) len;
                }
                if (rd_clear)               /* (for next time: the row's marks, all within lo..hi) */
                    memset(&redo[r][redo_lo[r]], 0, (size_t) (redo_hi[r] - redo_lo[r] + 1));
            }
            latch_off();
        }
        ck_flush();
    }
    p->tx0 = tx0; p->tx1 = tx1; p->ty0 = ty0; p->ty1 = ty1;
    p->last_tiles = mx_tiles_drawn;
    p->any_dirty = 0;                   /* (mark_written cleared the bytes) */
    for (i = 0; i < 8; i++)
        p->slotbank[i] = (uint8_t) bank_of[i];
    p->table = table;
    p->mirror = mmc3_mirror;
    p->nover = 0;

}

void mx_frame(int pg, struct mx_view *view)
{
    struct page *p = &pages[pg];
    unsigned region = MX_PAGE(pg), start, pan, table;
    const struct band *b0 = &frame_bands[0];
    uint16_t vs[FRAME_MAX_BANDS];
    int n = frame_nbands, status, split, top, i;
    long ox, oy;                    /* world position of the screen's top left, for the overdraw */

    prof(-1);
    mx_tiles_drawn = 0;
    mx_rebased = 0;
    mx_copied = 0;
    init_bits();
    VGA_BEGIN();
    band_starts(vs);
    camera(b0, vs[0]);
    set_line_bands();
    memset(spr_keep, 0, sizeof spr_keep);
    prof(5);
    table = (b0->ctrl & 0x10) ? 0x1000 : 0;

    /* the last band shows through the split if the status area can hold it */
    status = n >= 2 && frame_bands[n - 1].y0 >= 240 - (int) MX_STATUS_LINES && frame_bands[n - 1].y0 < 240;
    split = status ? frame_bands[n - 1].y0 : 240;
    top = n >= 2 ? frame_bands[1].y0 : 240;          /* band 0 shows lines 0..top-1 */
    if (top > 240)
        top = 240;
    if (status) {
        /* the status bar: same band, some cells written: redraw those now,
           before the written bits are cleared; anything else: whole, below */
        const struct band *bs = &frame_bands[n - 1];
        if (status_ok && status_v == vs[n - 1] && bg_same(&status_band, bs)) {
            if (status_written(vs[n - 1], split)) {
                status_cells((unsigned) (MX_STATUS - (unsigned) split * MX_PITCH), bs, vs[n - 1], split);
                mx_status_full[1]++;
            }
        } else
            status_ok = 0;
    }
    merge_dirty();                      /* (which clears hw_nt_dirty) */
    hw_nt_any = 0;
    prof(6);

    if (!(b0->mask & 0x08)) {
        /* Background off in the playfield (between screens): its lines are
           all backdrop. The page is filled once, from its region's start,
           and later frames only erase what was drawn over it (noted in
           screen coordinates: ox = oy = 0). When the background comes back
           the page is redrawn from scratch. */
        start = region;
        pan = 0;
        ox = oy = 0;
        if (!p->blank || p->blank_top != top) {
            fill(start, 0, 0, 256, 0, top, 0);
            p->blank = 1;
            p->blank_top = top;
        } else
            for (i = 0; i < p->nover; i++) {
                const struct wrect *w = &p->over[i];
                fill(start, 0, clamp_int(w->x0, 256), clamp_int(w->x1, 256), clamp_int(w->y0, top),
                     clamp_int(w->y1, top), 0);
            }
        p->nover = 0;
        p->valid = 0;
        p->strip_ok = 0;
        prof(1);
    } else {
        playfield(p, region, b0, table, top, split, (b0->mask & 0x0A) == 0x08);
        prof(1);
        start = region + (unsigned) offset_of(p, cam_x, cam_y);
        pan = (unsigned) ((cam_x - p->ox) & 3);
        ox = cam_x;
        oy = cam_y;
    }

    /* screen-space drawing over the playfield, noted for next time */
    if (attr_lines(vs[0]) && !p->blank) {
        /* Scrolled into the attribute rows (the title intro): the world
           model has no such rows; the camera puts row 0 below them, and
           they are drawn here */
        int l = attr_lines(vs[0]) < top ? attr_lines(vs[0]) : top;
        band_bg(start, pan, b0, vs[0], 0, l);
        add_over(p, ox, oy, ox + 256, oy + l, -1);
    }
    if ((b0->mask & 0x0A) == 0x08) {                        /* backdrop in the left 8 pixels */
        if (p->blank) {
            fill(start, pan, 0, 8, 0, top, 0);
            add_over(p, ox, oy, ox + 8, oy + top, -1);
        } else if (!p->strip_ok || strip_all || attr_lines(vs[0]) || p->strip_y0 != cam_y ||
                   p->strip_y1 != cam_y + top) {
            fill(start, pan, 0, 8, 0, top, 0);
        } else {
            /* the last strip is still there, but for the tiles drawn
               under it since and the part new to it */
            long ty0 = floor8(cam_y);
            int r = 0, nrows = (int) (floor8(cam_y + top - 1) + 1 - ty0);
            if (p->strip_x < cam_x)
                fill(start, pan, p->strip_x + 8 - cam_x > 0 ? (int) (p->strip_x + 8 - cam_x) : 0, 8, 0, top, 0);
            else if (p->strip_x > cam_x)
                fill(start, pan, 0, p->strip_x - cam_x < 8 ? (int) (p->strip_x - cam_x) : 8, 0, top, 0);
            while (r < nrows) {
                int e, y0, y1;
                if (!strip_rows[r]) {
                    r++;
                    continue;
                }
                for (e = r + 1; e < nrows && strip_rows[e]; e++)
                    ;
                y0 = (int) ((ty0 + r) * 8 - cam_y);
                y1 = (int) ((ty0 + e) * 8 - cam_y);
                fill(start, pan, 0, 8, y0 < 0 ? 0 : y0, y1 > top ? top : y1, 0);
                r = e;
            }
        }
        p->strip_ok = !p->blank;
        p->strip_x = cam_x;
        p->strip_lo = floor8(cam_x) * 8;        /* the leftmost tile column held */
        p->strip_y0 = cam_y;
        p->strip_y1 = cam_y + top;
    } else
        p->strip_ok = 0;
    for (i = 1; i < n; i++) {                                /* bands between: drawn whole */
        int y0 = frame_bands[i].y0, y1 = i + 1 < n ? frame_bands[i + 1].y0 : 240;
        if (status && i == n - 1)
            break;
        if (y1 > 240)
            y1 = 240;
        if (y1 > y0) {
            band_bg(start, pan, &frame_bands[i], vs[i], y0, y1);
            add_over(p, ox, oy + y0, ox + 256, oy + y1, -1);
        }
    }
    prof(2);
    /* the status bar area, if anything in it changed */
    if (status) {
        const struct band *bs = &frame_bands[n - 1];
        unsigned sbase = (unsigned) (MX_STATUS - (unsigned) split * MX_PITCH);
        if (!status_ok || status_v != vs[n - 1] || !bg_same(&status_band, bs)) {
            mx_status_full[status_band.y0 == 0 ? 0 : status_v != vs[n - 1] ? 2 : 3]++;
            band_bg(sbase, 0, bs, vs[n - 1], split, 240);
            status_band = *bs;
            status_v = vs[n - 1];
            status_ok = 1;
        } else
            if (!nst)
                ;
            else if (bs->mask & 0x08)           /* erase last frame's sprites there */
                status_erase(sbase, bs, vs[n - 1], split);
            else
                for (i = 0; i < nst; i++) {     /* (background off: the backdrop) */
                    uint16_t v = vs[n - 1];
                    int y;
                    for (y = split; y < st_rect[i][1]; y++)
                        v = next_line(v);
                    band_bg_cols(sbase, 0, bs, v, st_rect[i][1], st_rect[i][3], st_rect[i][0], st_rect[i][2]);
                }
    }
    prof(3);
    /* sprites last; those in the status area are erased by redrawing it
       next frame */
    sprites(start, pan, split, (unsigned) (MX_STATUS - (unsigned) split * MX_PITCH), vs);
    for (i = 0; i < nspr; i++) {
        /* (add_over, inline: four long arguments a sprite) */
        if (p->nover < 80) {
            struct wrect *r = &p->over[p->nover];
            p->over_spr[p->nover++] = (signed char) spr_idx[i];
            r->x0 = ox + spr_rect[i][0];
            r->y0 = oy + spr_rect[i][1];
            r->x1 = ox + spr_rect[i][2];
            r->y1 = oy + spr_rect[i][3];
        } else {
            p->valid = 0;
            p->blank = 0;
        }
    }
    /* what this page now shows of the sprites */
    if (!p->blank) {
        p->spr_ok = 1;
        p->spr_cx = cam_x;
        p->spr_cy = cam_y;
        p->spr_split = split;
        p->spr_nbands = n;
        if (nspr >= KEEP_MIN) {         /* (keep_candidates looks at them only then) */
            memcpy(p->spr_bands, frame_bands, sizeof p->spr_bands);
            memcpy(p->spr_oam, hw_oam, sizeof p->spr_oam);
        }
        memset(p->spr_drawn, 0, sizeof p->spr_drawn);
        for (i = 0; i < nspr; i++)
            p->spr_drawn[spr_idx[i] >> 3] |= (uint8_t) (1 << (spr_idx[i] & 7));
        p->spr_count = nspr;
    } else
        p->spr_ok = 0;
    prof(4);
    view->start = start;
    view->pan = pan;
    view->split = split;
}

void mx_reset(void)
{
    unsigned long a;
    VGA_BEGIN();
    VGA_MASK(15);
    for (a = 0; a < 0x10000ul; a++)
        VGA_PUT((unsigned) a, MX_BLACK);
    pages[0].valid = pages[1].valid = 0;
    pages[0].blank = pages[1].blank = 0;
    pages[0].spr_ok = pages[1].spr_ok = 0;
    status_ok = 0;
    cam_ok = 0;
    ck_forget();
    sc_forget();
}

void mx_forget(int pg)
{
    pages[pg].valid = 0;
    pages[pg].spr_ok = 0;
    pages[pg].blank = 0;
    status_ok = 0;
}

int mx_dac(uint8_t *dac)
{
    static uint8_t last[33 * 3], last_pal[32];
    static int have;
    int i;
    /* (nearly every frame: the game's palette as it was, so the DAC too) */
    if (have && !memcmp(last_pal, hw_palette, sizeof last_pal))
        return 0;
    memcpy(last_pal, hw_palette, sizeof last_pal);
    have = 1;
    for (i = 0; i < 32; i++) {
        const uint8_t *c = nes_rgb[hw_palette[i] & 0x3F];
        dac[i * 3] = (uint8_t) (c[0] >> 2);
        dac[i * 3 + 1] = (uint8_t) (c[1] >> 2);
        dac[i * 3 + 2] = (uint8_t) (c[2] >> 2);
    }
    dac[96] = dac[97] = dac[98] = 0;
    if (!memcmp(last, dac, sizeof last))
        return 0;
    memcpy(last, dac, sizeof last);
    return 1;
}
