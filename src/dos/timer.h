/* High-resolution timer using PIT channel 0 (Zen timer style).
   Units are PIT clocks: 1,193,182 per second (about 0.838 us). */
#ifndef TIMER_H
#define TIMER_H

#define TIMER_HZ 1193182.0

void timer_init(void);           /* switch channel 0 to mode 2 (same 18.2 Hz rate) */
void timer_done(void);           /* restore the BIOS default (mode 3) */
unsigned long timer_read(void);  /* PIT clocks since midnight, wraps every hour */

#endif
