/* CHR banks for the PC test tools: straight from the ROM file's CHR ROM. */
#include "mx.h"

static const uint8_t *chr_rom;
unsigned long chr_misses;               /* (never: as the DOS cache's count, see mx.h) */
static unsigned chr_banks = 1;

void chr_set_rom(const uint8_t *chr, unsigned long size)
{
    chr_rom = chr;
    chr_banks = (unsigned) (size / 1024);
}

unsigned char chr_trace[32];            /* the banks read since lockstep -H last wrote them, a bit each */

chrptr chr_bank(unsigned bank)
{
    bank %= chr_banks;
    chr_trace[bank >> 3] |= (unsigned char) (1 << (bank & 7));
    return chr_rom + bank * 1024u;
}
