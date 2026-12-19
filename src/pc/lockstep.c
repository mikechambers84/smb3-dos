/* Lockstep check: the translated game (generated C) and the original ROM
 * (in the agnes reference emulator) run side by side with the same input,
 * and their RAM, WRAM, registers and PRG banks are compared every frame.
 *
 * Frames are matched at the start of vblank. The translated code reaches
 * vblank when it calls platform_wait() from a wait loop; the reference
 * reaches it when its PPU says so, and is then normally spinning in the
 * same wait loop. If the reference is still busy when vblank starts with
 * NMI on, the original game lags: its NMI interrupts the frame's work,
 * which the translated code cannot do, so that frame is not compared
 * (reported as a lag frame). With NMI off, vblanks that pass while the
 * reference is not waiting have no counterpart and are skipped.
 *
 * Controller input is keyed by the translated game's frame count (as in
 * smb3pc), and given to both at the same point of each frame.
 *
 * Usage: lockstep ROM FRAMES [-r] [-n N] [-w ADDR,..] [-t A,F1,F2] [-e F] [-z SEED] [-W N [-M Y,X,XHI[,TILE]]] [from-to:buttons ...]
 *   -r      after a difference, copy the reference state into the translated
 *           game and continue (to find more than one); default: stop
 *   -n N    stop after N frames with differences (default 10)
 *   -w      print the frames where these RAM bytes change, in both games
 *   -t A,F1,F2  log every reference instruction that changes RAM byte A
 *           during frames F1 to F2 (to find the code that wrote it)
 *   -V F[,N] from frame F, compare the reference renderer's picture with
 *           agnes's each frame; save the first N differing pairs (default 4)
 *   -C      (with -V) instead draw each frame with the CGA renderer (cga.c)
 *           and compare the NES colour it drew at each pixel of its 200
 *           lines with nesref's picture of the NES line shown there
 *   -X      (with -V) also draw each frame with the Mode X renderer into a
 *           simulated VGA and compare it with nesref (no sprite limit)
 *   -S F1,F2..  save the reference renderer's picture at these frames
 *           (shotFFFFF.idx; tools/frame2png.py makes PNGs)
 *   -O N, -P N  calibration offsets for frame.c (IRQ line, re-armed IRQ)
 *   -B FILE write a 32-bit mask per frame of the banks whose routines ran
 *           (not with -e)
 *   -H FILE (with -V and -X or -C) write the CHR banks the renderer read
 *           each frame: 32 bytes, a bit per 1 KB bank (tools/preloadtab.py)
 *   -z SEED random input (new buttons every 12 frames), added to any presses
 *   -W N    start in World N (1-8) through the game's unused debug menu (full
 *           inventory, debug mode: no timer, Select changes suit); scripted
 *           and random input start at frame 1200; lives are kept topped up
 *   -M Y,X,XHI[,TILE]  with -W: put Mario at this map position (hex: row,
 *           column, screen, as in the world's ByRowType/ByScrCol tables) on
 *           this map tile (default $66, a plain enterable tile) and press
 *           A, entering that level; other input starts at frame 1500
 *           (tools/levelruns.py runs every level this way)
 *   -e F    during frame F, compare at every routine entry of the translated
 *           code (the reference is run to the same entry): the first entry
 *           with a difference brackets the code that went wrong
 *           (needs the SMB3_CHECKS build, the default)
 *   buttons A B s (Select) S (Start) U D L R, held from frame 'from' to 'to'
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cpu.h"
#include "routines.h"
#include "agnes_ref.h"
#include "hw_stub.h"
#include "frame.h"
#include "nesref.h"
#include "mx.h"
#include "vga.h"
#include "cga.h"
#include "warps.h"

/* ---- options and input ------------------------------------------------------ */

struct press { unsigned long from, to; uint8_t buttons; };
static struct press presses[32];
static int npresses;
static unsigned long frames, frame_limit;
static int opt_resync, max_diff_frames = 10;
static unsigned watch_addr[8]; static int nwatch;
static int watch_c[8], watch_ref[8];
static unsigned trace_addr; static unsigned long trace_from, trace_to = 0;

static unsigned long fuzz_seed;     /* -z: random input */
static int start_world;             /* -W: world 1-8, started from the game's debug menu */
static int enter_level;             /* -M: enter the level at this map position */
static uint8_t map_y, map_x, map_xhi, map_tile = 0x66;   /* default TILE_PATHANDNUB */
#define PAD_A_BIT       0x01
#define PAD_START_BIT   0x08
#define MAP_POKE_FRAME  1400        /* with -M: the map is idle (it is from frame 1345) */
static unsigned long world_input_from = 1200;  /* with -W: other input starts here (1500 with -M) */

static uint8_t buttons_at(unsigned long f)
{
    uint8_t b = 0;
    int i;
    if (start_world && f < world_input_from)
        /* Start: skip the intro to the 1P/2P menu; Start again: leave the
           debug menu (entered at frame 1100, see world_select); A: enter
           the level Mario was put on (-M) */
        return (uint8_t) ((f >= 1000 && f <= 1008) || (f >= 1150 && f <= 1158) ? PAD_START_BIT :
                          enter_level && f >= MAP_POKE_FRAME + 10 && f <= MAP_POKE_FRAME + 14 ? PAD_A_BIT : 0);
    if (fuzz_seed) {
        /* new buttons every 12 frames from a hash of the seed and the
           frame; Start and Select only now and then */
        unsigned long h = (f / 12) * 2654435761ul ^ fuzz_seed * 40503ul;
        h ^= h >> 13; h *= 0x5bd1e995ul; h ^= h >> 15;
        b = (uint8_t) (h & 0xF3);
        if ((h >> 8 & 15) == 0) b |= (uint8_t) (h >> 12 & 0x0C);
    }
    for (i = 0; i < npresses; i++)
        if (f >= presses[i].from && f <= presses[i].to)
            b |= presses[i].buttons;
    return b;
}

/* ---- symbols (build/gen/debug_syms.txt) -------------------------------------- */

struct sym { uint16_t addr, size; char name[32]; };
static struct sym *syms; static int nsyms;
static uint8_t page1_var[0x100];    /* page 1 bytes that are variables, not stack */
struct wait_loop { uint8_t bank; uint16_t start, end; };
static struct wait_loop waits[32]; static int nwaits;
struct rtn { unsigned long key; char name[40]; };        /* key: bank << 16 | address */
static struct rtn *rtns; static int nrtns;

static void load_syms(const char *exe)
{
    char path[512], line[128], *slash;
    FILE *f;
    strncpy(path, exe, sizeof path - 40);
    path[sizeof path - 40] = 0;
    slash = strrchr(path, '\\');
    if (!slash) slash = strrchr(path, '/');
    strcpy(slash ? slash + 1 : path, "../gen/debug_syms.txt");
    f = fopen(path, "r");
    if (!f) f = fopen("debug_syms.txt", "r");
    if (!f) { printf("warning: no debug_syms.txt (run tools/xlat/gen_c.py); no names or wait loops\n"); return; }
    syms = malloc(4096 * sizeof *syms);
    rtns = malloc(4096 * sizeof *rtns);
    while (fgets(line, sizeof line, f)) {
        unsigned a, s, b;
        char name[64];
        if (sscanf(line, "ram %x %u %63s", &a, &s, name) == 3 && nsyms < 4096) {
            struct sym *y = &syms[nsyms++];
            y->addr = (uint16_t) a; y->size = (uint16_t) (s ? s : 1);
            strncpy(y->name, name, sizeof y->name - 1);
            y->name[sizeof y->name - 1] = 0;
        } else if (sscanf(line, "wait %u %x %x", &b, &a, &s) == 3 && nwaits < 32) {
            waits[nwaits].bank = (uint8_t) b;
            waits[nwaits].start = (uint16_t) a;
            waits[nwaits++].end = (uint16_t) s;
        } else if (sscanf(line, "rtn %u %x %63s", &b, &a, name) == 3 && nrtns < 4096) {
            rtns[nrtns].key = ((unsigned long) b << 16) | a;       /* the file is sorted */
            strncpy(rtns[nrtns].name, name, sizeof rtns[nrtns].name - 1);
            rtns[nrtns++].name[sizeof rtns[nrtns].name - 1] = 0;
        }
    }
    fclose(f);
    {
        int i;
        unsigned a;
        for (i = 0; i < nsyms; i++)
            for (a = syms[i].addr; a < (unsigned) syms[i].addr + syms[i].size; a++)
                if (a >= 0x100 && a < 0x200)
                    page1_var[a - 0x100] = 1;
    }
}

/* Names for a RAM/WRAM address: every variable that covers it ("Name" or
   "Name+3"), joined with '/' (RAM is reused between game modes). */
static const char *sym_name(unsigned a)
{
    static char buf[160];
    int i;
    buf[0] = 0;
    for (i = 0; i < nsyms; i++) {
        char one[48];
        if (a < syms[i].addr || a >= (unsigned) syms[i].addr + syms[i].size)
            continue;
        if (a == syms[i].addr) strcpy(one, syms[i].name);
        else sprintf(one, "%s+%u", syms[i].name, a - syms[i].addr);
        if (strlen(buf) + strlen(one) + 2 >= sizeof buf)
            break;
        if (buf[0]) strcat(buf, "/");
        strcat(buf, one);
    }
    if (!buf[0] && a >= 0x100 && a < 0x200)
        return "(stack)";
    return buf;
}

static const char *rtn_name(int bank, unsigned addr)
{
    static char buf[48];
    unsigned long key = ((unsigned long) bank << 16) | addr;
    int lo = 0, hi = nrtns - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (rtns[mid].key == key) return rtns[mid].name;
        if (rtns[mid].key < key) lo = mid + 1; else hi = mid - 1;
    }
    sprintf(buf, "%02d:%04X", bank, addr);
    return buf;
}

static const struct wait_loop *wait_at(uint16_t pc)
{
    int i;
    for (i = 0; i < nwaits; i++)
        if (pc >= waits[i].start && pc < waits[i].end)
            return &waits[i];
    return NULL;
}

/* ---- the reference ---------------------------------------------------------- */

static struct agnes *ref;
static unsigned long c_nmis, ref_nmis, ref_irqs, lag_frames, lag_resyncs, compared, diff_frames, total_diffs;
static unsigned long view_from, view_frames, view_bad, view_pixels, view_lagged, view_edge_pixels;  /* -V */
static int mx_check;                                                /* -X */
static int cga_check;                                               /* -C */
static unsigned long cga_frames, cga_bad, cga_pixels, cga_mem_bad, cga_self_frames, cga_self_bad;
static unsigned long mx_frames, mx_bad, mx_pixels, mx_tiles_total, mx_rebases;
static unsigned long mx_behind_seen, mx_behind_frames[8], mx_behind_nframes;  /* frames with sprites behind */
static unsigned long mx_skip_seed, mx_skipped;          /* -Y: see mx_skip_frame */
static unsigned long ref_instructions;

static void finish(int code)
{
    FILE *f;
    printf("frames %lu: %lu compared, %lu lag frames in the reference (%lu resyncs after them), "
           "%lu with differences (%lu bytes)\n",
           frames, compared, lag_frames, lag_resyncs, diff_frames, total_diffs);
    printf("NMIs: translated %lu, reference %lu; reference IRQs %lu\n", c_nmis, ref_nmis, ref_irqs);
    if (cga_check)
        printf("CGA: %lu compared with nesref, %lu differ (%lu pixels); card memory wrong on %lu lines; "
               "strip composed whole in %lu frames, %lu lines composed whole, %lu cells, "
               "%lu bytes written (%lu a frame), %lu tiles decoded; "
               "drawn lines wrong in %lu frames (%lu lines)\n",
               cga_frames, cga_bad, cga_pixels, cga_mem_bad, cga_bgframes, cga_bglines, cga_cells, cga_bytes,
               cga_frames ? cga_bytes / cga_frames : 0, cga_misses, cga_self_frames, cga_self_bad);
    if (mx_check)
        printf("Mode X: %lu compared with nesref, %lu differ (%lu pixels); %lu tiles drawn (%lu a frame), "
               "%lu pages redrawn whole\n", mx_frames, mx_bad, mx_pixels, mx_tiles_total,
               mx_frames ? mx_tiles_total / mx_frames : 0, mx_rebases);
    if (mx_check)
        printf("status bar redrawn whole: %lu first, %lu its rows written, %lu its scroll changed, %lu band changed\n",
               mx_status_full[0], mx_status_full[1], mx_status_full[2], mx_status_full[3]);
    if (mx_skip_seed)
        printf("frames not drawn (-Y): %lu%c", mx_skipped, 10);
    if (mx_check)
        printf("sprites left on the page as drawn: %lu\n", mx_sprites_kept);
    if (mx_behind_nframes) {
        unsigned long k;
        printf("sprites behind the background in %lu frames:", mx_behind_nframes);
        for (k = 0; k < mx_behind_nframes && k < 8; k++)
            printf(" %lu", mx_behind_frames[k]);
        printf("\n");
    }
    if (view_from)
        printf("pictures: %lu compared, %lu differ (%lu pixels in all), %lu skipped after lag; "
               "%lu pixels differ on split lines\n",
               view_frames, view_bad, view_pixels, view_lagged, view_edge_pixels);
    f = fopen("ram.bin", "wb");
    if (f) { fwrite(RAM, 1, sizeof RAM, f); fwrite(WRAM, 1, sizeof WRAM, f); fclose(f); }
    f = fopen("ref_ram.bin", "wb");
    if (f) { fwrite(ref_ram(ref), 1, 0x800, f); fwrite(ref_wram(ref), 1, 0x2000, f); fclose(f); }
    fflush(stdout);
    exit(code);
}

/* One reference instruction; counts interrupts, logs traced writes. */
static int ref_tick(void)
{
    int nf = 0, pend = ref_pending(ref);
    uint16_t pc = ref_pc(ref);
    uint8_t before = 0;
    if (pend == 1) ref_nmis++;
    if (pend == 2) ref_irqs++;
    if (trace_to && frames >= trace_from && frames <= trace_to)
        before = trace_addr < 0x800 ? ref_ram(ref)[trace_addr] : ref_wram(ref)[trace_addr - 0x6000];
    if (!ref_step(ref, &nf)) {
        printf("frame %lu: reference stopped at $%04X (bad opcode)\n", frames, ref_pc(ref));
        finish(3);
    }
    ref_instructions++;
    if (trace_to && frames >= trace_from && frames <= trace_to) {
        uint8_t after = trace_addr < 0x800 ? ref_ram(ref)[trace_addr] : ref_wram(ref)[trace_addr - 0x6000];
        if (after != before)
            printf("  ref frame %lu: $%04X %s %02X -> %02X by $%04X%s\n", frames, trace_addr,
                   sym_name(trace_addr), before, after, pc, pend ? " (interrupt entry)" : "");
    }
    return nf;
}

/* ---- comparison ----------------------------------------------------------------- */

struct diff { const char *what; unsigned addr; uint8_t c, r; };
static struct diff diffs[0x3000];
static int ndiffs;
static int after_lag;               /* a lag frame since the last comparison */
static int lag_since_compare;       /* the same, for the picture comparison (-V) */


static void add(const char *what, unsigned a, unsigned c, unsigned r)
{
    if (ndiffs < (int) (sizeof diffs / sizeof *diffs)) {
        diffs[ndiffs].what = what;
        diffs[ndiffs].addr = a;
        diffs[ndiffs].c = (uint8_t) c;
        diffs[ndiffs].r = (uint8_t) r;
    }
    ndiffs++;
}

static void resync(void)
{
    int i;
    memcpy(RAM, ref_ram(ref), sizeof RAM);
    memcpy(WRAM, ref_wram(ref), sizeof WRAM);
    A = ref_reg(ref, 0); X = ref_reg(ref, 1); Y = ref_reg(ref, 2); S = ref_reg(ref, 3);
    for (i = 0; i < 8; i++) {
        mapper_write(0x8000, (uint8_t) ((ref_mmc3(ref, 8) & 0xC0) | i));
        mapper_write(0x8001, ref_mmc3(ref, i));
    }
    mapper_write(0x8000, ref_mmc3(ref, 8));
    mapper_write(0xA000, (uint8_t) ref_mirror(ref));
    memcpy(hw_vram, ref_vram(ref), sizeof hw_vram);
    memcpy(hw_palette, ref_palette(ref), sizeof hw_palette);
    hw_ppu_ctrl = (uint8_t) ((hw_ppu_ctrl & 0x7F) | (ref_nmi_enabled(ref) ? 0x80 : 0));
}

/* Collect the differences between the two machines into diffs[].
   with_a: compare A too (not at wait loops, where A only holds the polled
   value: a RAM byte compared anyway, or $2002 with open-bus low bits). */
static int collect_diffs(int with_a)
{
    uint8_t *rr = ref_ram(ref), *rw = ref_wram(ref), *rv = ref_vram(ref), *rp = ref_palette(ref);
    uint8_t rs = ref_reg(ref, 3);
    /* free stack below this is ignored, except the variables kept low in
       page 1 (Update_Select, Raster_Effect, Debug_Flag) */
    unsigned a, stack_top = 0x100 + (S > rs ? S : rs);

    ndiffs = 0;
    if (with_a && A != ref_reg(ref, 0)) add("A", 0, A, ref_reg(ref, 0));
    if (X != ref_reg(ref, 1)) add("X", 0, X, ref_reg(ref, 1));
    if (Y != ref_reg(ref, 2)) add("Y", 0, Y, ref_reg(ref, 2));
    if (S != rs) add("S", 0, S, rs);
    if ((mmc3_reg[6] & 31) != (ref_mmc3(ref, 6) & 31)) add("R6", 0x8000, mmc3_reg[6], ref_mmc3(ref, 6));
    if ((mmc3_reg[7] & 31) != (ref_mmc3(ref, 7) & 31)) add("R7", 0xA000, mmc3_reg[7], ref_mmc3(ref, 7));
    if ((mmc3_cmd & 0x40) != (ref_mmc3(ref, 8) & 0x40)) add("mode", 0x8000, mmc3_cmd, ref_mmc3(ref, 8));
    if (!(hw_ppu_ctrl & 0x80) != !ref_nmi_enabled(ref)) add("NMI", 0x2000, hw_ppu_ctrl >> 7, ref_nmi_enabled(ref));
    /* Raster_State ($0378) is not compared: only the MMC3 IRQ handlers use
       it (the raster splits of the 32-pixel partition and the bonus games;
       the NMI resets it), and the translated game runs no IRQ: the DOS
       renderer does the splits itself. It is the IRQ's only RAM effect. */
    for (a = 0; a < 0x800; a++)
        if (RAM[a] != rr[a] && !(a >= 0x100 && a <= stack_top && !page1_var[a - 0x100]) && a != 0x378)
            add("RAM", a, RAM[a], rr[a]);
    for (a = 0; a < 0x2000; a++)
        if (WRAM[a] != rw[a])
            add("WRAM", 0x6000 + a, WRAM[a], rw[a]);
    /* PPU memory, as written through $2006/$2007 (shown at its first
       nametable address for the current mirroring) */
    if (mmc3_mirror != ref_mirror(ref)) add("mirror", 0xA000, mmc3_mirror, ref_mirror(ref));
    for (a = 0; a < 0x800; a++)
        if (hw_vram[a] != rv[a])
            add("VRAM", 0x2000 + (mmc3_mirror && a >= 0x400 ? a + 0x400 : a), hw_vram[a], rv[a]);
    for (a = 0; a < 32; a++)
        if (hw_palette[a] != rp[a])
            add("pal", 0x3F00 + a, hw_palette[a], rp[a]);
    return ndiffs;
}

static void print_diffs(int max)
{
    int i;
    for (i = 0; i < ndiffs && i < max; i++)
        printf("  %-6s $%04X %-26s C %02X  ref %02X\n", diffs[i].what, diffs[i].addr,
               diffs[i].what[0] == 'R' || diffs[i].what[0] == 'W' ? sym_name(diffs[i].addr) : "",
               diffs[i].c, diffs[i].r);
    if (ndiffs > max)
        printf("  ... %d in all\n", ndiffs);
}

static void compare(uint16_t pc)
{
    int i;

    compared++;
    for (i = 0; i < nwatch; i++) {
        unsigned w = watch_addr[i];
        int c = w < 0x800 ? RAM[w] : WRAM[w - 0x6000];
        int r = w < 0x800 ? ref_ram(ref)[w] : ref_wram(ref)[w - 0x6000];
        if (c != watch_c[i] || r != watch_ref[i]) {
            printf("frame %lu: $%04X %s = C %02X, ref %02X%s\n", frames, w, sym_name(w), c, r,
                   c != r ? "  <-- differ" : "");
            watch_c[i] = c; watch_ref[i] = r;
        }
    }
    collect_diffs(0);

    if (after_lag) {
        /* Expected: the original's light NMIs ran during the long pass
           (sound engine, video updates; Clear_RAM_thru_ZeroPage may wipe part
           of their work). Summarise, take over the reference state, carry
           on. A different stack depth is not a lag effect: both are at the
           end of the same pass, so it is reported as a real difference. */
        after_lag = 0;
        if (!ndiffs)
            return;
        for (i = 0; i < ndiffs; i++)
            if (!strcmp(diffs[i].what, "S")) {
                printf("frame %lu (wait $%04X): %d differences after lag, including the stack depth\n",
                       frames, pc, ndiffs);
                print_diffs(32);
                diff_frames++;
                total_diffs += ndiffs;
                finish(1);
            }
        lag_resyncs++;
        printf("frame %lu: %d differences after the lag frame (resynced):", frames, ndiffs);
        for (i = 0; i < ndiffs && i < 48; i++) {
            const char *nm = diffs[i].what[0] == 'R' && diffs[i].what[1] == 'A' ? sym_name(diffs[i].addr) : "";
            if (*nm) printf(" %s", nm); else printf(" %s $%04X", diffs[i].what, diffs[i].addr);
        }
        printf("%s\n", ndiffs > 8 ? " ..." : "");
        resync();
        return;
    }
    if (!ndiffs)
        return;

    printf("frame %lu (wait $%04X): %d differences\n", frames, pc, ndiffs);
    print_diffs(32);
    diff_frames++;
    total_diffs += ndiffs;
    if (!opt_resync || diff_frames >= (unsigned long) max_diff_frames)
        finish(1);
    resync();
}

/* ---- routine-entry checks (-e) ----------------------------------------------------- */

static unsigned long entry_frame;   /* compare at every routine entry during this frame */
static unsigned long entries_checked;
static int vblank_pending;          /* the reference reached vblank during entry checks */
static int ref_at_entry;            /* the reference is at the entry last matched */
static unsigned long entry_log[16]; static unsigned entry_pos;

static int ref_bank_at(uint16_t addr)
{
    return addr >= 0x8000 ? ref_bank(ref, (addr - 0x8000) >> 13) : -1;
}

/* Called at each routine entry in the translated code: run the reference
   to the same routine (same address, same bank mapped) and compare. The
   first entry with a difference brackets the code that went wrong: it ran
   between the previous entry and this one. */
static void entry_check(uint8_t bank, uint16_t addr)
{
    unsigned long n = 0;
    unsigned nmi_vec = ROM(0xFFFA) | (ROM(0xFFFB) << 8);
    unsigned i;

    if (frame_in_irq)                   /* the reference runs its IRQ mid-frame, not here */
        return;
    entry_log[entry_pos++ & 15] = ((unsigned long) bank << 16) | addr;
    if (addr == nmi_vec) {
        ref_at_entry = 0;
        /* The reference takes its NMI and runs the handler's first
           instruction in one step, so this entry is not compared. */
        while (ref_pending(ref) != 1)
            if (ref_tick() || ++n > 200000) goto lost;
        if (ref_tick()) goto lost;
        return;
    }
    /* still at the entry matched last time: move on from it first */
    if (ref_at_entry && ref_tick()) goto lost;
    ref_at_entry = 0;
    while (!(ref_pc(ref) == addr && ref_bank_at(addr) == bank))
        if (ref_tick() || ++n > 200000) goto lost;
    ref_at_entry = 1;
    entries_checked++;
    if (!collect_diffs(1))
        return;
    printf("frame %lu: first difference at the entry to %s (bank %d $%04X), routine entry %lu of the frame\n",
           frames, rtn_name(bank, addr), bank, addr, entries_checked);
    printf("  routine entries before it, oldest first:\n");
    for (i = entry_pos > 16 ? entry_pos - 16 : 0; i + 1 < entry_pos; i++)
        printf("    %s\n", rtn_name((int) (entry_log[i & 15] >> 16), (unsigned) entry_log[i & 15] & 0xFFFF));
    print_diffs(32);
    finish(1);

lost:
    if (n > 200000)
        printf("frame %lu: the reference did not reach %s (bank %d $%04X); entry checks stopped\n",
               frames, rtn_name(bank, addr), bank, addr);
    else {
        printf("frame %lu: the reference reached vblank before %s (bank %d $%04X); entry checks stopped\n",
               frames, rtn_name(bank, addr), bank, addr);
        vblank_pending = 1;
    }
    printf("  the translated code's routine entries before it, oldest first:\n");
    for (i = entry_pos > 16 ? entry_pos - 16 : 0; i + 1 < entry_pos; i++)
        printf("    %s\n", rtn_name((int) (entry_log[i & 15] >> 16), (unsigned) entry_log[i & 15] & 0xFFFF));
    printf("  the reference is at $%04X\n", ref_pc(ref));
    enter_hook = NULL;
}

/* Run the reference to the vblank that matches the translated game's
   wait at pc, and compare there. */
static void sync_reference(uint16_t pc)
{
    const struct wait_loop *want = wait_at(pc), *at;
    unsigned long skipped = 0;
    uint16_t rpc;

    for (;;) {
        if (vblank_pending)
            vblank_pending = 0;
        else
            while (!ref_tick())
                ;
        rpc = ref_pc(ref);
        at = wait_at(rpc);
        if (at && want && at->start == want->start) {
            compare(pc);
            return;
        }
        if (at) {
            printf("frame %lu: control flow differs: translated code waits at $%04X, reference at $%04X\n",
                   frames, pc, rpc);
            finish(1);
        }
        if (ref_nmi_enabled(ref)) {
            /* NMI on, reference busy: the original lags. Its NMI now is a
               light one (video and sound only: VBlank_TickEn is clear while
               the frame's work runs), and the work goes on into the next
               frame. The translated game never lags, so it waits here while
               the reference finishes the same pass of the game loop. */
            if (++lag_frames <= 20)
                printf("frame %lu: lag frame, reference busy at $%04X\n", frames, rpc);
            after_lag = 1;
            lag_since_compare = 1;
            if (++skipped > 600) {
                printf("frame %lu: reference busy for 600 vblanks (now at $%04X)\n", frames, rpc);
                finish(1);
            }
            continue;
        }
        if (++skipped > 600) {
            printf("frame %lu: reference did not reach the wait at $%04X in 600 vblanks (now at $%04X)\n",
                   frames, pc, rpc);
            finish(1);
        }
    }
}

/* Set a RAM byte in both machines (only at a comparison point, where they
   are the same) */
static void poke(unsigned a, uint8_t v)
{
    RAM[a] = v;
    ref_ram(ref)[a] = v;
}

/* -W: the game's own debug menu (Title_State 7, unused in the released
   game) picks the world and starts with a full inventory and debug mode
   (no timer; Select changes suit in levels). Lives are kept topped up so a
   game over never sends the run back to World 1. */
static void world_select(void)
{
    if (frames == 1100) {
        if (RAM[0xDE] != 3) {                   /* Title_State: 1P/2P menu */
            printf("frame %lu: not in the 1P/2P menu (Title_State %02X), cannot select a world\n",
                   frames, RAM[0xDE]);
            finish(2);
        }
        poke(0xDE, 7);                          /* Title_State = debug menu */
        poke(0x3C8, (uint8_t) (start_world - 1)); /* World_Num_Debug */
        printf("frame %lu: debug menu, World %d\n", frames, start_world);
    }
    if (enter_level && frames == MAP_POKE_FRAME) {
        /* -M: put Mario on a level of the map and let A enter it. The
           A button checks the cached tile under Mario (World_Map_Tile);
           Map_PrepareLevel then finds the level from his position, in
           the world's ByRowType/ByScrCol tables. */
        if (RAM[0x729] != 0x0D) {               /* Map_Operation: idle on the map */
            printf("frame %lu: the map is not idle (Map_Operation %02X)\n", frames, RAM[0x729]);
            finish(2);
        }
        poke(0x75, map_y);                      /* World_Map_Y (Mario) */
        poke(0x79, map_x);                      /* World_Map_X */
        poke(0x77, map_xhi);                    /* World_Map_XHi */
        poke(0xE5, map_tile);                   /* World_Map_Tile: an enterable tile */
        printf("frame %lu: Mario put at map row $%02X, column $%02X, screen %d\n", frames, map_y, map_x, map_xhi);
    }
    if (frames > world_input_from && RAM[0x736] < 3)
        poke(0x736, 9);                         /* Player_Lives (Mario) */
}

/* -V F[,N]: from frame F, draw each frame with the reference renderer
   (nesref.c, from the stub's PPU memory and the bands frame.c recorded)
   and compare it with agnes's picture of the same frame; save the first N
   differing pairs (fFRAME_c.idx, fFRAME_ref.idx: 256x240 NES colour
   indices; tools/frame2png.py makes PNGs). */
static int view_save = 4, view_have;
static unsigned long shot_frame[8]; static int nshots;     /* -S */
/* -X (with -V): draw each frame with the Mode X renderer (mx.c) into the
   simulated VGA and compare its picture with nesref's (no sprite limit) */
static uint8_t mx_img[256 * 240], nr_img[256 * 240];

static void save_idx(const char *name, const uint8_t *img);

/* -Y SEED: frames not drawn, as the DOS program's frame skipping does when
   the PC is slow: about 2 in 5 at random, at most 3 in a row; only the
   frames drawn are compared */
static int mx_skip_frame(void)
{
    static int run;
    if (!mx_skip_seed)
        return 0;
    mx_skip_seed = mx_skip_seed * 1103515245ul + 12345;
    if (run < 3 && ((mx_skip_seed >> 16) % 5) < 2) {
        run++;
        mx_skipped++;
        return 1;
    }
    run = 0;
    return 0;
}

/* -C: the CGA renderer, its NES colours against nesref's lines; and the
   card's memory against the renderer's copy of it */
static void cga_compare(void)
{
    int x, y, n = 0, x0 = 256, x1 = -1, y0 = 240, y1 = -1;
    static int started;
    if (!started) {
        cga_reset();
        started = 1;
    }
    if (mx_skip_frame())
        return;
    cga_frame();
    {
        int bad = cga_check_frame();
        if (bad && ++cga_self_frames <= 10)
            printf("frame %lu: CGA lines drawn differ from the lines composed whole on %d lines\n", frames, bad);
        cga_self_bad += (unsigned long) bad;
    }
    nesref_render(nr_img, 0);
    cga_frames++;
    for (y = 0; y < CGA_LINES; y++) {
        const uint8_t *ref_line = nr_img + cga_nes_line[y] * 256;
        const uint8_t *line = cga_line(y);
        unsigned a = (unsigned) (y & 1) * 0x2000 + (unsigned) (y >> 1) * 80 + CGA_X0;
        if (memcmp(cgasim_mem + a, line, CGA_W))
            cga_mem_bad++;
        for (x = 0; x < 256; x++)
            if (cga_nes[y][x] != ref_line[x]) {
                n++;
                if (x < x0) x0 = x;
                if (x > x1) x1 = x;
                if (y < y0) y0 = y;
                if (y > y1) y1 = y;
            }
    }
    if (!n)
        return;
    if (++cga_bad <= 10)
        printf("frame %lu: CGA picture differs from nesref in %d pixels, x %d-%d, picture lines %d-%d\n",
               frames, n, x0, x1, y0, y1);
    cga_pixels += n;
    if (cga_bad <= 4) {                 /* the two pictures, 200 lines each (then black) */
        static uint8_t a[256 * 240], b[256 * 240];
        char name[32];
        memset(a, 0x0F, sizeof a);
        memset(b, 0x0F, sizeof b);
        for (y = 0; y < CGA_LINES; y++) {
            memcpy(a + y * 256, cga_nes[y], 256);
            memcpy(b + y * 256, nr_img + cga_nes_line[y] * 256, 256);
        }
        sprintf(name, "f%05lu_cga.idx", frames);
        save_idx(name, a);
        sprintf(name, "f%05lu_nr.idx", frames);
        save_idx(name, b);
    }
}

static void mx_compare(void)
{
    int i, n = 0, x0 = 256, x1 = -1, y0 = 240, y1 = -1;
    if (mx_skip_frame())
        return;
    {
        /* as the DOS program does: draw into the back page, show it */
        static int pg;
        struct mx_view view;
        mx_frame(pg, &view);
        vgasim_picture(view.start, view.pan, view.split, mx_img);
        mx_tiles_total += mx_tiles_drawn;
        mx_rebases += mx_rebased;
        if (mx_behind_runs != mx_behind_seen) {     /* frames with sprites behind the background */
            mx_behind_seen = mx_behind_runs;
            if (mx_behind_nframes < 8)
                mx_behind_frames[mx_behind_nframes] = frames;
            mx_behind_nframes++;
        }
        pg ^= 1;
    }
    nesref_render(nr_img, 0);
    mx_frames++;
    for (i = 0; i < 256 * 240; i++)
        if (mx_img[i] != nr_img[i]) {
            int x = i & 255, y = i >> 8;
            n++;
            if (x < x0) x0 = x;
            if (x > x1) x1 = x;
            if (y < y0) y0 = y;
            if (y > y1) y1 = y;
        }
    if (!n)
        return;
    if (++mx_bad <= 10)
        printf("frame %lu: Mode X picture differs from nesref in %d pixels, x %d-%d, y %d-%d\n",
               frames, n, x0, x1, y0, y1);
    mx_pixels += n;
    if (mx_bad <= 3) {
        char name[32];
        for (i = 0; i < frame_nbands; i++)
            printf("  band %d: from line %d, v %04X, x %d, ctrl %02X, mask %02X, keep_y %d, banks %02X %02X\n",
                   i, frame_bands[i].y0, frame_bands[i].v, frame_bands[i].x, frame_bands[i].ctrl,
                   frame_bands[i].mask, frame_bands[i].keep_y, frame_bands[i].chr[0], frame_bands[i].chr[1]);
        sprintf(name, "f%05lu_mx.idx", frames);
        save_idx(name, mx_img);
        sprintf(name, "f%05lu_nr.idx", frames);
        save_idx(name, nr_img);
    }
}
static uint8_t view_img[256 * 240];
static struct band view_bands[FRAME_MAX_BANDS];     /* the bands view_img was drawn from */
static int view_nbands;
static uint8_t view_edge[240];          /* lines at an IRQ split (counted apart) */

static void save_idx(const char *name, const uint8_t *img)
{
    FILE *f = fopen(name, "wb");
    if (f) {
        fwrite(img, 1, 256 * 240, f);
        fclose(f);
    }
}

static void view_compare(void)
{
    const uint8_t *r = ref_screen(ref);
    int i, n = 0, x0 = 256, x1 = -1, y0 = 240, y1 = -1;
    view_have = 0;
    if (lag_since_compare) {            /* agnes drew frames the C game did not */
        lag_since_compare = 0;
        view_lagged++;
        return;
    }
    view_frames++;
    {
        /* The line before each IRQ split and the split line itself depend
           on sub-line timing (IRQ latency, the handler blanking the screen
           for a moment, the PPU's two-tile prefetch): counted apart. */
        int b;
        memset(view_edge, 0, sizeof view_edge);
        for (b = 1; b < view_nbands; b++) {
            if (view_bands[b].y0 >= 1 && view_bands[b].y0 <= 240) view_edge[view_bands[b].y0 - 1] = 1;
            if (view_bands[b].y0 < 240) view_edge[view_bands[b].y0] = 1;
        }
    }
    for (i = 0; i < 256 * 240; i++)
        /* agnes paints the clipped left 8 pixels with its index 63 (black);
           a real PPU shows the backdrop colour there, as nesref does */
        if ((view_img[i] & 0x3F) != (r[i] & 0x3F) && !((i & 255) < 8 && (r[i] & 0x3F) == 0x3F)) {
            int x = i & 255, y = i >> 8;
            if (view_edge[y]) {
                view_edge_pixels++;
                continue;
            }
            n++;
            if (x < x0) x0 = x;
            if (x > x1) x1 = x;
            if (y < y0) y0 = y;
            if (y > y1) y1 = y;
        }
    if (!n)
        return;
    view_bad++;
    view_pixels += n;
    {
        /* one line per change of the differing region (not per frame) */
        static long last = -1;
        static int printed;
        long sig = ((long) x0 << 24) ^ ((long) x1 << 16) ^ ((long) y0 << 8) ^ y1 ^ ((long) (n > 50) << 30);
        if (sig != last && printed < 60) {
            printf("frame %lu: picture differs in %d pixels, x %d-%d, y %d-%d\n", frames - 1, n, x0, x1, y0, y1);
            printed++;
            last = sig;
        }
    }
    if (view_bad <= (unsigned long) view_save) {
        char name[32];
        for (i = 0; i < view_nbands; i++)
            printf("  band %d: from line %d, v %04X, x %d, ctrl %02X, mask %02X, CHR mode %d, banks %02X %02X %02X %02X %02X %02X\n",
                   i, view_bands[i].y0, view_bands[i].v, view_bands[i].x, view_bands[i].ctrl, view_bands[i].mask,
                   view_bands[i].chr_mode, view_bands[i].chr[0], view_bands[i].chr[1], view_bands[i].chr[2],
                   view_bands[i].chr[3], view_bands[i].chr[4], view_bands[i].chr[5]);
        sprintf(name, "f%05lu_c.idx", frames - 1);
        save_idx(name, view_img);
        sprintf(name, "f%05lu_ref.idx", frames - 1);
        save_idx(name, r);
    }
}

/* -B FILE: a 32-bit mask per frame of the banks whose routines the
   translated code entered (for planning code banking in 16-bit DOS) */
static FILE *bank_file;
static uint32_t bank_mask;
static FILE *chr_file;                  /* -H FILE */
extern unsigned char chr_trace[32];     /* (chr_pc.c) */

static void bank_record(uint8_t bank, uint16_t addr)
{
    (void) addr;
    bank_mask |= (uint32_t) 1 << bank;
}

void platform_wait(uint16_t pc)
{
    int i;
    frames++;
    if (bank_file) {
        fwrite(&bank_mask, 4, 1, bank_file);
        bank_mask = 0;
    }
    if (chr_file) {
        fwrite(chr_trace, 32, 1, chr_file);
        memset(chr_trace, 0, 32);
    }
    if (frames >= frame_limit)
        finish(diff_frames ? 1 : 0);
    hw_buttons = buttons_at(frames);
    hw_ppu_status |= 0x80;
    if (enter_hook == entry_check) {
        printf("frame %lu: no difference at %lu routine entries\n", frames, entries_checked);
        enter_hook = NULL;
    }
    sync_reference(pc);
    if (view_have)
        view_compare();
    if (start_world)
        world_select();
    /* input for this frame's NMI and the next frame's code */
    ref_set_buttons(ref, buttons_at(frames));
    if (entry_frame && frames + 1 == entry_frame) {
        entries_checked = 0;
        enter_hook = entry_check;
    }
    /* The NMI pushes the address it interrupted: use the reference's, which
       may be any instruction of the wait loop (RTI does not use it) */
    cpu_set_interrupted_pc(wait_at(ref_pc(ref)) == wait_at(pc) ? ref_pc(ref) : pc);
    if (hw_ppu_ctrl & 0x80) {
        c_nmis++;
        cpu_nmi();
    }
    frame_after_nmi();
    if (view_from && frames >= view_from) {
        nesref_render(view_img, 1);     /* the picture of the coming frame */
        memcpy(view_bands, frame_bands, sizeof view_bands);
        view_nbands = frame_nbands;
        if (mx_check)
            mx_compare();
        else if (cga_check)
            cga_compare();
        for (i = 0; i < nshots; i++)
            if (shot_frame[i] == frames) {
                char name[32];
                sprintf(name, "shot%05lu.idx", frames);
                save_idx(name, view_img);
            }
        view_have = 1;
    }
}

/* ---- main -------------------------------------------------------------------------- */

int main(int argc, char **argv)
{
    FILE *f;
    long size;
    unsigned char *rom;
    int i;

    if (argc < 3) {
        printf("usage: lockstep ROM FRAMES [-r] [-n N] [-w ADDR,..] [-t ADDR,F1,F2] [from-to:buttons ...]\n");
        return 2;
    }
    f = fopen(argv[1], "rb");
    if (!f) { printf("cannot open %s\n", argv[1]); return 2; }
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    rom = malloc(size);
    fread(rom, 1, size, f);
    fclose(f);
    ref = ref_make(rom, (unsigned long) size);
    if (!ref) { printf("agnes could not load %s\n", argv[1]); return 2; }
    load_syms(argv[0]);
    /* CHR ROM for the reference renderer: after the 16-byte iNES header and
       the PRG ROM (header byte 4: 16 KB units; byte 5: 8 KB CHR units) */
    if (size > 16 && 16 + rom[4] * 16384L + rom[5] * 8192L <= size)
    {
        nesref_set_chr(rom + 16 + rom[4] * 16384L, rom[5] * 8192L);
        chr_set_rom(rom + 16 + rom[4] * 16384L, rom[5] * 8192L);
    }

    frame_limit = strtoul(argv[2], NULL, 10);
    for (i = 3; i < argc; i++) {
        const char *c = strchr(argv[i], ':');
        if (!strcmp(argv[i], "-r")) opt_resync = 1;
        else if (!strcmp(argv[i], "-n") && i + 1 < argc) max_diff_frames = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-w") && i + 1 < argc) {
            char *w = argv[++i];
            while (*w && nwatch < 8) {
                watch_addr[nwatch] = (unsigned) strtoul(w, &w, 16);
                watch_c[nwatch] = watch_ref[nwatch] = -1;
                nwatch++;
                if (*w == ',') w++; else break;
            }
        } else if (!strcmp(argv[i], "-t") && i + 1 < argc) {
            if (sscanf(argv[++i], "%x,%lu,%lu", &trace_addr, &trace_from, &trace_to) != 3)
                trace_to = 0;
        } else if (!strcmp(argv[i], "-W") && i + 1 < argc) {
            start_world = atoi(argv[++i]);
            if (start_world < 1 || start_world > 8) { printf("-W: world 1 to 8\n"); return 2; }
        } else if (!strcmp(argv[i], "-M") && i + 1 < argc) {
            unsigned y, x, xhi, tile = 0x66;
            if (sscanf(argv[++i], "%x,%x,%x,%x", &y, &x, &xhi, &tile) < 3) { printf("-M: Y,X,XHI in hex\n"); return 2; }
            map_y = (uint8_t) y; map_x = (uint8_t) x; map_xhi = (uint8_t) xhi; map_tile = (uint8_t) tile;
            enter_level = 1;
            world_input_from = 1500;
        } else if (!strcmp(argv[i], "-z") && i + 1 < argc) {
            fuzz_seed = strtoul(argv[++i], NULL, 10);
        } else if (!strcmp(argv[i], "-V") && i + 1 < argc) {
            if (sscanf(argv[++i], "%lu,%d", &view_from, &view_save) < 1)
                view_from = 0;
        } else if (!strcmp(argv[i], "-S") && i + 1 < argc) {
            char *w = argv[++i];
            while (*w && nshots < 8) {
                shot_frame[nshots++] = strtoul(w, &w, 10);
                if (*w == ',') w++; else break;
            }
            if (!view_from || shot_frame[0] < view_from) view_from = shot_frame[0];
        } else if (!strcmp(argv[i], "-X")) {
            mx_check = 1;
        } else if (!strcmp(argv[i], "-C")) {
            cga_check = 1;
        } else if (!strcmp(argv[i], "-w")) {
            /* the DOS game's cheat menu places (src/dos/warps.c), from the
               ROM's data, as tools/warptab.py --list prints them */
            static const char *const kinds[] = {"PANEL", "FORT", "TOWER", "QUICKSAND", "PYRAMID", "PLANT", "HAND",
                                                "TANK", "NAVY", "AIRSHIP", "CASTLE", "TOAD", "SPADE"};
            int w, p;
            warps_init();
            for (w = 0; w < 8; w++) {
                printf("World %d: ", w + 1);
                for (p = warp_first[w]; p < warp_first[w + 1]; p++) {
                    printf("%s%s", p > warp_first[w] ? ", " : "", kinds[warp_places[p].kind]);
                    if (warp_places[p].num)
                        printf("%d", warp_places[p].num);
                }
                printf("\n");
            }
            printf("Warp Zone pipes: ");
            for (p = 0; p < 8; p++)
                printf("%s%02X,%02X,%X", p ? ", " : "", warp_pipes[p][0], warp_pipes[p][1], warp_pipes[p][2]);
            printf("\n");
            for (w = 0; w < 8; w++)
                for (p = warp_first[w]; p < warp_first[w + 1]; p++)
                    printf("W%d %02X %02X %d %d %d %d\n", w + 1, warp_places[p].y, warp_places[p].x,
                           warp_places[p].xhi, warp_places[p].kind, warp_places[p].num, warp_places[p].via);
            return 0;
        } else if (!strcmp(argv[i], "-Y") && i + 1 < argc) {
            mx_skip_seed = strtoul(argv[++i], NULL, 10);
        } else if (!strcmp(argv[i], "-O") && i + 1 < argc) {
            frame_irq_offset = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "-P") && i + 1 < argc) {
            frame_rearm_offset = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "-H") && i + 1 < argc) {
            chr_file = fopen(argv[++i], "wb");
        } else if (!strcmp(argv[i], "-B") && i + 1 < argc) {
            bank_file = fopen(argv[++i], "wb");
            enter_hook = bank_record;
        } else if (!strcmp(argv[i], "-e") && i + 1 < argc) {
            entry_frame = strtoul(argv[++i], NULL, 10);
        } else if (c && npresses < 32) {
            struct press *p = &presses[npresses];
            if (sscanf(argv[i], "%lu-%lu", &p->from, &p->to) != 2)
                continue;
            p->buttons = 0;
            for (c++; *c; c++) {
                const char *k = strchr("ABsSUDLR", *c);
                if (k) p->buttons |= (uint8_t) (1 << (k - "ABsSUDLR"));
            }
            npresses++;
        }
    }

    ref_set_buttons(ref, buttons_at(0));
    hw_buttons = buttons_at(0);
    /* power-on RAM is undefined: start from the reference's */
    memcpy(RAM, ref_ram(ref), sizeof RAM);
    memcpy(WRAM, ref_wram(ref), sizeof WRAM);
    mapper_reset();
    mapper_write(0xA000, (uint8_t) ref_mirror(ref));   /* power-on mirroring: from the ROM header */
    S = 0xFD;
    fI = 1;
    vector_reset();
    printf("reset routine returned\n");
    finish(2);
    return 2;
}
