"""Routines of the game the port does in its own code instead of translating
them (gen_c.py, gen_asm.py).

The NES way of some routines is expensive translated: Read_Joypads reads
each controller a bit at a time, twice, through the hardware stub (32 stub
calls a frame); Sprite_RAM_Clear loops over the sprite page a byte at a
time; PT2_Full_CHRROM_Switch and the PRG switches write the MMC3's
registers one at a time through its generic register code; Video_Misc_Updates
sends the PPU its updates a byte at a time through a pointer. Each native
version leaves RAM (the stack page included), the hardware stub and the
6502 registers and flags as the original does, so lockstep (which compares
RAM every frame) checks them like the rest.

NATIVE_C: done in C (src/core/native.c) in both back ends. The generator
writes no body for them; the 8086 code calls them as C routines (the
registers and flags through the C globals, as for any routine in C).

NATIVE_ASM: in the 8086 back end, a hand-written body instead of the
translation (asm_body below); the C back end translates them as usual.
They are leaves, return N and Z in AH (lahf, as the generated routines do)
and keep X, Y and C; the routine's callers see what the original's
analysis says it reads and writes.
"""

NATIVE_C = ("Read_Joypads", "Sprite_RAM_Clear", "PT2_Full_CHRROM_Switch", "Video_Misc_Updates")

NATIVE_ASM = ("PRGROM_Change_A000", "PRGROM_Change_C000", "PRGROM_Change_Both")

# the symbols src/core/native.c uses: SYM_name in routines.h
NATIVE_SYMS = ("Read_Joypads", "Sprite_RAM_Clear", "PT2_Full_CHRROM_Switch", "Video_Misc_Updates",
               "Temp_Var1", "Temp_Var2", "Temp_Var3", "Controller1", "Controller2", "Controller1Press",
               "Controller2Press", "Pad_Input", "Pad_Holding", "Player_Current", "Read_Joypads_UnkTable",
               "Sprite_RAM", "PatTable_BankSel", "Video_Upd_AddrL", "Video_Upd_AddrH", "PPU_CTL1_Copy")


def native_defines(an, symbols):
    """routines.h lines: the symbols native.c uses, and the return address
    Read_Joypads' second JSR Read_Joypad pushes (its bytes stay in the
    stack page), checked against the code"""
    sym = {n: symbols[n][0] for n in NATIVE_SYMS}
    assert sym["Controller2"] == sym["Controller1"] + 1 and sym["Controller2Press"] == sym["Controller1Press"] + 1
    assert sym["Video_Upd_AddrH"] == sym["Video_Upd_AddrL"] + 1
    rj = next(e for e in an.routines if an.routine_name(e) == "Read_Joypads")
    jsrs = [an.code[a] for a in sorted(an.routines[rj]) if an.code[a]["mnem"] == "JSR"]
    assert len(jsrs) == 2 and all((it["expr"] or "").strip() == "Read_Joypad" for it in jsrs), jsrs
    lines = ["", "/* The symbols of the routines done in the port's own code (src/core/native.c;",
             "   tools/xlat/native.py), and the return address Read_Joypads' second",
             "   JSR Read_Joypad pushes */"]
    lines += ["#define SYM_%s 0x%04X" % (n, sym[n]) for n in NATIVE_SYMS]
    lines.append("#define NATIVE_RJ_RET 0x%04X" % ((jsrs[1]["pc"] + 2) & 0xFFFF))
    return lines


def asm_body(name, symbols, h):
    """The 8086 body of routine name (lines after the proc line, up to the
    retf), or None. h formats a number for WASM. MMC3 bank select $46/$47
    (MMC3_8K_TO_PRG_C000/A000) have bit 6 set: R6 at $C000, the
    second-last bank (30) at $8000, as mmc3_update in src/core/cpu.c."""
    if name not in NATIVE_ASM:
        return None
    s = lambda n: h(symbols[n][0])
    cmd_a, cmd_c = symbols["MMC3_8K_TO_PRG_A000"][0], symbols["MMC3_8K_TO_PRG_C000"][0]
    assert cmd_a == 0x47 and cmd_c == 0x46, (cmd_a, cmd_c)
    tail = ["or al,al", "lahf", "add byte ptr _S,2", "retf"]     # (N Z of the last LDA; RTS)
    r6 = ["mov dl,byte ptr _mmc3_reg+6", "and dl,31", "mov byte ptr _MAP_BANK+4,30", "mov byte ptr _MAP_BANK+6,dl"]
    if name == "PRGROM_Change_A000":
        return (["mov al,%s" % h(cmd_a), "mov byte ptr _RAM+%s,al" % s("PAGE_CMD"), "mov byte ptr _mmc3_cmd,al"]
                + r6 + ["mov al,byte ptr _RAM+%s" % s("PAGE_A000"), "mov byte ptr _mmc3_reg+7,al",
                        "mov dl,al", "and dl,31", "mov byte ptr _MAP_BANK+5,dl"] + tail)
    if name == "PRGROM_Change_C000":
        return (["mov al,%s" % h(cmd_c), "mov byte ptr _RAM+%s,al" % s("PAGE_CMD"), "mov byte ptr _mmc3_cmd,al",
                 "mov al,byte ptr _RAM+%s" % s("PAGE_C000"), "mov byte ptr _mmc3_reg+6,al"]
                + r6 + tail)
    # PRGROM_Change_Both: C000 then A000 (PAGE_CMD left alone)
    return (["mov al,byte ptr _RAM+%s" % s("PAGE_C000"), "mov byte ptr _mmc3_reg+6,al"] + r6
            + ["mov byte ptr _mmc3_cmd,%s" % h(cmd_a), "mov al,byte ptr _RAM+%s" % s("PAGE_A000"),
               "mov byte ptr _mmc3_reg+7,al", "mov dl,al", "and dl,31", "mov byte ptr _MAP_BANK+5,dl"] + tail)
