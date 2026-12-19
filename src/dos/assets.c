/* SMB3.BIN: the ROM's data the game's code reads, and its graphics.
 *
 * The game holds none of the ROM's data. tools/mkbin.c makes SMB3.BIN
 * from the player's own ROM: a 32-byte header (see mkbin.c), the arrays
 * the translated code reads the ROM's data bytes from (ROM_STORE_0..: the
 * generator's layout, gen_c.py), then the CHR. Here the arrays (empty in
 * the program: romspace0.c... in the generated code's loaded folder) are
 * read from it, after a check that the file has this game's layout; then
 * chr_dos.c reads the graphics from it, a 1 KB bank at a time as the game
 * needs them.
 *
 * On DOS the arrays are read with DOS's own read, straight into their far
 * memory (the near data, where the C library's buffers are, is full), and
 * the file opened again with the C library for the graphics. */
#include <stdio.h>
#include <string.h>
#include "cpu.h"
#include "routines.h"
#include "assets.h"

int chr_attach(FILE *f, long offset, unsigned banks);     /* chr_dos.c */

#if defined(__I86__) || defined(_M_I86)
#include <dos.h>
#include <fcntl.h>
typedef int file_t;
static int f_open(const char *path, file_t *f)
{
    return _dos_open(path, O_RDONLY, f) ? -1 : 0;
}
static unsigned f_read(file_t f, void __far *dst, unsigned n)
{
    unsigned got;
    return _dos_read(f, dst, n, &got) ? 0 : got;
}
static void f_close(file_t f)
{
    _dos_close(f);
}
#else
typedef FILE *file_t;
static int f_open(const char *path, file_t *f)
{
    return (*f = fopen(path, "rb")) ? 0 : -1;
}
static unsigned f_read(file_t f, void *dst, unsigned n)
{
    return (unsigned) fread(dst, 1, n, f);
}
static void f_close(file_t f)
{
    fclose(f);
}
#endif

static unsigned get16(const unsigned char *p)
{
    return p[0] | (unsigned) p[1] << 8;
}

static unsigned long get32(const unsigned char *p)
{
    return get16(p) | (unsigned long) get16(p + 2) << 16;
}

int assets_load(const char *path)
{
    static const unsigned size[ROM_NSTORES] = ROM_STORE_SIZES;
    unsigned char h[32];
    long at = sizeof h;
    unsigned k;
    file_t f;
    FILE *chr;
    if (f_open(path, &f)) {
        printf("%s not found. Make it from your Super Mario Bros. 3 ROM (an iNES .NES file)\n"
               "with MKBIN: MKBIN SMB3.NES\n", path);
        return -1;
    }
    if (f_read(f, h, sizeof h) != sizeof h || memcmp(h, "SMB3BIN\x1A", 8) || get16(h + 8) != 1) {
        printf("%s is not a file MKBIN made.\n", path);
        f_close(f);
        return -1;
    }
    for (k = 0; k < ROM_NSTORES && get16(h + 22 + 2 * k) == size[k]; k++)
        ;
    if (get32(h + 12) != ROM_LAYOUT_ID || get16(h + 10) != ROM_NSTORES || k < ROM_NSTORES) {
        printf("%s was made for another version of this game: make it again with this\n"
               "game's MKBIN (MKBIN SMB3.NES).\n", path);
        f_close(f);
        return -1;
    }
    for (k = 0; k < ROM_NSTORES; k++) {
        /* (the arrays are const to the code that reads them) */
        if (f_read(f, (uint8_t ROMDATA *) ROM_STORES[k], size[k]) != size[k]) {
            printf("%s is too short: make it again with MKBIN.\n", path);
            f_close(f);
            return -1;
        }
        at += size[k];
    }
    f_close(f);
    chr = fopen(path, "rb");
    if (!chr || chr_attach(chr, at, get16(h + 20))) {
        printf("%s has no graphics: make it again with MKBIN.\n", path);
        return -1;
    }
    return 0;
}
