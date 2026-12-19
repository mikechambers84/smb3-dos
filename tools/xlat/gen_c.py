"""Generate C from the SMB3 disassembly.

Usage: python tools/xlat/gen_c.py [--out build/gen]

Runs the NESASM model and the analysis in-process, then writes:
  routines.h   prototypes, routine table, ROM bank declarations
  bankNN.c     one C function per routine whose entry is in bank NN
  tables.c     routine table (for call_dispatch), vectors, PRG_BANK
  romstoreK.c  the PRG banks' data bytes, compact (layout_rom; far data in 16-bit builds)
  loaded/romspaceK.c  the same arrays empty, for the DOS game: filled at start
               from SMB3.BIN (src/dos/assets.c), which tools/mkbin.c makes
               from the player's ROM, so the game holds none of the ROM's data
  romlayout.h  for mkbin.c: which ROM bytes make each store, the layout's ID
The C works on the globals in src/core/cpu.h.
"""
import argparse
import glob
import os
import re
import struct
import sys
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from nesasm import Assembler, BANK_SIZE  # noqa: E402
import analyze  # noqa: E402
from analyze import N, Z, C, V, ALL, BRANCH  # noqa: E402
import native  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

MNEMS = None
PROF_KINDS = []         # --profile: instruction kinds counted (mnemonic and operand kind)
PROF_ADDRS = []         # --profile: each instruction counted on its own (bank, pc), for asmcost.py

# The registers and flags as locals in the generated routines (Gen.loc)
LOCAL = {"A": "rA", "X": "rX", "Y": "rY", "fN": "rN", "fZ": "rZ", "fC": "rC", "fV": "rV"}
LOCAL_RE = re.compile(r"\b(A|X|Y|fN|fZ|fC|fV)\b")

COND = {"BEQ": "!fZ", "BNE": "fZ", "BMI": "fN & 0x80", "BPL": "!(fN & 0x80)",
        "BCS": "fC", "BCC": "!fC", "BVS": "fV", "BVC": "!fV"}
# Instructions allowed in the body of a wait loop (no side effects)
WAIT_OPS = {"LDA", "LDX", "LDY", "AND", "CMP", "CPX", "CPY", "BIT"} | BRANCH


class Gen:
    def __init__(self, an):
        self.an = an
        self.asm = an.asm
        self.sym = self.asm.symbols
        self.names = {}
        used = set()
        for e in sorted(an.routines):
            n = "f_" + an.routine_name(e)
            if n in used:
                n = "f_%s_b%02d_%04X" % (an.routine_name(e), e[0], e[1])
            used.add(n)
            self.names[e] = n
        self.find_wait_loops()
        self.stats = {"wait_loops": 0, "traps": 0, "tail": 0}
        self.profile = False            # --profile: count instructions and calls per routine
        self.loc = False                # A, X, Y and N Z C V in locals (see routine())
        self.loc_leaf = False           # ... in routines that call nothing (off: slower with Watcom 16-bit)
        self.ids = {e: i for i, e in enumerate(sorted(an.routines))}

    # ---- analysis helpers ------------------------------------------------------

    def find_wait_loops(self):
        """Short backward loops that only read RAM or PPU status: the game
        is waiting for the NMI (or for vblank)."""
        an = self.an
        self.wait_loops = set()
        for a, it in an.code.items():
            if it["mnem"] not in BRANCH or a not in an.owner:
                continue
            t = (a[0], it["value"])
            if t[1] > a[1] or a[1] - t[1] > 12 or an.owner.get(t) != an.owner[a]:
                continue
            ok, p = True, t
            while p != a:
                pit = an.code.get(p)
                if not pit or pit["mnem"] not in WAIT_OPS:
                    ok = False
                    break
                if pit["mode"] in ("abs", "absx", "absy") and pit["value"] is not None:
                    v = pit["value"]
                    if not (v < 0x2000 or v == 0x2002 or 0x6000 <= v < 0x8000):
                        ok = False
                        break
                if pit["mnem"] in BRANCH and pit["value"] != t[1] and not (t[1] <= pit["value"] <= a[1]):
                    ok = False
                    break
                p = (p[0], p[1] + pit["size"])
            if ok:
                self.wait_loops.add(a)

    # ---- operands ------------------------------------------------------------------

    def mem(self, it):
        """(kind, lvalue, address) for the instruction's memory operand.
        kind: ram (lvalue readable/writable), rom (lvalue readable), hw, gen."""
        mode, v = it["mode"], it["value"]
        if mode in ("zp", "zpx", "zpy"):
            v &= 0xFF
            if mode == "zp":
                return "ram", "RAM[0x%02X]" % v, "0x%02X" % v
            r = "X" if mode == "zpx" else "Y"
            return "ram", "RAM[(uint8_t) (0x%02X + %s)]" % (v, r), "(uint8_t) (0x%02X + %s)" % (v, r)
        if mode == "indy":
            z = v & 0xFF
            addr = "(uint16_t) ((RAM[0x%02X] | (RAM[0x%02X] << 8)) + Y)" % (z, (z + 1) & 0xFF)
            return "gen", None, addr
        if mode == "indx":
            z = v & 0xFF
            addr = "(uint16_t) (RAM[(uint8_t) (0x%02X + X)] | (RAM[(uint8_t) (0x%02X + X)] << 8))" % (z, (z + 1) & 0xFF)
            return "gen", None, addr
        idx = {"abs": "", "absx": "X", "absy": "Y"}[mode]
        span = 255 if idx else 0
        ix = (" + " + idx) if idx else ""
        addr = "(uint16_t) (0x%04X%s)" % (v, ix) if idx else "0x%04X" % v
        if v + span < 0x800:
            return "ram", "RAM[0x%04X%s]" % (v, ix), addr
        if v + span < 0x2000:
            return "ram", "RAM[(0x%04X%s) & 0x7FF]" % (v, ix), addr
        if 0x6000 <= v and v + span < 0x8000:
            return "ram", "WRAM[0x%04X%s]" % (v - 0x6000, ix), addr
        if v >= 0x8000 and (v >> 13) == ((v + span) >> 13) and v + span <= 0xFFFF:
            # A ROM table: read it straight from the bank's compact data when
            # the bank is known here (layout_rom); otherwise rd() translates
            # the address at run time.
            w, off = v >> 13, v & 0x1FFF
            b = self.rom_bank(it, w)
            if b is not None:
                k, runs = self.rom[b]
                r = find_run(runs, off, bool(idx))
                if r:
                    c = r[2] + off - r[0]
                    return "rom", "ROMD(%d, %d, %d, %d%s, 0x%04X%s)" % (k, b, w, c, ix, off, ix), addr
            return "gen", None, addr
        if 0x2000 <= v and v + span < 0x6000:
            return "hw", None, addr
        return "gen", None, addr

    def rom_bank(self, it, w):
        """The bank an access through window w reads: the instruction's own
        bank for its own window, 30 and 31 for the fixed windows, else the
        bank of the label it names. Debug builds check it is mapped."""
        if w == it["pc"] >> 13:
            return it["bank"]
        if w == 4:
            return 30
        if w == 7:
            return 31
        for name in re.findall(r"[A-Za-z_][A-Za-z0-9_]*", it["expr"] or ""):
            val, bank = self.sym.get(name, (None, None))
            if bank is not None and val is not None and val >= 0x8000 and val >> 13 == w:
                return bank
        return None

    @staticmethod
    def hw_reg(it):
        """The register an access at a known hardware address reaches (the
        suffix of its HW_ macro in hw_stub.h), or None if indexed"""
        if it["mode"] != "abs":
            return None
        v = it["value"]
        if v < 0x4000:
            return "%04X" % (0x2000 | (v & 7))     # PPU registers repeat every 8 bytes
        if v in (0x4014, 0x4016):
            return "%04X" % v
        return "APU" if v < 0x4018 else "NONE"

    def read(self, it):
        if it["mode"] == "imm":
            return "0x%02X" % (it["value"] & 0xFF)
        kind, lval, addr = self.mem(it)
        if kind in ("ram", "rom"):
            return lval
        if kind == "hw":
            reg = self.hw_reg(it)
            if reg in ("2002", "2007", "4016"):
                return "HW_R%s()" % reg
            if reg:
                return "HW_RNONE()"
            if it["value"] == 0x4016 and it["mode"] in ("absx", "absy"):
                idx = "X" if it["mode"] == "absx" else "Y"
                return "(%s ? hw_read(%s) : HW_R4016())" % (idx, addr)
            return "hw_read(%s)" % addr
        return "RD(%s)" % addr

    def write(self, it, val):
        kind, lval, addr = self.mem(it)
        if kind == "ram":
            return "%s = %s;" % (lval, val)
        if kind == "rom":
            return "mapper_write(%s, %s);" % (addr, val)
        if kind == "hw":
            reg = self.hw_reg(it)
            if reg == "2002":
                return "HW_WPPU(%s);" % val
            if reg == "NONE":
                return ";"
            if reg == "APU":
                return "HW_WAPU(0x%04X, %s);" % (it["value"], val)
            if reg:
                return "HW_W%s(%s);" % (reg, val)
            return "hw_write(%s, %s);" % (addr, val)
        return "WR(%s, %s);" % (addr, val)

    @staticmethod
    def nz(var, live):
        out = ""
        if live & N:
            out += " fN = %s;" % var
        if live & Z:
            out += " fZ = %s;" % var
        return out

    # ---- calls -------------------------------------------------------------------------

    @property
    def so(self):           # the registers and flags to the globals, before a call
        return "SYNC_OUT; " if self.loc else ""

    @property
    def si(self):           # back from them, after
        return " SYNC_IN;" if self.loc else ""

    def call(self, t):
        return "%s();" % self.names[t]

    def tail(self, t):
        self.stats["tail"] += 1
        return "{ %s%s(); return; }" % (self.so, self.names[t])

    def goto_or_tail(self, e_local, t, where):
        """Code that continues execution at address t."""
        if t in e_local:
            return "goto L_%04X;" % t[1]
        if t in self.an.routines:
            return self.tail(t)
        self.stats["traps"] += 1
        return 'trap("execution reached non-code at bank %d $%04X (from %s)");' % (t[0], t[1], where)

    # ---- instructions ----------------------------------------------------------------------

    def instruction(self, it, live, local, e):
        mn, mode = it["mnem"], it["mode"]
        a = (it["bank"], it["pc"])
        here = "bank %d $%04X" % a
        r = self.read
        if mn in ("LDA", "LDX", "LDY"):
            reg = mn[2]
            return "%s = %s;%s" % (reg, r(it), self.nz(reg, live))
        if mn in ("STA", "STX", "STY"):
            return self.write(it, mn[2])
        if mn in ("TAX", "TAY", "TXA", "TYA", "TSX"):
            src, dst = {"TAX": ("A", "X"), "TAY": ("A", "Y"), "TXA": ("X", "A"),
                        "TYA": ("Y", "A"), "TSX": ("S", "X")}[mn]
            return "%s = %s;%s" % (dst, src, self.nz(dst, live))
        if mn == "TXS":
            return "S = X;"
        if mn in ("INX", "INY", "DEX", "DEY"):
            reg = mn[2]
            op = "+" if mn[0] == "I" else "-"
            return "%s = (uint8_t) (%s %s 1);%s" % (reg, reg, op, self.nz(reg, live))
        if mn in ("INC", "DEC"):
            op = "+" if mn == "INC" else "-"
            kind, lval, addr = self.mem(it)
            if kind == "ram":
                return "%s = (uint8_t) (%s %s 1);%s" % (lval, lval, op, self.nz(lval, live))
            return "{ uint8_t t = (uint8_t) (%s %s 1); %s%s }" % (r(it), op, self.write(it, "t"), self.nz("t", live))
        if mn in ("ADC", "SBC"):
            m = r(it) if mn == "ADC" else "(uint8_t) ~%s" % r(it)
            s = "{ uint8_t m = %s; unsigned t = A + m + fC;" % m
            if live & V:
                s += " fV = (uint8_t) (((~(A ^ m) & (A ^ t)) >> 7) & 1);"
            if live & C:
                s += " fC = (uint8_t) (t >> 8);"
            return s + " A = (uint8_t) t;%s }" % self.nz("A", live)
        if mn in ("AND", "ORA", "EOR"):
            op = {"AND": "&", "ORA": "|", "EOR": "^"}[mn]
            return "A %s= %s;%s" % (op, r(it), self.nz("A", live))
        if mn in ("CMP", "CPX", "CPY"):
            reg = {"CMP": "A", "CPX": "X", "CPY": "Y"}[mn]
            s = "{ uint8_t m = %s;" % r(it)
            if live & C:
                s += " fC = %s >= m;" % reg
            if live & (N | Z):
                s += " { uint8_t t = (uint8_t) (%s - m);%s }" % (reg, self.nz("t", live))
            return s + " (void) m; }"
        if mn == "BIT":
            s = "{ uint8_t m = %s;" % r(it)
            if live & N:
                s += " fN = m;"
            if live & V:
                s += " fV = (m >> 6) & 1;"
            if live & Z:
                s += " fZ = A & m;"
            return s + " (void) m; }"
        if mn in ("ASL", "LSR", "ROL", "ROR"):
            if mode == "acc":
                src, store = "A", "A = t;"
            else:
                src = r(it)
                store = self.write(it, "t")
            s = "{ uint8_t v = %s; uint8_t c = fC; uint8_t t;" % src
            if mn == "ASL":
                s += " t = (uint8_t) (v << 1);"
            elif mn == "LSR":
                s += " t = (uint8_t) (v >> 1);"
            elif mn == "ROL":
                s += " t = (uint8_t) ((v << 1) | c);"
            else:
                s += " t = (uint8_t) ((v >> 1) | (c << 7));"
            if live & C:
                s += " fC = (uint8_t) (%s);" % ("v >> 7" if mn in ("ASL", "ROL") else "v & 1")
            return s + " %s%s (void) c; }" % (store, self.nz("t", live))
        if mn in ("CLC", "SEC"):
            return "fC = %d;" % (mn == "SEC") if live & C else ";"
        if mn == "CLV":
            return "fV = 0;" if live & V else ";"
        if mn in ("CLI", "SEI"):
            return "fI = %d;" % (mn == "SEI")
        if mn in ("CLD", "SED"):
            return "fD = %d;" % (mn == "SED")
        if mn == "PHA":
            return "PUSH(A);"
        if mn == "PLA":
            return "A = PULL();%s" % self.nz("A", live)
        if mn == "PHP":
            return ("SYNC_FLAGS_OUT; " if self.loc else "") + "PUSH(get_p(1));"
        if mn == "PLP":
            return "set_p(PULL());" + (" SYNC_FLAGS_IN;" if self.loc else "")
        if mn == "NOP":
            return ";"
        if mn == "BRK":
            return "%scpu_brk(0x%04X);%s" % (self.so, (it["pc"] + 2) & 0xFFFF, self.si)
        if mn in BRANCH:
            t = (it["bank"], it["value"])
            go = self.goto_or_tail(local, t, here)
            if a in self.wait_loops and t in local:
                self.stats["wait_loops"] += 1
                return "if (%s) { %splatform_wait(0x%04X);%s goto L_%04X; }" % (COND[mn], self.so, t[1], self.si, t[1])
            return "if (%s) %s" % (COND[mn], go)
        if mn == "JMP":
            if mode == "ind":
                p = it["value"]
                lo_addr = p
                hi_addr = (p & 0xFF00) | ((p + 1) & 0xFF)     # the 6502 JMP ($xxFF) wrap
                if p < 0x800:
                    ptr = "(uint16_t) (RAM[0x%04X] | (RAM[0x%04X] << 8))" % (lo_addr, hi_addr)
                else:
                    ptr = "(uint16_t) (rd(0x%04X) | (rd(0x%04X) << 8))" % (lo_addr, hi_addr)
                return "{ %scall_dispatch(%s); return; }" % (self.so, ptr)
            kind, t = self.an.successors(a)[0]
            if kind == "dispatch":
                return "{ %scall_dispatch(0x%04X); return; }" % (self.so, it["value"])
            return self.goto_or_tail(local, t, here)
        if mn == "JSR":
            ret = (it["pc"] + 2) & 0xFFFF
            if (it["expr"] or "").strip() == "DynJump":
                return self.dynjump(it)
            # After the call, S must be back where it was before the push. If
            # it is higher, the callee pulled return addresses and its RTS
            # went past us: return straight away too (our caller checks the
            # same way). This covers every unwinding pattern exactly.
            kind, t = self.an.successors(a)[0]
            if kind == "calln":
                return "{ uint8_t s0 = S; PUSH16(0x%04X); %scall_dispatch(0x%04X);%s if (S != s0) return; }" % (
                    ret, self.so, it["value"], self.si)
            if t not in self.an.routines:
                self.stats["traps"] += 1
                return 'trap("JSR to untranslated code at %s");' % here
            return "{ uint8_t s0 = S; PUSH16(0x%04X); %s%s%s if (S != s0) return; }" % (
                ret, self.so, self.call(t), self.si)
        if mn == "RTS":
            return self.so + "S += 2; CHECK_RTS(); return;"
        if mn == "RTI":
            return self.so + "set_p(PULL()); S += 2; return;"
        raise ValueError("no translation for " + mn)

    def dynjump(self, it):
        """JSR DynJump with its table: do what DynJump does (pull its own
        return address, leave Y, A, flags and Temp_Var1-4 as it would), then
        jump to the entry; the target's RTS returns to our caller."""
        an = self.an
        b, pc = it["bank"], it["pc"]
        ret = (pc + 2) & 0xFFFF
        tv = [self.sym["Temp_Var%d" % i][0] for i in (1, 2, 3, 4)]
        lines = ["{ /* JSR DynJump */" + (" SYNC_OUT;" if self.loc else ""),
                 "  RAM[0x100 + S] = 0x%02X; RAM[0x100 + (uint8_t) (S - 1)] = 0x%02X;" % (ret >> 8, ret & 0xFF),
                 "  fC = A >> 7; Y = (uint8_t) (A << 1);",
                 "  RAM[0x%02X] = 0x%02X; RAM[0x%02X] = 0x%02X;" % (tv[0], ret & 0xFF, tv[1], ret >> 8),
                 "  switch (Y >> 1) {"]
        for k, (expr, v) in enumerate(an.words_from(b, pc + 3)):
            t = (an.resolve(b, v, expr), v)
            if t in an.routines:
                lines.append("  case %d: RAM[0x%02X] = 0x%02X; RAM[0x%02X] = 0x%02X; Y = (uint8_t) (Y + 2);"
                             " A = 0x%02X; fN = A; fZ = A; %s(); return;" % (
                                 k, tv[2], v & 0xFF, tv[3], v >> 8, v >> 8, self.names[t]))
        self.stats["traps"] += 1
        lines.append('  default: trap("DynJump index has no routine at bank %d $%04X");' % (b, pc))
        lines.append("  }")
        lines.append("}")
        return "\n    ".join(lines)

    # ---- routines -------------------------------------------------------------------------------

    def routine(self, e, items=None, live_override=None):
        """C for routine e (see routine_text): with the registers in locals
        if it calls nothing (Gen.loc_leaf: syncing them around every call
        makes the code too big for 640 KB)"""
        if not self.loc_leaf:
            return self.routine_text(e, items, live_override)
        stats = dict(self.stats)
        self.loc = True
        text = self.routine_text(e, items, live_override)
        self.loc = False
        calls = ("SYNC_IN", "SYNC_FLAGS", "SYNC_OUT; f_", "SYNC_OUT; call_dispatch", "DynJump", "SYNC_OUT; cpu_brk")
        if any(c in text for c in calls):
            self.stats = stats          # (counted again by the second try)
            return self.routine_text(e, items, live_override)
        self.stats["leaf"] = self.stats.get("leaf", 0) + 1
        return text

    def routine_text(self, e, items=None, live_override=None):
        """C for routine e. items: instruction dicts in emission order (default:
        the routine's own instructions); live_override: address -> flags."""
        an = self.an
        if items is None:
            items = [an.code[a] for a in an.routines[e]]
        local = {(it["bank"], it["pc"]) for it in items}
        targets = set()
        for it in items:
            if it["mnem"] in BRANCH or (it["mnem"] == "JMP" and it["mode"] == "abs"):
                targets.add((it["bank"], it["value"]))
        first = an.code[e]
        out = ["/* %s:%d, bank %d $%04X */" % (first["file"], first["line"], e[0], e[1]),
               "void %s(void)" % self.names[e], "{"]
        if self.loc:
            # The registers and N Z C V in locals, which the compiler can keep
            # in machine registers; the globals get them back around calls,
            # returns and the wait loops' NMI (the so/si strings, SYNC_* in
            # cpu.h). Hardware and memory accesses do not touch them.
            out.append("    uint8_t rA = A, rX = X, rY = Y, rN = fN, rZ = fZ, rC = fC, rV = fV;")
        out.append("    ENTER(%d, 0x%04X);" % e)
        prof = "PI(%d); " % self.ids[e] if self.profile else ""
        mnems = MNEMS
        if self.profile:
            out.append("    PROF_CALL(%d);" % self.ids[e])
        # Instructions are emitted in address order, but the routine may own
        # code below its entry (reached by branches): start at the entry.
        if (items[0]["bank"], items[0]["pc"]) != e:
            targets.add(e)
            out.append("    goto L_%04X;" % e[1])
            self.stats["entry_jumps"] = self.stats.get("entry_jumps", 0) + 1
        for i, it in enumerate(items):
            a = (it["bank"], it["pc"])
            if a in targets:
                out.append("L_%04X:" % a[1])
            live = (live_override or {}).get(a, an.live_after.get(a, ALL))
            src = "%s %s" % (it["mnem"], it["expr"] or "")
            text = self.instruction(it, live, local, e)
            if self.loc and "DynJump" not in text and "trap(" not in text:
                text = LOCAL_RE.sub(lambda m: LOCAL[m.group(1)], text)
            pm = ""
            if self.profile:
                kind = self.mem(it)[0] if it["mode"] not in ("imm", "imp", "acc", "rel", "ind") and it["mnem"] not in ("JMP", "JSR") else it["mode"]
                k = "%s %s" % (it["mnem"], kind)
                if k not in PROF_KINDS:
                    PROF_KINDS.append(k)
                pm = "PM(%d); PA(%d); " % (PROF_KINDS.index(k), len(PROF_ADDRS))
                PROF_ADDRS.append(a)
            out.append("    %-60s /* %04X %s */" % (prof + pm + text, a[1], src.strip()[:40]))
            # what follows this instruction
            if it["mnem"] in ("RTS", "RTI", "JMP") or (it["mnem"] == "JSR" and (it["expr"] or "").strip() == "DynJump"):
                continue
            nxt = (a[0], (a[1] + it["size"]) & 0xFFFF)
            if i + 1 < len(items) and (items[i + 1]["bank"], items[i + 1]["pc"]) == nxt:
                continue
            if a in an.always_taken:
                self.stats["traps"] += 1
                out.append('    trap("branch assumed always taken at bank %d $%04X was not");' % a)
                continue
            out.append("    " + self.goto_or_tail(local, nxt, "bank %d $%04X" % a))
        out.append("}")
        return "\n".join(out)

    def cloud_bug(self, e):
        """LoadLevel_LittleCloudSolidRun with the original bug (docs/TRANSLATOR.md):
        the CPU runs into the tile table and executes BIT $A22D, BRK, then
        ASL $07 from the middle of an instruction, then continues normally."""
        an = self.an
        b = e[0]

        def synth(pc, mnem, mode, value, size, expr):
            return dict(kind="ins", bank=b, pc=pc, mnem=mnem, mode=mode, value=value, size=size,
                        expr=expr, file="(decoded from ROM bytes)", line=0, labels=[])
        items = [an.code[e], an.code[(b, e[1] + 2)],              # LDX #$01, BEQ (never taken)
                 synth(0xCFD4, "BIT", "abs", 0xA22D, 3, "$A22D (table bytes 2C 2D A2)"),
                 synth(0xCFD7, "BRK", "imp", None, 2, "(byte 00)"),
                 synth(0xCFD9, "ASL", "zp", 0x07, 2, "<$07 (bytes 06 07)"),
                 synth(0xCFDB, "AND", "imm", 0x0F, 2, "#$0F")]
        pc = 0xCFDD
        while True:
            it = an.code[(b, pc)]
            items.append(it)
            if it["mnem"] == "RTS":
                break
            pc += it["size"]
        live = {(b, it["pc"]): ALL for it in items[:6]}
        text = self.routine(e, items, live)
        return text.replace("void %s(void)\n{" % self.names[e],
                            "void %s(void)\n{\n    /* Original game bug, kept on purpose: see docs/TRANSLATOR.md. */"
                            % self.names[e], 1)


STORE_LIMIT = 0xFFF0        # one 16-bit far segment per store


# Banks kept whole: always mapped, and the original reads some of their
# instruction bytes as data (LevelJct_GetVScreenH reads past the end of
# PRG030_9E6C; level layout pointers of the bonus panels land in bank 30
# code). Found by the ROM read checks under lockstep.
ROM_WHOLE_BANKS = (30, 31)
NOT_READS = ("STA", "STX", "STY", "JMP", "JSR")


def layout_rom(asm, code, rom_bank):
    """Keep only the ROM bytes the code can read, stored compactly: each
    bank's kept runs back to back, banks packed into a few arrays
    ("stores", one 16-bit far segment each).

    Kept: data items; the gap bytes of tables read as Label-1,X (index 0
    reads the instruction byte before the table, and the original uses it);
    the banks in ROM_WHOLE_BANKS. code: the analysis' instructions;
    rom_bank(it, window): the bank an instruction reads (Gen.rom_bank).

    Returns (stores, banks): stores is a list of bytearrays; banks[b] =
    (store index, runs), runs a sorted list of (start, end, pos): bank
    offsets start..end-1 are store bytes pos..pos+end-start-1."""
    kept = [bytearray(BANK_SIZE) for _ in range(32)]
    for it in asm.items:
        if it["kind"] in ("data", "word") and it["bank"] is not None:
            o = it["pc"] & (BANK_SIZE - 1)
            for i in range(len(it["data"])):
                kept[it["bank"]][o + i] = 1
    for b in ROM_WHOLE_BANKS:
        kept[b][:] = b"\x01" * BANK_SIZE
    for it in code.values():
        v = it.get("value")
        if it["mode"] not in ("absx", "absy") or it["mnem"] in NOT_READS or v is None or v < 0x8000:
            continue
        b = rom_bank(it, v >> 13)
        off = v & (BANK_SIZE - 1)
        if b is None or kept[b][off]:
            continue
        nxt = next((o for o in range(off + 1, min(off + 256, BANK_SIZE)) if kept[b][o]), None)
        if nxt is not None:
            kept[b][off:nxt] = b"\x01" * (nxt - off)
    runs = []
    for b in range(32):
        rs, o = [], 0
        while o < BANK_SIZE:
            if kept[b][o]:
                e = o
                while e < BANK_SIZE and kept[b][e]:
                    e += 1
                rs.append((o, e))
                o = e
            else:
                o += 1
        runs.append(rs)
    stores, banks = [], [None] * 32
    for b in sorted(range(32), key=lambda b: -sum(kept[b])):       # first fit, largest first
        n = sum(kept[b])
        k = next((k for k, st in enumerate(stores) if len(st) + n <= STORE_LIMIT), None)
        if k is None:
            stores.append(bytearray())
            k = len(stores) - 1
        out = []
        for a, e in runs[b]:
            out.append((a, e, len(stores[k])))
            stores[k] += asm.prg[b * BANK_SIZE + a:b * BANK_SIZE + e]
        banks[b] = (k, out)
    return stores, banks


def find_run(runs, off, indexed):
    """The data run an access at bank offset off reads: the one containing
    off, or for an indexed access one starting within 255 bytes after it
    (tables addressed as Label-1). None if there is none."""
    for r in runs:
        if r[0] <= off < r[1]:
            return r
    if indexed:
        for r in runs:
            if off < r[0] <= off + 255:
                return r
    return None


def c_bytes(data):
    rows = []
    for i in range(0, len(data), 16):
        rows.append("    " + ", ".join("0x%02X" % x for x in data[i:i + 16]))
    return ",\n".join(rows)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out", default=os.path.join(ROOT, "build", "gen"))
    ap.add_argument("--profile", action="store_true",
                    help="count the instructions and calls of each routine (PC builds with -dSMB3_PROFILE)")
    ap.add_argument("--asm", default="",
                    help="banks to write as 8086 assembly (gen_asm.py): comma-separated numbers or 'all' "
                         "(16-bit DOS builds only; use another --out than the PC's)")
    ap.add_argument("--no-native", action="store_true",
                    help="translate the routines native.py does in the port's own code too (to compare)")
    ap.add_argument("--asm-trace", action="store_true",
                    help="the assembly records routine entries in the debug trace (build_dos.py --checks)")
    args = ap.parse_args()
    os.makedirs(args.out, exist_ok=True)

    asm = Assembler(ROOT)
    asm.assemble()
    an = analyze.Analysis(asm)
    an.find_entries()
    an.find_dispatch()
    an.find_mapped_calls()
    an.build_routines()
    an.check_flow()
    an.stack_tricks()
    an.must_writes()
    an.may_writes()
    if args.asm == "all":
        asm_banks = set(range(32))
    else:
        asm_banks = {int(x) for x in args.asm.split(",") if x.strip()}
    # routines done in the port's own C (native.py, src/core/native.c): no
    # body generated; in an assembly bank they are routines in C all the same
    native_c = {e for e in an.routines if an.routine_name(e) in native.NATIVE_C}
    assert len(native_c) == len(native.NATIVE_C)
    if args.no_native:
        native_c = set()
        native.NATIVE_ASM = ()

    def in_asm(e):
        return e[0] in asm_banks and e not in native_c

    # (8086 assembly: a routine there hands back in AH the flags its
    # caller needs where no code of an assembly caller merges them back:
    # tail calls, calls through tables, calls from C; see liveness)
    an.liveness(carried=(lambda e, t, kind: in_asm(t) and
                         (kind != "call" or not in_asm(e))) if asm_banks else None)
    g = Gen(an)
    g.profile = args.profile
    ag = None
    if asm_banks:
        from gen_asm import AsmGen
        ag = AsmGen(an, asm_banks, trace=args.asm_trace, native_c=native_c, symbols=asm.symbols)

    cloud = next(e for e in an.routines if an.routine_name(e) == "LoadLevel_LittleCloudSolidRun")
    by_bank = {}
    for e in sorted(an.routines):
        by_bank.setdefault(e[0], []).append(e)

    hdr = ["/* Generated by tools/xlat/gen_c.py from the SMB3 disassembly. Do not edit. */",
           "#ifndef ROUTINES_H", "#define ROUTINES_H", "#include <stdint.h>", "",
           "/* ROM data is far data in 16-bit builds (256 KB does not fit a 64 KB segment) */",
           "#ifndef ROMDATA", "#if defined(__I86__) || defined(_M_I86)", "#define ROMDATA __far",
           "#else", "#define ROMDATA", "#endif", "#endif", "",
           "/* kind 1: fn is a routine in 8086 assembly (gen_asm.py), run through asm_call */",
           "struct routine_entry { uint8_t bank; uint16_t addr; void (*fn)(void); uint8_t kind; };",
           "void asm_call(void (*fn)(void));                 /* src/core/asmcall.asm */",
           "extern const struct routine_entry ROMDATA routine_table[];   /* far in 16-bit builds */",
           "extern const unsigned routine_count;",
           "void vector_nmi(void);", "void vector_reset(void);", "void vector_irq(void);", ""]
    stores, rbanks = layout_rom(asm, an.code, g.rom_bank)
    assert len(stores) <= 4, "SMB3.BIN's header has room for 4 stores"
    # the runs in store order (PRG bank, offsets start..end-1): how mkbin.c
    # makes each store from the ROM; the layout's ID (a CRC of it), which
    # SMB3.BIN must carry for this game
    runs_in_order = sorted(((k, pos, b, a, e) for b in range(32) for k in [rbanks[b][0]]
                            for a, e, pos in rbanks[b][1]))
    blob = struct.pack("<%dH" % len(stores), *(len(st) for st in stores))
    for k, pos, b, a, e in runs_in_order:
        blob += struct.pack("<BBHHH", k, b, a, e, pos)
    layout_id = zlib.crc32(blob) & 0xFFFFFFFF
    prg_crc = zlib.crc32(bytes(asm.prg)) & 0xFFFFFFFF
    # the world maps' tables (bank 12) and the layouts the cheat menu names
    # its places by (src/dos/warps.c, as tools/warptab.py)
    map_syms = ["Map_ByXHi_InitIndex", "Map_ByRowType", "Map_ByScrCol", "Map_LevelLayouts", "Map_Tile_Layouts"]
    for name in map_syms:
        assert asm.symbols[name][1] == 12, (name, asm.symbols[name])
    layout_syms = ["W7I1L", "W7I2L", "W8T1L", "W8T2L", "W8BSL", "W8AirshipL"]
    g.rom = rbanks
    if ag:
        ag.rom = rbanks
    hdr += ["/* The PRG banks' data bytes, compact (layout_rom in gen_c.py). Bank b's",
            "   offsets ROM_RUNS[i].start..end-1, for i from ROM_BANK_RUN[b] to",
            "   ROM_BANK_RUN[b + 1] - 1, are ROM_STORES[ROM_BANK_STORE[b]] bytes from",
            "   ROM_RUNS[i].pos. Reads the generator can place use ROMD (cpu.h). */",
            "struct rom_run { uint16_t start, end, pos; };",
            "extern const struct rom_run ROM_RUNS[];",
            "extern const uint16_t ROM_BANK_RUN[33];",
            "extern const uint8_t ROM_BANK_STORE[32];",
            "extern const uint8_t ROMDATA *const ROM_STORES[%d];" % len(stores)]
    hdr += ["extern const uint8_t ROMDATA ROM_STORE_%d[%d];" % (k, len(st)) for k, st in enumerate(stores)]
    hdr += ["", "/* The DOS game reads the stores from SMB3.BIN at start (src/dos/assets.c;",
            "   tools/mkbin.c makes it from the ROM, whose PRG has CRC32 ROM_PRG_CRC):",
            "   the file must have this layout's ID */",
            "#define ROM_NSTORES %d" % len(stores),
            "#define ROM_STORE_SIZES { %s }" % ", ".join("%du" % len(st) for st in stores),
            "#define ROM_LAYOUT_ID 0x%08XUL" % layout_id,
            "#define ROM_PRG_CRC 0x%08XUL" % prg_crc,
            "", "/* The world maps' tables, in bank 12, and the level layouts the cheat",
            "   menu names places by (src/dos/warps.c) */"]
    hdr += ["#define SYM_%s 0x%04X" % (n, asm.symbols[n][0]) for n in map_syms + layout_syms]
    hdr += native.native_defines(an, asm.symbols)
    hdr += [""] + ["void %s(void);" % g.names[e] for e in sorted(an.routines)]
    if ag:
        hdr += [""] + ["void %s(void);" % ag.aname(e)[:-1] for e in sorted(an.routines) if in_asm(e)]
    hdr += ["", "#endif"]
    with open(os.path.join(args.out, "routines.h"), "w") as f:
        f.write("\n".join(hdr) + "\n")

    total_lines = 0
    for old in glob.glob(os.path.join(args.out, "bank*.c")) + glob.glob(os.path.join(args.out, "bank*.asm")):
        os.remove(old)
    # routines in C that reach routines in assembly (they need C entries)
    from_c = set()
    if ag:
        for e, addrs in an.routines.items():
            if e[0] in asm_banks:
                continue                # (natives call nothing: they need none)
            for a in addrs:
                for kind, t in an.successors(a):
                    if t in an.routines and in_asm(t) and t != e:
                        from_c.add(t)
                    if kind in ("calln", "dispatch"):
                        from_c.update(t2 for t2 in an.dispatch.get(a, []) if in_asm(t2))
    for b, es in sorted(by_bank.items()):
        es = [e for e in es if e not in native_c]
        if b in asm_banks:
            text = ag.bank_file(b, es, cloud, [e for e in es if e in from_c])
            total_lines += text.count(chr(10))
            with open(os.path.join(args.out, "bank%02d.asm" % b), "w") as f:
                f.write(text)
            continue
        body = ["/* Generated by tools/xlat/gen_c.py from the SMB3 disassembly. Do not edit. */",
                "/* Bank %d */" % b, '#include "cpu.h"', '#include "routines.h"', '#include "hw_stub.h"', ""]
        for e in es:
            body.append(g.cloud_bug(e) if e == cloud else g.routine(e))
            body.append("")
        text = "\n".join(body)
        total_lines += text.count("\n")
        with open(os.path.join(args.out, "bank%02d.c" % b), "w") as f:
            f.write(text)

    vec = {v: k for k, v in an.vectors.items()}
    # The routine table serves call_dispatch only: the targets of the jumps
    # and calls whose target is found at run time (through a pointer, or in a
    # switched bank window), as the analysis lists them for each (13 places;
    # the 14th, DynJump's own JMP (Temp_Var3), is in no routine: JSR DynJump
    # is translated in place). 284 of the 1,931 routines: 16 KB less resident
    # data in the 16-bit build.
    dispatched = set()
    for a, it in an.code.items():
        if an.owner.get(a) is None or (it["mnem"] == "JSR" and (it["expr"] or "").strip() == "DynJump"):
            continue                    # (DynJump's tables: jumped to directly, see dynjump)
        for kind, t in an.successors(a):
            if kind in ("dispatch", "calln"):
                dispatched.update(an.dispatch.get(a, []))
    tab = ["/* Generated by tools/xlat/gen_c.py from the SMB3 disassembly. Do not edit. */",
           '#include "cpu.h"', '#include "routines.h"', "",
           "const struct routine_entry ROMDATA routine_table[] = {"]
    for e in sorted(dispatched):
        if in_asm(e):
            tab.append("    { %d, 0x%04X, %s, 1 }," % (e[0], e[1], ag.aname(e)[:-1]))
        else:
            tab.append("    { %d, 0x%04X, %s, 0 }," % (e[0], e[1], g.names[e]))
    tab.append("};")
    tab.append("const unsigned routine_count = %d;" % len(dispatched))
    tab.append("")
    for name, key in (("nmi", "vector NMI"), ("reset", "vector RESET"), ("irq", "vector IRQ")):
        if in_asm(vec[key]):
            tab.append("void vector_%s(void) { asm_call(%s); }" % (name, ag.aname(vec[key])[:-1]))
        else:
            tab.append("void vector_%s(void) { %s(); }" % (name, g.names[vec[key]]))
    tab.append("")
    # data runs of each bank, for reads placed at run time (rom_read)
    tab.append("const struct rom_run ROM_RUNS[] = {")
    first, n = [], 0
    for b in range(32):
        first.append(n)
        for a, e, pos in rbanks[b][1]:
            tab.append("    { 0x%04X, 0x%04X, 0x%04X },   /* bank %d */" % (a, e, pos, b))
            n += 1
    first.append(n)
    tab.append("};")
    tab.append("const uint16_t ROM_BANK_RUN[33] = { %s };" % ", ".join(str(x) for x in first))
    tab.append("const uint8_t ROM_BANK_STORE[32] = { %s };" % ", ".join(str(rbanks[b][0]) for b in range(32)))
    tab.append("const uint8_t ROMDATA *const ROM_STORES[%d] = { %s };" % (
        len(stores), ", ".join("ROM_STORE_%d" % k for k in range(len(stores)))))
    if ag:
        # each instruction's usual-path length in 8086 instructions and the C
        # helpers it calls, for tools/asmcost.py
        with open(os.path.join(args.out, "asmcost.txt"), "w") as f:
            for c in ag.costs:
                f.write("%02X %04X %s %s %d %s" % c + chr(10))
    with open(os.path.join(args.out, "tables.c"), "w") as f:
        f.write("\n".join(tab) + "\n")
    if args.profile:
        pn = ["/* Generated by tools/xlat/gen_c.py --profile. */", '#include "cpu.h"', "",
              "const unsigned prof_count = %d;" % len(an.routines),
              "unsigned long prof_ins[%d], prof_calls[%d];" % (len(an.routines), len(an.routines)),
              "const char *const prof_names[] = {"]
        pn += ['    "%s",' % g.names[e] for e in sorted(an.routines)]
        pn.append("};")
        pn.append("const unsigned long prof_rkey[] = {")
        pn += ["    0x%02X%04XUL," % e for e in sorted(an.routines)]
        pn.append("};")
        pn.append("const unsigned prof_naddrs = %d;" % len(PROF_ADDRS))
        pn.append("unsigned long prof_addr[%d];" % len(PROF_ADDRS))
        pn.append("const unsigned long prof_addr_key[] = {")
        pn += ["    0x%02X%04XUL," % a for a in PROF_ADDRS]
        pn.append("};")
        pn.append("const unsigned prof_nkinds = %d;" % len(PROF_KINDS))
        pn.append("unsigned long prof_kind[%d];" % len(PROF_KINDS))
        pn.append("const char *const prof_kind_names[] = {")
        pn += ['    "%s",' % k for k in PROF_KINDS]
        pn.append("};")
        with open(os.path.join(args.out, "profnames.c"), "w") as f:
            f.write(chr(10).join(pn) + chr(10))
    else:
        for old in glob.glob(os.path.join(args.out, "profnames.c")):
            os.remove(old)

    # the packed ROM data, one file per store (each its own far segment in
    # 16-bit builds); remove the files of earlier layouts
    for old in glob.glob(os.path.join(args.out, "rom*.c")) + glob.glob(os.path.join(args.out, "loaded", "rom*.c")):
        os.remove(old)
    os.makedirs(os.path.join(args.out, "loaded"), exist_ok=True)
    for k, st in enumerate(stores):
        # the DOS game's: the same arrays, empty (filled from SMB3.BIN)
        rom = ["/* Generated by tools/xlat/gen_c.py: store %d's space, filled from SMB3.BIN" % k,
               "   at start (src/dos/assets.c). (No routines.h here: it declares the store",
               "   const, for the code that reads it.) */",
               "#include <stdint.h>", "",
               "#if defined(__I86__) || defined(_M_I86)", "#define ROMDATA __far", "#else",
               "#define ROMDATA", "#endif", "",
               "uint8_t ROMDATA ROM_STORE_%d[%d];" % (k, len(st))]
        with open(os.path.join(args.out, "loaded", "romspace%d.c" % k), "w") as f:
            f.write("\n".join(rom) + "\n")
    lay = ["/* Generated by tools/xlat/gen_c.py: how SMB3.BIN's PRG data is taken from",
           "   the ROM (tools/mkbin.c). Offsets only: no data of the ROM. */", "",
           "#define ROM_NSTORES %d" % len(stores),
           "static const unsigned short rom_store_size[%d] = { %s };" % (
               len(stores), ", ".join("%du" % len(st) for st in stores)),
           "#define ROM_LAYOUT_ID 0x%08XUL" % layout_id,
           "#define ROM_PRG_CRC 0x%08XUL" % prg_crc, "",
           "/* the stores' bytes in order: PRG bank (8 KB), offsets start..end-1 */",
           "#define ROM_LAYOUT_RUNS %d" % len(runs_in_order),
           "static const struct { unsigned char store, bank; unsigned short start, end; } rom_layout[%d] = {" % (
               len(runs_in_order))]
    lay += ["    { %d, %d, 0x%04X, 0x%04X }," % (k, b, a, e) for k, pos, b, a, e in runs_in_order]
    lay += ["};"]
    with open(os.path.join(args.out, "romlayout.h"), "w") as f:
        f.write("\n".join(lay) + "\n")
    for k, st in enumerate(stores):
        users = ", ".join(str(b) for b in range(32) if rbanks[b][0] == k)
        rom = ["/* Generated by tools/xlat/gen_c.py: packed PRG data (banks %s). */" % users,
               '#include "routines.h"', "",
               "const uint8_t ROMDATA ROM_STORE_%d[%d] = {" % (k, len(st)), c_bytes(st), "};"]
        with open(os.path.join(args.out, "romstore%d.c" % k), "w") as f:
            f.write("\n".join(rom) + "\n")
    print("ROM data: %d of 256 KB kept, in stores of %s bytes" % (
        sum(len(st) for st in stores) // 1024, " + ".join("%d" % len(st) for st in stores)))

    # For the PC test tools (lockstep): RAM variable names and wait loop
    # extents, as text so the generated C stays free of debug data.
    dbg = []
    for it in asm.items:
        if it["kind"] == "ds" and it["bank"] is None and (it["pc"] < 0x800 or 0x6000 <= it["pc"] < 0x8000):
            for lab in it["labels"]:
                if "." not in lab:
                    dbg.append("ram %04X %d %s" % (it["pc"], it["size"], lab))
    for a in sorted(g.wait_loops):
        dbg.append("wait %d %04X %04X" % (a[0], an.code[a]["value"], a[1] + an.code[a]["size"]))
    for e in sorted(an.routines):
        dbg.append("rtn %d %04X %s" % (e[0], e[1], an.routine_name(e)))
    with open(os.path.join(args.out, "debug_syms.txt"), "w") as f:
        f.write("\n".join(dbg) + "\n")

    print("routines: %d in %d bank files, %d lines of C" % (len(an.routines), len(by_bank), total_lines))
    print("wait loops hooked: %d; tail calls: %d; traps: %d" % (
        g.stats["wait_loops"], g.stats["tail"], g.stats["traps"]))
    print("routines whose entry is not their lowest address: %d" % g.stats.get("entry_jumps", 0))
    print("routines with the registers in locals (calling nothing): %d" % g.stats.get("leaf", 0))


if __name__ == "__main__":
    main()
