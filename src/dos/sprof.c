/* -R [F]: a sampling profile of the DOS games (dosmain.c), from frame F.
 *
 * The AT's real-time clock (an MC146818 at ports 70h/71h) raises IRQ 8
 * 1,024 times a second when its periodic interrupt is on (register A's
 * rate 6, register B's PIE bit). The handler counts where the CPU was, a
 * count per 32 bytes of code: in an overlay section (code there runs with
 * CS at the segment the section is loaded at, which the overlay manager's
 * table, __OVLTAB__, gives for each loaded section), in the program's
 * resident code (its offset from the load address), or elsewhere (below
 * the program: DOS and drivers; at A000h or above: the BIOS; anywhere else
 * in the program). Code that runs with interrupts off is not seen: the
 * timer interrupt's handler (vflip.c, which measures its own time), and
 * the others; their time goes to the code they interrupted. At the end
 * the counts go to SAMPLES.BIN, and tools/sprof.py names them from the
 * link map. Works on a real AT as in DOSBox-X.
 *
 * The file: "SPRF", then 16-bit words: version 1, the rate, the first
 * frame, the frames counted (32 bits), the samples (32 bits), below, above,
 * elsewhere (32 bits each), the timer interrupt's PIT clocks (32 bits),
 * the resident counts' number, the sections' number, then each section's
 * size in paragraphs, then the counts (resident, then each section's).
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <conio.h>
#include <dos.h>
#include <i86.h>
#include "sprof.h"

extern char __far __OVLTAB__[], __far __OVLTABEND__[];
#pragma aux __OVLTAB__ "*"
#pragma aux __OVLTABEND__ "*"

#define RES_PARAS 0x2000u           /* resident code: the program's first 128 KB */
#define MAXSEC 48

static uint16_t __far *hits;        /* the counts: resident, then the sections' */
static unsigned nsec, total;
static uint16_t __far sec_base[MAXSEC], __far sec_paras[MAXSEC];
static unsigned base;               /* the program's load segment */
static unsigned long samples, below, above, elsewhere, first;
static void (__interrupt __far *old70)(void);
static uint8_t old_a, old_b, old_mask1, old_mask2;
static int running;

static void bump(unsigned i)
{
    if (hits[i] != 0xFFFF)
        hits[i]++;
}

static void __interrupt __far rtc(union INTPACK r)
{
    unsigned cs = r.w.cs, k;
    const uint16_t __far *e = (const uint16_t __far *) (__OVLTAB__ + 10);
    samples++;
    for (k = 0; k < nsec; k++, e += 8)
        if (e[3] == cs && (e[0] & 0x5000) == 0x4000) {     /* (loaded: FLAG_INMEM, not FLAG_RET_TRAP) */
            bump(sec_base[k] + (r.w.ip >> 5));
            goto done;
        }
    if (cs < base)
        below++;
    else if (cs - base < RES_PARAS)
        bump((cs - base + (r.w.ip >> 4)) >> 1);
    else if (cs >= 0xA000)
        above++;
    else
        elsewhere++;
done:
    outp(0x70, 0x0C);
    inp(0x71);                      /* (register C read: the interrupt answered) */
    outp(0xA0, 0x20);
    outp(0x20, 0x20);
}

int sprof_alloc(void)
{
    const uint16_t __far *t = (const uint16_t __far *) __OVLTAB__;
    unsigned k, seg, paras;
    nsec = (FP_OFF(__OVLTABEND__) - FP_OFF(__OVLTAB__) - 10) / 16;
    if (nsec > MAXSEC)
        nsec = MAXSEC;
    total = (RES_PARAS + 0x1000) / 2;           /* (32 bytes a count; IP adds up to 4 KB of paragraphs) */
    for (k = 0; k < nsec; k++) {
        sec_base[k] = (uint16_t) total;
        sec_paras[k] = t[5 + 8 * k + 4];
        total += (sec_paras[k] + 1) / 2;
    }
    paras = (unsigned) (((unsigned long) total * 2 + 15) / 16);
    if (_dos_allocmem(paras, &seg) != 0)
        return 0;
    hits = (uint16_t __far *) MK_FP(seg, 0);
    _fmemset(hits, 0, total * 2);
    base = _psp + 0x10;
    return 1;
}

void sprof_start(unsigned long frame)
{
    if (!hits || running)
        return;
    first = frame;
    _disable();
    outp(0x70, 0x0A);
    old_a = (uint8_t) inp(0x71);
    outp(0x70, 0x0A);
    outp(0x71, (old_a & 0xF0) | 6);             /* 1,024 Hz */
    outp(0x70, 0x0B);
    old_b = (uint8_t) inp(0x71);
    outp(0x70, 0x0B);
    outp(0x71, old_b | 0x40);                   /* the periodic interrupt on */
    outp(0x70, 0x0C);
    inp(0x71);
    old70 = _dos_getvect(0x70);
    _dos_setvect(0x70, rtc);
    old_mask2 = (uint8_t) inp(0xA1);
    old_mask1 = (uint8_t) inp(0x21);
    outp(0xA1, old_mask2 & ~0x01);              /* IRQ 8 */
    outp(0x21, old_mask1 & ~0x04);              /* (the second controller's line) */
    running = 1;
    _enable();
}

void sprof_stop(unsigned long frame, unsigned long isr_clocks)
{
    static const char magic[4] = {'S', 'P', 'R', 'F'};
    uint16_t head[20];
    int h;
    unsigned n;
    if (!running)
        return;
    _disable();
    outp(0x70, 0x0B);
    outp(0x71, old_b);
    outp(0x70, 0x0A);
    outp(0x71, old_a);
    outp(0x70, 0x0C);
    inp(0x71);
    outp(0xA1, old_mask2);
    outp(0x21, old_mask1);
    _dos_setvect(0x70, old70);
    running = 0;
    _enable();
    head[0] = 1;
    head[1] = 1024;
    head[2] = (uint16_t) first;
    head[3] = (uint16_t) (first >> 16);
    head[4] = (uint16_t) (frame - first);
    head[5] = (uint16_t) ((frame - first) >> 16);
    head[6] = (uint16_t) samples;
    head[7] = (uint16_t) (samples >> 16);
    head[8] = (uint16_t) below;
    head[9] = (uint16_t) (below >> 16);
    head[10] = (uint16_t) above;
    head[11] = (uint16_t) (above >> 16);
    head[12] = (uint16_t) elsewhere;
    head[13] = (uint16_t) (elsewhere >> 16);
    head[14] = (uint16_t) isr_clocks;
    head[15] = (uint16_t) (isr_clocks >> 16);
    head[16] = (uint16_t) ((RES_PARAS + 0x1000) / 2);
    head[17] = (uint16_t) nsec;
    if (_dos_creat("SAMPLES.BIN", 0, &h) != 0)
        return;
    _dos_write(h, magic, 4, &n);
    _dos_write(h, head, 18 * 2, &n);
    _dos_write(h, sec_paras, nsec * 2, &n);
    {
        /* (in pieces under 64 KB) */
        unsigned long left = (unsigned long) total * 2, at = 0;
        while (left) {
            unsigned piece = left > 0x8000u ? 0x8000u : (unsigned) left;
            _dos_write(h, (const char __far *) hits + at, piece, &n);
            at += piece;
            left -= piece;
        }
    }
    _dos_close(h);
}
