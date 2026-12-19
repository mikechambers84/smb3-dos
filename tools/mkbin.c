/* MKBIN: SMB3.BIN, the data the DOS game reads at start, made from the
 * player's own Super Mario Bros. 3 ROM.
 *
 * Usage: MKBIN [ROM [BIN]]     (default SMB3.NES and SMB3.BIN)
 *
 * The game (SMB3.EXE, SMB3CGA.EXE) holds none of the ROM's data. Its
 * translated code reads the ROM's data bytes (the levels, the objects,
 * the text, the music...) from three arrays it fills from SMB3.BIN at
 * start, and it reads the graphics (the CHR) from the file as it needs
 * them. This program takes both from the ROM: the iNES file's PRG (256
 * KB) must be the one the game was translated from (its CRC-32 is
 * ROM_PRG_CRC; another version or revision has other code, which the
 * translation does not run); the arrays are its data bytes in the order
 * romlayout.h gives (written by tools/xlat/gen_c.py with the game's code,
 * offsets only); then the CHR (128 KB) as it is.
 *
 * SMB3.BIN: a 32-byte header (little-endian), then the arrays, then the
 * CHR:
 *    0  "SMB3BIN" 1Ah
 *    8  the version (1)
 *   10  the number of arrays
 *   12  the layout's ID (ROM_LAYOUT_ID: the game takes only its own)
 *   16  the PRG's CRC-32
 *   20  the CHR's 1 KB banks
 *   22  each array's size (4 words; 0 for those there are not)
 *   30  0
 *
 * Standard C (Open Watcom: the DOS program, build_dos.py MKBIN, and the
 * Windows one, build_pc.py mkbin); runs on an 8088. */
#include <stdio.h>
#include <string.h>
#include "romlayout.h"

#define PRG_SIZE 262144L
#define CHR_SIZE 131072L

static unsigned char buf[4096];
static unsigned long crc_table[256];

static void crc_init(void)
{
    unsigned n, k;
    for (n = 0; n < 256; n++) {
        unsigned long c = n;
        for (k = 0; k < 8; k++)
            c = (c & 1) ? 0xEDB88320UL ^ (c >> 1) : c >> 1;
        crc_table[n] = c;
    }
}

/* crc: 0xFFFFFFFF to start, inverted at the end */
static unsigned long crc_add(unsigned long crc, const unsigned char *p, unsigned n)
{
    while (n--)
        crc = crc_table[(unsigned) (crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return crc;
}

static void put16(unsigned char *p, unsigned v)
{
    p[0] = (unsigned char) v;
    p[1] = (unsigned char) (v >> 8);
}

static void put32(unsigned char *p, unsigned long v)
{
    put16(p, (unsigned) (v & 0xFFFF));
    put16(p + 2, (unsigned) (v >> 16));
}

static int fail(const char *what, const char *name)
{
    fprintf(stderr, "MKBIN: %s: %s\n", name, what);
    return 1;
}

/* n bytes of in from offset at to out (and their CRC into *crc if not 0) */
static int copy(FILE *in, long at, long n, FILE *out, unsigned long *crc)
{
    if (fseek(in, at, SEEK_SET))
        return -1;
    while (n > 0) {
        unsigned len = n > (long) sizeof buf ? (unsigned) sizeof buf : (unsigned) n;
        if (fread(buf, 1, len, in) != len)
            return -1;
        if (crc)
            *crc = crc_add(*crc, buf, len);
        if (out && fwrite(buf, 1, len, out) != len)
            return -1;
        n -= len;
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *rom = argc > 1 ? argv[1] : "SMB3.NES", *bin = argc > 2 ? argv[2] : "SMB3.BIN";
    unsigned char h[16], hdr[32];
    unsigned long crc = 0xFFFFFFFFUL, size[4];
    long prg_at, chr_at;
    unsigned i, k;
    FILE *in, *out;
    if (argc > 3 || (argc > 1 && (!strcmp(argv[1], "/?") || !strcmp(argv[1], "-h")))) {
        printf("MKBIN [ROM [BIN]]: SMB3.BIN for the DOS game, from your Super Mario Bros. 3\n"
               "ROM (an iNES file; default SMB3.NES, and SMB3.BIN)\n");
        return 1;
    }
    crc_init();
    in = fopen(rom, "rb");
    if (!in)
        return fail("cannot open it", rom);
    if (fread(h, 1, 16, in) != 16 || memcmp(h, "NES\x1A", 4))
        return fail("not an iNES ROM file (.NES)", rom);
    if (h[4] * 16384L != PRG_SIZE || h[5] * 8192L != CHR_SIZE)
        return fail("not Super Mario Bros. 3: the ROM is not 256 KB of PRG and 128 KB of CHR", rom);
    prg_at = 16 + ((h[6] & 4) ? 512 : 0);  /* (a trainer: 512 bytes before the PRG) */
    chr_at = prg_at + PRG_SIZE;
    if (copy(in, prg_at, PRG_SIZE, 0, &crc) || copy(in, chr_at, CHR_SIZE, 0, 0))
        return fail("cannot read it (too short?)", rom);
    crc = ~crc;
    if (crc != ROM_PRG_CRC) {
        fprintf(stderr, "MKBIN: %s: not the version of Super Mario Bros. 3 this game was made from\n"
                "(its program's CRC-32 is %08lX, the game's %08lX; the ROM it needs has\n"
                "CRC-32 2E6301ED without its 16-byte header)\n", rom, crc, ROM_PRG_CRC);
        return 1;
    }
    out = fopen(bin, "wb");
    if (!out)
        return fail("cannot create it", bin);
    memset(hdr, 0, sizeof hdr);
    memcpy(hdr, "SMB3BIN\x1A", 8);
    put16(hdr + 8, 1);
    put16(hdr + 10, ROM_NSTORES);
    put32(hdr + 12, ROM_LAYOUT_ID);
    put32(hdr + 16, crc);
    put16(hdr + 20, (unsigned) (CHR_SIZE / 1024));
    for (k = 0; k < ROM_NSTORES; k++)
        put16(hdr + 22 + 2 * k, rom_store_size[k]);
    if (fwrite(hdr, 1, sizeof hdr, out) != sizeof hdr)
        return fail("cannot write it", bin);
    /* the arrays: their runs in order */
    memset(size, 0, sizeof size);
    for (i = 0; i < ROM_LAYOUT_RUNS; i++) {
        long n = (long) rom_layout[i].end - rom_layout[i].start;
        if (copy(in, prg_at + rom_layout[i].bank * 8192L + rom_layout[i].start, n, out, 0))
            return fail("cannot read the ROM or write the file", bin);
        size[rom_layout[i].store] += n;
    }
    for (k = 0; k < ROM_NSTORES; k++)
        if (size[k] != rom_store_size[k])
            return fail("the layout does not add up (romlayout.h)", bin);
    if (copy(in, chr_at, CHR_SIZE, out, 0))
        return fail("cannot read the ROM or write the file", bin);
    fclose(in);
    if (fclose(out))
        return fail("cannot write it (disk full?)", bin);
    printf("MKBIN: wrote %s from %s\n", bin, rom);
    return 0;
}
