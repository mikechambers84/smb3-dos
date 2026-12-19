/* SMB3 for DOS: the translated game with the Mode X renderer.
 *
 * Usage: SMB3 [BIN] [-h] [-q] [-e N] [-f FRAMES] [-F] [-N] [-S F1,F2..] [-z SEED] [-W N [-M Y,X,XHI[,TILE]]]
 *             [from-to:buttons ...]
 *   BIN     the ROM's data and graphics (default SMB3.BIN), made from the
 *           player's ROM by MKBIN (tools/mkbin.c): the program holds none
 *           of the ROM's data (assets.c)
 *   -f      stop after FRAMES frames (default: run until Alt+Q)
 *   -F      redraw the whole picture each frame (the first renderer)
 *   -K      (SMB3CGA) check each frame drawn against its lines composed
 *           whole and the card's memory (slow; a count printed at the end)
 *   -p N    (SMB3CGA) start with palette N (1-3, as P steps through them:
 *           1 cyan, red, white, the default; 2 cyan, magenta, white;
 *           3 green, red, yellow)
 *   -N      (SMB3) no preloading: each bank's code and graphics load when
 *           first used, during play, not when the scene starts (preload.c)
 *   -k N    frame skipping: frames are not drawn while the game is behind
 *           the clock, at most N in a row (default 9); -k 0 draws every
 *           frame (the game then slows down instead)
 *   -e N    (SMB3) steady pacing: a frame drawn every N frames (1-6), shown
 *           at even intervals (60 Hz / N), instead of each frame drawn when
 *           there is time
 *   -h      the options and keys
 *   -P [F]  profile: print where the time of a frame goes (from frame F)
 *   -R [F]  sampling profile from frame F: where the CPU was, 1,024 times a
 *           second, to SAMPLES.BIN (sprof.c; tools/sprof.py reads it)
 *   -q      no sound (otherwise the AdLib plays it, if there is one)
 *   -S      save the picture shown at these frames (Snnnnn.IDX, 256x240
 *           NES colour indices; tools/frame2png.py makes PNGs)
 *   -z, -W, -M, presses: scripted input as in smb3pc (main.c, with
 *           from-to/P:buttons for presses every P frames); the
 *           environment variables SMB3_NOHIT and SMB3_FLY too
 * Keys: arrows, X = A, Z = B, Enter = Start, Right Shift = Select, Alt+Q quits;
 * SMB3CGA: P the next of the CGA's palettes.
 * Cheats (cheats.c): in a level 0-6 the suit (0 small, 1 big, 2 fire, 3
 * raccoon, 4 frog, 5 tanooki, 6 hammer), I invincibility on and off, J
 * jumps in the air on and off;
 * Alt+C the cheat menu (also the Starman, a P-Wing, lives, items, and a
 * warp to any level). SMB3_MENU=F:KEYS[,F:KEYS...] opens it at frame F
 * with scripted keys (cheats.h), and SMB3_POKE=F:AAAA=VV[,...] sets a RAM
 * byte at frame F (hex), for tests.
 *
 * Each frame (platform_wait): the NMI, the frame's bands (frame.c), the
 * picture drawn into the back page (mx.c), the page flip at vertical
 * retrace, which paces the game at 60 Hz, then the palette. A frame that
 * would be shown late is not drawn (frame skipping): the game keeps its
 * speed and the picture catches up.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <conio.h>
#include <dos.h>
#include <i86.h>
#include <time.h>
#include "cpu.h"
#include "opl.h"
#include "adlib.h"
#include "vflip.h"
#include "routines.h"
#include "hw_stub.h"
#include "frame.h"
#include "mx.h"
#include "vga.h"
#include "modex.h"
#include "timer.h"
#include "assets.h"
#include "warps.h"
#include "preload.h"
#include "sprof.h"
#include "cheats.h"
#ifdef SMB3_CGA
#include "cga.h"
#endif

extern unsigned long chr_misses;

unsigned char __far *vga_mem = (unsigned char __far *) MK_FP(0xA000, 0);

/* ---- keyboard ------------------------------------------------------------- */

volatile uint8_t kb_down[128];
volatile uint8_t kb_hit[128];               /* went down since looked at (not the key's repeats) */
static void (__interrupt __far *old_int9)(void);

static void __interrupt __far kb_isr(void)
{
    uint8_t sc = (uint8_t) inp(0x60), b;
    if (sc != 0xE0) {
        uint8_t k = (uint8_t) (sc & 0x7F), down = (uint8_t) !(sc & 0x80);
        if (down && !kb_down[k])
            kb_hit[k] = 1;
        kb_down[k] = down;
    }
    b = (uint8_t) inp(0x61);                /* acknowledge (needed on an XT) */
    outp(0x61, b | 0x80);
    outp(0x61, b);
    outp(0x20, 0x20);
}

static uint8_t key_buttons(void)
{
    return (uint8_t) ((kb_down[0x2D] ? 0x01 : 0) | (kb_down[0x2C] ? 0x02 : 0) | (kb_down[0x36] ? 0x04 : 0) |
                      (kb_down[0x1C] ? 0x08 : 0) | (kb_down[0x48] ? 0x10 : 0) | (kb_down[0x50] ? 0x20 : 0) |
                      (kb_down[0x4B] ? 0x40 : 0) | (kb_down[0x4D] ? 0x80 : 0));
}

/* ---- scripted input (as main.c) ------------------------------------------------ */

struct press { unsigned long from, to, period; uint8_t buttons; };   /* period: see the usage */
static struct press presses[32];
static int npresses;
static unsigned long frames, frame_limit, fuzz_seed, world_input_from = 1200;
static unsigned long shots[8]; static int nshots;
static int start_world, enter_level;
static uint8_t map_y, map_x, map_xhi, map_tile = 0x66;
#define MAP_POKE_FRAME 1400

static uint8_t script_buttons(unsigned long f)
{
    uint8_t b = 0;
    int i;
    if (start_world && f < world_input_from)
        return (uint8_t) ((f >= 1000 && f <= 1008) || (f >= 1150 && f <= 1158) ? 0x08 :
                          enter_level && f >= MAP_POKE_FRAME + 10 && f <= MAP_POKE_FRAME + 14 ? 0x01 : 0);
    if (fuzz_seed) {
        unsigned long h = (f / 12) * 2654435761ul ^ fuzz_seed * 40503ul;
        h ^= h >> 13; h *= 0x5bd1e995ul; h ^= h >> 15;
        b = (uint8_t) (h & 0xF3);
        if ((h >> 8 & 15) == 0) b |= (uint8_t) (h >> 12 & 0x0C);
    }
    for (i = 0; i < npresses; i++)
        if (f >= presses[i].from && f <= presses[i].to &&
            (!presses[i].period || (f - presses[i].from) % presses[i].period < presses[i].period / 3))
            b |= presses[i].buttons;
    return b;
}

static void world_select(void)
{
    if (frames == 1100 && RAM[0xDE] == 3) {
        RAM[0xDE] = 7;
        RAM[0x3C8] = (uint8_t) (start_world - 1);
    }
    if (enter_level && frames == MAP_POKE_FRAME && RAM[0x729] == 0x0D) {
        RAM[0x75] = map_y; RAM[0x79] = map_x; RAM[0x77] = map_xhi; RAM[0xE5] = map_tile;
    }
    if (frames > world_input_from && RAM[0x736] < 3)
        RAM[0x736] = 9;
}

/* Test aids, as smb3pc's (main.c): SMB3_NOHIT sets the no-hurt flag each
   frame; SMB3_FLY=F,T,YHI,Y keeps Mario at running speed to the right at
   height YHI:Y (hex) from frame F to T, to script runs to a level's end */
#define PLAYER_NOHIT (0x7CFF - 0x6000)     /* (WRAM) Player_DebugNoHitFlag */
static int test_nohit;
static unsigned long fly_from, fly_to;
static uint8_t fly_yhi, fly_y;

/* SMB3_POKE=F:AAAA=VV[,...]: RAM byte AAAA set to VV (hex) at frame F */
static unsigned long poke_frame[4];
static unsigned poke_addr[4];
static uint8_t poke_val[4];
static int npokes;

static void test_aids_init(void)
{
    unsigned yhi, y;
    const char *p = getenv("SMB3_POKE");
    while (p && *p && npokes < 4) {
        unsigned long f;
        unsigned a, v;
        int n = 0;
        if (sscanf(p, "%lu:%x=%x%n", &f, &a, &v, &n) < 3 || !n)
            break;
        poke_frame[npokes] = f;
        poke_addr[npokes] = a & 0x7FF;
        poke_val[npokes++] = (uint8_t) v;
        p += n;
        if (*p == ',')
            p++;
    }
    test_nohit = getenv("SMB3_NOHIT") != NULL;
    if (getenv("SMB3_FLY") && sscanf(getenv("SMB3_FLY"), "%lu,%lu,%x,%x", &fly_from, &fly_to, &yhi, &y) == 4) {
        fly_yhi = (uint8_t) yhi;
        fly_y = (uint8_t) y;
    } else
        fly_to = 0;
}

/* SMB3_MENU: the frames the menu opens at, with its scripted keys */
static unsigned long menu_frame[4];
static char menu_keys[4][48];
static int nmenus;

static void menu_script_init(void)
{
    const char *m = getenv("SMB3_MENU");
    while (m && *m && nmenus < 4) {
        int n = 0;
        menu_frame[nmenus] = strtoul(m, (char **) &m, 10);
        if (*m == ':')
            m++;
        while (*m && *m != ',' && n < 47)
            menu_keys[nmenus][n++] = *m++;
        menu_keys[nmenus++][n] = 0;
        if (*m == ',')
            m++;
    }
}

static void test_aids(void)
{
    int i;
    for (i = 0; i < npokes; i++)
        if (poke_frame[i] == frames)
            RAM[poke_addr[i]] = poke_val[i];
    if (test_nohit)
        WRAM[PLAYER_NOHIT] = 1;
    if (fly_to && frames >= fly_from && frames <= fly_to) {
        RAM[0xBD] = 0x28;                   /* Player_XVel */
        RAM[0xCF] = 0;                      /* Player_YVel */
        RAM[0x87] = fly_yhi;                /* Player_YHi:Player_Y */
        RAM[0xA2] = fly_y;
    }
}

/* ---- video ------------------------------------------------------------------------ */

static int back = 1, full_redraw, shown_split = -1, drawn_any;
static int no_sound, sound_on;              /* -q; the AdLib found and playing */

/* The overlay area grows into the free memory found at start: the program
   is linked with the least area it runs well in (build_dos.py AREA), so
   that it starts on machines with less memory, and takes up to 64 KB more
   (about 240 KB in all, past which no bank loads are saved), leaving 8 KB
   for DOS and the C library. _ovl_addarea is Open Watcom's dynamic overlay
   manager's (wovl.lib, not in its headers): the segment and size in
   paragraphs of a block to add, at least 3. */
extern void __far _ovl_addarea(unsigned seg, unsigned paras);
static unsigned area_added;                 /* paragraphs added */

static void grow_overlay_area(void)
{
    unsigned seg, avail = 0;
    if (_dos_allocmem(0xFFFF, &avail) == 0)     /* (cannot succeed: all of memory) */
        return;
    if (avail <= 512 + 64)
        return;
    avail -= 512;                               /* (8 KB left) */
    if (avail > 4096)
        avail = 4096;                           /* (64 KB) */
    if (_dos_allocmem(avail, &seg) != 0)
        return;
    _ovl_addarea(seg, avail);
    area_added = avail;
}

/* Frame pacing: the game's time follows the clock. Frame f is due f frame
   times after the start (the schedule: frame sched_frame at sched_time).
   After a frame's logic, if its time has passed (the game is behind), it
   is not drawn and the next frame runs at once; once the game has caught
   up, the frame is drawn and shown at its retrace. (Skipping also the
   frames that drawing would make late, by the average drawing time, drew
   30% fewer frames for the same speed: the idle wait for the retrace only
   moves, from after a late frame to before an early one.) So the game keeps the
   NES's speed whenever the logic alone is faster than real time, however
   long drawing takes; drawing happens as often as there is time for it.
   At least every max_skip + 1st frame is drawn (the picture never stops);
   lag past CATCH_UP frames (a scene load, where the NES lags too) is
   dropped instead of raced through. Each frame drawn moves the schedule's
   base to that frame's due time (no drift). */
#define CATCH_UP 8
static int max_skip = 9;
#ifdef SMB3_CGA
static int cga_checking;                    /* -K */
static unsigned long cga_check_frames, cga_check_bad, cga_check_lines, cga_check_first;
#endif
static unsigned long frame_clocks = 19886;  /* PIT clocks a display frame (measured at start) */
static unsigned long sched_time, sched_frame;

#ifndef SMB3_CGA
/* Steady pacing (-e N): a frame drawn every N frames whatever the time, so
   the pictures come at even intervals (60 Hz / N: Mode X runs at 60 Hz).
   On a slow machine the frames drawn whenever there is time come 1 to 5
   frames apart, unevenly (World 1-1 on DOSBox-X's 286 preset at 16 MHz: 31%
   one frame after the last, 41% two, 20% three, 7% four or more), which
   shows as jerky scrolling. A frame not done by its time is shown late (-P
   counts them: vf_late). */
#define PACE_MAX 6
static int pace_step;                       /* N; 0: off */
static unsigned long pace_last;             /* the frame drawn last */
#endif
static int skipped;                         /* frames not drawn in a row */
static unsigned long frames_skipped;
static unsigned long skip_runs[11];         /* -P: drawn frames by the frames not drawn before them */

/* -P: PIT clocks spent in the game logic, the NMI and IRQ, drawing, and
   waiting for the retrace */
static int profile;
static unsigned long prof_from;             /* -P F: from frame F */
static unsigned long t_mark, t_logic, t_nmi, t_draw, t_wait, t_frames;
static unsigned long t_n1, t_n2;          /* -P: the NMI step until the NMI, until its end */
/* frames that missed their retrace (more than 1.5 frame times since the
   last flip), and the first few of them: frame, PIT clocks of logic, tiles
   drawn, page rebased, PIT clocks of the NMI and of drawing */
#define LATE_LOG 12
static unsigned long t_flip, t_late, late_log[LATE_LOG][6];
static unsigned char late_hist[40];          /* missed retraces by 128 frames */
static unsigned long prof_snap[8], prof_frame[8], late_stage[LATE_LOG][8];  /* drawing stages (mx_prof) */
static unsigned long t_busy[3];      /* this frame: logic, NMI and IRQ, drawing */
/* -P: the game's speed second by second: the game frames in each second
   of real time (the NES makes 60.1), as a histogram, the lowest and highest */
static unsigned long spd_mark, spd_frames;  /* the PIT time and frame count when the second began */
static unsigned spd_hist[8], spd_min = 999, spd_max, spd_secs;
/* -P: disk reads (DOS function 3Fh, counted on INT 21h: CHR banks and
   overlay sections), and the first frames that read */
static void (__interrupt __far *old21)(void);
static volatile unsigned long dos_reads, dos_read_bytes;
static unsigned long reads_seen, bytes_seen, read_frames, reads_in_play, bytes_in_play;
#define READ_LOG 24
static unsigned long read_log[READ_LOG][3];   /* frame, reads, bytes */

#ifndef SMB3_CGA
/* Preloading (preload.c): the Level_Tileset the last scene started with;
   -N; -P: the PIT clocks spent, the reads and bytes */
static uint8_t scene_tileset = 0xFE;
static int no_preload;
static unsigned long t_preload, preload_reads, preload_bytes;
#endif

static void __interrupt __far int21(union INTPACK r)
{
    if (r.h.ah == 0x3F) {
        dos_reads++;
        dos_read_bytes += r.w.cx;
    }
    _chain_intr(old21);
}
static struct mx_view shown;

#ifndef SMB3_CGA
/* Mode X narrowed to 256 pixels: same timing, 64 characters displayed,
   blanking and sync moved 8 characters earlier to centre the picture
   (DOSBox-X shows the active area only; centring is for real monitors). */
static void mode_256(void)
{
    outp(CRTC_INDEX, 0x11);
    outp(CRTC_INDEX + 1, inp(CRTC_INDEX + 1) & 0x7F);
    outpw(CRTC_INDEX, 0x3F01);      /* horizontal display end: 64 characters */
    outpw(CRTC_INDEX, 0x4002);      /* horizontal blank start */
    outpw(CRTC_INDEX, 0x9A03);      /* horizontal blank end (low bits) */
    outpw(CRTC_INDEX, 0x4C04);      /* horizontal sync start */
    outpw(CRTC_INDEX, 0x1805);      /* horizontal sync end; blank end bit 5 = 0 */
    modex_pitch(MX_PITCH);          /* 72 bytes per line in VRAM, 64 shown */
}
#endif

#ifdef SMB3_CGA
/* CGA 320x200 4 colours (BIOS mode 4), background black (cga.c) */
/* The 4 colours (P picks the next of 3, all at high intensity: cyan, red
   and white, the default; cyan, magenta and white; green, red and
   yellow). Each keeps the brightness order the renderer maps to: colour 2
   the darkest, then 1, then 3. On a CGA:
   the colour select register (3D9h: bit 5 the palette, bit 4 high
   intensity, background black) and the mode control register (3D8h: bit
   2, colour burst off, gives the third palette on an RGB monitor, as BIOS
   mode 5). An EGA or VGA has neither (its BIOS keeps mode 4 going on its
   own registers): there the video BIOS sets the attribute controller's
   palette registers 0-3 (in the 200-line modes bit 4 of a value is the
   intensity, bits 2-0 red, green, blue: brown is 6). */
#define CGA_PALETTES 3
static const uint8_t cga_select[CGA_PALETTES] = {0x30, 0x30, 0x10};
static const uint8_t cga_control[CGA_PALETTES] = {0x2E, 0x2A, 0x2A};
static const uint8_t ega_colours[CGA_PALETTES][4] = {
    {0x00, 0x13, 0x14, 0x17},               /* cyan, red, white */
    {0x00, 0x13, 0x15, 0x17},               /* cyan, magenta, white */
    {0x00, 0x12, 0x14, 0x16}};              /* green, red, yellow */
static const uint8_t cga_shot_nes[CGA_PALETTES][4] = { /* (as NES colours, for -S) */
    {0x0F, 0x2C, 0x16, 0x30}, {0x0F, 0x2C, 0x24, 0x30}, {0x0F, 0x2A, 0x16, 0x28}};
static int cga_pal;
static int cga_ega;                         /* the card is an EGA or a VGA */
static uint8_t cga_readback[4];             /* its palette registers as read back (a VGA; -P prints them) */
#define NES_FRAME_CLOCKS 19854ul            /* the NES's frame (60.1 Hz) in PIT clocks */
static int cga_locked;                      /* the display's frames are the game's (see platform_wait) */

static void cga_detect(void)
{
    union REGS r;
    r.w.ax = 0x1A00;                        /* VGA: read the display combination */
    int86(0x10, &r, &r);
    if (r.h.al == 0x1A) {
        cga_ega = 1;
        return;
    }
    r.h.ah = 0x12;                          /* EGA: its information (BL changed) */
    r.h.bl = 0x10;
    int86(0x10, &r, &r);
    cga_ega = r.h.bl != 0x10;
}

static void cga_palette(int n)
{
    cga_pal = n;
    if (cga_ega) {
        union REGS r;
        int i;
        for (i = 0; i < 4; i++) {
            r.w.ax = 0x1000;                /* set a palette register: BL which, BH the value */
            r.h.bl = (unsigned char) i;
            r.h.bh = ega_colours[n][i];
            int86(0x10, &r, &r);
            r.w.ax = 0x1007;                /* (a VGA: read it back, for -P) */
            r.h.bl = (unsigned char) i;
            r.h.bh = 0xFF;
            int86(0x10, &r, &r);
            cga_readback[i] = r.h.bh;
        }
    } else {
        outp(0x3D8, cga_control[n]);
        outp(0x3D9, cga_select[n]);
    }
}

static void cga_mode(int mode)
{
    union REGS r;
    r.w.ax = (unsigned short) mode;
    int86(0x10, &r, &r);
    if (mode == 4) {
        cga_detect();
        cga_palette(cga_pal);
    }
}

/* The picture shown (the renderer's copy of the card), as NES colours
   for the palette's, 256x200 and 40 lines of black */
static void save_shot(void)
{
    const uint8_t *nes_of = cga_shot_nes[cga_pal];
    static uint8_t line[256];
    char name[16];
    FILE *f;
    int x, y;
    sprintf(name, "S%05lu.IDX", frames);
    f = fopen(name, "wb");
    if (!f)
        return;
    for (y = 0; y < 240; y++) {
        if (y < CGA_LINES) {
            const uint8_t __far *l = cga_line(y);
            for (x = 0; x < 256; x++)
                line[x] = nes_of[(l[x >> 2] >> (6 - 2 * (x & 3))) & 3];
        } else
            memset(line, 0x0F, sizeof line);
        fwrite(line, 1, 256, f);
    }
    fclose(f);
}
#else
/* The picture shown (as the VGA reads it: start and pel panning down to
   the split, then the status area), as NES colour indices */
static void save_shot(void)
{
    static uint8_t line[256];
    char name[16];
    FILE *f;
    int x, y;
    sprintf(name, "S%05lu.IDX", frames);
    f = fopen(name, "wb");
    if (!f)
        return;
    for (y = 0; y < 240; y++) {
        for (x = 0; x < 256; x++) {
            unsigned sx = y < shown.split ? shown.pan + x : (unsigned) x;
            unsigned a = (y < shown.split ? shown.start + y * MX_PITCH : MX_STATUS + (y - shown.split) * MX_PITCH)
                         + (sx >> 2);
            uint8_t v = VGA_GET(a, sx & 3);
            line[x] = (uint8_t) (v < 32 ? hw_palette[v] & 0x3F : cheat_nes_colour(v));
        }
        fwrite(line, 1, 256, f);
    }
    fclose(f);
}
#endif

void dos_save_shot(void)
{
    save_shot();
}

static clock_t start_clock;

/* Give back what the game took over (the keyboard, timer and DOS
   interrupts, the timer's rate, the display, the AdLib): from quit, and at
   any other exit (a trap, the overlay manager's errors) through atexit, so
   DOS is never left calling handlers in a program that has gone */
static int took_over;

/* -R [F] (sprof.c): on; from frame F; the timer interrupt's time then */
static int sprof_on;
static unsigned long sprof_from, sprof_isr0;

static void restore(void)
{
    if (!took_over)
        return;
    took_over = 0;
    sprof_stop(frames, vf_isr - sprof_isr0);
    vf_stop();
    _dos_setvect(9, old_int9);
    if (old21)
        _dos_setvect(0x21, old21);
    if (sound_on)
        opl_silence();
#ifdef SMB3_CGA
    cga_mode(3);
#else
    modex_exit();
#endif
    timer_done();
}

static void quit(int code)
{
    int i;
    unsigned long ms = (unsigned long) (clock() - start_clock) * 1000 / CLOCKS_PER_SEC;
    restore();
#ifdef SMB3_CGA
    if (cga_checking)
        printf("CGA check: %lu frames drawn, %lu with lines wrong (%lu lines), the first at frame %lu\n",
               cga_check_frames, cga_check_bad, cga_check_lines, cga_check_first);
    if (profile)
        printf("display: %lu PIT clocks a frame, %s; %s card, palette %d (registers %02X %02X %02X %02X)\n",
               vf_frame_clocks, cga_locked ? "the game's frames at its retrace" : "the game at the NES's 60.1 Hz",
               cga_ega ? "an EGA or VGA" : "a CGA", cga_pal + 1, cga_readback[0], cga_readback[1], cga_readback[2],
               cga_readback[3]);
    if (profile && t_frames) {
#define CS(t) ((t) / t_frames * 100 / 1193)
        printf("1/100 ms a frame: logic %lu, NMI and IRQ %lu, drawing %lu, waiting %lu\n", CS(t_logic), CS(t_nmi),
               CS(t_draw), CS(t_wait));
        {
            unsigned long drawn = 0;
            for (i = 0; i < 11; i++)
                drawn += skip_runs[i];
            if (!drawn)
                drawn = 1;
#define CD(t) ((t) / drawn * 100 / 1193)
            printf("CGA, %lu frames drawn; each, 1/100 ms: drawing %lu: setup %lu, strip composed whole %lu, "
                   "CHR banks and palettes %lu, window moving %lu, cells written %lu, other lines %lu, "
                   "sprite lists %lu, lines out %lu (comparing and writing %lu)\n",
                   drawn, CD(t_draw), CD(cga_prof[0]), CD(cga_prof[1]), CD(cga_prof[7]), CD(cga_prof[5]),
                   CD(cga_prof[6]), CD(cga_prof[2]), CD(cga_prof[3]), CD(cga_prof[4]), CD(cga_prof[10]));
            printf("CGA: %lu bytes written (%lu a frame drawn), strip composed whole in %lu frames, %lu lines "
                   "composed whole, %lu cells, %lu tiles decoded\n", cga_bytes, cga_bytes / drawn, cga_bgframes,
                   cga_bglines, cga_cells, cga_misses);
            printf("CGA counts a frame drawn: copies derived %lu, sprite rows %lu, cells for nametable writes %lu, "
                   "for CHR banks and palettes %lu, other lines %lu, other lines looked at %lu, strip lines %lu, "
                   "strip column rows %lu\n", cga_stat[0] / drawn, cga_stat[1] / drawn, cga_stat[2] / drawn,
                   cga_stat[3] / drawn, cga_stat[4] / drawn, cga_stat[5] / drawn, cga_stat[6] / drawn,
                   cga_stat[7] / drawn);
        }
        printf("game speed, game frames in each second (NES 60): lowest %u, highest %u; seconds at <20 %u, "
               "20-29 %u, 30-39 %u, 40-44 %u, 45-49 %u, 50-54 %u, 55-58 %u, 59+ %u\n", spd_min, spd_max, spd_hist[0],
               spd_hist[1], spd_hist[2], spd_hist[3], spd_hist[4], spd_hist[5], spd_hist[6], spd_hist[7]);
        printf("frames drawn after 0, 1, 2, ... 9, 10+ not drawn:");
        for (i = 0; i < 11; i++)
            printf(" %lu", skip_runs[i]);
        printf("\n");
    }
#else
    if (profile && t_frames) {
        /* in hundredths of a ms a frame (1193 PIT clocks a ms), integers only:
           floating point would push the near data past 64 KB */
#define CS(t) ((t) / t_frames * 100 / 1193)
        printf("1/100 ms a frame: logic %lu, NMI and IRQ %lu, drawing %lu, waiting for retrace %lu\n",
               CS(t_logic), CS(t_nmi), CS(t_draw), CS(t_wait));
        printf("drawing: setup %lu (bands and camera %lu, status and written cells %lu, page checks %lu), "
               "playfield work list %lu, tiles %lu, drawn over %lu, status %lu, sprites %lu\n",
               CS(mx_prof[5] + mx_prof[6] + mx_prof[0]), CS(mx_prof[5]), CS(mx_prof[6]), CS(mx_prof[0]),
               CS(mx_prof[7]), CS(mx_prof[1]), CS(mx_prof[2]), CS(mx_prof[3]), CS(mx_prof[4]));
        printf("missed retraces %lu; tile cache misses %lu, sprite cache misses %lu\n", t_late, mx_cache_misses,
               mx_sprite_misses);
        printf("frames shown %lu (%lu late); retraces the timer interrupt came too late for %lu; in it %lu/100 ms"
               " a frame\n", vf_flips, vf_late, vf_missed, vf_isr / frames * 100 / 1193);
        printf("NMI step: before the NMI %lu, the NMI %lu, frame model and IRQ %lu\n", CS(t_n1),
               CS(t_n2 - t_n1), CS(t_nmi - t_n2));
        printf("game speed, game frames in each second (NES 60): lowest %u, highest %u; seconds at <20 %u, "
               "20-29 %u, 30-39 %u, 40-44 %u, 45-49 %u, 50-54 %u, 55-58 %u, 59+ %u\n", spd_min, spd_max, spd_hist[0],
               spd_hist[1], spd_hist[2], spd_hist[3], spd_hist[4], spd_hist[5], spd_hist[6], spd_hist[7]);
        printf("frames drawn after 0, 1, 2, ... 9, 10+ not drawn:");
        for (i = 0; i < 11; i++)
            printf(" %lu", skip_runs[i]);
        printf("\n");
        printf("preloads: %lu scenes, %lu ms, %lu reads (%lu KB): %lu sections, %lu CHR; %u banks, area %u KB\n",
               preload_scenes, t_preload / 1193, preload_reads, preload_bytes / 1024, preload_sections,
               preload_chr_loads, preload_banks, preload_area / 64);
        printf("disk reads: %lu (%lu KB) in %lu frames", reads_in_play, bytes_in_play / 1024, read_frames);
        for (i = 0; i < READ_LOG && i < (int) read_frames; i++)
            printf("%s%lu:%lu/%luK", i % 8 ? " " : "\n  ", read_log[i][0], read_log[i][1], read_log[i][2] / 1024);
        printf("\n");
        printf("missed by 128 frames:");
        for (i = 0; i < 40; i++)
            printf(" %u", late_hist[i]);
        printf("\n");
        for (i = 0; i < LATE_LOG && i < (int) t_late; i++)
            printf("  frame %lu: logic %lu, NMI %lu, drawing %lu, %lu tiles%s\n", late_log[i][0],
                   late_log[i][1] * 100 / 1193, late_log[i][4] * 100 / 1193, late_log[i][5] * 100 / 1193,
                   late_log[i][2], (late_log[i][3] & 1) ? ", rebased" : late_log[i][3] ? ", copied" : ""),
            printf("    stages %lu %lu %lu %lu %lu %lu %lu %lu\n", late_stage[i][0] * 100 / 1193,
                   late_stage[i][1] * 100 / 1193, late_stage[i][2] * 100 / 1193, late_stage[i][3] * 100 / 1193,
                   late_stage[i][4] * 100 / 1193, late_stage[i][5] * 100 / 1193, late_stage[i][6] * 100 / 1193,
                   late_stage[i][7] * 100 / 1193);
    }
#endif
    printf("frames %lu in %lu ms (%lu.%lu fps), %lu not drawn, CHR bank loads %lu, %s, overlay area +%u KB\n",
           frames, ms, ms ? frames * 1000 / ms : 0, ms ? frames * 10000 / ms % 10 : 0, frames_skipped, chr_misses,
           sound_on ? "AdLib sound" : no_sound ? "no sound (-q)" : "no sound (no AdLib found)", area_added / 64);
    exit(code);
}

void platform_wait(uint16_t pc)
{
    uint8_t dac[99];
    int i;
    frames++;
    if ((frame_limit && frames >= frame_limit) || (kb_down[0x38] && kb_down[0x10]))     /* Alt+Q */
        quit(0);
    if (sprof_on && frames == (sprof_from ? sprof_from : 1)) {
        sprof_isr0 = vf_isr;
        sprof_start(frames);
    }
    if (profile) {
        unsigned long now = vf_read();
        if (frames == prof_from) {          /* start counting here */
            t_logic = t_nmi = t_draw = t_wait = t_frames = t_late = t_n1 = t_n2 = 0;
#ifdef SMB3_CGA
            cga_bytes = cga_bgframes = cga_bglines = cga_misses = cga_cells = 0;
            memset(cga_prof, 0, sizeof cga_prof);
            memset(cga_stat, 0, sizeof cga_stat);
#else
            memset(mx_prof, 0, sizeof mx_prof);
            mx_cache_misses = 0;
            mx_sprite_misses = 0;
#endif
            spd_mark = now;
            spd_frames = frames;
            memset(skip_runs, 0, sizeof skip_runs);
        }
        if (frames > prof_from) {
            if (now - spd_mark >= 1193182ul) {          /* a second of real time */
                unsigned n = (unsigned) (frames - spd_frames);
                spd_hist[n >= 59 ? 7 : n >= 55 ? 6 : n >= 50 ? 5 : n >= 45 ? 4 : n >= 40 ? 3 : n >= 30 ? 2 :
                         n >= 20 ? 1 : 0]++;
                if (n < spd_min) spd_min = n;
                if (n > spd_max) spd_max = n;
                spd_secs++;
                spd_mark += 1193182ul;
                spd_frames = frames;
            }
            if (dos_reads != reads_seen) {
                if (read_frames < READ_LOG) {
                    read_log[read_frames][0] = frames;
                    read_log[read_frames][1] = dos_reads - reads_seen;
                    read_log[read_frames][2] = dos_read_bytes - bytes_seen;
                }
                read_frames++;
                reads_in_play += dos_reads - reads_seen;
                bytes_in_play += dos_read_bytes - bytes_seen;
            }
        }
        reads_seen = dos_reads;
        bytes_seen = dos_read_bytes;
        if (t_mark)
            t_logic += now - t_mark, t_frames++;
        t_busy[0] = t_mark ? now - t_mark : 0;
        t_mark = now;
    }
    if (start_world)
        world_select();
    cheat_frame(pc);
    test_aids();
#ifndef SMB3_CGA
    if (RAM[0x070A] != scene_tileset) {
        /* a scene starts (Level_Tileset has changed: the game loads it, the
           screen off): the banks it will use are loaded now (preload.c),
           the game's time standing still meanwhile */
        unsigned long t0 = vf_read(), t;
        scene_tileset = RAM[0x070A];
        if (!no_preload)
            preload_scene(scene_tileset);
        t = vf_read() - t0;
        sched_time += t;
        t_preload += t;
        if (profile) {
            t_mark += t;
            preload_reads += dos_reads - reads_seen;
            preload_bytes += dos_read_bytes - bytes_seen;
            reads_seen = dos_reads;
            bytes_seen = dos_read_bytes;
        }
    }
#endif
    {
        /* Alt+C: the cheat menu over the picture shown (the page drawn
           last; the game waits), its time not counted */
        const char *keys = 0;
        for (i = 0; i < nmenus; i++)
            if (menu_frame[i] == frames)
                keys = menu_keys[i];
        if (kb_hit[0x2E]) {                     /* C: with Alt held */
            kb_hit[0x2E] = 0;
            if (kb_down[0x38])
                keys = "";
        }
#ifdef SMB3_CGA
        if (kb_hit[0x19]) {                     /* P: the next of the CGA's palettes */
            kb_hit[0x19] = 0;
            cga_palette((cga_pal + 1) % CGA_PALETTES);
        }
#endif
        if (keys && drawn_any) {
            if (!*keys)
                keys = 0;                       /* (the keyboard) */
            vf_wait();
            cheat_menu(&shown, back ^ 1, sound_on, keys);
            sched_time = vf_read();
            sched_frame = frames;
        }
    }
    hw_buttons = cheat_pad((uint8_t) (key_buttons() | script_buttons(frames)));
    hw_ppu_status |= 0x80;
    cpu_set_interrupted_pc(pc);
    if (profile)
        t_n1 += vf_read() - t_mark;
    if (hw_ppu_ctrl & 0x80)
        cpu_nmi();
    if (profile)
        t_n2 += vf_read() - t_mark;
    frame_after_nmi();
    if (sound_on)
        opl_frame();                            /* the APU's state this frame on the AdLib */
    if (profile) {
        unsigned long now = vf_read();
        t_nmi += now - t_mark;
        t_busy[1] = now - t_mark;
        t_mark = now;
    }
    {
        /* this frame's time; behind by more than CATCH_UP frames: move the
           schedule to now */
        unsigned long due = sched_time + (frames - sched_frame) * frame_clocks;
        long late = (long) (vf_read() - due);
        if (late > (long) CATCH_UP * (long) frame_clocks) {
            /* (the lag past CATCH_UP frames is dropped; a machine too slow
               to keep up even without drawing stays behind and draws every
               max_skip + 1st frame) */
            sched_time += (unsigned long) (late - (long) CATCH_UP * (long) frame_clocks);
            late = (long) CATCH_UP * (long) frame_clocks;
        }
#ifndef SMB3_CGA
        if (pace_step) {
            /* steady pacing: drawn every pace_step frames, late or not */
            for (i = 0; i < nshots && shots[i] != frames; i++)
                ;
            if (frames - pace_last < (unsigned long) pace_step && i == nshots) {
                skipped++;
                frames_skipped++;
                return;
            }
        } else
#endif
        if (late > 0 && skipped < max_skip) {
            for (i = 0; i < nshots && shots[i] != frames; i++)
                ;
            if (i == nshots) {                  /* behind: not drawn, the next frame at once */
                skipped++;
                frames_skipped++;
                return;
            }
        }
    }
#ifdef SMB3_CGA
    {
        /* CGA: one screen, no page to flip. A frame not due yet waits for
           its time and then for the vertical retrace, so that it is written
           from the top while the beam is above the picture (no tearing on
           a machine fast enough). A display at the game's 60 Hz (a CGA):
           the schedule then starts from that retrace. At another rate (a
           VGA shows this mode at 70 Hz) the game keeps the NES's time: a
           retrace waited for only if it comes within a quarter of a frame,
           the schedule not moved. */
        unsigned long due = sched_time + (frames - sched_frame) * frame_clocks;
        if ((long) (vf_read() - due) < 0) {
            unsigned long give_up;
            while ((long) (vf_read() - due) < -(long) (frame_clocks / 16))
                ;
            give_up = cga_locked ? vf_read() + frame_clocks : due + frame_clocks / 4;
            while (!(inp(0x3DA) & 8) && (long) (vf_read() - give_up) < 0)
                ;
            if (cga_locked)
                due = vf_read();
        }
        if (profile) {
            unsigned long now = vf_read();
            t_wait += now - t_mark;
            t_mark = now;
        }
        cga_frame();
        if (profile) {
            unsigned long now = vf_read();
            t_draw += now - t_mark;
            t_mark = now;
        }
        if (cga_checking) {                     /* -K: each frame drawn against the lines composed whole */
            int bad = cga_check_frame();
            cga_check_frames++;
            if (bad) {
                if (!cga_check_bad)
                    cga_check_first = frames;
                cga_check_bad++;
                cga_check_lines += (unsigned) bad;
            }
            if (profile)
                t_mark = vf_read();
        }
        drawn_any = 1;
        sched_time = due;
        sched_frame = frames;
        skip_runs[skipped < 10 ? skipped : 10]++;
        skipped = 0;
    }
#else
    /* the page to draw into is on screen until the frame queued last is
       shown (vflip.c): a wait only if that has not happened yet */
    vf_wait();
    if (profile) {
        unsigned long now = vf_read();
        t_wait += now - t_mark;
        t_mark = now;
    }
    if (profile)
        memcpy(prof_snap, mx_prof, sizeof prof_snap);
    if (full_redraw)
        mx_draw(back, &shown);
    else
        mx_frame(back, &shown);
    pace_last = frames;
    if (profile)
        for (i = 0; i < 8; i++)
            prof_frame[i] = mx_prof[i] - prof_snap[i];
    if (profile) {
        unsigned long now = vf_read();
        t_draw += now - t_mark;
        t_busy[2] = now - t_mark;
        t_mark = now;
    }
    {
        /* drawn: queued for its retrace (the timer interrupt shows it, with
           the split line and the palette); the schedule's base moves to
           this frame */
        unsigned long due = sched_time + (frames - sched_frame) * frame_clocks;
        int split = -1;
        if (shown.split != shown_split) {
            split = shown.split < 240 ? shown.split : 512;
            shown_split = shown.split;
        }
        vf_queue(shown.start, shown.pan, split, mx_dac(dac) ? dac : 0, due);
        drawn_any = 1;
        sched_time = due;
        sched_frame = frames;
        skip_runs[skipped < 10 ? skipped : 10]++;
        skipped = 0;
    }
    if (profile) {
        unsigned long now = vf_read();
        t_mark = now;
        if (t_flip && now - t_flip > 29830ul && frames > prof_from) {      /* 1.5 x 16.68 ms */
            if (t_late < LATE_LOG) {
                late_log[t_late][0] = frames;
                late_log[t_late][1] = t_busy[0];
                late_log[t_late][4] = t_busy[1];
                late_log[t_late][5] = t_busy[2];
                late_log[t_late][2] = mx_tiles_drawn;
                late_log[t_late][3] = mx_rebased + 2 * mx_copied;
                memcpy(late_stage[t_late], prof_frame, sizeof prof_frame);
            }
            t_late++;
            if (frames / 128 < 40)
                late_hist[frames / 128]++;
        }
        t_flip = now;
    }
#endif
    for (i = 0; i < nshots; i++)
        if (shots[i] == frames) {
            vf_wait();                          /* (the picture as shown) */
            save_shot();
        }
    back ^= 1;
}

/* -h. (Far data: near data is nearly full.) */
static const char __far help_text[] =
#ifdef SMB3_CGA
    "SMB3CGA [BIN] [options]: Super Mario Bros. 3 on CGA\n"
#else
    "SMB3 [BIN] [options]: Super Mario Bros. 3 on VGA\n"
#endif
    "  BIN       the game's data, made from your ROM by MKBIN (default SMB3.BIN)\n"
    "  -h        this help\n"
    "  -q        no sound (otherwise the AdLib plays it, if there is one)\n"
#ifdef SMB3_CGA
    "  -p N      start with palette N: 1 cyan, red, white (the default);\n"
    "            2 cyan, magenta, white; 3 green, red, yellow\n"
#else
    "  -e N      steady pacing: draw every Nth frame (1-6), so the pictures come\n"
    "            at even intervals (60 Hz / N); try 3 or 4 on a 286\n"
    "  -N        no preloading: banks load when first used, not at scene start\n"
#endif
    "  -k N      at most N frames not drawn in a row (default 9; 0: draw all)\n"
    "  -f N      quit after N frames\n"
    "  -P [F]    print where the time went at the end (from frame F)\n"
    "  -R [F]    sampling profile from frame F to SAMPLES.BIN (tools/sprof.py)\n"
#ifdef SMB3_CGA
    "  -K        check each frame drawn (slow)\n"
#else
    "  -F        redraw the whole picture each frame (slow)\n"
#endif
    "  -S F,...  save the picture at these frames (Snnnnn.IDX)\n"
    "  -z SEED, -W N, -M Y,X,XHI[,TILE], FROM-TO:BUTTONS  scripted input (tests)\n"
    "Keys: arrows, X = A, Z = B, Enter = Start, Right Shift = Select, Alt+Q quit,\n"
    "Alt+C cheat menu; in a level 0-6 suit, I invincibility, J air jumps"
#ifdef SMB3_CGA
    ";\nP the next palette"
#endif
    "\n";

static void show_help(void)
{
    const char __far *p;
    for (p = help_text; *p; p++)
        putchar(*p);
}

int main(int argc, char **argv)
{
    const char *rom = "SMB3.BIN";
    int i;

    for (i = 1; i < argc; i++) {
        const char *c = strchr(argv[i], ':');
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "-?") || !strcmp(argv[i], "/?")) {
            show_help();
            return 0;
        }
        if (!strcmp(argv[i], "-f") && i + 1 < argc) frame_limit = strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "-F")) full_redraw = 1;
#ifdef SMB3_CGA
        else if (!strcmp(argv[i], "-K")) cga_checking = 1;
        else if (!strcmp(argv[i], "-p") && i + 1 < argc) cga_pal = (atoi(argv[++i]) + CGA_PALETTES - 1) % CGA_PALETTES;
#endif
#ifndef SMB3_CGA
        else if (!strcmp(argv[i], "-N")) no_preload = 1;
        else if (!strcmp(argv[i], "-e")) {
            pace_step = i + 1 < argc ? atoi(argv[++i]) : 0;
            if (pace_step < 1 || pace_step > PACE_MAX) {
                show_help();
                return 2;
            }
        }
#endif
        else if (!strcmp(argv[i], "-k") && i + 1 < argc) max_skip = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-q")) no_sound = 1;
        else if (!strcmp(argv[i], "-R")) {
            sprof_on = 1;
            if (i + 1 < argc && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9')
                sprof_from = strtoul(argv[++i], NULL, 10);
        }
        else if (!strcmp(argv[i], "-P")) {
            profile = 1;
            if (i + 1 < argc && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9')
                prof_from = strtoul(argv[++i], NULL, 10);
        }
        else if (!strcmp(argv[i], "-z") && i + 1 < argc) fuzz_seed = strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "-W") && i + 1 < argc) start_world = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-M") && i + 1 < argc) {
            unsigned y, x, xhi, t = 0x66;
            if (sscanf(argv[++i], "%x,%x,%x,%x", &y, &x, &xhi, &t) >= 3) {
                map_y = (uint8_t) y; map_x = (uint8_t) x; map_xhi = (uint8_t) xhi; map_tile = (uint8_t) t;
                enter_level = 1;
                world_input_from = 1500;
            }
        } else if (!strcmp(argv[i], "-S") && i + 1 < argc) {
            char *w = argv[++i];
            while (*w && nshots < 8) {
                shots[nshots++] = strtoul(w, &w, 10);
                if (*w == ',') w++; else break;
            }
        } else if (c && npresses < 32) {
            struct press *p = &presses[npresses];
            if (sscanf(argv[i], "%lu-%lu", &p->from, &p->to) == 2) {
                const char *per = strchr(argv[i], '/');
                p->period = per && per < c ? strtoul(per + 1, NULL, 10) : 0;
                p->buttons = 0;
                for (c++; *c; c++) {
                    const char *k = strchr("ABsSUDLR", *c);
                    if (k) p->buttons |= (uint8_t) (1 << (k - "ABsSUDLR"));
                }
                npresses++;
            }
        } else if (argv[i][0] != '-')
            rom = argv[i];
    }
    test_aids_init();
    menu_script_init();
    if (assets_load(rom))
        return 2;
    warps_init();                           /* (the cheat menu's places, from the ROM's data) */
    if (sprof_on)
        sprof_alloc();                      /* (before the overlay area takes the free memory) */
    grow_overlay_area();
#ifndef SMB3_CGA
    preload_init(area_added);
#endif

#ifdef SMB3_CGA
    cga_mode(4);
    cga_reset();
    cga_prof_on = profile;
#else
    modex_init();
    mode_256();
    modex_split_no_pan();               /* the status area does not pan */
    mx_reset();
#endif
    old_int9 = _dos_getvect(9);
    _dos_setvect(9, kb_isr);
    took_over = 1;
    atexit(restore);

    timer_init();
    if (!no_sound && adlib_detect()) {
        opl_init(adlib_write);
        sound_on = 1;
    }
    if (profile) {
#ifndef SMB3_CGA
        mx_clock = vf_read;
#endif
        old21 = _dos_getvect(0x21);
        _dos_setvect(0x21, int21);
    }
    vf_start();                         /* the timer interrupt, in step with the retrace */
    frame_clocks = vf_frame_clocks;
#ifdef SMB3_CGA
    /* the game's frames at the display's only if it runs at the NES's
       rate (within 2%): a CGA's 60 Hz, not a VGA's 70 */
    cga_locked = frame_clocks > NES_FRAME_CLOCKS * 49 / 50 && frame_clocks < NES_FRAME_CLOCKS * 51 / 50;
    if (!cga_locked)
        frame_clocks = NES_FRAME_CLOCKS;
#endif
    sched_frame = frames + 1;
    sched_time = vf_read() + frame_clocks;
    start_clock = clock();
    mapper_reset();
    S = 0xFD;
    fI = 1;
    vector_reset();
    quit(1);
    return 1;
}
