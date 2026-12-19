/* Run the original ROM in the reference emulator (agnes) with scripted
 * input, for comparison with the translated code (smb3pc). Same command
 * line, same SMB3_WATCH variable, writes ref_ram.bin (RAM + WRAM).
 *
 * Usage: smb3ref ROM FRAMES [from-to:buttons ...]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agnes_ref.h"

struct press { unsigned long from, to; uint8_t buttons; };
static struct press presses[32];
static int npresses;

static uint8_t buttons_at(unsigned long frame)
{
    uint8_t b = 0;
    int i;
    for (i = 0; i < npresses; i++)
        if (frame >= presses[i].from && frame <= presses[i].to)
            b |= presses[i].buttons;
    return b;
}

int main(int argc, char **argv)
{
    unsigned long frame_limit, frame;
    long size;
    unsigned char *rom;
    struct agnes *a;
    FILE *f;
    int i, nwatch = 0;
    unsigned waddr[8];
    int wlast[8];
    const char *w = getenv("SMB3_WATCH");

    if (argc < 3) {
        printf("usage: smb3ref ROM FRAMES [from-to:buttons ...]\n");
        return 1;
    }
    f = fopen(argv[1], "rb");
    if (!f) { printf("cannot open %s\n", argv[1]); return 1; }
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    rom = malloc(size);
    fread(rom, 1, size, f);
    fclose(f);
    a = ref_make(rom, (unsigned long) size);
    if (!a) { printf("agnes could not load %s\n", argv[1]); return 1; }

    frame_limit = strtoul(argv[2], NULL, 10);
    for (i = 3; i < argc && npresses < 32; i++) {
        struct press *p = &presses[npresses];
        const char *c = strchr(argv[i], ':');
        if (sscanf(argv[i], "%lu-%lu", &p->from, &p->to) != 2 || !c)
            continue;
        p->buttons = 0;
        for (c++; *c; c++) {
            const char *k = strchr("ABsSUDLR", *c);
            if (k) p->buttons |= (uint8_t) (1 << (k - "ABsSUDLR"));
        }
        npresses++;
    }
    while (w && *w && nwatch < 8) {
        waddr[nwatch] = (unsigned) strtoul(w, (char **) &w, 16) & 0x7FF;
        wlast[nwatch++] = -1;
        if (*w == ',') w++;
    }

    for (frame = 1; frame < frame_limit; frame++) {
        int nf = 0;
        ref_set_buttons(a, buttons_at(frame));
        while (!nf)
            if (!ref_step(a, &nf)) { printf("agnes stopped at frame %lu\n", frame); return 2; }
        for (i = 0; i < nwatch; i++)
            if (ref_ram(a)[waddr[i]] != wlast[i]) {
                wlast[i] = ref_ram(a)[waddr[i]];
                printf("frame %lu: $%04X = $%02X (pc $%04X)\n", frame, waddr[i], wlast[i], ref_pc(a));
            }
    }
    printf("frames %lu, PC $%04X, S %02X, lives %d, Level_Tileset %d\n", frame, ref_pc(a), ref_sp(a),
           ref_ram(a)[0x736], ref_ram(a)[0x70A]);
    f = fopen("ref_ram.bin", "wb");
    if (f) {
        fwrite(ref_ram(a), 1, 0x800, f);
        fwrite(ref_wram(a), 1, 0x2000, f);
        fclose(f);
    }
    return 0;
}
