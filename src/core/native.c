/* Routines of the game done in the port's own code instead of translated
 * (tools/xlat/native.py lists them: the generator writes no body for these,
 * and the 8086 code calls them as routines in C).
 *
 * Each leaves RAM (the stack page too), the hardware stub and the 6502
 * registers and flags as the original 6502 code does, so lockstep (which
 * compares RAM every frame) checks them like the rest. What goes is only
 * the NES hardware's way of doing it: a controller read a bit at a time
 * through the stub, twice; the sprite page a byte at a time; the MMC3's
 * registers one at a time; the PPU's updates a byte at a time through a
 * pointer.
 */
#include "cpu.h"
#include "routines.h"
#include "hw_stub.h"

/* a byte the game reads through a pointer: RAM or ROM (rd: any address) */
static uint8_t ptr_read(uint16_t a)
{
    if (a < 0x2000)
        return RAM[a & 0x7FF];
    if (a >= 0x8000)
        return rom_read(a);
    return rd(a);
}

/* Read_Joypads (PRG031): for pad 2 and then pad 1, Read_Joypad twice (its
   strobe latches the buttons, and 8 reads; the second time again until two
   reads agree, which with the buttons latched for the whole frame they do
   at once); the D-pad filtered through Read_Joypads_UnkTable; the buttons
   pressed since the last frame. Then, for Luigi, Pad_Holding and Pad_Input
   from pad 1's Select and Start and pad 2's other buttons. Through the
   stub, $4016 gives pad 1's buttons a bit a read (the first read ends in
   bit 7 of Temp_Var1; bit 1 of each read, always 0 here, in Temp_Var2),
   $4017 gives 0. */
void f_Read_Joypads(void)
{
    uint8_t s0 = S, b = hw_buttons, tv1 = 0, raw, x = 0, f = 0, a = 0, y;
    int pad, i, ones = 0;
    ENTER(31, SYM_Read_Joypads);
    for (i = 0; i < 8; i++) {
        tv1 = (uint8_t) (tv1 << 1 | (b >> i & 1));
        ones += b >> i & 1;
    }
    for (pad = 1; pad >= 0; pad--) {
        raw = (uint8_t) (pad ? 0 : tv1);                /* (Temp_Var1 | Temp_Var2) */
        x = raw & 0x0F;
        f = (uint8_t) ((raw & 0xF0) | ptr_read((uint16_t) (SYM_Read_Joypads_UnkTable + x)));
        RAM[SYM_Temp_Var3] = f;
        a = (uint8_t) ((f ^ RAM[SYM_Controller1 + pad]) & f);
        RAM[SYM_Controller1Press + pad] = a;
        RAM[SYM_Pad_Input] = a;
        RAM[SYM_Controller1 + pad] = f;
        RAM[SYM_Pad_Holding] = f;
        a = f;
    }
    RAM[SYM_Temp_Var1] = tv1;
    RAM[SYM_Temp_Var2] = 0;
    /* the stack page as the pushes left it: the value saved last, and below
       it the second JSR Read_Joypad's return address */
    RAM[0x100 + s0] = f;
    RAM[0x100 + (uint8_t) (s0 - 1)] = (uint8_t) (NATIVE_RJ_RET >> 8);
    RAM[0x100 + (uint8_t) (s0 - 2)] = (uint8_t) NATIVE_RJ_RET;
    /* the stub: the last strobe latched the buttons, 8 reads shifted them out */
    hw_pad_latch = 0;
    hw_pad_shift = 0xFF;
    hw_pad_bit = (uint8_t) (b >> 7);
    HW_COUNT_ADD(hw_pad_reads, 16);
    HW_COUNT_ADD(hw_pad_nonzero, 2 * ones);
    y = RAM[SYM_Player_Current];
    fN = fZ = y;
    if (y) {
        RAM[SYM_Temp_Var1] = (uint8_t) (RAM[SYM_Controller1] & 0x30);
        RAM[SYM_Pad_Holding] = (uint8_t) ((RAM[SYM_Controller2] & 0xCF) | RAM[SYM_Temp_Var1]);
        RAM[SYM_Temp_Var1] = (uint8_t) (RAM[SYM_Controller1Press] & 0x30);
        a = (uint8_t) ((RAM[SYM_Controller2Press] & 0xCF) | RAM[SYM_Temp_Var1]);
        RAM[SYM_Pad_Input] = a;
        fN = fZ = a;
    }
    A = a;
    X = x;
    Y = y;
    fC = 1;                                     /* (the last CMP: equal) */
    S += 2;
    CHECK_RTS();
}

/* Sprite_RAM_Clear (PRG031): every sprite's Y to $F8 (off the screen) and
   its tile to 1, by words */
void f_Sprite_RAM_Clear(void)
{
    uint16_t *p = (uint16_t *) &RAM[SYM_Sprite_RAM];
    unsigned n;
    ENTER(31, SYM_Sprite_RAM_Clear);
    for (n = 16; n; n--) {
        p[0] = 0x01F8;
        p[2] = 0x01F8;
        p[4] = 0x01F8;
        p[6] = 0x01F8;
        p += 8;
    }
    A = 0x01;
    Y = 0;
    fN = fZ = 0;                                /* (INY to 0) */
    S += 2;
    CHECK_RTS();
}

/* PT2_Full_CHRROM_Switch (PRG031): the MMC3's CHR banks R0-R5 from
   PatTable_BankSel; the bank select written last is 0 | $40 */
void f_PT2_Full_CHRROM_Switch(void)
{
    int i;
    ENTER(31, SYM_PT2_Full_CHRROM_Switch);
    for (i = 0; i < 6; i++)
        mmc3_reg[i] = RAM[SYM_PatTable_BankSel + i];
    mmc3_cmd = 0x40;
    mmc3_update();
    A = RAM[SYM_PatTable_BankSel];
    Y = 0xFF;
    fN = fZ = 0xFF;                             /* (DEY to $FF) */
    S += 2;
    CHECK_RTS();
}

/* Video_Misc_Updates (PRG026): the update commands at Video_Upd_AddrL/H
   to the PPU, until a 0: the PPU address (high, low), a count byte (bit 7:
   step 32, not 1; bit 6: one byte the count's times; bits 0-5: the count, 0
   meaning 256), the bytes; the pointer moved past each. The PPU status is
   read first (LDX PPU_STAT), the step written to PPU_CTL1 and its copy, the
   count byte shifted left pushed and pulled. */
void f_Video_Misc_Updates(void)
{
    uint8_t x = X, c = fC, v = fV, a, y, cnt, ctl, hi, r;
    uint16_t p, sum;
    ENTER(26, SYM_Video_Misc_Updates);
    for (;;) {
        p = (uint16_t) (RAM[SYM_Video_Upd_AddrL] | RAM[SYM_Video_Upd_AddrH] << 8);
        a = ptr_read(p);
        if (!a)
            break;
        x = hw_r2002();
        HW_W2006(a);
        HW_W2006(ptr_read((uint16_t) (p + 1)));
        cnt = ptr_read((uint16_t) (p + 2));
        ctl = (uint8_t) (RAM[SYM_PPU_CTL1_Copy] | 4);
        if (!(cnt & 0x80))
            ctl &= 0xFB;
        HW_W2000(ctl);
        RAM[SYM_PPU_CTL1_Copy] = ctl;
        RAM[0x100 + S] = (uint8_t) (cnt << 1);
        x = cnt & 0x3F;
        if (cnt & 0x40) {
            a = ptr_read((uint16_t) (p + 3));
            do
                HW_W2007(a);
            while (--x);
            y = 4;
        } else {
            y = 2;
            do {
                y++;
                HW_W2007(ptr_read((uint16_t) (p + y)));
            } while (--x);
            y++;
        }
        /* the pointer + Y (ADD, ADC #0): C and V from the high byte's add */
        sum = (uint16_t) (RAM[SYM_Video_Upd_AddrL] + y);
        RAM[SYM_Video_Upd_AddrL] = (uint8_t) sum;
        hi = RAM[SYM_Video_Upd_AddrH];
        sum = (uint16_t) (hi + (sum >> 8));
        r = (uint8_t) sum;
        c = (uint8_t) (sum >> 8);
        v = (uint8_t) (((hi ^ r) & r & 0x80) != 0);
        RAM[SYM_Video_Upd_AddrH] = r;
    }
    A = 0;
    X = x;
    Y = 0;
    fN = fZ = 0;                                /* (LDA of the 0) */
    fC = c;
    fV = v;
    S += 2;
    CHECK_RTS();
}
