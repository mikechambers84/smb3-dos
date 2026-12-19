"""The 8086 assembly back end of the translator (see docs/TRANSLATOR.md,
"Stage 6"). gen_c.py writes a bank as bankNN.asm with this instead of C
when asked (--asm); the C back end stays the reference.

Conventions of the generated routines (8086 instructions only):

- A in AL, X in BX and Y in CX (BH and CH always 0, so BX and CX index
  memory). AH, DX, SI, DI and ES are scratch. DS = DGROUP; BP is the
  traceable frame the overlay manager walks (inc bp / push bp / mov bp,sp).
- The 6502 N, Z and C are the 8086 SF, ZF and CF wherever they are live
  (the analysis's liveness). V is always in memory (fV, as the C runtime
  keeps it), so the 8086 OF never needs keeping; I and D too.
- Between generated routines the registers stay in registers; N Z C cross
  a call or return in AH (lahf/sahf) when the other side reads them.
- Each routine's entry is a_NAME (C: void a_NAME(void), symbol a_NAME_).
  C calls them through asm_call (src/core/asmcall.asm), which loads the
  registers from the globals A, X, Y, fN, fZ, fC and stores them back. A
  call from a generated routine to the C runtime or to a routine left in
  C gives the globals the registers first and takes them back after.
- The 6502 stack is kept exactly as by the C back end (return addresses
  pushed, S checked after each call), so unwinding works the same.
"""
import collections
import re

from analyze import N, Z, C, V, BRANCH, WRITES
from gen_c import Gen, find_run
import native

NZC = N | Z | C
JCC = {"BEQ": "jz", "BNE": "jnz", "BMI": "js", "BPL": "jns", "BCS": "jc", "BCC": "jnc"}
INV = {"jz": "jnz", "jnz": "jz", "js": "jns", "jns": "js", "jc": "jnc", "jnc": "jc"}
REG = {"A": "al", "X": "bl", "Y": "cl"}


def h(v):
    """An assembler number"""
    return "0%Xh" % v


class AsmGen(Gen):
    def __init__(self, an, asm_banks, trace=False, native_c=(), symbols=None):
        super().__init__(an)
        self.asm_banks = set(asm_banks)
        self.native_c = set(native_c)   # routines done in C (native.py): called as routines in C
        self.symbols = symbols or {}    # the disassembly's (native.py's bodies use them)
        self.trace = trace              # record routine entries (SMB3_CHECKS builds)
        self.costs = []                 # (bank, pc, mnemonic, kind, instructions, helpers): asmcost.py
        self.cold_lines, self.helpers = 0, []
        self.call_analysis()
        self.cur_leaf = False
        self.externs = set()            # far procedures this file calls
        self.strings = []               # trap messages (near data)

    def call_analysis(self):
        """may_unwind: routines after whose return S may not be where it was
        before the JSR (they, or what they call or jump to, pull return
        addresses, return with something else pushed, set S, return by RTI,
        or go where the analysis cannot follow); a JSR to any other needs no
        S check. leaf: routines that call nothing that could load an
        overlay section while they run (no JSR but DynJump's table jumps, no
        wait loop, whose NMI runs game code, no BRK, no jump through an
        unknown table): they need no traceable frame. Tail jumps are fine:
        the frame is gone before them."""
        an = self.an
        base, edges = set(an.unwinders) | set(an.odd_rts), collections.defaultdict(set)
        self.leaf = set()
        for e, addrs in an.routines.items():
            leaf = True
            for a in addrs:
                it = an.code[a]
                mn = it["mnem"]
                if mn in ("TXS", "RTI", "BRK"):
                    base.add(e)
                if mn == "BRK" or (mn == "JSR" and (it["expr"] or "").strip() != "DynJump") or a in self.wait_loops:
                    leaf = False
                for kind, t in an.successors(a):
                    if kind in ("dispatch", "calln"):
                        tgts = an.dispatch.get(a, [])
                        if not tgts:
                            base.add(e)
                        if not (mn == "JSR" and (it["expr"] or "").strip() == "DynJump"):
                            leaf = False        # (through call_dispatch, the frame still there)
                        edges[e].update(tgts)
                    elif kind in ("call", "jump", "branch", "fall") and t is not None and an.owner.get(t) != e:
                        if t in an.routines:
                            edges[e].add(t)
                        elif t in an.code:
                            base.add(e)             # into another routine's middle: not followed
            if leaf:
                self.leaf.add(e)
        # S may move after e if e or anything it reaches is in base
        rev = collections.defaultdict(set)
        for e, ts in edges.items():
            for t in ts:
                rev[t].add(e)
        self.may_unwind = set(base)
        work = list(base)
        while work:
            t = work.pop()
            for e in rev[t]:
                if e not in self.may_unwind:
                    self.may_unwind.add(e)
                    work.append(e)

    def leave(self):
        """The lines that drop this routine's frame (none for a leaf)"""
        return [] if self.cur_leaf else ["mov sp,bp", "pop bp", "dec bp"]

    def is_asm(self, e):
        return e[0] in self.asm_banks and e not in self.native_c

    def aname(self, e):
        """The symbol of routine e's assembly entry"""
        return "a_%s_" % self.names[e][2:]

    def cname(self, e):
        return self.names[e] + "_"

    # ---- per-routine state ------------------------------------------------------------

    def label(self, kind="L"):
        self.nlab += 1
        return "%s%d_%d" % (kind, self.rid, self.nlab)

    def emit(self, *lines):
        self.out.extend("        " + l if not l.endswith(":") else l for l in lines)

    def cold(self, n):
        """The last n instruction lines are off the usual path (for the cost
        estimate, tools/asmcost.py)"""
        self.cold_lines += n

    def far(self, sym):
        if sym not in self.local_procs:
            self.externs.add(sym)
        return sym

    # ---- syncing with the C globals ----------------------------------------------------

    def sync_out(self):
        """The registers and N Z C to the globals (flags kept)"""
        self.emit("lahf",
                  "mov byte ptr _A,al", "mov byte ptr _X,bl", "mov byte ptr _Y,cl",
                  "mov dl,ah", "and dl,80h", "mov byte ptr _fN,dl",        # N: bit 7
                  "mov dl,ah", "and dl,1", "mov byte ptr _fC,dl",          # C
                  "mov dl,ah", "not dl", "rol dl,1", "rol dl,1", "and dl,1",
                  "mov byte ptr _fZ,dl",                                     # Z: fZ = 0 when set
                  "sahf")

    def sync_in(self):
        """The registers and N Z C from the globals"""
        l = self.label()
        self.emit("mov al,byte ptr _A", "mov bl,byte ptr _X", "mov bh,0", "mov cl,byte ptr _Y", "mov ch,0",
                  "mov ah,byte ptr _fN", "and ah,80h", "mov dl,byte ptr _fC", "and dl,1", "or ah,dl",
                  "cmp byte ptr _fZ,0", "jnz %s" % l, "or ah,40h", "%s:" % l, "sahf")

    def c_call(self, func, ax=None, dx=None, keep_a=True, keep_flags=True):
        """Call a C function (Watcom: AX, DX arguments; BX, CX, SI, DI kept;
        AX, DX, ES and the flags not). ax/dx: how to set them, as lines."""
        if keep_flags:
            self.emit("pushf")
        if keep_a:
            self.emit("push ax")
        for l in (dx or []):
            self.emit(l)
        for l in (ax or []):
            self.emit(l)
        self.emit("call far ptr %s" % self.far(func))
        self.helpers.append(func)
        if keep_a:
            self.emit("pop ax")
        if keep_flags:
            self.emit("popf")
        self.es = None

    # ---- memory ---------------------------------------------------------------------------

    def simple(self, it):
        """A memory operand that needs no flag-touching code to reach, as
        (setup lines, operand, ROM store or None), or None: zero page,
        absolute and indexed RAM/WRAM within range, ROM tables. Y-indexed
        ones need SI = Y first. use() emits the setup."""
        mode, v = it["mode"], it["value"]
        if mode == "zp":
            return [], "byte ptr _RAM+%s" % h(v & 0xFF), None
        if mode in ("zpx", "zpy"):
            z = v & 0xFF
            if z == 0:
                return ([], "byte ptr _RAM[bx]", None) if mode == "zpx" else (["mov si,cx"], "byte ptr _RAM[si]", None)
            # (z + index) & 0xFF: LEA and MOV leave the flags alone (DX used)
            setup = ["lea dx,[bx+%s]" % h(z)] if mode == "zpx" else ["mov si,cx", "lea dx,[si+%s]" % h(z)]
            return setup + ["mov dh,0", "mov si,dx"], "byte ptr _RAM[si]", None
        if mode not in ("abs", "absx", "absy"):
            return None
        span = 0 if mode == "abs" else 255
        ix, setup = "", []
        if mode == "absx":
            ix = "[bx]"
        elif mode == "absy":
            ix, setup = "[si]", ["mov si,cx"]
        if v + span < 0x800:
            return setup, "byte ptr _RAM+%s%s" % (h(v), ix), None
        if 0x6000 <= v and v + span < 0x8000:
            return setup, "byte ptr _WRAM+%s%s" % (h(v - 0x6000), ix), None
        if v >= 0x8000 and (v >> 13) == ((v + span) >> 13):
            w, off = v >> 13, v & 0x1FFF
            b = self.rom_bank(it, w)
            if b is not None:
                k, runs = self.rom[b]
                r = find_run(runs, off, bool(span))
                if r:
                    c = r[2] + off - r[0]
                    return setup, "byte ptr es:_ROM_STORE_%d+%s%s" % (k, h(c), ix), k
        return None

    def use(self, s):
        """Emit a simple operand's setup (and ES for a ROM store); its operand"""
        setup, operand, k = s
        self.emit(*setup)
        if k is not None and self.es != k:
            self.emit("mov dx,seg _ROM_STORE_%d" % k, "mov es,dx")
            self.es = k
            self.uses_rom.add(k)
        return operand

    def address(self, it):
        """Lines that put the operand's address in SI (they touch flags)"""
        mode, v = it["mode"], it["value"]
        if mode in ("zpx", "zpy"):
            return ["mov dl,%s" % ("bl" if mode == "zpx" else "cl"), "add dl,%s" % h(v & 0xFF),
                    "mov dh,0", "mov si,dx"]
        if mode == "indy":
            z = v & 0xFF
            if z == 0xFF:
                load = ["mov dl,byte ptr _RAM+0FFh", "mov dh,byte ptr _RAM", "mov si,dx"]
            else:
                load = ["mov si,word ptr _RAM+%s" % h(z)]
            return load + ["add si,cx"]
        if mode == "indx":
            z = v & 0xFF
            return ["mov dl,bl", "add dl,%s" % h(z), "mov dh,0", "mov di,dx",
                    "mov dl,byte ptr _RAM[di]", "inc di", "and di,0FFh", "mov dh,byte ptr _RAM[di]", "mov si,dx"]
        idx = {"abs": None, "absx": "bx", "absy": "cx"}[mode]
        return ["mov si,%s" % h(v)] + (["add si,%s" % idx] if idx else [])

    def read_into(self, dst, it):
        """Read the 6502 operand into 8-bit register dst (al, bl, cl or dl);
        returns 1 if the flags were touched"""
        if it["mode"] == "imm":
            self.emit("mov %s,%s" % (dst, h(it["value"] & 0xFF)))
            return 0
        s = self.simple(it)
        if s:
            self.emit("mov %s,%s" % (dst, self.use(s)))
            return 0
        kind = self.mem(it)[0]
        if kind == "hw":
            self.hw_read(dst, it)
            return 1
        # anywhere: RAM and WRAM inline, the rest through rd()
        self.emit(*self.address(it))
        self.mem_dispatch(dst, None)
        return 1

    def mem_dispatch(self, dst, src):
        """Read into dst (src None) or write src at the address in SI"""
        hi, oth, done = self.label(), self.label(), self.label()
        self.emit("cmp si,2000h", "jae %s" % hi, "and si,7FFh")
        self.emit("mov %s,byte ptr _RAM[si]" % dst if src is None else "mov byte ptr _RAM[si],%s" % src)
        self.emit("jmp %s" % done, "%s:" % hi, "lea di,[si-6000h]", "cmp di,2000h", "jae %s" % oth)
        self.emit("mov %s,byte ptr _WRAM[di]" % dst if src is None else "mov byte ptr _WRAM[di],%s" % src)
        self.emit("jmp %s" % done, "%s:" % oth)
        n0 = len(self.out)
        h0 = len(self.helpers)
        if src is None:
            # (rd_fast, src/core/asmcall.asm: ROM through cpu.c's page table
            # without C's register saves; the rest through rd_)
            if dst == "al":
                self.c_call("rd_fast_", ax=["mov ax,si"], keep_a=False, keep_flags=False)
            else:
                self.emit("push ax")
                self.c_call("rd_fast_", ax=["mov ax,si"], keep_a=False, keep_flags=False)
                self.emit("mov %s,al" % dst, "pop ax")
        else:
            self.c_call("wr_", dx=["mov dl,%s" % src], ax=["mov ax,si"], keep_flags=False)
        self.cold(5 + sum(1 for l in self.out[n0:] if l.startswith("        ")))
        del self.helpers[h0:]               # (the usual path calls nothing)
        self.emit("%s:" % done)

    def hw_data(self, *names):
        """Byte globals of the hardware stub (src/pc/hw_stub.c) this file uses"""
        self.hw_globals.update(names)

    def hw_read(self, dst, it):
        """A hardware register into dst (the flags touched). At a known
        address as the C back end does it (HW_R* in hw_stub.h): the joypad
        and $2002 inline, $2007 to its function, the rest read as 0;
        indexed through hw_read."""
        reg = self.hw_reg(it)
        if reg == "4016":           # HW_R4016: the next bit of the latched buttons
            self.hw_data("_hw_pad_shift", "_hw_pad_bit")
            self.emit("mov %s,byte ptr _hw_pad_shift" % dst, "and %s,1" % dst, "mov byte ptr _hw_pad_bit,%s" % dst,
                      "shr byte ptr _hw_pad_shift,1", "or byte ptr _hw_pad_shift,80h")
            return
        if reg == "2002":           # hw_r2002: the status, vblank cleared, the write toggle reset
            self.hw_data("_hw_ppu_status", "_hw_w")
            self.emit("mov %s,byte ptr _hw_ppu_status" % dst, "and byte ptr _hw_ppu_status,7Fh",
                      "mov byte ptr _hw_w,0")
            return
        if reg is not None and reg != "2007":
            self.emit("mov %s,0" % dst)
            return
        if reg == "2007":
            if dst == "al":
                self.c_call("hw_r2007_", keep_a=False, keep_flags=False)
            else:
                self.emit("push ax")
                self.c_call("hw_r2007_", keep_a=False, keep_flags=False)
                self.emit("mov %s,al" % dst, "pop ax")
            return
        kind, lval, addr = self.mem(it)
        if it["mode"] == "abs":
            ax = ["mov ax,%s" % h(it["value"])]
        else:
            ax = self.address(it) + ["mov ax,si"]
        if dst == "al":
            self.c_call("hw_read_", ax=ax, keep_a=False, keep_flags=False)
        else:
            self.emit("push ax")
            self.c_call("hw_read_", ax=ax, keep_a=False, keep_flags=False)
            self.emit("mov %s,al" % dst, "pop ax")

    def rmw(self, it, keep_flags, ops):
        """A read-modify-write of memory not simple() reaches: the value in
        DL, ops applied (they set the flags it leaves). The address goes in
        SI once; mem_dispatch keeps it usable for the write (rd() keeps SI;
        RAM's masking keeps it below $2000). keep_flags: the flags kept for
        the ops (CF in for ROL/ROR, CF kept for INC/DEC)."""
        kind = self.mem(it)[0]
        if kind in ("hw", "rom"):
            if it["mode"] != "abs":
                raise ValueError("read-modify-write of an indexed register at bank %d $%04X"
                                 % (it["bank"], it["pc"]))
            if keep_flags:
                self.emit("pushf")
            self.read_into("dl", it)
            if keep_flags:
                self.emit("popf")
            self.emit(*ops)
            self.emit("pushf")
            self.write_from("dl", it)
            self.emit("popf")
            return
        if keep_flags:
            self.emit("pushf")
        self.emit(*self.address(it))
        self.mem_dispatch("dl", None)
        if keep_flags:
            self.emit("popf")
        self.emit(*ops)
        self.emit("pushf")
        self.mem_dispatch(None, "dl")
        self.emit("popf")

    def mapper_write(self, a, src):
        """An MMC3 register write at address a (known), as mapper_write in
        src/core/cpu.c does it, inline: the register, and the PRG mapping
        (MAP_BANK) when it changes. Returns 1 (the flags touched) or 0."""
        reg = a & 0xE001
        self.hw_data(*{0x8000: ("_mmc3_cmd", "_mmc3_reg", "_MAP_BANK"),
                       0x8001: ("_mmc3_cmd", "_mmc3_reg", "_MAP_BANK"),
                       0xA000: ("_mmc3_mirror",), 0xA001: (),
                       0xC000: ("_mmc3_irq_latch",), 0xC001: ("_mmc3_irq_reload",),
                       0xE000: ("_mmc3_irq_enabled",), 0xE001: ("_mmc3_irq_enabled",)}[reg])

        def prg_swap(cmd):
            """MAP_BANK[4] and [6] from R6 and bit 6 of the bank select (in
            cmd): R6 at $8000 and the second-last bank (30) at $C000, or the
            other way round"""
            l = self.label()
            self.emit("mov dl,byte ptr _mmc3_reg+6", "and dl,31", "mov dh,30", "test %s,40h" % cmd, "jz %s" % l,
                      "xchg dl,dh", "%s:" % l, "mov byte ptr _MAP_BANK+4,dl", "mov byte ptr _MAP_BANK+6,dh")

        if reg == 0x8000:
            self.emit("mov byte ptr _mmc3_cmd,%s" % src)
            prg_swap(src)
            return 1
        if reg == 0x8001:
            done, r7 = self.label(), self.label()
            self.emit("mov dl,byte ptr _mmc3_cmd", "and dl,7", "mov dh,0", "mov di,dx",
                      "mov byte ptr _mmc3_reg[di],%s" % src, "cmp dl,6", "jb %s" % done, "jne %s" % r7)
            prg_swap("byte ptr _mmc3_cmd")
            self.emit("jmp %s" % done, "%s:" % r7, "mov dl,%s" % src, "and dl,31", "mov byte ptr _MAP_BANK+5,dl",
                      "%s:" % done)
            return 1
        if reg == 0xA000:
            self.emit("mov dl,%s" % src, "and dl,1", "mov byte ptr _mmc3_mirror,dl")
            return 1
        if reg == 0xA001:
            return 0                # WRAM protect: ignored
        if reg == 0xC000:
            self.emit("mov byte ptr _mmc3_irq_latch,%s" % src)
        elif reg == 0xC001:
            self.emit("mov byte ptr _mmc3_irq_reload,1")
        else:
            self.emit("mov byte ptr _mmc3_irq_enabled,%d" % (reg == 0xE001))
        return 0

    def write_from(self, src, it):
        """Write 8-bit register src to the operand; returns 1 if the flags
        were touched"""
        kind = self.mem(it)[0]
        if kind == "rom":           # a mapper register
            if it["mode"] == "abs" and src not in ("dl", "dh"):
                return self.mapper_write(it["value"], src)
            if it["mode"] != "abs":
                self.emit(*self.address(it))
            ax = ["mov ax,%s" % h(it["value"])] if it["mode"] == "abs" else ["mov ax,si"]
            self.c_call("mapper_write_", dx=["mov dl,%s" % src], ax=ax, keep_flags=False)
            return 1
        if kind == "hw":
            reg = self.hw_reg(it)
            if reg in ("NONE", "2002"):
                return 0            # nothing to do in this build (no access counts)
            if reg == "APU":            # the sound registers: apu.c
                self.c_call("apu_write_", dx=["mov dl,%s" % src], ax=["mov ax,%s" % h(it["value"])],
                            keep_flags=False)
                return 1
            if reg is not None and src not in ("dl", "dh"):
                # at a known address as the C back end does it (HW_W* in
                # hw_stub.h): the simple ones inline, the others straight
                # to their function
                if reg == "2000":
                    self.hw_data("_hw_ppu_ctrl", "_hw_t")
                    self.emit("mov byte ptr _hw_ppu_ctrl,%s" % src, "mov dl,%s" % src, "and dl,3",
                              "shl dl,1", "shl dl,1", "and byte ptr _hw_t+1,0F3h", "or byte ptr _hw_t+1,dl")
                    return 1
                if reg == "2001":
                    self.hw_data("_hw_ppu_mask")
                    self.emit("mov byte ptr _hw_ppu_mask,%s" % src)
                    return 0
                if reg == "2003":
                    self.hw_data("_hw_oam_addr")
                    self.emit("mov byte ptr _hw_oam_addr,%s" % src)
                    return 0
                if reg == "2004":
                    self.hw_data("_hw_oam_addr", "_hw_oam")
                    self.emit("mov dl,byte ptr _hw_oam_addr", "mov dh,0", "mov di,dx",
                              "mov byte ptr _hw_oam[di],%s" % src, "inc byte ptr _hw_oam_addr")
                    return 1
                if reg == "4016":       # the strobe: latch the buttons on its falling edge
                    l = self.label()
                    self.hw_data("_hw_pad_latch", "_hw_pad_shift", "_hw_buttons")
                    self.emit("mov dl,%s" % src, "and dl,1", "cmp byte ptr _hw_pad_latch,0", "jz %s" % l,
                              "or dl,dl", "jnz %s" % l, "mov dh,byte ptr _hw_buttons",
                              "mov byte ptr _hw_pad_shift,dh", "%s:" % l, "mov byte ptr _hw_pad_latch,dl")
                    return 1
                fn = {"4014": "hw_dma_"}.get(reg, "hw_w%s_" % reg)
                self.c_call(fn, ax=[] if src == "al" else ["mov al,%s" % src], keep_flags=False)
                return 1
            if it["mode"] != "abs":
                assert src not in ("dl", "dh")
                self.emit(*self.address(it))            # (SI; it may use DX)
            ax = ["mov ax,%s" % h(it["value"])] if it["mode"] == "abs" else ["mov ax,si"]
            self.c_call("hw_write_", dx=["mov dl,%s" % src], ax=ax, keep_flags=False)
            return 1
        s = self.simple(it)
        if s:
            assert not (src in ("dl", "dh") and (s[2] is not None or any("d" in l for l in s[0])))
            self.emit("mov %s,%s" % (self.use(s), src))
            return 0
        self.emit(*self.address(it))
        self.mem_dispatch(None, src)
        return 1

    # ---- flags --------------------------------------------------------------------------

    def set_nz(self, reg, keep_c):
        """SF and ZF from reg; CF kept if keep_c"""
        if keep_c:
            self.emit("inc %s" % reg, "dec %s" % reg)
        else:
            self.emit("or %s,%s" % (reg, reg))

    def v_from_of(self):
        """fV from the 8086 OF (flags kept)"""
        l1, l2 = self.label(), self.label()
        self.emit("jo %s" % l1, "mov byte ptr _fV,0", "jmp %s" % l2, "%s:" % l1, "mov byte ptr _fV,1", "%s:" % l2)

    # ---- calls and exits --------------------------------------------------------------------

    def epilogue(self, flags):
        """Return to the caller; flags: N Z C it needs (to AH)"""
        if flags & NZC:
            self.emit("lahf")
        self.emit(*(self.leave() + ["retf"]))

    def tail(self, t, live_unused=0):
        """Continue in routine t, which returns to our caller"""
        self.stats["tail"] += 1
        if self.is_asm(t):
            if self.an.live_in[t] & NZC:
                self.emit("lahf")
            self.emit(*(self.leave() + ["jmp far ptr %s" % self.far(self.aname(t))]))
        else:
            self.sync_out()
            self.emit("call far ptr %s" % self.far(self.cname(t)))
            self.sync_in()
            self.epilogue(NZC)

    def jsr(self, it, t, ret, live):
        """JSR: push the return address, call, and return at once if the
        callee pulled return addresses (S not back where it was). N Z C the
        callee reads go in AH; those needed after it that it never writes
        are kept here across the call and merged with its own."""
        unwind = self.label()
        mask = {N: 0x80, Z: 0x40, C: 0x01}
        pas = 0
        if t is not None and self.is_asm(t):
            pas = live & NZC & ~self.an.may_write.get(t, 0xFF)
            if (self.an.live_in[t] | pas) & NZC:
                self.emit("lahf")
            if pas:
                self.emit("push ax")
        else:
            self.sync_out()
        # (the flags are in AH or the globals by now: SUB may touch them)
        check = t is None or t in self.may_unwind
        self.emit("mov dl,byte ptr _S", "mov dh,0", "mov di,dx")
        if check:
            self.emit("push dx")
        self.emit("mov word ptr _RAM+0FFh[di],%s" % h(ret),        # (S >= 1, as always in SMB3)
                  "sub byte ptr _S,2")
        if t is None:
            self.emit("mov ax,%s" % h(it["value"]), "call far ptr %s" % self.far("call_dispatch_"))
        elif self.is_asm(t):
            self.emit("call far ptr %s" % self.far(self.aname(t)))
        else:
            self.emit("call far ptr %s" % self.far(self.cname(t)))
        if check:
            self.emit("pop dx", "cmp byte ptr _S,dl", "jnz %s" % unwind)
        if t is None or not self.is_asm(t):
            self.sync_in()
            if check:
                self.unwinds.append((unwind, "c"))
        else:
            if pas:
                m = sum(v for f, v in mask.items() if pas & f)
                self.emit("pop dx", "and dh,%s" % h(m), "and ah,%s" % h(0xFF & ~m), "or ah,dh")
            self.emit("sahf")                          # the callee's N Z C (and those kept)
            if check:
                self.unwinds.append((unwind, "asm"))
        self.es = None

    def wait(self, cond, pc, target):
        """A wait loop's branch: the NMI runs (platform_wait), then the loop again"""
        l = self.label("W")
        self.emit("%s %s" % (cond, l))
        self.ool.append((l, pc, target))

    def trap(self, msg):
        n = len(self.strings)
        self.strings.append(msg)
        self.c_call("trap_", ax=["mov ax,offset DGROUP:S%d_%d" % (self.bank, n)], keep_a=False, keep_flags=False)

    # ---- instructions -----------------------------------------------------------------------

    def instruction(self, it, live, local, e):
        mn, mode = it["mnem"], it["mode"]
        a = (it["bank"], it["pc"])
        defs = WRITES.get(mn, 0)
        need = defs & live
        keep = live & ~defs & NZC
        keep_c = bool(live & C) and not (defs & C)

        def guarded(body):
            """body(), with the live flags it does not define kept"""
            if keep:
                self.emit("pushf")
            body()
            if keep:
                self.emit("popf")

        if mn in ("LDA", "LDX", "LDY"):
            r = REG[mn[2]]
            if it["mode"] == "imm" or self.simple(it):
                self.read_into(r, it)
            else:
                if keep_c:
                    self.emit("pushf")
                self.read_into(r, it)
                if keep_c:
                    self.emit("popf")
            if need & (N | Z):
                self.set_nz(r, keep_c)
            return
        if mn in ("STA", "STX", "STY"):
            r = REG[mn[2]]
            if self.simple(it) and self.mem(it)[0] != "rom":
                self.write_from(r, it)
            else:
                guarded(lambda: self.write_from(r, it))
            return
        if mn in ("TAX", "TAY", "TXA", "TYA"):
            src, dst = {"TAX": ("al", "bl"), "TAY": ("al", "cl"), "TXA": ("bl", "al"), "TYA": ("cl", "al")}[mn]
            self.emit("mov %s,%s" % (dst, src))
            if need & (N | Z):
                self.set_nz(dst, keep_c)
            return
        if mn == "TSX":
            self.emit("mov bl,byte ptr _S")
            if need & (N | Z):
                self.set_nz("bl", keep_c)
            return
        if mn == "TXS":
            self.emit("mov byte ptr _S,bl")
            return
        if mn in ("INX", "INY", "DEX", "DEY"):
            self.emit("%s %s" % ("inc" if mn[0] == "I" else "dec", REG[mn[2]]))   # CF kept
            return
        if mn in ("INC", "DEC"):
            op = "inc" if mn == "INC" else "dec"                    # (CF kept)
            s = self.simple(it)
            if s and self.mem(it)[0] == "ram":
                self.emit("%s %s" % (op, self.use(s)))
                return
            self.rmw(it, keep_c, ["%s dl" % op])
            return
        if mn in ("ADC", "SBC", "AND", "ORA", "EOR", "CMP", "CPX", "CPY", "BIT"):
            reg = {"CPX": "bl", "CPY": "cl"}.get(mn, "al")
            reads_c = mn in ("ADC", "SBC")
            if it["mode"] == "imm":
                src = h(it["value"] & 0xFF)
            else:
                s = self.simple(it)
                if s:
                    src = self.use(s)
                else:
                    save = (live & ~defs & NZC) or reads_c
                    if save:
                        self.emit("pushf")
                    self.read_into("dl", it)
                    if save:
                        self.emit("popf")
                    src = "dl"
            if mn == "ADC":
                self.emit("adc al,%s" % src)
            elif mn == "SBC":
                self.emit("cmc", "sbb al,%s" % src, "cmc")
            elif mn in ("AND", "ORA", "EOR"):
                op = {"AND": "and", "ORA": "or", "EOR": "xor"}[mn]
                if keep_c:
                    self.emit("lahf", "%s al,%s" % (op, src), "rcr ah,1")     # CF back, SF ZF kept
                else:
                    self.emit("%s al,%s" % (op, src))
            elif mn in ("CMP", "CPX", "CPY"):
                self.emit("cmp %s,%s" % (reg, src), "cmc")                   # C = no borrow
            else:   # BIT: N = bit 7, V = bit 6, Z = A & M == 0
                if src != "dl":
                    self.emit("mov dl,%s" % src)
                self.emit("lahf", "and ah,1")                                # keep C only
                if need & N:
                    self.emit("mov dh,dl", "and dh,80h", "or ah,dh")
                if need & Z:
                    l = self.label()
                    self.emit("test al,dl", "jnz %s" % l, "or ah,40h", "%s:" % l)
                if need & V:
                    self.emit("mov dh,dl", "rol dh,1", "rol dh,1", "and dh,1", "mov byte ptr _fV,dh")
                self.emit("sahf")
                return
            if need & V:
                self.v_from_of()
            return
        if mn in ("ASL", "LSR", "ROL", "ROR"):
            op = {"ASL": "shl", "LSR": "shr", "ROL": "rcl", "ROR": "rcr"}[mn]
            rot = mn in ("ROL", "ROR")
            if mode == "acc":
                self.emit("%s al,1" % op)
                if rot and need & (N | Z):
                    self.set_nz("al", True)
                return
            s = self.simple(it)
            if s and self.mem(it)[0] == "ram":
                m = self.use(s)
                self.emit("%s %s,1" % (op, m))
                if rot and need & (N | Z):
                    self.emit("mov dl,%s" % m)
                    self.set_nz("dl", True)
                return
            ops = ["%s dl,1" % op] + (["inc dl", "dec dl"] if rot and need & (N | Z) else [])
            self.rmw(it, rot, ops)
            return
        if mn in ("CLC", "SEC"):
            if live & C:
                self.emit("clc" if mn == "CLC" else "stc")
            return
        if mn == "CLV":
            if live & V:
                self.emit("mov byte ptr _fV,0")
            return
        if mn in ("CLI", "SEI"):
            self.emit("mov byte ptr _fI,%d" % (mn == "SEI"))
            return
        if mn in ("CLD", "SED"):
            self.emit("mov byte ptr _fD,%d" % (mn == "SED"))
            return
        if mn == "NOP":
            return
        if mn == "PHA":
            self.push_reg("al")
            return
        if mn == "PLA":
            self.emit("mov dl,byte ptr _S", "mov dh,0", "mov di,dx", "lea dx,[di+1]", "mov byte ptr _S,dl",
                      "mov dh,0", "mov di,dx", "mov al,byte ptr _RAM+100h[di]")
            if need & (N | Z):
                self.set_nz("al", keep_c)
            return
        if mn == "PHP":
            self.php()
            return
        if mn == "PLP":
            self.plp()
            return
        if mn == "BRK":
            self.sync_out()
            self.emit("mov ax,%s" % h((it["pc"] + 2) & 0xFFFF), "call far ptr %s" % self.far("cpu_brk_"))
            self.sync_in()
            return
        if mn in BRANCH:
            t = (it["bank"], it["value"])
            if mn in ("BVS", "BVC"):
                go, stay = self.label(), self.label()
                self.emit("lahf", "test byte ptr _fV,1", "%s %s" % ("jnz" if mn == "BVS" else "jz", go), "sahf",
                          "jmp %s" % stay, "%s:" % go, "sahf")
                self.goto(t, local, "jmp")
                self.emit("%s:" % stay)
                return
            cond = JCC[mn]
            if a in self.wait_loops and t in local:
                self.stats["wait_loops"] += 1
                self.wait(cond, t[1], t)
                return
            self.goto(t, local, cond)
            return
        if mn == "JMP":
            if mode == "ind":
                p = it["value"]
                hi_addr = (p & 0xFF00) | ((p + 1) & 0xFF)
                self.sync_out()
                if p < 0x800:
                    self.emit("mov al,byte ptr _RAM+%s" % h(p), "mov ah,byte ptr _RAM+%s" % h(hi_addr))
                else:
                    self.c_call("rd_", ax=["mov ax,%s" % h(p)], keep_a=False, keep_flags=False)
                    self.emit("mov dl,al", "push dx")
                    self.c_call("rd_", ax=["mov ax,%s" % h(hi_addr)], keep_a=False, keep_flags=False)
                    self.emit("pop dx", "mov ah,al", "mov al,dl")
                self.emit("call far ptr %s" % self.far("call_dispatch_"))
                self.sync_in()
                self.epilogue(NZC)
                return
            kind, t = self.an.successors(a)[0]
            if kind == "dispatch":
                self.sync_out()
                self.emit("mov ax,%s" % h(it["value"]), "call far ptr %s" % self.far("call_dispatch_"))
                self.sync_in()
                self.epilogue(NZC)
                return
            self.goto(t, local, "jmp")
            return
        if mn == "JSR":
            ret = (it["pc"] + 2) & 0xFFFF
            if (it["expr"] or "").strip() == "DynJump":
                self.dynjump(it)
                return
            kind, t = self.an.successors(a)[0]
            if kind == "calln":
                self.jsr(it, None, ret, live)
                return
            if t not in self.an.routines:
                self.stats["traps"] += 1
                self.trap("JSR to untranslated code at bank %d $%04X" % a)
                return
            self.jsr(it, t, ret, live)
            return
        if mn == "RTS":
            if self.an.exit_live[e] & NZC:
                self.emit("lahf")
            self.emit(*(["add byte ptr _S,2"] + self.leave() + ["retf"]))
            return
        if mn == "RTI":
            self.plp()
            self.emit(*(["lahf", "add byte ptr _S,2"] + self.leave() + ["retf"]))
            return
        raise ValueError("no translation for " + mn)

    def push_reg(self, r):
        self.emit("mov dl,byte ptr _S", "mov dh,0", "mov di,dx", "mov byte ptr _RAM+100h[di],%s" % r,
                  "lea dx,[di-1]", "mov byte ptr _S,dl")

    def php(self):
        """P to the stack: N V 1 B D I Z C"""
        l = self.label()
        self.emit("lahf", "push ax",
                  "mov al,ah", "and al,81h",                           # N, C
                  "or al,30h",                                         # bit 5, B
                  "test ah,40h", "jz %s" % l, "or al,2", "%s:" % l,    # Z
                  "mov dl,byte ptr _fV", "and dl,1", "ror dl,1", "ror dl,1", "or al,dl",     # V: bit 6
                  "mov dl,byte ptr _fD", "and dl,1", "shl dl,1", "shl dl,1", "shl dl,1", "or al,dl",
                  "mov dl,byte ptr _fI", "and dl,1", "shl dl,1", "shl dl,1", "or al,dl")
        self.push_reg("al")
        self.emit("pop ax", "sahf")

    def plp(self):
        """P from the stack"""
        l = self.label()
        self.emit("push ax",
                  "mov dl,byte ptr _S", "mov dh,0", "mov di,dx", "lea dx,[di+1]", "mov byte ptr _S,dl",
                  "mov dh,0", "mov di,dx", "mov al,byte ptr _RAM+100h[di]",
                  "mov dl,al", "rol dl,1", "rol dl,1", "and dl,1", "mov byte ptr _fV,dl",
                  "mov dl,al", "shr dl,1", "shr dl,1", "shr dl,1", "and dl,1", "mov byte ptr _fD,dl",
                  "mov dl,al", "shr dl,1", "shr dl,1", "and dl,1", "mov byte ptr _fI,dl",
                  "mov ah,al", "and ah,81h",
                  "test al,2", "jz %s" % l, "or ah,40h", "%s:" % l,
                  "mov dl,ah", "pop ax", "mov ah,dl", "sahf")

    def goto(self, t, local, how):
        """Continue at t: a local jump, or a tail call out of line"""
        if t in local:
            self.emit("%s %s" % (how, self.loc_label(t)))
            return
        if t in self.an.routines:
            l = self.label("T")
            self.emit("%s %s" % (how, l))
            self.ool_tail.append((l, t))
            return
        self.stats["traps"] += 1
        l = self.label("X")
        self.emit("%s %s" % (how, l))
        self.ool_trap.append((l, "execution reached non-code at bank %d $%04X" % t))

    def loc_label(self, t):
        return "L%d_%04X" % (self.rid, t[1])

    def dynjump(self, it):
        """JSR DynJump with its table (as gen_c.py's dynjump): the entry's
        RTS returns to our caller"""
        an = self.an
        b, pc = it["bank"], it["pc"]
        ret = (pc + 2) & 0xFFFF
        tv = [self.sym["Temp_Var%d" % i][0] for i in (1, 2, 3, 4)]
        table, bad = self.label("D"), self.label("X")
        self.emit("mov dl,byte ptr _S", "mov dh,0", "mov di,dx", "mov byte ptr _RAM+100h[di],%s" % h(ret >> 8),
                  "lea dx,[di-1]", "mov dh,0", "mov di,dx", "mov byte ptr _RAM+100h[di],%s" % h(ret & 0xFF),
                  "mov byte ptr _RAM+%s,%s" % (h(tv[0]), h(ret & 0xFF)),
                  "mov byte ptr _RAM+%s,%s" % (h(tv[1]), h(ret >> 8)))
        entries = []
        for k, (expr, v) in enumerate(an.words_from(b, pc + 3)):
            t = (an.resolve(b, v, expr), v)
            entries.append((k, t if t in an.routines else None, v))
        self.emit("mov dl,al", "and dl,7Fh", "cmp dl,%s" % h(len(entries)), "jae %s" % bad,
                  "mov dh,0", "mov di,dx", "shl di,1", "jmp word ptr cs:%s[di]" % table)
        cases = []
        for k, t, v in entries:
            lab = self.label("C")
            cases.append(lab)
            self.emit("%s:" % lab)
            if t is None:
                self.emit("jmp %s" % bad)
                continue
            self.emit("mov byte ptr _RAM+%s,%s" % (h(tv[2]), h(v & 0xFF)),
                      "mov byte ptr _RAM+%s,%s" % (h(tv[3]), h(v >> 8)),
                      "mov cl,al", "shl cl,1",                 # Y = A << 1, C = A bit 7
                      "inc cl", "inc cl",                      # Y += 2 (C kept)
                      "mov al,%s" % h(v >> 8))
            self.set_nz("al", True)
            self.tail(t)
        self.out.append("%s label word" % table)
        for lab in cases:
            self.emit("dw %s" % lab)
        self.emit("%s:" % bad)
        self.stats["traps"] += 1
        self.trap("DynJump index has no routine at bank %d $%04X" % (b, pc))

    # ---- routines -----------------------------------------------------------------------------

    def routine_asm(self, e, items=None, live_override=None):
        an = self.an
        if items is None:
            items = [an.code[a] for a in an.routines[e]]
        self.rid = self.ids[e]
        self.nlab = 0
        self.out = []
        self.ool, self.ool_tail, self.ool_trap, self.unwinds = [], [], [], []
        self.es = None
        local = {(it["bank"], it["pc"]) for it in items}
        targets = {e}
        for it in items:
            if it["mnem"] in BRANCH or (it["mnem"] == "JMP" and it["mode"] == "abs"):
                targets.add((it["bank"], it["value"]))
        first = an.code[e]
        self.out.append("; %s:%d, bank %d $%04X" % (first["file"], first["line"], e[0], e[1]))
        self.out.append("%s proc far" % self.aname(e))
        body = native.asm_body(an.routine_name(e), self.symbols, h)
        if body is not None:
            # done in the port's own code (native.py), a leaf
            self.out.append("; (native.py: the port's own code, not translated)")
            self.hw_data("_mmc3_cmd", "_mmc3_reg", "_MAP_BANK")
            self.emit(*body)
            self.costs.append((e[0], e[1], "entry", "", len(body), ""))
            self.out.append("%s endp" % self.aname(e))
            return self.out
        self.cur_leaf = e in self.leaf
        if not self.cur_leaf:
            self.emit("inc bp", "push bp", "mov bp,sp")
        self.costs.append((e[0], e[1], "entry", "", (0 if self.cur_leaf else 3) + bool(an.live_in[e] & NZC), ""))
        if self.trace:
            # as ENTER in cpu.h (asm_trace: src/core/asmcall.asm; it keeps
            # every register and the flags)
            self.emit("mov word ptr _trace_addr,%s" % h(e[1]), "mov byte ptr _trace_bank,%d" % e[0],
                      "call far ptr %s" % self.far("asm_trace_"))
        if an.live_in[e] & NZC:
            self.emit("sahf")
        if (items[0]["bank"], items[0]["pc"]) != e:
            self.emit("jmp %s" % self.loc_label(e))
        for i, it in enumerate(items):
            a = (it["bank"], it["pc"])
            if a in targets:
                self.out.append("%s:" % self.loc_label(a))
                self.es = None
            live = (live_override or {}).get(a, an.live_after.get(a, 0xFF))
            self.out.append("; %04X %s %s" % (a[1], it["mnem"], (it["expr"] or "").strip()[:40]))
            n0, self.cold_lines, self.helpers = len(self.out), 0, []
            self.instruction(it, live, local, e)
            body = [l for l in self.out[n0:] if l.startswith("        ") and not l.startswith("        dw ")]
            self.costs.append((a[0], a[1], it["mnem"], self.mem(it)[0] if it["mode"] not in
                               ("imm", "imp", "acc", "rel", "ind") and it["mnem"] not in ("JMP", "JSR") else it["mode"],
                               len(body) - self.cold_lines, " ".join(self.helpers)))
            if it["mnem"] in ("RTS", "RTI", "JMP") or (it["mnem"] == "JSR" and (it["expr"] or "").strip() == "DynJump"):
                continue
            nxt = (a[0], (a[1] + it["size"]) & 0xFFFF)
            if i + 1 < len(items) and (items[i + 1]["bank"], items[i + 1]["pc"]) == nxt:
                continue
            if a in an.always_taken:
                self.stats["traps"] += 1
                self.trap("branch assumed always taken at bank %d $%04X was not" % a)
                continue
            self.goto(nxt, local, "jmp")
        # out of line: wait loops, tail calls, unwinding returns, traps
        for l, pc, t in self.ool:
            self.out.append("%s:" % l)
            self.sync_out()
            self.emit("mov ax,%s" % h(pc), "call far ptr %s" % self.far("platform_wait_"))
            self.sync_in()
            self.emit("jmp %s" % self.loc_label(t))
        for l, t in self.ool_tail:
            self.out.append("%s:" % l)
            self.tail(t)
        for l, kind in self.unwinds:
            self.out.append("%s:" % l)
            if kind == "c":
                self.sync_in()
                self.epilogue(NZC)
            else:
                self.emit(*(self.leave() + ["retf"]))      # AH: the callee's N Z C
        for l, msg in self.ool_trap:
            self.out.append("%s:" % l)
            self.trap(msg)
        self.out.append("%s endp" % self.aname(e))
        return self.out

    def bank_file(self, b, routines, cloud=None, c_entries=()):
        """The assembly file of bank b. c_entries: routines that C code
        calls by name (routines left in C reach them): f_NAME_ entries that
        go through asm_call."""
        self.bank = b
        self.externs = set()
        self.strings = []
        self.uses_rom = set()
        self.hw_globals = set()
        self.local_procs = {self.aname(e) for e in routines}
        body = []
        for e in routines:
            if e == cloud:
                body += self.cloud_asm(e)
            else:
                body += self.routine_asm(e)
            body.append("")
        # The C entries: C sees void f(void), which must keep every register
        # but AX (Watcom keeps values in DX across calls, for one), so only
        # AX carries the routine; asm_entry (src/core/asmcall.asm) keeps the
        # rest. Its segment is this code's (CS), as loaded by the overlay
        # manager.
        if c_entries:
            ent = "C%d_entry" % b
            for e in c_entries:
                body += ["%s proc far" % self.cname(e),
                         "        mov ax,offset %s" % self.aname(e), "        jmp %s" % ent,
                         "%s endp" % self.cname(e), ""]
            body += ["%s proc far" % ent,
                     "        mov word ptr _asm_fn,ax", "        mov word ptr _asm_fn+2,cs",
                     "        jmp far ptr %s" % self.far("asm_entry_"), "%s endp" % ent, ""]
        hdr = ["; Generated by tools/xlat/gen_c.py (gen_asm.py) from the SMB3 disassembly. Do not edit.",
               "; Bank %d" % b, ".8086", ".model medium", "",
               ".data",
               "extrn _A:byte, _X:byte, _Y:byte, _S:byte, _fN:byte, _fZ:byte, _fC:byte, _fV:byte, _fI:byte, _fD:byte",
               "extrn _RAM:byte, _WRAM:byte"]
        if c_entries:
            hdr.append("extrn _asm_fn:dword")
        if self.trace:
            hdr.append("extrn _trace_addr:word, _trace_bank:byte")
        for n, msg in enumerate(self.strings):
            hdr.append("S%d_%d db '%s', 0" % (b, n, msg.replace("'", "")))
        hdr += [""]
        for k in sorted(self.uses_rom):
            hdr.append("extrn _ROM_STORE_%d:byte" % k)
        for g in sorted(self.hw_globals):
            hdr.append("extrn %s:byte" % g)
        for sym in sorted(self.externs):
            hdr.append("extrn %s:far" % sym)
        publics = sorted(self.local_procs) + sorted(self.cname(e) for e in c_entries)
        hdr += ["", ".code bank%02d_TEXT" % b]
        for i in range(0, len(publics), 8):
            hdr.append("public " + ", ".join(publics[i:i + 8]))
        hdr.append("")
        return "\n".join(hdr + body + ["end", ""])

    def cloud_asm(self, e):
        """LoadLevel_LittleCloudSolidRun with the original bug (see gen_c.py)"""
        an = self.an
        b = e[0]

        def synth(pc, mnem, mode, value, size, expr):
            return dict(kind="ins", bank=b, pc=pc, mnem=mnem, mode=mode, value=value, size=size,
                        expr=expr, file="(decoded from ROM bytes)", line=0, labels=[])
        items = [an.code[e], an.code[(b, e[1] + 2)],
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
        live = {(b, it["pc"]): 0xFF for it in items[:6]}
        return self.routine_asm(e, items, live)
