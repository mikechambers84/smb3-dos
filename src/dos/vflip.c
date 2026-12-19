/* Retrace-timed page flips for the DOS game (dosmain.c).

   The PIT's channel 0 interrupts once a frame, LEAD clocks before the
   vertical retrace. The handler shows the frame queued for that retrace:
   the start address before the retrace, then, once it begins, the pel
   panning, the split line and the palette. So the game never sits waiting
   for a retrace while it is behind: it queues the frame and goes on, and
   waits only before drawing into the page still on screen (vf_wait).

   The handler stays on the retrace: it measures how early it came (from
   the interrupt to the retrace's start) and sets the period after next
   (a period written takes effect at the next interrupt) to half the error
   less half the last correction, with 1/64 of the error added to the
   period estimate. Simulated, this settles within a few frames to within
   50 PIT clocks under 60 clocks of interrupt delay; larger gains oscillate.
   A retrace it comes too late for (more than about the retrace's own 64 us
   after it) is missed: the frame waits for the next one.

   It also keeps the time (vf_read: PIT clocks, 1,193,182 a second) and
   calls the BIOS's handler at its own 18.2 Hz, so the time of day stays
   right. 8086 code; the handler takes no address of its locals (SS can be
   DOS's stack when it runs) and is resident (not in an overlay). */
#include <conio.h>
#include <dos.h>
#include <i86.h>
#include <string.h>
#include "timer.h"
#include "vflip.h"

#define INPUT_STATUS 0x3DA
#define CRTC_INDEX   0x3D4
#define LEAD  300                   /* PIT clocks the interrupt comes before the retrace (0.25 ms) */
/* (It waits in the handler from then until the retrace begins: at 700 that
   was 0.68 ms a frame, 4% of a frame. The interrupt must come at least 100
   clocks before the retrace for the start address, so 300 leaves 200, 0.17
   ms, for its latency: a later one is a retrace missed, counted in
   vf_missed.) */
#define PULSE 150                   /* how long after its expected start a retrace is waited for */

unsigned long vf_frame_clocks;
volatile unsigned long vf_flips, vf_missed, vf_late, vf_isr;

static void (__interrupt __far *old_irq0)(void);
static volatile unsigned long ticks;        /* PIT clocks up to the last interrupt */
static volatile unsigned p_run;             /* the period running (loaded at the last interrupt) */
static volatile unsigned w_last;            /* the period loaded at the next interrupt */
static unsigned base;                       /* the frame period measured at start */
static long fadj64, d_last;                 /* the period estimate's correction (x64); the last correction */
static unsigned long bios_acc;              /* PIT clocks toward the next BIOS tick (65,536) */
static unsigned long last_edge;             /* PIT time of the last retrace start */
static int started;

/* the flip queued */
static volatile int q_pending;
static unsigned q_start, q_pan;
static int q_split, q_dac;
static unsigned char q_dacbuf[99];
static unsigned long q_due;

static unsigned counter(void)               /* channel 0's count (with interrupts off) */
{
    unsigned lo, hi;
    outp(0x43, 0x00);                       /* latch */
    lo = inp(0x40);
    hi = inp(0x40);
    return lo | (hi << 8);
}

/* From display line 'line' (0-239) down, show VRAM from address 0. Line
   compare counts scan lines. Mode X doubles each line, so display line L
   starts at scan line 2L; the address counter resets after the scan line
   that matches, hence 2L - 1. Bit 8 is in the overflow register (bit 4),
   bit 9 in the maximum scan line register (bit 6). */
static void split(unsigned line)
{
    unsigned v = line * 2 - 1;
    unsigned char r;
    outp(CRTC_INDEX, 0x11);                 /* unprotect registers 0-7 */
    outp(CRTC_INDEX + 1, inp(CRTC_INDEX + 1) & 0x7F);
    outpw(CRTC_INDEX, 0x18 | ((v & 0xFF) << 8));
    outp(CRTC_INDEX, 0x07);
    r = (unsigned char) inp(CRTC_INDEX + 1);
    outp(CRTC_INDEX + 1, (r & ~0x10) | ((v >> 4) & 0x10));
    outp(CRTC_INDEX, 0x09);
    r = (unsigned char) inp(CRTC_INDEX + 1);
    outp(CRTC_INDEX + 1, (r & ~0x40) | ((v >> 3) & 0x40));
    outp(CRTC_INDEX, 0x11);                 /* protect them again */
    outp(CRTC_INDEX + 1, inp(CRTC_INDEX + 1) | 0x80);
}

static void __interrupt __far irq0(void)
{
    unsigned elapsed = p_run, c, n, w, i;
    unsigned long t_irq, e_exp, t;
    long err, d;
    int flip = 0, seen = 0;

    ticks += elapsed;
    p_run = w_last;
    c = counter();
    t_irq = ticks + (p_run - c);
    e_exp = last_edge + (unsigned long) ((long) base + fadj64 / 64);
    if ((long) (e_exp - t_irq) > 100) {
        /* in time for this retrace: the start address now, if a frame is
           queued for it (due at or before it, give or take half a frame) */
        flip = q_pending && (long) (e_exp - q_due) > -(long) (base / 2);
        if (flip) {
            outpw(CRTC_INDEX, 0x0C | (q_start & 0xFF00));
            outpw(CRTC_INDEX, 0x0D | (q_start << 8));
        }
        for (n = 0;; n++) {                 /* the retrace's start */
            if (inp(INPUT_STATUS) & 8) {
                seen = 1;
                break;
            }
            if ((n & 15) == 15) {
                c = counter();
                if ((long) (ticks + (p_run - c) - e_exp) > PULSE)
                    break;
            }
        }
    }
    if (seen) {
        c = counter();
        t = ticks + (p_run - c);
        last_edge = t;
        err = (long) (t - t_irq) - LEAD;    /* + : came too early */
        if (flip) {
            inp(INPUT_STATUS);
            outp(0x3C0, 0x33);              /* pel panning (0x13), display on */
            outp(0x3C0, q_pan * 2);
            if (q_split >= 0)
                split((unsigned) q_split);
            if (q_dac) {
                outp(0x3C8, 0);
                for (i = 0; i < 99; i++)
                    outp(0x3C9, q_dacbuf[i]);
            }
            q_pending = 0;
            vf_flips++;
            if ((long) (e_exp - q_due) >= (long) (base / 2))
                vf_late++;                  /* (queued after the retrace nearest its time) */
        }
    } else {
        /* too late for it: take it as on time, and come earlier */
        last_edge = e_exp;
        err = -(long) LEAD;
        vf_missed++;
    }
    /* the period after next */
    fadj64 += err;
    d = (err - d_last) / 2;
    if (d > (long) (base / 8))
        d = base / 8;
    if (d < -(long) (base / 8))
        d = -(long) (base / 8);
    w = (unsigned) ((long) base + fadj64 / 64 + d);
    d_last = (long) w - (long) base;
    outp(0x40, w & 0xFF);                   /* (no control word: loads at the next interrupt) */
    outp(0x40, w >> 8);
    w_last = w;
    vf_isr += ticks + (p_run - counter()) - t_irq;     /* (this handler's time, waiting for the retrace mostly) */

    bios_acc += elapsed;
    if (bios_acc >= 65536ul) {
        bios_acc -= 65536ul;
        _chain_intr(old_irq0);              /* (the BIOS's handler ends the interrupt) */
    }
    outp(0x20, 0x20);
}

static void wait_retrace(void)
{
    while (inp(INPUT_STATUS) & 8)
        ;
    while (!(inp(INPUT_STATUS) & 8))
        ;
}

void vf_start(void)
{
    unsigned long t0, t1;
    int i;
    /* the frame period, timed with the BIOS-rate timer (timer.c) */
    wait_retrace();
    t0 = timer_read();
    for (i = 0; i < 10; i++)
        wait_retrace();
    t1 = timer_read();
    vf_frame_clocks = base = (unsigned) ((t1 - t0) / 10);
    fadj64 = d_last = 0;
    bios_acc = 0;
    q_pending = 0;
    old_irq0 = _dos_getvect(8);
    _disable();
    _dos_setvect(8, irq0);
    /* start at a retrace: the first period ends LEAD before the next one,
       the ones after are a frame */
    while (inp(INPUT_STATUS) & 8)
        ;
    while (!(inp(INPUT_STATUS) & 8))
        ;
    outp(0x43, 0x34);                       /* channel 0, low then high byte, mode 2 */
    outp(0x40, (base - LEAD) & 0xFF);
    outp(0x40, (base - LEAD) >> 8);
    outp(0x40, base & 0xFF);                /* (the reload after the first period) */
    outp(0x40, base >> 8);
    ticks = 0;
    last_edge = 0;
    p_run = base - LEAD;
    w_last = base;
    started = 1;
    _enable();
}

void vf_stop(void)
{
    if (!started)
        return;
    started = 0;
    _disable();
    outp(0x43, 0x34);                       /* back to the BIOS's 18.2 Hz (mode 2, as timer.c) */
    outp(0x40, 0);
    outp(0x40, 0);
    _dos_setvect(8, old_irq0);
    q_pending = 0;
    _enable();
}

unsigned long vf_read(void)
{
    unsigned long t;
    unsigned c, p, w;
    unsigned char irr;
    _disable();
    c = counter();
    t = ticks;
    p = p_run;
    w = w_last;
    outp(0x20, 0x0A);                       /* the PIC's request register */
    irr = (unsigned char) inp(0x20);
    _enable();
    if ((irr & 1) && c > w / 2)             /* reloaded, the interrupt not taken yet */
        return t + p + (w - c);
    return t + (p - c);
}

void vf_queue(unsigned start, unsigned pan, int split_line, const unsigned char *dac, unsigned long due)
{
    _disable();
    q_start = start;
    q_pan = pan;
    q_split = split_line;
    q_dac = dac != 0;
    if (dac)
        memcpy(q_dacbuf, dac, sizeof q_dacbuf);
    q_due = due;
    q_pending = 1;
    _enable();
}

void vf_wait(void)
{
    while (q_pending)
        ;
}
