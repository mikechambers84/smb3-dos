/* Mode X setup. See modex.h. */
#include <string.h>
#include <conio.h>
#include <dos.h>
#include <i86.h>
#include "modex.h"

void modex_init(void)
{
    /* CRTC values for 240 double-scanned lines at 60 Hz (Abrash's Mode X). */
    static const unsigned short crtc_240[] = {
        0x0D06,     /* vertical total */
        0x3E07,     /* overflow */
        0x4109,     /* cell height: double scan */
        0xEA10,     /* vertical sync start */
        0xAC11,     /* vertical sync end, protect registers 0-7 again */
        0xDF12,     /* vertical displayed */
        0x0014,     /* underline location: dword mode off */
        0xE715,     /* vertical blank start */
        0x0616,     /* vertical blank end */
        0xE317      /* mode control: byte mode */
    };
    union REGS r;
    unsigned i;

    r.w.ax = 0x0013;
    int86(0x10, &r, &r);

    outpw(SC_INDEX, 0x0604);            /* chain-4 off: unchained planes */
    outpw(SC_INDEX, 0x0100);            /* synchronous reset */
    outp(0x3C2, 0xE3);                  /* 25 MHz dot clock, 480-line timing */
    outpw(SC_INDEX, 0x0300);            /* restart the sequencer */
    outp(CRTC_INDEX, 0x11);             /* unprotect CRTC registers 0-7 */
    outp(CRTC_INDEX + 1, inp(CRTC_INDEX + 1) & 0x7F);
    for (i = 0; i < sizeof crtc_240 / sizeof crtc_240[0]; i++)
        outpw(CRTC_INDEX, crtc_240[i]);

    modex_planes(0x0F);
    _fmemset(MK_FP(VGA_SEG, 0), 0, 0x8000);
    _fmemset(MK_FP(VGA_SEG, 0x8000), 0, 0x8000);
}

void modex_exit(void)
{
    union REGS r;
    r.w.ax = 0x0003;
    int86(0x10, &r, &r);
}

void modex_planes(unsigned mask)
{
    outpw(SC_INDEX, MAP_MASK | (mask << 8));
}

void modex_pitch(unsigned bytes)
{
    /* CRTC offset register counts words in byte mode with this setup */
    outpw(CRTC_INDEX, 0x13 | ((bytes >> 1) << 8));
}

void modex_split_no_pan(void)
{
    /* Attribute controller mode register (0x10), bit 5: pixel panning
       mode. Index values keep bit 5 (palette address source) set so the
       display stays on. Reading INPUT_STATUS resets the index flip-flop. */
    unsigned char v;

    inp(INPUT_STATUS);
    outp(0x3C0, 0x30);
    v = inp(0x3C1);
    inp(INPUT_STATUS);
    outp(0x3C0, 0x30);
    outp(0x3C0, v | 0x20);
}
