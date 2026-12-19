/* 6502 state and memory map for the translated SMB3 code.
 *
 * The generated C (build/gen) works on these globals exactly as the 6502
 * code works on its registers and memory, so RAM can be compared with the
 * original game frame by frame. Nothing here interprets 6502 code.
 *
 * Flags: fN keeps the N flag in bit 7; fZ is zero exactly when Z is set
 * (so most instructions just store their result in both); fC, fV, fI and
 * fD are 0 or 1.
 */
#ifndef CPU_H
#define CPU_H

#include <stdint.h>

extern uint8_t A, X, Y, S;
extern uint8_t fN, fZ, fC, fV, fI, fD;

/* ROM data is far data in 16-bit builds (256 KB does not fit a 64 KB segment) */
#ifndef ROMDATA
#if defined(__I86__) || defined(_M_I86)
#define ROMDATA __far
#else
#define ROMDATA
#endif
#endif

extern uint8_t RAM[0x800];          /* $0000-$07FF, mirrored to $1FFF */
extern uint8_t WRAM[0x2000];        /* $6000-$7FFF */

/* Any CPU address (used for [ptr],Y and addresses not known at build time) */
uint8_t rd(uint16_t a);
void wr(uint16_t a, uint8_t v);
/* The same for the generated code, inline for RAM and WRAM, which most
   pointer accesses reach (WRAM: the level's tiles); rd_a holds the address */
extern uint16_t rd_a;
#define RD(a)    (rd_a = (uint16_t) (a), rd_a < 0x2000 ? RAM[rd_a & 0x7FF] : \
                  (uint16_t) (rd_a - 0x6000) < 0x2000 ? WRAM[rd_a - 0x6000] : rd(rd_a))
#define WR(a, v) do { uint16_t a_ = (uint16_t) (a); \
                      if (a_ < 0x2000) RAM[a_ & 0x7FF] = (v); \
                      else if ((uint16_t) (a_ - 0x6000) < 0x2000) WRAM[a_ - 0x6000] = (v); \
                      else wr(a_, (v)); } while (0)

/* Hardware: PPU $2000-$3FFF, APU and I/O $4000-$5FFF, mapper $8000+ */
uint8_t hw_read(uint16_t a);
void hw_write(uint16_t a, uint8_t v);
void mapper_write(uint16_t a, uint8_t v);
void mapper_reset(void);

/* Status register as pushed by PHP/BRK (b = break flag) and as pulled */
uint8_t get_p(int b);
void set_p(uint8_t p);

/* Call the routine at a CPU address through the current bank mapping
   (JMP [ptr] and calls whose bank depends on the mapping). */
void call_dispatch(uint16_t addr);

/* Interrupts, entered the way the CPU does: push PC and P, set I. */
void cpu_nmi(void);
void cpu_irq(void);
void cpu_brk(uint16_t ret);         /* BRK at ret - 2 */

/* Called when the game is about to spin in a wait loop (polling a RAM
   flag the NMI sets, or the PPU status): the platform layer finishes the
   frame and runs the NMI. pc is the loop's address. */
void platform_wait(uint16_t pc);
void cpu_set_interrupted_pc(uint16_t pc);

void trap(const char *msg);         /* never returns */

/* ROM reads. Only the banks' data bytes are kept, stored compactly (see
   layout_rom in tools/xlat/gen_c.py and routines.h).
   MAP_BANK[w]: the bank mapped in 8 KB window w ($8000-$FFFF: w = 4-7).
   ROMD(k, b, w, c, o): a read the generator placed: bank b, read through
   window w at bank offset o, is byte c of store k. Debug builds check that
   bank b is mapped and that o really is store byte c.
   rom_read(a): any other ROM address, placed at run time. */
extern uint8_t MAP_BANK[8];
uint8_t rom_read(uint16_t a);
/* per bank and 512-byte page: 1 + the store offset less the page's offset
   when the page lies in one data run, else 0 (rom_read; rd_fast in
   asmcall.asm, the 8086 code's) */
extern uint16_t ROMDATA rom_page[32 * 16];
/* The byte at CPU address a ($8000-$FFFF) of PRG bank b (8 KB), mapped
   or not; $FF if it is not data (the cheat menu's warps.c) */
uint8_t rom_bank_byte(int b, uint16_t a);
#ifdef SMB3_CHECKS
uint8_t rom_direct_checked(int k, int b, int w, int c, uint16_t o);
#define ROMD(k, b, w, c, o)  rom_direct_checked((k), (b), (w), (c), (uint16_t) (o))
#else
#define ROMD(k, b, w, c, o)  (ROM_STORE_##k[c])
#endif
#define ROM(a)      rom_read(a)
#define PUSH(v)     (RAM[0x100 + S--] = (uint8_t) (v))
#define PULL()      (RAM[0x100 + (uint8_t) ++S])
#define PUSH16(v)   (PUSH((uint16_t) (v) >> 8), PUSH((v) & 0xFF))

/* The generated routines keep A, X, Y and N Z C V in locals (rA..rV) and
   give them back to the globals around calls, returns and the NMI */
#define SYNC_OUT        (A = rA, X = rX, Y = rY, fN = rN, fZ = rZ, fC = rC, fV = rV)
#define SYNC_IN         (rA = A, rX = X, rY = Y, rN = fN, rZ = fZ, rC = fC, rV = fV)
#define SYNC_FLAGS_OUT  (fN = rN, fZ = rZ, fC = rC, fV = rV)
#define SYNC_FLAGS_IN   (rN = fN, rZ = fZ, rC = fC, rV = fV)

/* Profiling builds (gen_c.py --profile, -dSMB3_PROFILE): instructions and
   calls per routine, and the runtime's slower paths (prof_rt) */
#ifdef SMB3_PROFILE
extern unsigned long prof_ins[], prof_calls[], prof_total, prof_rt[8];
extern const unsigned prof_count;
extern const char *const prof_names[];
#define PI(n)        (prof_ins[n]++, prof_total++)
#define PROF_CALL(n) (prof_calls[n]++)
#define PM(k)        (prof_kind[k]++)
#define PA(n)        (prof_addr[n]++)
extern unsigned long prof_addr[];
extern const unsigned long prof_addr_key[], prof_rkey[];
extern const unsigned prof_naddrs;
extern unsigned long prof_kind[];
extern const unsigned prof_nkinds;
extern const char *const prof_kind_names[];
#define PROF_RT(k)   (prof_rt[k]++)
enum { PROF_RD, PROF_WR, PROF_DISPATCH, PROF_HWREAD, PROF_HWWRITE, PROF_ROMREAD, PROF_GETP, PROF_SETP };
#else
#define PROF_RT(k)   ((void) 0)
#endif

/* Stack checks at RTS (debug builds): S must be back where it was on
   entry, unless the routine is one of the known unwinders. */
#ifdef SMB3_CHECKS
/* Debug trace: the last routine entries (bank, address, S), printed by trap() */
extern uint32_t trace_ring[64];
extern unsigned trace_pos;
/* enter_hook: called at every routine entry when set (the lockstep tool) */
extern void (*enter_hook)(uint8_t bank, uint16_t addr);
#define ENTER(b, a)     uint8_t s_entry = S; \
                        (trace_ring[trace_pos++ & 63] = ((uint32_t) (b) << 16) | (a) | ((uint32_t) S << 24), \
                         enter_hook ? enter_hook((b), (a)) : (void) 0)
#else
#define ENTER(b, a)     uint8_t s_entry = S
#endif
#ifdef SMB3_CHECKS
/* S may be higher than expected by an even amount: the routine pulled
   return addresses and is unwinding (callers notice and return too).
   Lower, or odd, means something was left on the stack: a real bug. */
#define CHECK_RTS()     do { if ((uint8_t) (S - s_entry - 2) & 0x81) trap("stack not balanced at RTS"); } while (0)
#else
#define CHECK_RTS()     ((void) s_entry)
#endif


extern uint8_t mmc3_cmd, mmc3_reg[8], mmc3_mirror;
void mmc3_update(void);                 /* MAP_BANK from the bank select and R6, R7 */

#endif
