/* PC smoke test for the translated SMB3 code: reset the CPU and run the
 * game for a number of frames with stub hardware (hw_stub.c), running the
 * NMI from platform_wait() once per frame, as the real NMI would.
 *
 * Usage: smb3pc [frames] [from-to:buttons ...]
 *   buttons: A B s (Select) S (Start) U D L R, held from frame 'from' to 'to'
 *   (from-to/P:buttons: held for the first third of every P frames, e.g.
 *   repeated jumps)
 *   e.g. smb3pc 2000 300-305:S 600-605:A 900-1400:R
 * SMB3_WATCH=04E2,04E8 prints the frames where these RAM bytes change.
 * SMB3_NOHIT=1 sets the game's unused no-hurt flag each frame (as the DOS
 * game's I key), to script runs deep into a level. SMB3_FLY=F,T,YHI,Y
 * carries Mario from frame F to T: running speed to the right at height
 * YHI:Y (hex), so the game moves him and scrolls after him (to reach a
 * level's end).
 * -p prints the frame number every 10 frames (to see where a run hangs).
 * -z SEED, -W N, -M Y,X,XHI[,TILE]: random input, start in World N, enter
 * the level at that map position, as in lockstep.c.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "cpu.h"
#include "apu.h"
#include "routines.h"
#include "hw_stub.h"
#include "frame.h"

struct press { unsigned long from, to, period; uint8_t buttons; };   /* period: see the usage */
static struct press presses[32];
static int npresses;
static unsigned long frames, frame_limit = 300, nmis;
static int progress;                /* -p: print the frame number every 10 frames */
static int nohit;                   /* SMB3_NOHIT */
static unsigned long fly_from, fly_to;  /* SMB3_FLY */
static uint8_t fly_yhi, fly_y;
static uint8_t max_pad_holding;
static uint16_t wait_pcs[16]; static unsigned long wait_counts[16]; static int nwait;
static uint16_t last_wait_pc; static unsigned long last_change_frame;
/* time per block of 100 frames, printed at the end (clock(): 55 ms ticks on
   DOS, so blocks rather than single frames) */
#define BLOCK 100
static clock_t block_start;
static unsigned long block_ms[200];

/* -z, -W, -M: random input and starting in a world or level, the same as in
   lockstep.c (keep the two in step), so a level run can be repeated here
   and in the DOS build and the final RAM compared. */
static unsigned long fuzz_seed;
static int start_world, enter_level;
static uint8_t map_y, map_x, map_xhi, map_tile = 0x66;
static unsigned long world_input_from = 1200;
#define MAP_POKE_FRAME 1400

static uint8_t buttons_at(unsigned long f)
{
    uint8_t b = 0;
    int i;
    if (start_world && f < world_input_from)
        return (uint8_t) ((f >= 1000 && f <= 1008) || (f >= 1150 && f <= 1158) ? 0x08 :
                          enter_level && f >= MAP_POKE_FRAME + 10 && f <= MAP_POKE_FRAME + 14 ? 0x01 : 0);
    if (fuzz_seed) {
        unsigned long h = (f / 12) * 2654435761ul ^ fuzz_seed * 40503ul;
        h ^= h >> 13; h *= 0x5bd1e995ul; h ^= h >> 15;
        b = (uint8_t) (h & 0xF3);
        if ((h >> 8 & 15) == 0) b |= (uint8_t) (h >> 12 & 0x0C);
    }
    for (i = 0; i < npresses; i++)
        if (f >= presses[i].from && f <= presses[i].to &&
            (!presses[i].period || (f - presses[i].from) % presses[i].period < presses[i].period / 3))
            b |= presses[i].buttons;
    return b;
}

static void world_select(void)
{
    if (frames == 1100 && RAM[0xDE] == 3) {     /* 1P/2P menu: to the debug menu */
        RAM[0xDE] = 7;
        RAM[0x3C8] = (uint8_t) (start_world - 1);
    }
    if (enter_level && frames == MAP_POKE_FRAME && RAM[0x729] == 0x0D) {
        RAM[0x75] = map_y; RAM[0x79] = map_x; RAM[0x77] = map_xhi; RAM[0xE5] = map_tile;
    }
    if (frames > world_input_from && RAM[0x736] < 3)
        RAM[0x736] = 9;
}

/* SMB3_APULOG=file: the game's APU writes, two bytes each (register $00-$17,
   value), and FF 00 after each frame's, to see what the sound engine does */
static FILE *apulog_file;
static void apulog_write(uint8_t reg, uint8_t val)
{
    fputc(reg, apulog_file);
    fputc(val, apulog_file);
}

#ifdef SMB3_CHECKS
/* SMB3_FIRSTSEEN=F (debug builds): list the routines first entered at or
   after frame F, with that frame (to find code a run reaches first) */
static unsigned long firstseen_from;
static unsigned long seen_key[2048];
static unsigned long seen_frame[2048];
static int nseen;

/* SMB3_ENTRYLOG=n: every routine entry of frame n (bank:addr/S A X Y),
   to set beside the assembly build's trace (gen_c.py --asm-trace) */
static unsigned long entrylog_frame, entrylog_count;
static void entrylog_hook(uint8_t bank, uint16_t addr)
{
    if (frames + 1 == entrylog_frame) {
        uint16_t h = 0;         /* RAM, the free stack left out (trace_frame) */
        unsigned i;
        for (i = 0; i < sizeof RAM; i++)
            h = (uint16_t) (((h << 1) | (h >> 15)) ^ (i >= 0x161 && i <= 0x100u + S ? 0 : RAM[i]));
        printf("E %02X:%04X/%02X %02X %02X %02X %04X\n", bank, addr, S, A, X, Y, h);
        if (++entrylog_count >= 50000) {    /* (a frame that never ends: stop, keeping the file) */
            printf("entry limit\n");
            exit(3);
        }
    }
}

static void firstseen_hook(uint8_t bank, uint16_t addr)
{
    unsigned long key = ((unsigned long) bank << 16) | addr;
    int i;
    for (i = 0; i < nseen; i++)
        if (seen_key[i] == key)
            return;
    if (nseen < 2048) {
        seen_key[nseen] = key;
        seen_frame[nseen++] = frames;
    }
}
#endif

#ifdef SMB3_PROFILE
/* Profiling builds: 6502 instructions executed, in the game loop, the NMI
   and the IRQ handler, the runtime's slower paths, and the routines that
   execute the most instructions (to prof.txt, from frame prof_from on) */
static unsigned long prof_from = 0, prof_nmi, prof_irq, prof_at_from, prof_rt_from[8];
static unsigned long *prof_ins_from, *prof_kind_from, *prof_addr_from, *prof_calls_from;
static int prof_cmp(const void *a, const void *b)
{
    unsigned long x = prof_ins[*(const unsigned *) a] - prof_ins_from[*(const unsigned *) a];
    unsigned long y = prof_ins[*(const unsigned *) b] - prof_ins_from[*(const unsigned *) b];
    return x < y ? 1 : x > y ? -1 : 0;
}
static void prof_mark(void)
{
    unsigned i;
    prof_ins_from = malloc(prof_count * sizeof *prof_ins_from);
    for (i = 0; i < prof_count; i++)
        prof_ins_from[i] = prof_ins[i];
    prof_at_from = prof_total;
    prof_nmi = prof_irq = 0;
    memcpy(prof_rt_from, prof_rt, sizeof prof_rt);
    prof_kind_from = malloc(prof_nkinds * sizeof *prof_kind_from);
    for (i = 0; i < prof_nkinds; i++)
        prof_kind_from[i] = prof_kind[i];
    prof_addr_from = malloc(prof_naddrs * sizeof *prof_addr_from);
    memcpy(prof_addr_from, prof_addr, prof_naddrs * sizeof *prof_addr_from);
    prof_calls_from = malloc(prof_count * sizeof *prof_calls_from);
    memcpy(prof_calls_from, prof_calls, prof_count * sizeof *prof_calls_from);
}
static int prof_kcmp(const void *a, const void *b)
{
    unsigned long x = prof_kind[*(const unsigned *) a] - prof_kind_from[*(const unsigned *) a];
    unsigned long y = prof_kind[*(const unsigned *) b] - prof_kind_from[*(const unsigned *) b];
    return x < y ? 1 : x > y ? -1 : 0;
}
static void prof_report(void)
{
    static const char *const rt[8] = { "rd (any address)", "wr (any address)", "call_dispatch", "hw_read",
                                       "hw_write", "rom_read", "get_p", "set_p" };
    unsigned *order = malloc(prof_count * sizeof *order), i;
    unsigned long n = frames > prof_from ? frames - prof_from : 1, total = prof_total - prof_at_from;
    FILE *f = fopen("prof.txt", "w");
    if (!f || !order)
        return;
    fprintf(f, "frames %lu (from %lu): 6502 instructions a frame %lu: game loop %lu, NMI %lu, IRQ %lu\n", n,
            prof_from, total / n, (total - prof_nmi - prof_irq) / n, prof_nmi / n, prof_irq / n);
    for (i = 0; i < 8; i++)
        fprintf(f, "  %-18s %8lu a frame\n", rt[i], (prof_rt[i] - prof_rt_from[i]) / n);
    {
        unsigned *ko = malloc(prof_nkinds * sizeof *ko);
        for (i = 0; i < prof_nkinds; i++)
            ko[i] = i;
        qsort(ko, prof_nkinds, sizeof *ko, prof_kcmp);
        fprintf(f, "instruction kinds a frame:\n");
        for (i = 0; i < 40 && i < prof_nkinds; i++)
            fprintf(f, "  %7lu %5.1f%%  %s\n", (prof_kind[ko[i]] - prof_kind_from[ko[i]]) / n,
                    100.0 * (prof_kind[ko[i]] - prof_kind_from[ko[i]]) / total, prof_kind_names[ko[i]]);
        free(ko);
    }
    for (i = 0; i < prof_count; i++)
        order[i] = i;
    qsort(order, prof_count, sizeof *order, prof_cmp);
    fprintf(f, "routines by instructions a frame (calls a frame):\n");
    for (i = 0; i < 80 && i < prof_count; i++) {
        unsigned k = order[i];
        unsigned long ins = prof_ins[k] - prof_ins_from[k];
        if (!ins)
            break;
        fprintf(f, "  %7lu %5.1f%%  %-40s %lu\n", ins / n, 100.0 * ins / total, prof_names[k], prof_calls[k] / n);
    }
    fclose(f);
    /* each instruction's count and each routine's calls, for tools/asmcost.py */
    f = fopen("profpc.txt", "w");
    if (!f)
        return;
    fprintf(f, "frames %lu\n", n);
    for (i = 0; i < prof_naddrs; i++)
        if (prof_addr[i] != prof_addr_from[i])
            fprintf(f, "A %06lX %lu\n", prof_addr_key[i], prof_addr[i] - prof_addr_from[i]);
    for (i = 0; i < prof_count; i++)
        if (prof_calls[i] != prof_calls_from[i])
            fprintf(f, "C %06lX %lu\n", prof_rkey[i], prof_calls[i] - prof_calls_from[i]);
    fclose(f);
}
#endif

static void report(void)
{
    unsigned long sum = 0, wsum = 0;
    unsigned i;
    FILE *f;
    for (i = 0; i < sizeof RAM; i++)        /* (the free stack as zero: trace_frame) */
        sum = sum * 31 + (i >= 0x161 && i <= 0x100u + S ? 0 : RAM[i]);
    for (i = 0; i < sizeof WRAM; i++)
        wsum = wsum * 31 + WRAM[i];
    {
        /* the PPU's state as the stub keeps it: memory, sprites, registers */
        unsigned long psum = 0;
        for (i = 0; i < sizeof hw_vram; i++)
            psum = psum * 31 + hw_vram[i];
        for (i = 0; i < sizeof hw_palette; i++)
            psum = psum * 31 + hw_palette[i];
        for (i = 0; i < sizeof hw_oam; i++)
            psum = psum * 31 + hw_oam[i];
        psum = ((psum * 31 + hw_ppu_ctrl) * 31 + hw_ppu_mask) * 31 + hw_t;
        psum = ((psum * 31 + hw_v) * 31 + hw_x) * 31 + hw_oam_addr;
        printf("frames %lu, NMIs %lu, PPU writes %lu, APU writes %lu, RAM hash %08lX\n",
               frames, nmis, hw_ppu_writes, hw_apu_writes, sum & 0xFFFFFFFFul);
        printf("WRAM hash %08lX, PPU hash %08lX\n", wsum & 0xFFFFFFFFul, psum & 0xFFFFFFFFul);
    }
    printf("banks: $A000 = %d, $C000 = %d; S = %02X\n", mmc3_reg[7] & 31, mmc3_reg[6] & 31, S);
    printf("pad reads %lu (%lu set bits), highest Pad_Holding seen %02X\n",
           hw_pad_reads, hw_pad_nonzero, max_pad_holding);
    for (i = 0; i < (unsigned) nwait; i++)
        printf("wait loop $%04X: %lu frames\n", wait_pcs[i], wait_counts[i]);
    printf("last wait loop $%04X since frame %lu\n", last_wait_pc, last_change_frame);
#ifdef SMB3_CHECKS
    for (i = 0; i < (unsigned) nseen; i++)
        if (firstseen_from && seen_frame[i] >= firstseen_from)
            printf("first entered in frame %lu: bank %lu $%04lX\n", seen_frame[i] + 1, seen_key[i] >> 16,
                   seen_key[i] & 0xFFFF);
#endif
    printf("ms per frame, by %d-frame block:", BLOCK);
    for (i = 0; i < frames / BLOCK && i < 200; i++)
        printf("%s%lu", i % 10 ? " " : "\n  ", block_ms[i] / BLOCK);
    printf("\n");
#ifdef SMB3_PROFILE
    prof_report();
#endif
    f = fopen("ram.bin", "wb");             /* RAM then WRAM, for inspection */
    if (f) {
        fwrite(RAM, 1, sizeof RAM, f);
        fwrite(WRAM, 1, sizeof WRAM, f);
        fclose(f);
    }
}

/* SMB3_TRACE=file: a hash of RAM and of WRAM each frame (two 16-bit words,
   little-endian), to find the first frame where two builds differ
   (tools/tracecmp.py): the C build on the PC against the assembly build on
   DOS, say. The free part of the stack (from $0161, above the page's last
   variable, up to S) counts as zero: nothing reads it, and what is left
   there differs between builds in flags nobody reads (the P pushed by the
   NMI holds N Z C as the waiting code left them, which the C build does not
   keep when they are dead). */
static void trace_frame(void)
{
    static FILE *tf;
    static int opened;
    uint16_t h[2] = { 0, 0 };
    unsigned i;
    if (!opened) {
        const char *name = getenv("SMB3_TRACE");
        nohit = getenv("SMB3_NOHIT") != NULL;
        if (getenv("SMB3_FLY")) {
            unsigned yhi, y;
            if (sscanf(getenv("SMB3_FLY"), "%lu,%lu,%x,%x", &fly_from, &fly_to, &yhi, &y) == 4) {
                fly_yhi = (uint8_t) yhi;
                fly_y = (uint8_t) y;
            } else
                fly_to = 0;
        }
        opened = 1;
        if (name)
            tf = fopen(name, "wb");
    }
    if (!tf)
        return;
    for (i = 0; i < sizeof RAM; i++)
        h[0] = (uint16_t) (((h[0] << 1) | (h[0] >> 15)) ^
                           (i >= 0x161 && i <= 0x100u + S ? 0 : RAM[i]));
    for (i = 0; i < sizeof WRAM; i++)
        h[1] = (uint16_t) (((h[1] << 1) | (h[1] >> 15)) ^ WRAM[i]);
    for (i = 0; i < 2; i++) {
        fputc(h[i] & 0xFF, tf);
        fputc(h[i] >> 8, tf);
    }
}

void platform_wait(uint16_t pc)
{
    int i;
    trace_frame();
    frames++;
    if (frames % BLOCK == 0 && frames / BLOCK <= 200) {
        clock_t now = clock();
        block_ms[frames / BLOCK - 1] = (unsigned long) (now - block_start) * 1000 / CLOCKS_PER_SEC;
        block_start = now;
    }
    if (frames >= frame_limit) {
        report();
        exit(0);
    }
    if (start_world)
        world_select();
    if (nohit)
        WRAM[0x7CFF - 0x6000] = 1;          /* Player_DebugNoHitFlag */
    if (fly_to && frames >= fly_from && frames <= fly_to) {
        RAM[0xBD] = 0x28;                   /* Player_XVel */
        RAM[0xCF] = 0;                      /* Player_YVel */
        RAM[0x87] = fly_yhi;                /* Player_YHi:Player_Y */
        RAM[0xA2] = fly_y;
    }
    hw_buttons = buttons_at(frames);
    if (progress && frames % 10 == 0) {
        printf("[%lu]", frames);
        fflush(stdout);                     /* (a run that hangs is killed: keep what it printed) */
    }
    if (RAM[0x17] > max_pad_holding) max_pad_holding = RAM[0x17];
    {
        static int nwatch = -1;
        static unsigned waddr[8];
        static int wlast[8];
        if (nwatch < 0) {
            const char *w = getenv("SMB3_WATCH");
            nwatch = 0;
            while (w && *w && nwatch < 8) {
                waddr[nwatch] = (unsigned) strtoul(w, (char **) &w, 16) & 0x7FF;
                wlast[nwatch++] = -1;
                if (*w == ',') w++;
            }
        }
        for (i = 0; i < nwatch; i++)
            if (RAM[waddr[i]] != wlast[i]) {
                printf("frame %lu: $%04X = $%02X (wait $%04X)\n", frames, waddr[i], RAM[waddr[i]], pc);
                wlast[i] = RAM[waddr[i]];
            }
    }
    for (i = 0; i < nwait && wait_pcs[i] != pc; i++)
        ;
    if (i == nwait && nwait < 16) { wait_pcs[nwait] = pc; wait_counts[nwait] = 0; nwait++; }
    if (i < 16) wait_counts[i]++;
    if (pc != last_wait_pc) { last_wait_pc = pc; last_change_frame = frames; }

    hw_ppu_status |= 0x80;
    cpu_set_interrupted_pc(pc);
#ifdef SMB3_PROFILE
    if (frames == 1 && getenv("SMB3_PROF_FROM"))
        prof_from = strtoul(getenv("SMB3_PROF_FROM"), NULL, 10);
    if (frames == (prof_from ? prof_from : 1))
        prof_mark();
    {
        unsigned long t0 = prof_total;
        if (hw_ppu_ctrl & 0x80) {
            nmis++;
            cpu_nmi();
        }
        if (prof_ins_from)
            prof_nmi += prof_total - t0;
        t0 = prof_total;
        frame_after_nmi();
        if (prof_ins_from)
            prof_irq += prof_total - t0;
    }
#else
    if (hw_ppu_ctrl & 0x80) {
        nmis++;
        cpu_nmi();
    }
    frame_after_nmi();                  /* the frame's bands; runs the IRQ handler */
#endif
}

int main(int argc, char **argv)
{
    int i;
    setvbuf(stdout, NULL, _IONBF, 0);    /* keep output if the program hangs */
    if (argc > 1)
        frame_limit = strtoul(argv[1], NULL, 10);
    for (i = 2; i < argc && npresses < 32; i++) {
        struct press *p = &presses[npresses];
        const char *c = strchr(argv[i], ':');
        if (!strcmp(argv[i], "-p")) { progress = 1; continue; }
        if (!strcmp(argv[i], "-z") && i + 1 < argc) { fuzz_seed = strtoul(argv[++i], NULL, 10); continue; }
        if (!strcmp(argv[i], "-W") && i + 1 < argc) { start_world = atoi(argv[++i]); continue; }
        if (!strcmp(argv[i], "-M") && i + 1 < argc) {
            unsigned y, x, xhi, t = 0x66;
            if (sscanf(argv[++i], "%x,%x,%x,%x", &y, &x, &xhi, &t) >= 3) {
                map_y = (uint8_t) y; map_x = (uint8_t) x; map_xhi = (uint8_t) xhi; map_tile = (uint8_t) t;
                enter_level = 1;
                world_input_from = 1500;
            }
            continue;
        }
        if (sscanf(argv[i], "%lu-%lu", &p->from, &p->to) != 2 || !c)
            continue;
        p->period = strchr(argv[i], '/') && strchr(argv[i], '/') < c ? strtoul(strchr(argv[i], '/') + 1, NULL, 10) : 0;
        p->buttons = 0;
        for (c++; *c; c++) {
            const char *keys = "ABsSUDLR";
            const char *k = strchr(keys, *c);
            if (k)
                p->buttons |= (uint8_t) (1 << (k - keys));
        }
        npresses++;
    }
    hw_buttons = buttons_at(0);
#ifdef SMB3_CHECKS
    if (getenv("SMB3_FIRSTSEEN")) {
        firstseen_from = strtoul(getenv("SMB3_FIRSTSEEN"), NULL, 10);
        enter_hook = firstseen_hook;
    }
    if (getenv("SMB3_ENTRYLOG")) {
        entrylog_frame = strtoul(getenv("SMB3_ENTRYLOG"), NULL, 10);
        enter_hook = entrylog_hook;
    }
#endif
    if (getenv("SMB3_APULOG")) {
        apulog_file = fopen(getenv("SMB3_APULOG"), "wb");
        if (apulog_file)
            apu_log = apulog_write;
    }
    block_start = clock();
    mapper_reset();
    S = 0xFD;
    fI = 1;
    vector_reset();
    printf("reset routine returned at frame %lu (S=%02X)\n", frames, S);
    report();
    trap("reset routine returned");     /* prints the last routine entries in debug builds */
    return 1;
}
