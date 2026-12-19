/* CHR banks for the DOS build: 1 KB banks read from SMB3.BIN's CHR (made
 * from the player's ROM: src/dos/assets.c, tools/mkbin.c) into a small
 * cache (128 KB does not fit next to the game; a frame uses at most 8
 * banks, plus the status bar's). Least recently used goes. */
#include <stdio.h>
#include <string.h>
#include "mx.h"

#ifdef SMB3_CGA
#define SLOTS 16                    /* (the CGA build: its renderer's buffers take the memory) */
#else
#define SLOTS 24
#endif

static uint8_t __far cache[SLOTS][1024];
static int tag[SLOTS];
static signed char where[256];      /* slot holding each bank, or -1 */
static unsigned long used[SLOTS], tick;
static FILE *rom;
static long chr_offset;
static unsigned chr_banks = 1;
unsigned long chr_misses;

/* The graphics: banks 1 KB bytes apart from offset in the open file f
   (SMB3.BIN, src/dos/assets.c); 0 on success */
int chr_attach(FILE *f, long offset, unsigned banks)
{
    int i;
    rom = f;
    chr_offset = offset;
    chr_banks = banks;
    for (i = 0; i < SLOTS; i++)
        tag[i] = -1;
    memset(where, -1, sizeof where);
    return chr_banks && chr_banks <= 256 ? 0 : -1;
}

chrptr chr_bank(unsigned bank)
{
    static uint8_t buf[1024];
    int i, victim = 0;
    bank %= chr_banks;
    tick++;
    if (where[bank] >= 0) {
        used[(int) where[bank]] = tick;
        return cache[(int) where[bank]];
    }
    for (i = 1; i < SLOTS; i++)
        if (used[i] < used[victim])
            victim = i;
    if (tag[victim] >= 0)
        where[tag[victim]] = -1;
    where[bank] = (signed char) victim;
    chr_misses++;
    fseek(rom, chr_offset + bank * 1024L, SEEK_SET);
    fread(buf, 1, sizeof buf, rom);
    _fmemcpy(cache[victim], buf, sizeof buf);
    tag[victim] = (int) bank;
    used[victim] = tick;
    return cache[victim];
}
