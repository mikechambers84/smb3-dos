/* High-resolution timer using PIT channel 0.
 *
 * The BIOS runs channel 0 in mode 3 (square wave), where the counter steps
 * by 2 and is awkward to read. Mode 2 with the same divisor (65536) keeps
 * the 18.2 Hz BIOS tick but counts down by 1, so
 *     time = BIOS ticks * 65536 + (65536 - counter).
 */
#include <conio.h>
#include <i86.h>
#include "timer.h"

#define BIOS_TICKS ((volatile unsigned long __far *) MK_FP(0x40, 0x6C))

void timer_init(void)
{
    _disable();
    outp(0x43, 0x34);           /* channel 0, low then high byte, mode 2 */
    outp(0x40, 0);
    outp(0x40, 0);
    _enable();
}

void timer_done(void)
{
    _disable();
    outp(0x43, 0x36);           /* channel 0, low then high byte, mode 3 */
    outp(0x40, 0);
    outp(0x40, 0);
    _enable();
}

unsigned long timer_read(void)
{
    unsigned long t1, t2;
    unsigned lo, hi;

    /* Retry if the tick count changed while reading: the counter may have
       wrapped between the two reads. */
    do {
        t1 = *BIOS_TICKS;
        _disable();
        outp(0x43, 0x00);       /* latch channel 0 */
        lo = inp(0x40);
        hi = inp(0x40);
        _enable();
        t2 = *BIOS_TICKS;
    } while (t1 != t2);

    return (t1 << 16) + (unsigned) (0u - ((hi << 8) | lo));
}
