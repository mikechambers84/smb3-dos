/* The reference NES emulator (agnes, third_party/agnes, MIT) built into the
 * PC test tools, never the DOS game. Including agnes.c here gives access to
 * its internal CPU, RAM and mapper state for the lockstep comparison.
 *
 * Open Watcom predefines 'interrupt' as a keyword macro; agnes uses it as a
 * struct field, so it is renamed for this file only. */
#undef interrupt
#define interrupt agnes_interrupt
#include "../../third_party/agnes/agnes.c"
#undef interrupt

#include "agnes_ref.h"

agnes_t *ref_make(const void *ines, unsigned long size)
{
    agnes_t *a = agnes_make();
    if (a && !agnes_load_ines_data(a, (void *) ines, size)) {
        agnes_destroy(a);
        return NULL;
    }
    return a;
}

void ref_set_buttons(agnes_t *a, uint8_t b)
{
    /* b: NES read order bits, A B Select Start Up Down Left Right */
    agnes_input_t in;
    in.a = (b & 0x01) != 0;
    in.b = (b & 0x02) != 0;
    in.select = (b & 0x04) != 0;
    in.start = (b & 0x08) != 0;
    in.up = (b & 0x10) != 0;
    in.down = (b & 0x20) != 0;
    in.left = (b & 0x40) != 0;
    in.right = (b & 0x80) != 0;
    agnes_set_input(a, &in, NULL);
}

int ref_step(agnes_t *a, int *new_frame)
{
    bool nf = false;
    bool ok = agnes_tick(a, &nf);
    *new_frame = nf;
    return ok;
}

uint16_t ref_pc(const agnes_t *a) { return a->cpu.pc; }
uint8_t ref_sp(const agnes_t *a) { return a->cpu.sp; }
uint8_t *ref_ram(agnes_t *a) { return a->ram; }
uint8_t *ref_wram(agnes_t *a) { return a->mapper.m4.prg_ram; }
uint8_t ref_p(const agnes_t *a) { return (uint8_t) (cpu_get_flags(&a->cpu) | 0x20); }
int ref_pending(const agnes_t *a) { return (int) a->cpu.agnes_interrupt; }   /* renamed field, see top */
int ref_nmi_enabled(const agnes_t *a) { return a->ppu.ctrl.nmi_enabled; }
uint8_t ref_mmc3(const agnes_t *a, int r)
{
    if (r < 8)
        return a->mapper.m4.regs[r];
    return (uint8_t) ((a->mapper.m4.prg_mode << 6) | (a->mapper.m4.chr_mode << 7) | a->mapper.m4.reg_ix);
}
uint8_t *ref_vram(agnes_t *a) { return a->ppu.nametables; }
uint8_t *ref_palette(agnes_t *a) { return a->ppu.palette; }
int ref_bank(const agnes_t *a, int w) { return (int) (a->mapper.m4.prg_bank_offsets[w & 3] / 0x2000) & 31; }
const uint8_t *ref_screen(const agnes_t *a) { return a->ppu.screen_buffer; }
int ref_mirror(const agnes_t *a) { return a->mirroring_mode == MIRRORING_MODE_HORIZONTAL; }
uint8_t ref_reg(const agnes_t *a, int r)
{
    switch (r) {
    case 0: return a->cpu.acc;
    case 1: return a->cpu.x;
    case 2: return a->cpu.y;
    default: return a->cpu.sp;
    }
}
