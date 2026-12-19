/* Loading a scene's code and graphics when it starts (SMB3.EXE, the VGA
 * build).
 *
 * The overlay manager loads a bank's code the first time the game calls
 * into it, and the CHR cache (chr_dos.c) loads a CHR bank the first time the
 * renderer draws from it: from the disk, during play. Most of those loads
 * come in a scene's first second; the rest come when something new appears
 * (an enemy whose code or graphics are in a bank not loaded yet). Instead,
 * when a scene starts (the game's Level_Tileset changes, while it loads
 * the scene with the screen off: dosmain.c), the banks that the scenes of
 * that tileset used in the level runs (preload_tab.h, tools/preloadtab.py)
 * are loaded then.
 *
 * Code. Each bank has a preload entry (bank_preload_NN: a far procedure
 * that only returns, linked into the bank's section by tools/build_dos.py):
 * calling it loads the section. The list (the most used first) is cut to
 * what fits in the overlay area, then loaded in bank order: the reads go
 * forward through the file. Open Watcom's dynamic overlay manager (wovl.lib;
 * its source is bld/wl/ovlldr in open-watcom-v2) makes room by a second
 * chance rule:
 * each call through a section's overlay vector marks it used (a byte in its
 * table entry); when it needs room it goes round the sections, clearing
 * marks, and unloads the first one without a mark. One round clears every
 * mark, so left to itself it would also unload banks just loaded (one
 * pass over the list read 850 KB for 4 scenes of 6,000 frames, against 300
 * KB of loads without preloading). So before each bank of the list that is
 * not loaded, the loaded banks of the list are marked (a call to each) and
 * the marks of the other loaded banks cleared: the room is made by
 * unloading the previous scene's banks the new one does not use. The
 * overlay manager's table (__OVLTAB__ to __OVLTABEND__): a prolog with the
 * area's size as linked (paragraphs, at offset 8), then 16 bytes per
 * section: the mark in the low byte of its first word, its size in
 * paragraphs at offset 8. A vector not yet loaded begins CALL (E8h) to the
 * loader, then the section's number; once loaded it is rewritten to begin
 * CS: (2Eh) INC (the mark).
 *
 * CHR: chr_bank for each bank, in bank order too (the table has no more
 * banks than the cache has slots).
 */
#include <stdint.h>
#include <i86.h>
#include "mx.h"
#include "preload.h"
#include "preload_tab.h"

extern char __far __OVLTAB__[], __far __OVLTABEND__[];
#pragma aux __OVLTAB__ "*"
#pragma aux __OVLTABEND__ "*"

#define ENTRY(n) extern void __far bank_preload_##n(void);
ENTRY(00) ENTRY(01) ENTRY(02) ENTRY(03) ENTRY(04) ENTRY(05) ENTRY(06) ENTRY(07)
ENTRY(08) ENTRY(09) ENTRY(10) ENTRY(11) ENTRY(12) ENTRY(13) ENTRY(14) ENTRY(15)
ENTRY(16) ENTRY(17) ENTRY(18) ENTRY(19) ENTRY(20) ENTRY(21) ENTRY(22) ENTRY(23)
ENTRY(24) ENTRY(25) ENTRY(26) ENTRY(27) ENTRY(28) ENTRY(29) ENTRY(30) ENTRY(31)

typedef void (__far *entry_fn)(void);
static entry_fn const __far entry[32] = {
    bank_preload_00, bank_preload_01, bank_preload_02, bank_preload_03, bank_preload_04, bank_preload_05,
    bank_preload_06, bank_preload_07, bank_preload_08, bank_preload_09, bank_preload_10, bank_preload_11,
    bank_preload_12, bank_preload_13, bank_preload_14, bank_preload_15, bank_preload_16, bank_preload_17,
    bank_preload_18, bank_preload_19, bank_preload_20, bank_preload_21, bank_preload_22, bank_preload_23,
    bank_preload_24, bank_preload_25, bank_preload_26, bank_preload_27, bank_preload_28, bank_preload_29,
    bank_preload_30, bank_preload_31
};

#define VEC_CALL 0xE8                   /* a vector, its section not loaded */
#define VEC_LOADED 0x2E                 /* a vector rewritten: its section loaded */
#define MARGIN 128                      /* paragraphs of the area left out (the manager's own use) */

static uint16_t paras[32];              /* each overlay bank's section, in paragraphs (0: resident) */
static uint8_t section[32];             /* and its number in the overlay manager's table */
unsigned preload_banks, preload_area;
unsigned long preload_scenes, preload_sections, preload_chr_loads;

static const uint8_t __far *vector(int b)
{
    return (const uint8_t __far *) entry[b];
}

static uint8_t __far *mark(int b)      /* (the byte that marks the section used) */
{
    return (uint8_t __far *) __OVLTAB__ + 10 + 16 * (section[b] - 1);
}

static int loaded(int b)
{
    return paras[b] && vector(b)[0] == VEC_LOADED;
}

void preload_init(unsigned added_paras)
{
    int b;
    const uint16_t __far *t = (const uint16_t __far *) __OVLTAB__;
    unsigned nsec = (FP_OFF(__OVLTABEND__) - FP_OFF(__OVLTAB__) - 10) / 16;
    for (b = 0; b < 32; b++) {
        const uint8_t __far *v = vector(b);
        unsigned sec = *(const uint16_t __far *) (v + 3);
        if (v[0] == VEC_CALL && sec >= 1 && sec <= nsec) {      /* (all unloaded at start) */
            paras[b] = t[5 + 8 * (sec - 1) + 4];
            section[b] = (uint8_t) sec;
            preload_banks++;
        }
    }
    preload_area = t[4] + added_paras;
}

void preload_scene(unsigned tileset)
{
    uint8_t want[32], chr[32];              /* the overlay banks; the CHR banks, a bit each */
    int b, k;
    unsigned used = 0, room = preload_area > MARGIN ? preload_area - MARGIN : 0;
    const uint8_t __far *p;
    unsigned long m = chr_misses;
    if (tileset >= PRELOAD_TILESETS)
        return;
    preload_scenes++;
    for (k = 0; k < 32; k++)
        want[k] = chr[k] = 0;
    for (p = preload_code[tileset]; *p != 0xFF; p++)          /* the most used first, while they fit */
        if (paras[*p] && used + paras[*p] + 1 <= room) {      /* (+1: a return trap's paragraph) */
            want[*p] = 1;
            used += paras[*p] + 1;
        }
    for (b = 0; b < 32; b++) {              /* (in bank order: the reads go forward in the file) */
        if (!want[b] || loaded(b))
            continue;
        for (k = 0; k < 32; k++)            /* (room from the banks not wanted) */
            if (loaded(k)) {
                if (want[k])
                    entry[k]();             /* (marked used) */
                else
                    *mark(k) = 0;
            }
        entry[b]();
        preload_sections++;
    }
    for (b = 0; b < 32; b++)
        if (want[b])
            entry[b]();                     /* (all marked used, the new ones too) */
    for (p = preload_chr[tileset]; *p != 0xFF; p++)
        chr[*p >> 3] |= (uint8_t) (1 << (*p & 7));
    for (b = 0; b < 256; b++)
        if (chr[b >> 3] >> (b & 7) & 1)
            chr_bank(b);
    preload_chr_loads += chr_misses - m;
}
