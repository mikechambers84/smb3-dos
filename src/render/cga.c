/* CGA renderer: the game in CGA's 320x200 4-colour mode.
 *
 * Draws from the same PPU state as the Mode X renderer (mx.c): the frame's
 * bands (frame.c), the nametables, palette and sprite memory the stub
 * keeps (hw_stub.c), the CHR banks (chr_bank). CGA has 16 KB of video
 * memory, one screen, no page flipping, no split screen and scrolling
 * only by 8 pixels, so everything is drawn by the CPU in ordinary memory
 * and the card gets only the bytes that changed: smooth scrolling changes
 * 10-35% of them a frame (sky and solid backgrounds stay the same).
 *
 * The picture (cga.h): 256 pixels of each line, centred; the playfield's
 * NES lines 24-191 (the ground at the bottom matters more than the sky
 * at the top), then 32 lines of the status bar from 4 lines below its
 * split (240 lines do not fit in 200). Each picture line shows one
 * NES line, with that line's band (its scroll, CHR banks, mask) and the
 * PPU address v it has, as the PPU steps it.
 *
 * Colours: by brightness, pixel values 0 (black), 2, 1, 3 from the darkest
 * (the front end's palettes keep that order: by default black, red, cyan
 * and white): each NES colour is the nearest of 7 levels, the 4 colours
 * and the 50/50 mixes between neighbours (0-2, 2-1, 1-3), the mixes as a
 * checkerboard anchored to the tile, so it moves with the scenery. The
 * backdrop is one of the 4 colours, never a mix (a solid colour shifted
 * is the same; a checkerboard shifted one pixel is not).
 *
 * The playfield is kept composed in a strip that follows the camera over
 * the world (the nametables' plane, unwrapped frame to frame): 33 tile
 * columns by 168 lines, circular both ways, in 4 copies shifted by 0-3
 * pixels (CGA has 4 pixels a byte), so a line at any scroll is 64 bytes
 * copied. When the camera moves, only the lines and tile columns coming
 * into view are composed; nametable bytes written and CHR banks switched
 * recompose the cells they change. The playfield's lines that do not
 * show the strip (another band, the attribute rows the title scrolls
 * through: rare) are composed each frame; the status bar's lines are
 * composed whole and kept while what they show stays the same.
 *
 * Each frame, the lines that may have changed (the camera moved, cells
 * recomposed, sprites on them this frame or last) are put together (the
 * background, the sprites over it in OAM order: the first to claim a
 * pixel shows, behind-background sprites only over the backdrop, no limit
 * of 8 a line), compared with what the card shows and the differing bytes
 * written.
 *
 * Buffers (far): the strip with the tile cache (a tile's 8 rows as CGA
 * pixels for a palette, 2 bytes a row, and their opaque pixels), the
 * status bar's lines, what the card shows, the sprite rows. The hot loops
 * are in cgaa.asm on DOS (rows of tiles into the strip, the shifted
 * copies, the sprites, comparing and writing); the C here does the same
 * on the PC, where lockstep -C checks every frame against its lines
 * composed whole (cga_check_frame). */
#include <string.h>
#include "cpu.h"
#include "hw_stub.h"
#include "frame.h"
#include "cga.h"

#if defined(__I86__) || defined(_M_I86)
#define fmemcpy  _fmemcpy
#define fmemset  _fmemset
#define fmemcmp  _fmemcmp
#else
#define fmemcpy  memcpy
#define fmemset  memset
#define fmemcmp  memcmp
uint8_t cgasim_mem[0x4000];
uint8_t cga_nes[CGA_LINES][256];
#endif

unsigned long cga_bytes, cga_bglines, cga_bgframes, cga_misses, cga_cells;
unsigned long cga_stat[8];
static unsigned rc_cause;                   /* cga_stat[] slot of the cells recomposed now */
static int rc_eager;                        /* cells recomposed: their shifted copies derived now (scrolling) */
static unsigned nt_hits;                    /* cells recomposed this frame for nametable bytes written */
uint8_t cga_nes_line[CGA_LINES];

/* DOS: the time of each part of cga_frame (PIT clocks), when cga_prof_on */
#if defined(__I86__) || defined(_M_I86)
unsigned long vf_read(void);
unsigned long cga_prof[CGA_PROF_N];
int cga_prof_on;
static unsigned long prof_t;
#define PROF_START()  do { if (cga_prof_on) prof_t = vf_read(); } while (0)
#define PROF(i)       do { if (cga_prof_on) { unsigned long n_ = vf_read(); cga_prof[i] += n_ - prof_t; prof_t = n_; } } while (0)
#define PROF_T()      (cga_prof_on ? vf_read() : 0)
#define PROF_ACC(i, t) do { if (cga_prof_on) cga_prof[i] += vf_read() - (t); } while (0)
#else
#define PROF_T()      0
#define PROF_ACC(i, t) ((void) (t))
#define PROF_START()  ((void) 0)
#define PROF(i)       ((void) 0)
#endif

static uint8_t CGA_FAR shown[CGA_LINES][CGA_W];
static uint8_t whole[CGA_LINES];            /* write the line whole (the card's contents unknown) */

/* ---- colours ------------------------------------------------------------------ */

/* The 7 levels as the pixel values of a checkerboard's two phases */
static const uint8_t lvl_a[7] = {0, 0, 2, 2, 1, 1, 3}, lvl_b[7] = {0, 2, 2, 1, 1, 3, 3};
static uint8_t lvl_of[64];                  /* NES colour -> level */
static uint8_t solid_of[64];                /* NES colour -> the nearest of the 4 colours (the backdrop) */
static uint8_t pal_a[32], pal_b[32];        /* this frame's palette entries -> pixel values */
static uint8_t last_pal[32];
static int pal_ok;
static unsigned back;                       /* the backdrop's byte (4 pixels) */
static unsigned pal_changed;                /* this frame: the background palettes whose colours 1-3 changed (bit p) */
static uint8_t pal_cmask[4];                /* and which of their colours (bit c) */

static void init_colours(void)
{
    /* brightness (0-255) of the 4 colours and the mixes */
    static const int lum[7] = {0, 77, 155, 180, 204, 230, 255};
    int i, k;
    for (i = 0; i < 64; i++) {
        int y = (int) ((77u * nes_rgb[i][0] + 151u * nes_rgb[i][1] + 28u * nes_rgb[i][2]) >> 8), best = 0;
        for (k = 1; k < 7; k++)
            if ((y > lum[k] ? y - lum[k] : lum[k] - y) < (y > lum[best] ? y - lum[best] : lum[best] - y))
                best = k;
        lvl_of[i] = (uint8_t) best;
        best = 0;
        for (k = 2; k < 7; k += 2)              /* the solid levels: 0, 2, 4, 6 */
            if ((y > lum[k] ? y - lum[k] : lum[k] - y) < (y > lum[best] ? y - lum[best] : lum[best] - y))
                best = k;
        solid_of[i] = (uint8_t) best;
    }
}

/* ---- the tile cache --------------------------------------------------------------- */

struct ctile {
    uint16_t w[8];                          /* a row's 8 pixels, 2 bits each, the leftmost in bits 15-14 */
    uint8_t m[8];                           /* its opaque pixels, bit 7 the leftmost */
};
#define TC_SETS 64
#define TC_WAYS 4

/* The playfield strip (below): its size */
#define SH  CGA_PF                          /* lines */
#define SC  33                              /* tile columns */
#define SW  (SC * 2)                        /* bytes a line */

/* One far segment for the strip and the tile cache (cgaa.asm reaches
   both with one segment register): strip[k][r][j], the pixels
   4j+k..4j+k+3 of strip line r (mod 264). (Which pixels are not the
   backdrop, for the rare sprite behind the background, is composed again
   from the nametables when needed: not kept, to save memory.) */
static struct {
    uint8_t c[4][SH][SW];
    struct ctile tc[TC_SETS * TC_WAYS];
} CGA_FAR big;
#define strip    big.c
#define tc       big.tc
static uint16_t CGA_FAR tc_key[TC_SETS * TC_WAYS];  /* bank << 9 | tile << 3 | sprite << 2 | palette; 0xFFFF empty */
static uint8_t tc_next[TC_SETS];

static unsigned tc_last_key = 0xFFFF;       /* the tile looked up last (neighbours are often the same) */
static struct ctile CGA_FAR *tc_last;

static void tc_forget(void)
{
    fmemset(tc_key, 0xFF, sizeof tc_key);
    tc_last_key = 0xFFFF;
}

/* The tile 'tile' (0-63) of CHR bank 'bank' with palette 'pal' (0-3) of
   the background (spr 0: colour 0 the backdrop) or the sprites (colour 0
   transparent) */
/* The cache's entry for key (bank << 9 | tile << 3 | sprite << 2 |
   palette), or 0 if it has none (nothing replaced) */
static struct ctile CGA_FAR *tc_find(unsigned key)
{
    unsigned w, i;
    if (key == tc_last_key)
        return tc_last;
    w = (((key >> 3) ^ (key >> 9) ^ (key << 4)) & (TC_SETS - 1)) * TC_WAYS;
    for (i = 0; i < TC_WAYS; i++)
        if (tc_key[w + i] == key) {
            tc_last_key = key;
            return tc_last = &tc[w + i];
        }
    return 0;
}

static const struct ctile CGA_FAR *tile_of(unsigned bank, unsigned tile, unsigned spr, unsigned pal)
{
    unsigned key = bank << 9 | tile << 3 | spr << 2 | pal;
    unsigned set, i, r;
    struct ctile CGA_FAR *t = tc_find(key);
    const uint8_t ROMDATA *p;
    if (t)
        return t;
    set = ((key >> 3) ^ (key >> 9) ^ (key << 4)) & (TC_SETS - 1);
    i = set * TC_WAYS + tc_next[set];
    tc_next[set] = (uint8_t) ((tc_next[set] + 1) & (TC_WAYS - 1));
    tc_key[i] = (uint16_t) key;
    t = &tc[i];
    tc_last_key = key;                      /* (the entry it replaced may have been tc_last) */
    tc_last = t;
    p = chr_bank(bank) + tile * 16;
    cga_misses++;
    for (r = 0; r < 8; r++) {
        unsigned lo = p[r], hi = p[r + 8], wv = 0, m = 0, x;
        for (x = 0; x < 8; x++) {
            unsigned c = ((lo >> (7 - x)) & 1) | (((hi >> (7 - x)) & 1) << 1);
            unsigned e = c ? (spr ? 16 : 0) + pal * 4 + c : 0;
            wv = (wv << 2) | ((x + r) & 1 ? pal_a[e] : pal_b[e]);
            m = (m << 1) | (c != 0);
        }
        t->w[r] = (uint16_t) wv;
        t->m[r] = (uint8_t) m;
    }
    return t;
}

/* ---- PPU memory (as mx.c) ------------------------------------------------------------ */

static unsigned chr_for(const struct band *b, unsigned a)
{
    unsigned slot = (a >> 10) & 7;
    if (b->chr_mode)
        slot ^= 4;
    if (slot < 4)
        return (b->chr[slot >> 1] & 0xFE) | (slot & 1);
    return b->chr[2 + (slot - 4)];
}

#define NT_INDEX(a)  (mmc3_mirror ? ((((a) >> 1) & 0x400) | ((a) & 0x3FF)) : ((a) & 0x7FF))
#define NI_PAL(ni)   ((hw_vram[((ni) & 0x400) | 0x3C0 | (((ni) >> 4) & 0x38) | (((ni) >> 2) & 7)] \
                       >> ((((ni) >> 4) & 4) | ((ni) & 2))) & 3)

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

/* Which of the 64 tiles of 1 KB CHR banks a and b differ (out[t] = 1), as
   mx.c: a bank animation changes few tiles' pixels; the last pairs looked
   at are remembered (an animation cycles through a few banks) */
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
            if (fmemcmp(pa + t * 16, pb + t * 16, 16))
                td_cache[i].m[t >> 3] |= (uint8_t) (1 << (t & 7));
        td_cache[i].a = (uint8_t) a;
        td_cache[i].b = (uint8_t) b;
        td_cache[i].ok = 1;
    }
    for (t = 0; t < 64; t++)
        out[t] = (uint8_t) ((td_cache[i].m[t >> 3] >> (t & 7)) & 1);
}

static uint8_t line_band[240];
static uint16_t line_v[240];
static uint8_t cga_of[240];                 /* the picture line showing each NES line, or 0xFF */

/* Each NES line's band and v (band_starts and set_line_v in mx.c); which
   NES line each picture line shows */
static struct band lines_bands[FRAME_MAX_BANDS];   /* what lines() worked from */
static int lines_n = -1, lines_split = -1;
static void lines(void)
{
    int bi, y = 0, split = 0;
    uint16_t v = frame_bands[0].v;
    if (frame_nbands == lines_n && !memcmp(lines_bands, frame_bands, sizeof(struct band) * frame_nbands))
        return;                             /* (the same as last frame) */
    memcpy(lines_bands, frame_bands, sizeof(struct band) * frame_nbands);
    lines_n = frame_nbands;
    for (bi = 0; bi < frame_nbands && y < 240; bi++) {
        const struct band *b = &frame_bands[bi];
        int y1 = bi + 1 < frame_nbands ? frame_bands[bi + 1].y0 : 240;
        if (bi)
            v = b->keep_y ? (uint16_t) ((v & 0x7BE0) | (b->v & 0x041F)) : b->v;
        if (y1 > 240)
            y1 = 240;
        for (; y < y1; y++) {
            line_band[y] = (uint8_t) bi;
            line_v[y] = v;
            if ((v & 0x7000) != 0x7000)
                v += 0x1000;                /* (the next fine line: most of them) */
            else
                v = next_line(v);
        }
    }
    for (; y < 240; y++) {                  /* (a band past the end: the last carries on) */
        line_band[y] = (uint8_t) (frame_nbands - 1);
        line_v[y] = v;
        v = next_line(v);
    }
    /* the status bar: the last band, starting below the playfield shown */
    if (frame_nbands > 1 && frame_bands[frame_nbands - 1].y0 >= CGA_PF_TOP + CGA_PF &&
        frame_bands[frame_nbands - 1].y0 <= 240 - (CGA_LINES - CGA_PF) - 4)
        split = frame_bands[frame_nbands - 1].y0 + 4;
    if (split == lines_split)
        return;
    lines_split = split;
    memset(cga_of, 0xFF, sizeof cga_of);
    for (y = 0; y < CGA_LINES; y++) {
        int n = y < CGA_PF || !split ? CGA_PF_TOP + y : split + (y - CGA_PF);
        cga_nes_line[y] = (uint8_t) n;
        cga_of[n] = (uint8_t) y;
    }
}

/* ---- a line composed whole -------------------------------------------------------- */

/* Picture line y: the background of its NES line, into out (64 bytes)
   and which of its pixels are not the backdrop into op (32 bytes); the
   palettes it uses (bit p: palette p) */
static unsigned long frame_id;              /* frames drawn: nametables, palette, banks the same within one */
static struct {                             /* the tiles of the tile row composed last */
    unsigned long frame;
    uint16_t v;                             /* (v but its fine y) */
    unsigned x, bank[4], pals;
    struct ctile t[33];                     /* (copies: the cache's entries may be replaced) */
} rowm;

static unsigned bg_line(int y, uint8_t CGA_FAR *out, uint8_t CGA_FAR *op)
{
    int ny = cga_nes_line[y];
    const struct band *b = &frame_bands[line_band[ny]];
    uint16_t v = line_v[ny];
    cga_bglines++;
    if (!(b->mask & 0x08)) {                /* background off */
        fmemset(out, (int) back, CGA_W);
        fmemset(op, 0, 32);
    } else {
        unsigned table = (b->ctrl & 0x10) ? 0x1000 : 0, fine = (v >> 12) & 7, cy = (v >> 5) & 31;
        unsigned px0 = (v & 0x1F) * 8 + b->x, fx = px0 & 7, k, bank_of[4];
        for (k = 0; k < 4; k++)
            bank_of[k] = chr_for(b, table + k * 0x400);
        if (rowm.frame != frame_id || rowm.v != (v & 0x0FFF) || rowm.x != b->x ||
            memcmp(rowm.bank, bank_of, sizeof bank_of)) {
            /* a tile row's 33 tiles, kept for its other lines */
            rowm.frame = frame_id;
            rowm.v = (uint16_t) (v & 0x0FFF);
            rowm.x = b->x;
            memcpy(rowm.bank, bank_of, sizeof bank_of);
            rowm.pals = 0;
            for (k = 0; k < 33; k++) {
                unsigned px = (px0 & ~7u) + k * 8;
                unsigned a = 0x2000 | (v & 0x0800) | ((((v >> 10) & 1) ^ ((px >> 8) & 1)) << 10) | (cy << 5) |
                             ((px >> 3) & 31);
                unsigned ni = NT_INDEX(a), t = hw_vram[ni];
                unsigned pal = NI_PAL(ni);
                rowm.t[k] = *tile_of(bank_of[t >> 6], t & 63, 0, pal);
                rowm.pals |= 1u << pal;
            }
        }
        if (!fx)
            for (k = 0; k < 32; k++) {
                unsigned w = rowm.t[k].w[fine];
                out[2 * k] = (uint8_t) (w >> 8);
                out[2 * k + 1] = (uint8_t) w;
                op[k] = rowm.t[k].m[fine];
            }
        else {
            unsigned sw = 2 * fx, w0 = rowm.t[0].w[fine], m0 = rowm.t[0].m[fine];
            for (k = 0; k < 32; k++) {
                unsigned w1 = rowm.t[k + 1].w[fine], m1 = rowm.t[k + 1].m[fine];
                unsigned w = (w0 << sw) | (w1 >> (16 - sw));
                out[2 * k] = (uint8_t) (w >> 8);
                out[2 * k + 1] = (uint8_t) w;
                op[k] = (uint8_t) ((m0 << fx) | (m1 >> (8 - fx)));
                w0 = w1;
                m0 = m1;
            }
        }
        if (!(b->mask & 0x02)) {            /* the left 8 pixels clipped */
            out[0] = out[1] = (uint8_t) back;
            op[0] = 0;
        }
        return rowm.pals;
    }
    return 0;
}

#if !defined(__I86__) && !defined(_M_I86)
/* The PC tools: picture line y's background as NES colours (from the
   palette entries), into cga_nes */
static void nes_bg_line(int y)
{
    int ny = cga_nes_line[y];
    const struct band *b = &frame_bands[line_band[ny]];
    uint16_t v = line_v[ny];
    unsigned x;
    if (!(b->mask & 0x08))
        memset(cga_nes[y], hw_palette[0] & 0x3F, 256);
    else {
        unsigned table = (b->ctrl & 0x10) ? 0x1000 : 0, fine = (v >> 12) & 7, cy = (v >> 5) & 31;
        unsigned px0 = (v & 0x1F) * 8 + b->x;
        for (x = 0; x < 256; x++) {
            unsigned px = px0 + x;
            unsigned a = 0x2000 | (v & 0x0800) | ((((v >> 10) & 1) ^ ((px >> 8) & 1)) << 10) | (cy << 5) |
                         ((px >> 3) & 31);
            unsigned ni = NT_INDEX(a), t = hw_vram[ni], pa = table + t * 16;
            const uint8_t *p = chr_bank(chr_for(b, pa)) + (pa & 0x3F0);
            unsigned bit = 7 - (px & 7);
            unsigned c = ((p[fine] >> bit) & 1) | (((p[fine + 8] >> bit) & 1) << 1);
            if (x < 8 && !(b->mask & 0x02))
                c = 0;
            cga_nes[y][x] = (uint8_t) (hw_palette[c ? NI_PAL(ni) * 4 + c : 0] & 0x3F);
        }
    }
}
#endif

/* ---- the camera ------------------------------------------------------------------ */

static long cam_x, cam_y;                   /* the world position of NES line CGA_PF_TOP's left pixel */
static int cam_ok, last_nx, last_ny;
static uint8_t cam_mirror;

static int plane_w(void) { return mmc3_mirror ? 256 : 512; }   /* the nametables' plane, repeating */
static int plane_h(void) { return mmc3_mirror ? 480 : 240; }

/* With v in rows 30-31 (the attribute bytes: the title intro scrolls
   through them) the PPU shows them above row 0 of the same nametable, and
   row 0 follows: the lines of those rows at the top (as mx.c) */
static int attr_lines(uint16_t v)
{
    unsigned cy = (v >> 5) & 31;
    return cy >= 30 ? (int) ((32 - cy) * 8 - ((v >> 12) & 7)) : 0;
}

/* Where on the plane a line of band b with address v starts */
static void plane_pos(const struct band *b, uint16_t v, int *nx, int *ny)
{
    int px = plane_w(), py = plane_h(), cy = (v >> 5) & 31;
    *nx = (int) (((v & 0x1F) * 8 + b->x + ((v >> 10) & 1) * 256) % px);
    if (cy >= 30)
        *ny = (((v >> 11) & 1) * 240 - attr_lines(v) + py) % py;
    else
        *ny = (cy * 8 + ((v >> 12) & 7) + ((v >> 11) & 1) * 240) % py;
}

/* Follow the playfield's scroll across the plane's wraps; 1 when the
   camera starts again (the first frame, the mirroring changed) */
static int camera(int nx, int ny)
{
    int px = plane_w(), py = plane_h();
    int reset = !cam_ok || mmc3_mirror != cam_mirror;
    if (reset) {
        cam_x = nx;
        cam_y = ny;
        cam_ok = 1;
        cam_mirror = mmc3_mirror;
    } else {
        cam_x += ((nx - last_nx) % px + px + px / 2) % px - px / 2;
        cam_y += ((ny - last_ny) % py + py + py / 2) % py - py / 2;
    }
    last_nx = nx;
    last_ny = ny;
    return reset;
}

static long floor8(long a)                  /* a / 8, rounded down */
{
    return a >= 0 ? a / 8 : -((-a + 7) / 8);
}

static unsigned pmod(long a, unsigned m)     /* a mod m, 0..m-1 */
{
    long r = a % (long) m;
    return (unsigned) (r < 0 ? r + (long) m : r);
}

/* ---- the playfield strip ----------------------------------------------------------- */

/* (strip: with the tile cache, above) */
static uint8_t row_changed[SH];             /* strip lines composed (wholly or in part) this frame */
static uint8_t stale[SH];                   /* bit k: copy k of the line is to be derived again (from copy 0) */

static int st_ok;                           /* the strip holds the window below */
static long st_tc0, st_y0;                  /* the window: world tile columns st_tc0.., world lines st_y0.. */
static unsigned st_sc0, st_sr0;             /* their strip column and line */
static unsigned st_px0, st_py0;             /* their plane tile column and plane line */
static unsigned st_pcols, st_ph;            /* the plane's tile columns and lines */
static unsigned st_bank[4], st_table;       /* the background CHR banks and pattern table composed from */
static uint8_t st_mirror;

static void set_window(long tc0, long y0)
{
    st_tc0 = tc0;
    st_y0 = y0;
    st_sc0 = pmod(tc0, SC);
    st_sr0 = pmod(y0, SH);
    st_px0 = pmod(tc0, st_pcols);
    st_py0 = pmod(y0, st_ph);
}

/* The nametable byte of plane cell (pcx, pry), its index in hw_vram */
static unsigned cell_ni(unsigned pcx, unsigned pry)
{
    unsigned nty = pry >= 30;
    unsigned a = 0x2000 | nty << 11 | (pcx >> 5) << 10 | (pry - (nty ? 30 : 0)) << 5 | (pcx & 31);
    return NT_INDEX(a);
}

static const struct ctile CGA_FAR *cell(unsigned pcx, unsigned pry)
{
    unsigned ni = cell_ni(pcx, pry), t = hw_vram[ni];
    return tile_of(st_bank[t >> 6], t & 63, 0, NI_PAL(ni));
}

/* The shifted copies of strip line r, bytes j..j+n-1 (mod SW), from copy 0 */
static void derive(unsigned r, unsigned j, unsigned n)
{
    uint8_t CGA_FAR *c0 = strip[0][r], CGA_FAR *c1 = strip[1][r], CGA_FAR *c2 = strip[2][r],
            CGA_FAR *c3 = strip[3][r];
    unsigned nj = j + 1 == SW ? 0 : j + 1, ab;
    for (; n; n--) {
        ab = (unsigned) c0[j] << 8 | c0[nj];
        c1[j] = (uint8_t) (ab >> 6);
        c2[j] = (uint8_t) (ab >> 4);
        c3[j] = (uint8_t) (ab >> 2);
        j = nj;
        if (++nj == SW)
            nj = 0;
    }
}

#if defined(__I86__) || defined(_M_I86)
/* cgaa.asm: copy k of a strip line from copy 0 (si: copy 0's line, di:
   copy k's, dx: their segment, cx = 8 - 2k) */
void cga_derive(unsigned c0, unsigned ck, unsigned seg, unsigned shift);
#pragma aux cga_derive "*" parm [si] [di] [dx] [cx] modify [ax bx cx dx si di es];
/* cgaa.asm: n rows of a tile into the strip's lines, one column (the
   offsets in big's segment: the first row's pixels, copy 0's byte 2s of
   the first line); with eager, the shifted copies' 3 bytes around it
   derived too (columns 1-31 only) */
struct rows_job { uint16_t w, c0, n, wrap, changed, stale; };
void cga_rows(struct rows_job *job, unsigned seg, unsigned eager);
#pragma aux cga_rows "*" parm [bx] [dx] [ax] modify [ax bx cx dx si di es];
#endif

/* Copy k (1-3) of strip line r, all of it */
static void derive_copy(unsigned r, unsigned k)
{
#if defined(__I86__) || defined(_M_I86)
    cga_derive(FP_OFF(strip[0][r]), FP_OFF(strip[k][r]), FP_SEG(strip[0][r]), 8 - 2 * k);
#else
    const uint8_t *c0 = strip[0][r];
    uint8_t *ck = strip[k][r];
    unsigned j, sh = 8 - 2 * k;
    for (j = 0; j < SW - 1; j++)
        ck[j] = (uint8_t) (((unsigned) c0[j] << 8 | c0[j + 1]) >> sh);
    ck[SW - 1] = (uint8_t) (((unsigned) c0[SW - 1] << 8 | c0[0]) >> sh);
#endif
}

/* Rows f..f+n-1 of tile ct into strip lines r.. (round the strip's end),
   column s; their shifted copies derived now (eager: a column coming
   into view, the copies are all shown in turn as the camera moves on)
   or when shown */
static void put_rows(const struct ctile CGA_FAR *ct, unsigned f, unsigned n, unsigned r, unsigned s, int eager)
{
#if defined(__I86__) || defined(_M_I86)
    if (!eager || (s && s < SC - 1)) {
        static struct rows_job j;           /* (in the data segment: cga_rows reads it through ds) */
        j.w = FP_OFF(&ct->w[f]);
        j.c0 = FP_OFF(&strip[0][r][2 * s]);
        j.n = n;
        j.wrap = SH - r;
        j.changed = FP_OFF((uint8_t __far *) (row_changed + r));
        j.stale = FP_OFF((uint8_t __far *) (stale + r));
        cga_rows(&j, FP_SEG(&big), eager);
        return;
    }
#endif
    for (; n; n--, f++) {
        uint8_t CGA_FAR *c0 = strip[0][r];
        unsigned w = ct->w[f];
        c0[2 * s] = (uint8_t) (w >> 8);
        c0[2 * s + 1] = (uint8_t) w;
        row_changed[r] = 1;
        if (eager)
            derive(r, s ? 2 * s - 1 : SW - 1, 3);
        else
            stale[r] = 0x0E;
        if (++r == SH)
            r = 0;
    }
}

/* The window's tile columns c0..c1-1, its lines d0..d1-1 */
static void compose_block(unsigned c0, unsigned c1, unsigned d0, unsigned d1, int eager)
{
    unsigned c;
    for (c = c0; c < c1; c++) {
        unsigned s = (st_sc0 + c) % SC, pcx = (st_px0 + c) % st_pcols, d = d0;
        unsigned r = (st_sr0 + d0) % SH, py = (st_py0 + d0) % st_ph;
        while (d < d1) {
            unsigned f = py & 7, n = 8 - f;
            if (n > d1 - d)
                n = d1 - d;
            put_rows(cell(pcx, py >> 3), f, n, r, s, eager);
            cga_cells++;
            d += n;
            if ((py += n) >= st_ph)
                py -= st_ph;
            if ((r += n) >= SH)
                r -= SH;
        }
    }
}

/* Plane cell (pcx, pry) again wherever the window shows it */
static void recompose_cell(unsigned pcx, unsigned pry)
{
    unsigned c = pcx - st_px0, d = pry * 8 - st_py0, f, n, r, s;
    const struct ctile CGA_FAR *ct;
    if ((int) c < 0)
        c += st_pcols;
    if (c >= SC)
        return;
    if ((int) d < 0)
        d += st_ph;
    /* the cell's lines in the window: from its top, or (the window's top
       inside the cell) to its bottom */
    if (d < SH) {
        f = 0;
        n = SH - d < 8 ? SH - d : 8;
    } else if (d + 8 > st_ph) {
        f = st_ph - d;
        n = 8 - f;
        d = 0;
    } else
        return;
    ct = cell(pcx, pry);
    cga_cells++;
    cga_stat[rc_cause]++;
    nt_hits++;
    if ((r = st_sr0 + d) >= SH)
        r -= SH;
    for (; c < SC; c += st_pcols) {
        if ((s = st_sc0 + c) >= SC)
            s -= SC;
        put_rows(ct, f, n, r, s, rc_eager);
    }
}

/* Which colours (bit c: colour c, 1-3) the strip's background tile t
   has, from its pattern (kept for the strip's banks: tile_uses, 0xFF not
   known yet) */
static uint8_t tile_uses[256];

static unsigned tile_colours(unsigned t)
{
    if (tile_uses[t] == 0xFF) {
        const uint8_t ROMDATA *p = chr_bank(st_bank[t >> 6]) + (t & 63) * 16;
        unsigned r, c1 = 0, c2 = 0, c3 = 0;
        for (r = 0; r < 8; r++) {
            unsigned lo = p[r], hi = p[r + 8];
            c1 |= lo & ~hi;
            c2 |= hi & ~lo;
            c3 |= lo & hi;
        }
        tile_uses[t] = (uint8_t) ((c1 ? 2 : 0) | (c2 ? 4 : 0) | (c3 ? 8 : 0));
    }
    return tile_uses[t];
}

/* The index of the first of n bytes at p that table t marks, or n */
#if defined(__I86__) || defined(_M_I86)
unsigned cga_find(const uint8_t *p, unsigned n, const uint8_t *t);         /* (cgaa.asm) */
#pragma aux cga_find "*" parm [si] [cx] [bx] value [ax] modify [ax cx dx si];
#define FIND cga_find
#else
static unsigned FIND(const uint8_t *p, unsigned n, const uint8_t *t)
{
    unsigned k;
    for (k = 0; k < n && !t[p[k]]; k++)
        ;
    return k;
}
#endif

/* Cells on the same lines composed together (scan_cells): rows cb_f..
   of each, cb_n lines from strip line cb_r; on DOS in one cga_rows_multi */
#define NCB 34
static unsigned cb_f, cb_n, cb_r, cb_count;
#if defined(__I86__) || defined(_M_I86)
static struct { uint16_t w, c0; } cb_cell[NCB];
static struct { uint16_t n, wrap, changed, stale, count, cells; } cb_job;
void cga_rows_multi(void *job, unsigned seg, unsigned eager);         /* (cgaa.asm) */
#pragma aux cga_rows_multi "*" parm [bx] [dx] [ax] modify [ax bx cx dx si di es];
#else
static struct { const struct ctile *ct; unsigned s; } cb_cell[NCB];
#endif

static void flush_cells(void)
{
    if (!cb_count)
        return;
#if defined(__I86__) || defined(_M_I86)
    cb_job.n = cb_n;
    cb_job.wrap = SH - cb_r;
    cb_job.changed = FP_OFF((uint8_t __far *) (row_changed + cb_r));
    cb_job.stale = FP_OFF((uint8_t __far *) (stale + cb_r));
    cb_job.count = cb_count;
    cb_job.cells = FP_OFF((void __far *) cb_cell);
    cga_rows_multi(&cb_job, FP_SEG(&big), rc_eager);
#else
    {
        unsigned i;
        for (i = 0; i < cb_count; i++)
            put_rows(cb_cell[i].ct, cb_f, cb_n, cb_r, cb_cell[i].s, rc_eager);
    }
#endif
    cb_count = 0;
}

/* The window's column c (and c + 32 on a plane 32 columns wide), the
   nametable byte ni: into the batch */
static void scan_hit(unsigned c, unsigned ni)
{
    unsigned t = hw_vram[ni], pal = NI_PAL(ni);
    unsigned key = st_bank[t >> 6] << 9 | (t & 63) << 3 | pal;
    const struct ctile CGA_FAR *ct = tc_find(key);
    if (!ct) {
        flush_cells();                      /* (decoding replaces a cache entry: none waiting may use it) */
        ct = tile_of(st_bank[t >> 6], t & 63, 0, pal);
    }
    cga_cells++;
    cga_stat[rc_cause]++;
    for (; c < SC; c += st_pcols) {
        unsigned s = st_sc0 + c;
        if (s >= SC)
            s -= SC;
        if (rc_eager && (!s || s == SC - 1)) {
            put_rows(ct, cb_f, cb_n, cb_r, s, 1);   /* (the shifted copies' bytes wrap round: in C) */
            continue;
        }
#if defined(__I86__) || defined(_M_I86)
        cb_cell[cb_count].w = FP_OFF(&ct->w[cb_f]);
        cb_cell[cb_count].c0 = FP_OFF(&strip[0][cb_r][2 * s]);
#else
        cb_cell[cb_count].ct = ct;
        cb_cell[cb_count].s = s;
#endif
        if (++cb_count == NCB)
            flush_cells();
    }
}

/* The window's cells showing a tile that tchg marks (if not null) or
   coloured by a palette that pmask marks (bit p: palette p; only those
   whose tile has a colour that changed, pal_cmask) */
static void scan_cells(const uint8_t *tchg, unsigned pmask)
{
    unsigned q, nq = ((st_py0 & 7) + SH + 7) >> 3, prows = st_ph >> 3, pry = st_py0 >> 3;
    unsigned nc = st_pcols < SC ? st_pcols : SC;    /* (a plane 32 columns wide: the 33rd is the 1st) */
    int dtop = -(int) (st_py0 & 7);                 /* the window line of the tile row's top */
    for (q = 0; q < nq; q++, dtop += 8) {
        int d0 = dtop < 0 ? 0 : dtop, d1 = dtop + 8 > SH ? SH : dtop + 8;
        unsigned c = 0, pcx = st_px0;
        cb_f = (unsigned) (d0 - dtop);
        cb_n = (unsigned) (d1 - d0);
        cb_r = st_sr0 + (unsigned) d0;
        if (cb_r >= SH)
            cb_r -= SH;
        while (c < nc) {
            /* the cells in one nametable's row: their bytes follow on */
            unsigned run = 32 - (pcx & 31), ni = cell_ni(pcx, pry), k;
            if (run > nc - c)
                run = nc - c;
            if (tchg) {
                const uint8_t *p = &hw_vram[ni];
                for (k = 0; (k += FIND(p + k, run - k, tchg)) < run; k++)
                    scan_hit(c + k, ni + k);
            }
            if (pmask)
                for (k = 0; k < run; k++)
                    if ((pmask >> NI_PAL(ni + k)) & 1 && (tile_colours(hw_vram[ni + k]) & pal_cmask[NI_PAL(ni + k)]))
                        scan_hit(c + k, ni + k);
            c += run;
            if ((pcx += run) >= st_pcols)
                pcx -= st_pcols;
        }
        flush_cells();
        if (++pry == prows)
            pry = 0;
    }
}

/* The nametable bytes written: the cells they show or colour, where the
   byte changed (against nt_shadow: what the strip was composed from) */
static uint8_t CGA_FAR nt_shadow[0x800];

#define NT_BURST 300                        /* more cells than this written in a frame: compose the strip whole */

/* 0 if the cells were recomposed; 1 if the game wrote more than NT_BURST
   cells in view (a whole screen drawn with the picture on): the strip is
   to be composed whole */
static int nt_cells(void)
{
    unsigned i, j;
    nt_hits = 0;
    for (i = 0; i < sizeof hw_nt_dirty; i++) {
        unsigned bits = hw_nt_dirty[i];
        if (!bits)
            continue;
        for (j = 0; j < 8; j++)
            if (bits & (1 << j)) {
                unsigned ni = i * 8 + j, page = ni >> 10, o = ni & 0x3FF, nv = hw_vram[ni], ov = nt_shadow[ni];
                /* the physical page is nametables 2p and 2p+1 (mirrored
                   horizontally: one plane position) or p and p+2 */
                unsigned pcxb = mmc3_mirror ? 0 : page * 32, pryb = mmc3_mirror ? page * 30 : 0;
                if (nv == ov) {
                    hw_nt_dirty[i] &= (uint8_t) ~(1u << j);     /* (written, not changed: for the other lines too) */
                    continue;
                }
                nt_shadow[ni] = (uint8_t) nv;
                if (o < 0x3C0)
                    recompose_cell(pcxb + (o & 31), pryb + (o >> 5));
                else {
                    /* an attribute byte: the 2x2 cell quarters whose palette changed */
                    unsigned ab = o - 0x3C0, qd, diff = nv ^ ov;
                    for (qd = 0; qd < 4; qd++)
                        if ((diff >> (2 * qd)) & 3) {
                            unsigned r0 = (ab >> 3) * 4 + (qd >> 1) * 2, c0 = (ab & 7) * 4 + (qd & 1) * 2, rr, cc;
                            for (rr = r0; rr < r0 + 2 && rr < 30; rr++)
                                for (cc = c0; cc < c0 + 2; cc++)
                                    recompose_cell(pcxb + cc, pryb + rr);
                        }
                }
                if (nt_hits > NT_BURST)
                    return 1;
            }
    }
    return 0;
}

/* The window composed whole (the copies derived when shown) */
static void compose_whole(void)
{
    compose_block(0, SC, 0, SH, 0);
    fmemcpy(nt_shadow, hw_vram, sizeof nt_shadow);
    cga_bglines += SH;
    st_ok = 1;
    cga_bgframes++;
}

/* Bring the strip to the camera, for the playfield band b */
static void update_strip(const struct band *b, int cam_reset)
{
    unsigned table = (b->ctrl & 0x10) ? 0x1000 : 0, banks[4], k;
    long tc0 = floor8(cam_x), y0 = cam_y;
    for (k = 0; k < 4; k++)
        banks[k] = chr_for(b, table + k * 0x400);
    if (!st_ok || cam_reset || st_mirror != mmc3_mirror || st_table != table ||
        tc0 - st_tc0 >= SC || st_tc0 - tc0 >= SC || y0 - st_y0 >= SH || st_y0 - y0 >= SH) {
        memcpy(st_bank, banks, sizeof st_bank);
        memset(tile_uses, 0xFF, sizeof tile_uses);
        st_table = table;
        st_mirror = mmc3_mirror;
        st_pcols = (unsigned) plane_w() / 8;
        st_ph = (unsigned) plane_h();
        set_window(tc0, y0);
        compose_whole();
        return;
    }
    {
        /* a background CHR bank switched: the cells whose tiles' pixels
           changed (none, maybe); a palette's colours changed: the cells
           it colours */
        uint8_t tchg[256];
        int any = 0, switched = memcmp(banks, st_bank, sizeof banks) != 0;
        for (k = 0; switched && k < 4; k++)
            if (banks[k] != st_bank[k]) {
                tile_diff(st_bank[k], banks[k], tchg + k * 64);
                if (memchr(tchg + k * 64, 1, 64))
                    any = 1;
            } else
                memset(tchg + k * 64, 0, 64);
        memcpy(st_bank, banks, sizeof st_bank);
        if (switched)
            memset(tile_uses, 0xFF, sizeof tile_uses);
        if (any || pal_changed) {
            rc_cause = 3;
            scan_cells(any ? tchg : 0, pal_changed);
        }
    }
    PROF(7);
    if (tc0 != st_tc0 || y0 != st_y0) {
        int dy = (int) (y0 - st_y0), dc = (int) (tc0 - st_tc0);
        unsigned d0 = 0, d1 = SH;
        set_window(tc0, y0);
        /* the lines coming into view, whole; the columns coming into view
           on the lines kept */
        if (dy > 0) {
            compose_block(0, SC, SH - dy, SH, 0);
            d1 = SH - dy;
        } else if (dy < 0) {
            compose_block(0, SC, 0, (unsigned) -dy, 0);
            d0 = (unsigned) -dy;
        }
        cga_bglines += dy < 0 ? -dy : dy;
        cga_stat[6] += dy < 0 ? -dy : dy;
        if (dc > 0)
            compose_block(SC - dc, SC, d0, d1, 1);
        else if (dc < 0)
            compose_block(0, (unsigned) -dc, d0, d1, 1);
        cga_stat[7] += (unsigned long) (dc < 0 ? -dc : dc) * (d1 - d0);
    }
    PROF(5);
    rc_cause = 2;
    if (hw_nt_any && nt_cells())
        compose_whole();
    PROF(6);
}

/* ---- the other lines ------------------------------------------------------------- */

/* The lines below the playfield (the status bar): composed whole into bg,
   kept while what they show stays the same. (A line in the playfield
   that does not show the strip is rare: composed each frame.) */
#define NO  (CGA_LINES - CGA_PF)
static uint8_t CGA_FAR bg[NO][CGA_W];
static uint8_t CGA_FAR bg_op[NO][32];
/* What each was composed from: v, the fine x scroll, the pattern table
   ($2000 bit 4), the background's mask bits (on, left 8 pixels), the
   background CHR banks */
static uint16_t o_v[NO];
static uint8_t o_x[NO], o_ctrl[NO], o_mask[NO];
static uint8_t o_bank[NO][4];
static uint8_t o_ok[NO], o_new[NO];
static uint8_t o_pals[NO];                  /* the palettes each uses */
static uint8_t o_mirror;

/* Which tile numbers' pixels differ between background banks a[] and
   b[] (tchg[t]), the last pair remembered (the status bar's lines all
   ask the same) */
static uint8_t od_a[4], od_b[4], od_ok, od_chg[256];
static const uint8_t *banks_diff(const uint8_t *a, const unsigned *b)
{
    unsigned k;
    for (k = 0; k < 4 && od_ok && od_a[k] == a[k] && od_b[k] == b[k]; k++)
        ;
    if (k < 4) {
        for (k = 0; k < 4; k++) {
            od_a[k] = a[k];
            od_b[k] = (uint8_t) b[k];
            if (a[k] != b[k])
                tile_diff(a[k], b[k], od_chg + k * 64);
            else
                memset(od_chg + k * 64, 0, 64);
        }
        od_ok = 1;
    }
    return od_chg;
}

/* Whether a line of band b with address v shows a tile that tchg marks */
static int line_shows(const struct band *b, uint16_t v, const uint8_t *tchg)
{
    unsigned cy = (v >> 5) & 31, px0 = ((v & 0x1F) * 8 + b->x) & ~7u, k;
    for (k = 0; k < 33; k++) {
        unsigned px = px0 + k * 8;
        unsigned a = 0x2000 | (v & 0x0800) | ((((v >> 10) & 1) ^ ((px >> 8) & 1)) << 10) | (cy << 5) |
                     ((px >> 3) & 31);
        if (tchg[hw_vram[NT_INDEX(a)]])
            return 1;
    }
    return 0;
}

/* Whether nametable bytes a line with address v shows were written: its
   row in its nametable and the next across, and their attribute bytes */
static int nt_row_dirty(uint16_t v)
{
    unsigned cy = (v >> 5) & 31, n;
    if (cy >= 30)
        return 1;
    for (n = 0; n < 2; n++) {
        unsigned nt = ((v >> 10) & 3) ^ n;
        unsigned ri = NT_INDEX(0x2000 | nt << 10 | cy << 5) >> 3;
        unsigned ai = NT_INDEX(0x23C0 | nt << 10 | (cy >> 2) << 3) >> 3;
        if (hw_nt_dirty[ri] | hw_nt_dirty[ri + 1] | hw_nt_dirty[ri + 2] | hw_nt_dirty[ri + 3] | hw_nt_dirty[ai])
            return 1;
    }
    return 0;
}

/* What a tile row's lines share (their band's background banks, whether
   their nametable row was written), worked out once for its 8 lines */
static struct {
    unsigned long frame;
    unsigned band, v;                       /* (v but its fine y) */
    unsigned banks[4];
    int written, attr_written, few;         /* its nametable row written; its attribute bytes; 8 bytes or fewer */
} orow;

/* Whether the attribute bytes of the row of a line with address v (in its
   nametable and the next across) were written */
static int attr_row_dirty(uint16_t v)
{
    unsigned cy = (v >> 5) & 31, n;
    if (cy >= 30)
        return 1;
    for (n = 0; n < 2; n++) {
        unsigned nt = ((v >> 10) & 3) ^ n;
        if (hw_nt_dirty[NT_INDEX(0x23C0 | nt << 10 | (cy >> 2) << 3) >> 3])
            return 1;
    }
    return 0;
}

/* The written bytes of the nametable row of a line with address v (in
   its nametable and the next across) */
static unsigned row_written(uint16_t v)
{
    static const uint8_t bits[16] = {0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4};
    unsigned cy = (v >> 5) & 31, n, k, w = 0;
    for (n = 0; n < 2; n++) {
        const uint8_t *d = &hw_nt_dirty[NT_INDEX(0x2000 | (((v >> 10) & 3) ^ n) << 10 | cy << 5) >> 3];
        for (k = 0; k < 4; k++)
            w += bits[d[k] & 15] + bits[d[k] >> 4];
    }
    return w;
}

/* Status line i (of band b, address v, its tiles starting at a tile's
   edge): the cells whose nametable byte was written composed again */
static void patch_cells(int i, const struct band *b, uint16_t v, const unsigned *banks)
{
    unsigned cy = (v >> 5) & 31, fine = (v >> 12) & 7, px0 = (v & 0x1F) * 8, k;
    uint8_t CGA_FAR *out = bg[i];
    uint8_t CGA_FAR *op = bg_op[i];
    for (k = 0; k < 32; k++) {
        unsigned px = px0 + k * 8;
        unsigned a = 0x2000 | (v & 0x0800) | ((((v >> 10) & 1) ^ ((px >> 8) & 1)) << 10) | (cy << 5) |
                     ((px >> 3) & 31);
        unsigned ni = NT_INDEX(a);
        if (hw_nt_dirty[ni >> 3] & (1 << (ni & 7))) {
            unsigned t = hw_vram[ni], pal = NI_PAL(ni);
            const struct ctile CGA_FAR *ct = tile_of(banks[t >> 6], t & 63, 0, pal);
            o_pals[i] |= (uint8_t) (1u << pal);
            if (!k && !(b->mask & 0x02))
                continue;                   /* (the left 8 pixels clipped: the backdrop) */
            out[2 * k] = (uint8_t) (ct->w[fine] >> 8);
            out[2 * k + 1] = (uint8_t) ct->w[fine];
            op[k] = ct->m[fine];
            o_new[i] = 1;
        }
    }
}

static void other_line(int y)
{
    int ny = cga_nes_line[y], i = y - CGA_PF;
    const struct band *b = &frame_bands[line_band[ny]];
    uint16_t v = line_v[ny];
    unsigned k, *banks = orow.banks;
    uint8_t *ob = o_bank[i];
    int same_banks;
    if (orow.frame != frame_id || orow.band != line_band[ny] || orow.v != (v & 0x0FFF)) {
        unsigned table = (b->ctrl & 0x10) ? 0x1000 : 0;
        orow.frame = frame_id;
        orow.band = line_band[ny];
        orow.v = v & 0x0FFF;
        for (k = 0; k < 4; k++)
            banks[k] = chr_for(b, table + k * 0x400);
        orow.written = (b->mask & 0x08) && hw_nt_any && nt_row_dirty(v);
        orow.attr_written = orow.written && attr_row_dirty(v);
        orow.few = orow.written && row_written(v) <= 8;
    }
    if (o_ok[i] && o_v[i] == v && o_x[i] == b->x && o_ctrl[i] == (b->ctrl & 0x10) && o_mask[i] == (b->mask & 0x0A)) {
        if (!(b->mask & 0x08))
            return;                         /* (the background off: the backdrop) */
        same_banks = ob[0] == banks[0] && ob[1] == banks[1] && ob[2] == banks[2] && ob[3] == banks[3];
        if (!(o_pals[i] & pal_changed) && !orow.written) {
            if (same_banks)
                return;
            /* a bank switched: the same if its tiles on the line did not
               change */
            cga_stat[5]++;
            if (!line_shows(b, v, banks_diff(ob, banks))) {
                for (k = 0; k < 4; k++)
                    ob[k] = (uint8_t) banks[k];
                return;
            }
        } else if (!(o_pals[i] & pal_changed) && same_banks && !((v & 0x1F) * 8 + b->x & 7) &&
                   !orow.attr_written && orow.few) {
            /* only tile bytes written (a digit of the timer or the score):
               those cells (the line's tiles start at a tile's edge) */
            patch_cells(i, b, v, banks);
            return;
        }
    }
    cga_stat[4]++;
    o_pals[i] = (uint8_t) bg_line(y, bg[i], bg_op[i]);
    o_v[i] = v;
    o_x[i] = b->x;
    o_ctrl[i] = (uint8_t) (b->ctrl & 0x10);
    o_mask[i] = (uint8_t) (b->mask & 0x0A);
    for (k = 0; k < 4; k++)
        ob[k] = (uint8_t) banks[k];
    o_ok[i] = 1;
    o_new[i] = 1;
}

/* ---- sprites -------------------------------------------------------------------- */

static uint8_t rev_bits[256];               /* a byte's bits reversed */
static uint8_t rev_px[256];                 /* a byte's 4 pixels reversed */
static uint16_t expand2[256];               /* each bit of a byte doubled (pixel masks) */

static void init_tables(void)
{
    unsigned b, k;
    for (b = 0; b < 256; b++) {
        rev_bits[b] = rev_px[b] = 0;
        expand2[b] = 0;
        for (k = 0; k < 8; k++)
            if (b & (1 << k)) {
                rev_bits[b] |= (uint8_t) (0x80 >> k);
                expand2[b] |= (uint16_t) (3u << (2 * k));
            }
        for (k = 0; k < 4; k++)
            rev_px[b] |= (uint8_t) (((b >> (2 * k)) & 3) << (2 * (3 - k)));
    }
}

/* Each sprite's rows this frame, for the band they were looked up in:
   their pixels and opaque pixels as shown (flipped), row 0 the top */
static struct spr_rows {
    unsigned stamp;                         /* (frame_id when filled) */
    uint8_t band;
    uint16_t w[16];
    uint8_t m[16];
} spr_c[64];

static void sprite_fill(struct spr_rows *c, const uint8_t *s, const struct band *b, unsigned bi)
{
    unsigned attr = s[2], h = (b->ctrl & 0x20) ? 16 : 8, t, rr;
    c->stamp = (unsigned) frame_id;
    c->band = (uint8_t) bi;
    for (t = 0; t < h; t += 8) {
        unsigned table, tile, pa;
        const struct ctile CGA_FAR *ct;
        if (h == 16) {
            table = (s[1] & 1) ? 0x1000 : 0;
            tile = (s[1] & 0xFE) + (t >> 3);
        } else {
            table = (b->ctrl & 0x08) ? 0x1000 : 0;
            tile = s[1];
        }
        pa = table + tile * 16;
        ct = tile_of(chr_for(b, pa), (pa >> 4) & 63, 1, attr & 3);
        for (rr = 0; rr < 8; rr++) {
            unsigned w = ct->w[rr], m = ct->m[rr], row = t + rr;
            if (attr & 0x40) {              /* flipped horizontally */
                w = (unsigned) rev_px[w & 0xFF] << 8 | rev_px[w >> 8];
                m = rev_bits[m];
            }
            if (attr & 0x80)                /* vertically */
                row = h - 1 - row;
            c->w[row] = (uint16_t) w;
            c->m[row] = (uint8_t) m;
        }
    }
}

/* Each picture line's sprite rows, in OAM order: a list from sl_head[y]
   (the sprites taken last to first, each row put first), each row as it
   is drawn (cgaa.asm reads these: struct and SL_END as there) */
#define SPR_ROWS (64 * 16)
#define SL_END 0xFFFF
struct snode {
    uint16_t next, w;                       /* the next in the list; the row's pixels */
    uint8_t x, m, f, row;                   /* x, its opaque pixels (clipped); the sprite, bit 7 behind
                                               the background; the row of the sprite */
};
static struct snode CGA_FAR sn[SPR_ROWS];
static uint16_t sl_head[CGA_LINES];
static uint8_t sl_n[CGA_LINES];             /* how many */
static uint8_t sl_behind[CGA_LINES];        /* 0x80 if one is behind the background */

static void sprite_lists(void)
{
    int i;
    unsigned total = 0;
    struct snode CGA_FAR *nd = sn;
    memset(sl_head, 0xFF, sizeof sl_head);
    memset(sl_n, 0, sizeof sl_n);
    memset(sl_behind, 0, sizeof sl_behind);
    for (i = 63; i >= 0; i--) {
        const uint8_t *s = &hw_oam[i * 4];
        int top = s[0] + 1, h, r, r1;
        unsigned x = s[3], bi = 0xFFFF, on = 0, clip = 0, f = i | ((s[2] & 0x20) ? 0x80 : 0);
        struct spr_rows *c = &spr_c[i];
        if (top >= 240)
            continue;
        h = (frame_bands[line_band[top]].ctrl & 0x20) ? 16 : 8;
        r1 = top + h <= 240 ? h : 240 - top;
        for (r = 0; r < r1; r++) {
            int ny = top + r;
            unsigned y = cga_of[ny];
            if (y == 0xFF)
                continue;
            if (line_band[ny] != bi) {
                /* (the band's: sprites on, the left 8 pixels clipped,
                   the CHR banks the rows were looked up in) */
                const struct band *b = &frame_bands[bi = line_band[ny]];
                on = b->mask & 0x10;
                clip = 0xFF;
                if (x > 248)
                    clip &= 0xFFu << (x - 248);
                if (x < 8 && !(b->mask & 0x04))
                    clip &= 0xFFu >> (8 - x);
                if (on && (c->stamp != (unsigned) frame_id || c->band != bi))
                    sprite_fill(c, s, b, bi);
            }
            if (!on)
                continue;
            nd->next = sl_head[y];
            nd->w = c->w[r];
            nd->x = (uint8_t) x;
            nd->m = (uint8_t) (c->m[r] & clip);
            nd->f = (uint8_t) f;
            nd->row = (uint8_t) r;
            nd++;
            sl_head[y] = (uint16_t) total++;
            sl_n[y]++;
            sl_behind[y] |= (uint8_t) f;
        }
    }
}

#if defined(__I86__) || defined(_M_I86)
/* cgaa.asm: the sprite rows from node 'first' over the line lb (op: the
   background's opaque pixels, claim: zero, both near) */
void cga_sprites(unsigned first, unsigned nodes_off, unsigned nodes_seg, uint8_t *lb, const uint8_t *op,
                 uint8_t *claim);
#pragma aux cga_sprites "*" parm [ax] [cx] [dx] [di] [si] [bx] modify [ax bx cx dx si di es];
#else
/* The same on the PC */
static void sprite_node(uint8_t *lb, uint8_t *claim, const uint8_t *op, const struct snode *nd)
{
    unsigned x = nd->x, xb = x >> 3, sh8 = 8 - (x & 7), m16, c16, show;
    if (!nd->m)
        return;
    m16 = (unsigned) nd->m << sh8;
    c16 = (unsigned) claim[xb] << 8 | claim[xb + 1];
    show = m16 & ~c16;
    c16 |= m16;
    claim[xb] = (uint8_t) (c16 >> 8);
    claim[xb + 1] = (uint8_t) c16;
    if (nd->f & 0x80)
        show &= ~((unsigned) op[xb] << 8 | op[xb + 1]);
    show = (show >> sh8) & 0xFF;
    if (show) {
        unsigned j = x >> 2, ps = (x & 3) * 2, pm = expand2[show], pv = nd->w & pm;
        lb[j] = (uint8_t) ((lb[j] & ~(pm >> (8 + ps))) | (pv >> (8 + ps)));
        lb[j + 1] = (uint8_t) ((lb[j + 1] & ~(pm >> ps)) | (pv >> ps));
        if (ps)
            lb[j + 2] = (uint8_t) ((lb[j + 2] & ~(pm << (8 - ps))) | (pv << (8 - ps)));
    }
}
#endif

/* Sprite row k of picture line y over the line in lb (64 bytes); claim:
   the line's pixels claimed by earlier sprites (32 bytes); op: the
   background's opaque pixels (read for sprites behind it); nes: the
   check (cga_check_frame): the row looked up directly, not through
   spr_c, and on the PC its NES colours too */
static void sprite_row(uint8_t *lb, uint8_t *claim, const uint8_t CGA_FAR *op, int y, unsigned k, int nes)
{
    unsigned i = sn[k].f & 0x3F;
    const uint8_t *s = &hw_oam[i * 4];
    unsigned bi = line_band[cga_nes_line[y]];
    const struct band *b = &frame_bands[bi];
    unsigned x = s[3], m, w, c16, sh, show;
#if !defined(__I86__) && !defined(_M_I86)
    unsigned r = 0, pa = 0;
#endif
    if (!nes) {
        struct spr_rows *c = &spr_c[i];
        if (c->stamp != (unsigned) frame_id || c->band != bi)
            sprite_fill(c, s, b, bi);
        w = c->w[sn[k].row];
        m = c->m[sn[k].row];
    } else {
        unsigned attr = s[2], h = (b->ctrl & 0x20) ? 16 : 8, tile, table;
        const struct ctile CGA_FAR *ct;
#if defined(__I86__) || defined(_M_I86)
        unsigned r, pa;
#endif
        r = sn[k].row;
        if (attr & 0x80)
            r = h - 1 - r;
        if (h == 16) {
            table = (s[1] & 1) ? 0x1000 : 0;
            tile = (s[1] & 0xFE) + (r >> 3);
        } else {
            table = (b->ctrl & 0x08) ? 0x1000 : 0;
            tile = s[1];
        }
        pa = table + tile * 16;
        ct = tile_of(chr_for(b, pa), (pa >> 4) & 63, 1, attr & 3);
        w = ct->w[r & 7];
        m = ct->m[r & 7];
        if (attr & 0x40) {
            w = (unsigned) rev_px[w & 0xFF] << 8 | rev_px[w >> 8];
            m = rev_bits[m];
        }
    }
    if (x > 248)
        m &= 0xFFu << (x - 248);
    if (x < 8 && !(b->mask & 0x04))
        m &= 0xFFu >> (8 - x);
    if (!m)
        return;
    /* the claims and the background's opaque pixels at x..x+7 */
    sh = x & 7;
    c16 = (unsigned) claim[x >> 3] << 8 | (x < 248 ? claim[(x >> 3) + 1] : 0);
    show = m & ~(c16 >> (8 - sh)) & 0xFF;
    c16 |= m << (8 - sh);
    claim[x >> 3] = (uint8_t) (c16 >> 8);
    if (x < 248)
        claim[(x >> 3) + 1] = (uint8_t) c16;
    if (s[2] & 0x20) {                      /* behind the background: over the backdrop only */
        unsigned o16 = (unsigned) op[x >> 3] << 8 | (x < 248 ? op[(x >> 3) + 1] : 0);
        show &= ~(o16 >> (8 - sh)) & 0xFF;
    }
    if (!show)
        return;
#if !defined(__I86__) && !defined(_M_I86)
    if (nes) {
        unsigned i, row = r & 7;
        const uint8_t *p = chr_bank(chr_for(b, pa)) + (pa & 0x3F0);
        unsigned attr = s[2];
        for (i = 0; i < 8; i++)
            if (show & (0x80 >> i)) {
                unsigned bit = (attr & 0x40) ? i : 7 - i;
                unsigned c = ((p[row] >> bit) & 1) | (((p[row + 8] >> bit) & 1) << 1);
                cga_nes[y][x + i] = (uint8_t) (hw_palette[16 + (attr & 3) * 4 + c] & 0x3F);
            }
    }
#endif
    {
        /* the pixels into the 3 bytes from x / 4: the 16 bits from bit ps
           of the 24 (lb has 2 bytes to spare past the line) */
        unsigned j = x >> 2, ps = (x & 3) * 2, pm = expand2[show], pv = w & pm;
        lb[j] = (uint8_t) ((lb[j] & ~(pm >> (8 + ps))) | (pv >> (8 + ps)));
        lb[j + 1] = (uint8_t) ((lb[j + 1] & ~(pm >> ps)) | (pv >> ps));
        if (ps)
            lb[j + 2] = (uint8_t) ((lb[j + 2] & ~(pm << (8 - ps))) | (pv << (8 - ps)));
    }
}

/* ---- the frame ---------------------------------------------------------------------- */

/* Each picture line: what it shows (0 the strip, 1 the strip with the
   left 8 pixels clipped, 2 a line of its own), this frame and last */
#define K_STRIP  0
#define K_CLIP   1
#define K_OTHER  2
static uint8_t kind[CGA_LINES], last_kind[CGA_LINES];
static uint8_t spr_last[CGA_LINES];         /* sprites on it last frame */
static long out_cx, out_cy;                 /* the camera last frame */

void cga_reset(void)
{
    init_colours();
    init_tables();
    tc_forget();
    pal_ok = 0;
    st_ok = 0;
    cam_ok = 0;
    lines_n = lines_split = -1;
    memset(o_ok, 0, sizeof o_ok);
    memset(last_kind, 0xFF, sizeof last_kind);
    memset(spr_last, 0, sizeof spr_last);
    memset(whole, 1, sizeof whole);
}

void cga_forget(int y0, int y1)
{
    if (y0 < 0)
        y0 = 0;
    for (; y0 < y1 && y0 < CGA_LINES; y0++)
        whole[y0] = 1;
}

const uint8_t CGA_FAR *cga_line(int y)
{
    return shown[y];
}

/* ---- writing to the card ---------------------------------------------------------- */

#define CARD(y)  ((unsigned) ((y) & 1) * 0x2000 + (unsigned) ((y) >> 1) * 80 + CGA_X0)

/* A line's bytes from byte 'start' to compare with what the card shows
   and write where they differ: n1 bytes from p1, then the rest from p2
   (the strip's lines wrap round) */
#if defined(__I86__) || defined(_M_I86)
struct put_job { uint16_t seg, off1, n1, off2, len, shown, card; };
/* cgaa.asm: n jobs, the shown lines' segment; the writes made */
unsigned cga_put_jobs(struct put_job *jobs, unsigned n, unsigned shown_seg);
#pragma aux cga_put_jobs "*" parm [bx] [cx] [dx] value [ax] modify [ax bx cx dx si di es];
#define SET_JOB(jb, p1, n, p2, y, start) \
    ((jb)->seg = FP_SEG(p1), (jb)->off1 = FP_OFF(p1), (jb)->n1 = (n), (jb)->off2 = FP_OFF(p2), \
     (jb)->len = CGA_W - (start), (jb)->shown = FP_OFF(&shown[y][start]), (jb)->card = CARD(y) + (start))
#define PUT_JOBS(jobs, n)  (cga_bytes += 2ul * cga_put_jobs((jobs), (n), FP_SEG(shown)))
#else
struct put_job { const uint8_t *p1, *p2; unsigned n1, start; int y; };
#define SET_JOB(jb, q1, n, q2, yy, st) ((jb)->p1 = (q1), (jb)->n1 = (n), (jb)->p2 = (q2), (jb)->y = (yy), \
                                        (jb)->start = (st))
static unsigned put_jobs(const struct put_job *jb, unsigned n)
{
    unsigned i, j, writes = 0;
    for (i = 0; i < n; i++, jb++) {
        uint8_t *sh = shown[jb->y];
        unsigned a = CARD(jb->y);
        for (j = jb->start; j < CGA_W; j++) {
            uint8_t v = j - jb->start < jb->n1 ? jb->p1[j - jb->start] : jb->p2[j - jb->start - jb->n1];
            if (sh[j] != v) {
                sh[j] = v;
                CGA_PUT(a + j, v);
                writes++;
            }
        }
    }
    return writes;
}
#define PUT_JOBS(jobs, n)  (cga_bytes += put_jobs((jobs), (n)))
#endif

/* The strip's picture lines (from y0, n of them; strip lines from r0):
   which this frame changes (skip: 0), which are put together with
   sprites (general), the strip line each shows */
static uint8_t skip[CGA_PF], general[CGA_PF], line_r[CGA_PF];

/* Picture lines y0..y0+n-1 but those skip[] marks, strip lines from r0
   (copy kk, from byte j0; clip: the left 8 pixels the backdrop), the copy
   derived first where stale: compared and written where they differ */
#if defined(__I86__) || defined(_M_I86)
struct strip_run {
    uint16_t n, shown, card, odd, row, wrap, off1, len1, len2, start, back;
    uint16_t flags, stale, r, kbit, shift, copy;
};
/* cgaa.asm: the pass, the strip's segment, the shown lines'; the writes made */
unsigned cga_put_strip(struct strip_run *run, unsigned strip_seg, unsigned shown_seg);
#pragma aux cga_put_strip "*" parm [bx] [dx] [cx] value [ax] modify [ax bx cx dx si di es];
#endif

static void put_strip(int y0, unsigned n, unsigned r0, unsigned kk, unsigned j0, int clip)
{
    unsigned start = clip ? 2 : 0, n1 = SW - j0 > CGA_W ? CGA_W : SW - j0, off1, len1;
    if (!start) {
        off1 = j0;
        len1 = n1;
    } else if (n1 > 2) {
        off1 = j0 + 2;
        len1 = n1 - 2;
    } else {
        off1 = 2 - n1;
        len1 = CGA_W - 2;
    }
#if defined(__I86__) || defined(_M_I86)
    {
        static struct strip_run sr;         /* (in the data segment: cga_put_strip reads it through ds) */
        sr.n = n;
        sr.shown = FP_OFF(shown[y0]);
        sr.card = CARD(y0);
        sr.odd = y0 & 1;
        sr.row = FP_OFF(strip[kk][r0]);
        sr.wrap = SH - r0;
        sr.off1 = off1;
        sr.len1 = len1;
        sr.len2 = CGA_W - start - len1;
        sr.start = start;
        sr.back = back * 0x0101u;
        sr.flags = FP_OFF((uint8_t __far *) (skip + y0));
        sr.stale = FP_OFF((uint8_t __far *) stale);
        sr.r = r0;
        sr.kbit = kk ? 1u << kk : 0;
        sr.shift = 8 - 2 * kk;
        sr.copy = FP_OFF(strip[kk][0]) - FP_OFF(strip[0][0]);
        cga_bytes += 2ul * cga_put_strip(&sr, FP_SEG(strip), FP_SEG(shown));
    }
#else
    {
        /* the same as jobs, line by line */
        struct put_job jb;
        int y;
        unsigned r = r0;
        for (y = y0; y < y0 + (int) n; y++, r = r + 1 == SH ? 0 : r + 1) {
            if (skip[y])
                continue;
            if ((stale[r] >> kk) & 1) {
                derive_copy(r, kk);
                stale[r] &= (uint8_t) ~(1u << kk);
            }
            if (clip && (shown[y][0] != (uint8_t) back || shown[y][1] != (uint8_t) back)) {
                shown[y][0] = shown[y][1] = (uint8_t) back;
                CGA_PUT(CARD(y), back);
                CGA_PUT(CARD(y) + 1, back);
                cga_bytes += 2;
            }
            SET_JOB(&jb, strip[kk][r] + off1, len1, strip[kk][r], y, start);
            PUT_JOBS(&jb, 1);
        }
    }
#endif
}

/* Line y as composed in lb, written whole (what the card shows is not
   known) */
static void put_whole(int y, const uint8_t *lb)
{
    unsigned j, a = CARD(y);
    for (j = 0; j < CGA_W; j++)
        CGA_PUT(a + j, lb[j]);
    fmemcpy(shown[y], lb, CGA_W);
    cga_bytes += CGA_W;
    whole[y] = 0;
}

void cga_frame(void)
{
    int y, bgmap = 0, ns = 0, cam_reset, cam_moved, nx, ny;
    unsigned xs, j0, kk, nj = 0, nb = 0, pfband;
    int ys, ye;
    const struct band *pb;
    uint8_t claim[34], opb[34], scratch[CGA_W + 2];
    static struct put_job jobs[CGA_LINES];
#define NLB 16
    static uint8_t lbuf[NLB][CGA_W + 2];    /* lines composed, waiting to be compared and written */

    PROF_START();
    frame_id++;
    /* the palette as CGA pixel values: the backgrounds' entries changed
       means everything composed again */
    if (!pal_ok || memcmp(last_pal, hw_palette, sizeof last_pal)) {
        uint8_t na[32], nb[32];
        int i;
        for (i = 0; i < 32; i++) {
            uint8_t c = (uint8_t) (hw_palette[i] & 0x3F);
            na[i] = lvl_a[lvl_of[c]];
            nb[i] = lvl_b[lvl_of[c]];
        }
        /* the backdrop and the backgrounds' colour 0: a solid colour */
        for (i = 0; i < 16; i += 4)
            na[i] = nb[i] = lvl_a[solid_of[hw_palette[0] & 0x3F]];
        if (!pal_ok || na[0] != pal_a[0])
            bgmap = 1;                      /* (the backdrop: all of them) */
        else
            for (i = 0; i < 4; i++)
                if (memcmp(na + i * 4 + 1, pal_a + i * 4 + 1, 3) || memcmp(nb + i * 4 + 1, pal_b + i * 4 + 1, 3)) {
                    int c;
                    pal_changed |= 1u << i;
                    for (c = 1; c < 4; c++)
                        if (na[i * 4 + c] != pal_a[i * 4 + c] || nb[i * 4 + c] != pal_b[i * 4 + c])
                            pal_cmask[i] |= (uint8_t) (1u << c);
                }
        if (bgmap || pal_changed || memcmp(na, pal_a, 32) || memcmp(nb, pal_b, 32)) {
            memcpy(pal_a, na, sizeof pal_a);
            memcpy(pal_b, nb, sizeof pal_b);
            tc_forget();
        }
        memcpy(last_pal, hw_palette, sizeof last_pal);
        pal_ok = 1;
        back = lvl_a[solid_of[hw_palette[0] & 0x3F]] * 0x55u;
    }
    if (bgmap || o_mirror != mmc3_mirror) {
        memset(o_ok, 0, sizeof o_ok);
        o_mirror = mmc3_mirror;
    }
    if (bgmap)
        st_ok = 0;
    lines();

    /* the playfield: the band of its first line, the camera on its plane
       position; its lines show the strip, but for those in the attribute
       rows (v as the PPU steps it from line to line within the band:
       each line the next of the plane, but from those rows) */
    pfband = line_band[CGA_PF_TOP];
    pb = &frame_bands[pfband];
    plane_pos(pb, line_v[CGA_PF_TOP], &nx, &ny);
    cam_reset = camera(nx, ny);
    memset(kind, K_OTHER, sizeof kind);
    if (pb->mask & 0x08) {
        uint8_t ks = (uint8_t) ((pb->mask & 0x02) ? K_STRIP : K_CLIP);
        for (y = 0; y < CGA_PF && line_band[CGA_PF_TOP + y] == pfband; y++)
            if (((line_v[CGA_PF_TOP + y] >> 5) & 31) < 30) {
                kind[y] = ks;
                ns++;
            }
    }
    PROF(0);
    rc_eager = cam_x != out_cx;
    if (ns)
        update_strip(pb, cam_reset);
    else
        st_ok = 0;
    PROF(1);
    for (y = CGA_PF; y < CGA_LINES; y++)
        other_line(y);
    PROF(2);
    if (hw_nt_any) {
        memset(hw_nt_dirty, 0, sizeof hw_nt_dirty);
        hw_nt_any = 0;
    }

    /* the lines that may have changed, put together and written: the
       strip's lines without sprites in one pass compared from the strip
       (put_strip), the others composed in a line buffer first */
    sprite_lists();
    PROF(3);
    xs = pmod(cam_x, SW * 4);
    j0 = xs >> 2;
    kk = xs & 3;
    cam_moved = cam_x != out_cx || cam_y != out_cy;
    for (ys = 0; ys < CGA_PF && kind[ys] == K_OTHER; ys++)
        ;
    for (ye = ys; ye < CGA_PF && kind[ye] != K_OTHER; ye++)
        ;
    if (ye > ys) {
        /* (the strip's lines follow on: one band, attribute rows only at
           its start) */
        unsigned r = st_sr0 + (unsigned) ys, r0;
        if (r >= SH)
            r -= SH;
        r0 = r;
        for (y = ys; y < ye; y++) {
            unsigned n = sl_n[y], kd = kind[y];
            int dirty = cam_moved || row_changed[r] || n || spr_last[y] || kd != last_kind[y] || whole[y];
            spr_last[y] = (uint8_t) (n != 0);
            last_kind[y] = (uint8_t) kd;
            line_r[y] = (uint8_t) r;
            skip[y] = (uint8_t) (!dirty || n || whole[y]);    /* (with sprites: below) */
            general[y] = (uint8_t) (dirty && (n || whole[y]));
            if (++r == SH)
                r = 0;
        }
        {
            unsigned long t0 = PROF_T();
            put_strip(ys, ye - ys, r0, kk, j0, kind[ys] == K_CLIP);
            PROF_ACC(10, t0);
        }
    }
    for (y = 0; y < CGA_LINES; y++) {
        unsigned kd = kind[y], r = 0, k, n = sl_n[y], n1 = 0;
        int own = kd == K_OTHER && y < CGA_PF;  /* a line of its own in the playfield: composed each frame */
        const uint8_t CGA_FAR *p1 = 0, CGA_FAR *p2 = 0;
        uint8_t *lb = lbuf[nb];
        if (kd != K_OTHER) {
            if (!general[y])
                continue;
            r = line_r[y];
            if ((stale[r] >> kk) & 1) {
                derive_copy(r, kk);
                cga_stat[0]++;
                stale[r] &= (uint8_t) ~(1u << kk);
            }
            p1 = &strip[kk][r][j0];
            p2 = strip[kk][r];
            n1 = SW - j0 > CGA_W ? CGA_W : SW - j0;
        } else {
            int dirty = whole[y] || n || spr_last[y] || kd != last_kind[y] || own || (!own && o_new[y - CGA_PF]);
            spr_last[y] = (uint8_t) (n != 0);
            last_kind[y] = (uint8_t) kd;
            if (!dirty)
                continue;
            if (!own) {
                p1 = p2 = bg[y - CGA_PF];
                n1 = CGA_W;
            }
            if (!n && !whole[y] && !own) {
                SET_JOB(&jobs[nj], p1, n1, p2, y, 0);
                nj++;
                continue;
            }
        }
        /* composed in a line buffer: with sprites, written whole, or
           composed each frame */
        if (own)
            bg_line(y, lb, opb);
        else {
            fmemcpy(lb, p1, n1);
            if (n1 < CGA_W)
                fmemcpy(lb + n1, p2, CGA_W - n1);
            if (kd == K_CLIP)
                lb[0] = lb[1] = (uint8_t) back;
            if (kd == K_OTHER && (sl_behind[y] & 0x80))
                fmemcpy(opb, bg_op[y - CGA_PF], 32);
        }
        if (n) {
            if (kd != K_OTHER && (sl_behind[y] & 0x80))
                bg_line(y, scratch, opb);   /* (a sprite behind the background: the pixels not the backdrop) */
            memset(claim, 0, sizeof claim);
#if defined(__I86__) || defined(_M_I86)
            cga_sprites(sl_head[y], FP_OFF(sn), FP_SEG(sn), lb, opb, claim);
#else
            for (k = sl_head[y]; k != SL_END; k = sn[k].next)
                sprite_node(lb, claim, opb, &sn[k]);
#endif
            cga_stat[1] += n;
        }
        if (whole[y]) {
            put_whole(y, lb);
            continue;
        }
        SET_JOB(&jobs[nj], lb, CGA_W, lb, y, 0);
        nj++;
        if (++nb == NLB) {
            unsigned long t0 = PROF_T();
            PUT_JOBS(jobs, nj);
            PROF_ACC(10, t0);
            nj = nb = 0;
        }
    }
    if (nj) {
        unsigned long t0 = PROF_T();
        PUT_JOBS(jobs, nj);
        PROF_ACC(10, t0);
    }
    PROF(4);
    out_cx = cam_x;
    out_cy = cam_y;
    memset(row_changed, 0, sizeof row_changed);
    memset(o_new, 0, sizeof o_new);
    pal_changed = 0;
    memset(pal_cmask, 0, sizeof pal_cmask);
}

/* Every line composed whole from the PPU state (the background as
   bg_line does, the sprites; the PC tools: into cga_nes as NES colours
   too); the lines whose bytes differ from what cga_frame left the card
   showing (on DOS, or from the card's memory) */
int cga_check_frame(void)
{
    unsigned long misses = cga_misses, bglines = cga_bglines;
    int y, bad = 0;
    uint8_t lb[CGA_W + 2], op[34], claim[34];
    for (y = 0; y < CGA_LINES; y++) {
        unsigned k;
        bg_line(y, lb, op);
#if !defined(__I86__) && !defined(_M_I86)
        nes_bg_line(y);
#endif
        memset(claim, 0, sizeof claim);
        for (k = sl_head[y]; k != SL_END; k = sn[k].next)
            sprite_row(lb, claim, op, y, k, 1);
        if (fmemcmp(lb, shown[y], CGA_W))
            bad++;
#if defined(__I86__) || defined(_M_I86)
        else if (fmemcmp(lb, MK_FP(0xB800, CARD(y)), CGA_W))
            bad++;
#endif
    }
    cga_misses = misses;
    cga_bglines = bglines;
    return bad;
}
