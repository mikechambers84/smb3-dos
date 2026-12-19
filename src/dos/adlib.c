/* The AdLib (OPL2 at ports 388h/389h): detection and register writes.
   A real OPL2 needs 3.3 us after an index write and 23 us after a data
   write before the next access; as the AdLib documentation says, reading
   the status port 6 and 35 times gives that on any machine (each ISA read
   takes about 1 us or more). */
#include <conio.h>
#include "adlib.h"

#define ADLIB_INDEX 0x388
#define ADLIB_DATA  0x389

void adlib_write(uint8_t reg, uint8_t val)
{
    int i;
    outp(ADLIB_INDEX, reg);
    for (i = 0; i < 6; i++)
        (void) inp(ADLIB_INDEX);
    outp(ADLIB_DATA, val);
    for (i = 0; i < 35; i++)
        (void) inp(ADLIB_INDEX);
}

/* The documented test: timer 1 set to overflow at once; the status shows
   it (bits 7 and 6) only on an OPL chip */
int adlib_detect(void)
{
    uint8_t s1, s2;
    int i;
    adlib_write(0x04, 0x60);            /* reset both timers */
    adlib_write(0x04, 0x80);            /* reset the IRQ */
    s1 = (uint8_t) inp(ADLIB_INDEX);
    adlib_write(0x02, 0xFF);            /* timer 1: 80 us to overflow */
    adlib_write(0x04, 0x21);            /* start timer 1 */
    for (i = 0; i < 200; i++)           /* (at least 80 us) */
        (void) inp(ADLIB_INDEX);
    s2 = (uint8_t) inp(ADLIB_INDEX);
    adlib_write(0x04, 0x60);
    adlib_write(0x04, 0x80);
    return (s1 & 0xE0) == 0x00 && (s2 & 0xE0) == 0xC0;
}
