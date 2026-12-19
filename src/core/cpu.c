/* 6502 state, memory map and MMC3 bank switching for the translated code.
   See cpu.h. */
#include <stdio.h>
#include <stdlib.h>
#include "cpu.h"
#include "routines.h"       /* generated: routine table and vectors */

uint8_t A, X, Y, S = 0xFD;
uint8_t fN, fZ = 1, fC, fV, fI = 1, fD;
uint8_t RAM[0x800];
uint8_t WRAM[0x2000];
uint8_t MAP_BANK[8];

/* ---- MMC3 ----------------------------------------------------------- */

uint8_t mmc3_cmd;           /* $8000: bank select */
uint8_t mmc3_reg[8];        /* R0-R5 CHR banks, R6-R7 PRG banks */
uint8_t mmc3_mirror;        /* $A000 */
uint8_t mmc3_irq_latch, mmc3_irq_enabled, mmc3_irq_reload;

void mmc3_update(void)
{
    /* Bit 6 of the bank select swaps which of $8000/$C000 R6 controls;
       the other is fixed to the second-last bank (30). */
    MAP_BANK[4] = (uint8_t) ((mmc3_cmd & 0x40) ? 30 : (mmc3_reg[6] & 31));
    MAP_BANK[5] = (uint8_t) (mmc3_reg[7] & 31);
    MAP_BANK[6] = (uint8_t) ((mmc3_cmd & 0x40) ? (mmc3_reg[6] & 31) : 30);
    MAP_BANK[7] = 31;
}

/* ---- ROM data (only the data bytes are kept; layout_rom in gen_c.py) ------ */

/* The run of bank b holding offset o, or NULL if o was dropped (code) */
static const struct rom_run *rom_find(int b, uint16_t o)
{
    int lo = ROM_BANK_RUN[b], hi = ROM_BANK_RUN[b + 1] - 1;
    while (lo <= hi) {
        int mid = (lo + hi) >> 1;
        const struct rom_run *r = &ROM_RUNS[mid];
        if (o < r->start)
            hi = mid - 1;
        else if (o >= r->end)
            lo = mid + 1;
        else
            return r;
    }
    return 0;
}

/* For each bank and 512-byte page of it, if the whole page lies in one run:
   1 + the store offset less the page's offset in the bank (byte o of the
   bank is then store byte d - 1 + o); else 0, and the runs are searched (as
   before mapper_reset fills it in) */
uint16_t ROMDATA rom_page[32 * 16];        /* (also read by rd_fast in src/core/asmcall.asm) */

static void rom_pages(void)
{
    unsigned b, i, p;
    for (b = 0; b < 32; b++)
        for (i = ROM_BANK_RUN[b]; i < ROM_BANK_RUN[b + 1]; i++) {
            const struct rom_run *r = &ROM_RUNS[i];
            for (p = (r->start + 511u) >> 9; ((p + 1) << 9) <= r->end; p++)
                rom_page[b * 16 + p] = (uint16_t) (r->pos - r->start + 1);
        }
}

uint8_t rom_read(uint16_t a)
{
    /* the run found last time in each bank: pointer reads mostly walk
       through one table or level layout, so this usually hits */
    static const struct rom_run *last[32];
    int b = MAP_BANK[a >> 13];
    uint16_t o = a & 0x1FFF, d = rom_page[b * 16 + (o >> 9)];
    const struct rom_run *r;
    PROF_RT(PROF_ROMREAD);
    if (d)
        return ROM_STORES[ROM_BANK_STORE[b]][(uint16_t) (d - 1 + o)];
    r = last[b];
    if (!r || o < r->start || o >= r->end)
        last[b] = r = rom_find(b, o);
    if (r)
        return ROM_STORES[ROM_BANK_STORE[b]][r->pos + (o - r->start)];
#ifdef SMB3_CHECKS
    {
        char msg[80];
        sprintf(msg, "read of a dropped ROM byte: bank %d $%04X", b, a);
        trap(msg);
    }
#endif
    return 0xFF;
}

uint8_t rom_bank_byte(int b, uint16_t a)
{
    uint16_t o = a & 0x1FFF;
    const struct rom_run *r = rom_find(b, o);
    return r ? ROM_STORES[ROM_BANK_STORE[b]][r->pos + (o - r->start)] : 0xFF;
}

#ifdef SMB3_CHECKS
/* A read the generator placed (ROMD): bank b must be mapped in window w,
   and offset o must be byte c of store k. */
uint8_t rom_direct_checked(int k, int b, int w, int c, uint16_t o)
{
    const struct rom_run *r = rom_find(b, o);
    char msg[100];
    if (MAP_BANK[w] != b) {
        sprintf(msg, "ROM read of bank %d at $%04X, but bank %d is mapped", b, (unsigned) (w << 13 | o),
                MAP_BANK[w]);
        trap(msg);
    }
    if (!r || ROM_BANK_STORE[b] != k || r->pos + (o - r->start) != c) {
        sprintf(msg, "ROM read of bank %d at $%04X misplaced (dropped byte or other run)", b,
                (unsigned) (w << 13 | o));
        trap(msg);
    }
    return ROM_STORES[k][c];
}
#endif

void mapper_reset(void)
{
    int i;
    rom_pages();
    mmc3_cmd = 0;
    for (i = 0; i < 8; i++)
        mmc3_reg[i] = 0;
    mmc3_reg[6] = 0;
    mmc3_reg[7] = 1;
    mmc3_update();
}

void mapper_write(uint16_t a, uint8_t v)
{
    switch (a & 0xE001) {
    case 0x8000: mmc3_cmd = v; mmc3_update(); break;
    case 0x8001: mmc3_reg[mmc3_cmd & 7] = v; mmc3_update(); break;
    case 0xA000: mmc3_mirror = v & 1; break;
    case 0xA001: break;                         /* WRAM protect: ignored */
    case 0xC000: mmc3_irq_latch = v; break;
    case 0xC001: mmc3_irq_reload = 1; break;
    case 0xE000: mmc3_irq_enabled = 0; break;
    case 0xE001: mmc3_irq_enabled = 1; break;
    }
}

/* ---- memory ------------------------------------------------------------ */

#ifdef SMB3_PROFILE
unsigned long prof_total, prof_rt[8];
#endif
uint16_t rd_a;                  /* RD's address (cpu.h) */

uint8_t rd(uint16_t a)
{
    PROF_RT(PROF_RD);
    if (a >= 0x8000) return ROM(a);         /* (the 8086 code reads RAM and WRAM inline: ROM first) */
    if (a < 0x2000) return RAM[a & 0x7FF];
    if (a < 0x6000) return hw_read(a);
    return WRAM[a - 0x6000];
}

void wr(uint16_t a, uint8_t v)
{
    PROF_RT(PROF_WR);
    if (a < 0x2000) RAM[a & 0x7FF] = v;
    else if (a < 0x6000) hw_write(a, v);
    else if (a < 0x8000) WRAM[a - 0x6000] = v;
    else mapper_write(a, v);
}

/* ---- flags ----------------------------------------------------------------- */

uint8_t get_p(int b)
{
    PROF_RT(PROF_GETP);
    return (uint8_t) ((fN & 0x80) | (fV ? 0x40 : 0) | 0x20 | (b ? 0x10 : 0) |
                      (fD ? 0x08 : 0) | (fI ? 0x04 : 0) | (fZ ? 0 : 0x02) | (fC ? 0x01 : 0));
}

void set_p(uint8_t p)
{
    PROF_RT(PROF_SETP);
    fN = p & 0x80;
    fV = (p >> 6) & 1;
    fD = (p >> 3) & 1;
    fI = (p >> 2) & 1;
    fZ = (p & 0x02) ? 0 : 1;
    fC = p & 1;
}

/* ---- calls through the mapping ------------------------------------------------ */

void call_dispatch(uint16_t addr)
{
    int bank = addr >= 0x8000 ? MAP_BANK[addr >> 13] : 32, lo, hi;
    char msg[80];
    PROF_RT(PROF_DISPATCH);

    /* binary search by (bank, address); no 32-bit key, for 16-bit builds */
    lo = 0;
    hi = (int) routine_count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        const struct routine_entry ROMDATA *r = &routine_table[mid];
        if (r->bank == bank && r->addr == addr) {
#if defined(__I86__) || defined(_M_I86)
            if (r->kind)                /* in 8086 assembly (gen_asm.py) */
                asm_call(r->fn);
            else
#endif
                r->fn();
            return;
        }
        if (r->bank < bank || (r->bank == bank && r->addr < addr)) lo = mid + 1; else hi = mid - 1;
    }
    sprintf(msg, "no translated routine at bank %d $%04X", bank, addr);
    trap(msg);
}

/* ---- interrupts ------------------------------------------------------------------ */

static uint16_t interrupted_pc;

void cpu_nmi(void)
{
    PUSH16(interrupted_pc);
    PUSH(get_p(0));
    fI = 1;
    vector_nmi();
}

void cpu_irq(void)
{
    PUSH16(interrupted_pc);
    PUSH(get_p(0));
    fI = 1;
    vector_irq();
}

void cpu_brk(uint16_t ret)
{
    PUSH16(ret);
    PUSH(get_p(1));
    fI = 1;
    vector_irq();
}

void cpu_set_interrupted_pc(uint16_t pc)
{
    interrupted_pc = pc;
}

#ifdef SMB3_CHECKS
uint32_t trace_ring[64];
unsigned trace_pos;
void (*enter_hook)(uint8_t bank, uint16_t addr);
#endif

/* A routine entry of the assembly back end (gen_c.py --asm-trace, through
   asm_trace in asmcall.asm): as ENTER, with A X Y as the routine has them */
uint8_t trace_bank, trace_a, trace_x, trace_y;
uint16_t trace_addr;

void entry_trace(void)
{
#ifdef SMB3_CHECKS
    trace_ring[trace_pos++ & 63] = ((uint32_t) trace_bank << 16) | trace_addr | ((uint32_t) S << 24);
    if (enter_hook) {
        uint8_t a = A, x = X, y = Y;
        A = trace_a; X = trace_x; Y = trace_y;
        enter_hook(trace_bank, trace_addr);
        A = a; X = x; Y = y;
    }
#endif
}

void trap(const char *msg)
{
    printf("TRAP: %s (A=%02X X=%02X Y=%02X S=%02X)\n", msg, A, X, Y, S);
#ifdef SMB3_CHECKS
    {
        unsigned i;
        printf("last routine entries (oldest first), bank:addr/S:\n");
        for (i = trace_pos > 64 ? trace_pos - 64 : 0; i < trace_pos; i++) {
            uint32_t t = trace_ring[i & 63];
            printf(" %02X:%04X/%02X", (unsigned) (t >> 16) & 0xFF, (unsigned) t & 0xFFFF,
                    (unsigned) (t >> 24));
            if ((i & 7) == 7)
                printf("\n");
        }
        printf("\n");
    }
#endif
    fflush(stdout);
    exit(2);
}
