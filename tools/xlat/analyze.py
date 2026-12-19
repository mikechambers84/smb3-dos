"""Analyse the SMB3 code for translation to C.

Works from the NESASM model's record (nesasm.py), which reassembles the ROM
byte for byte. Finds entry points and routines, builds control flow,
computes which CPU flags are live after each instruction, and lists the
places that need a decision by hand.

Usage: python tools/xlat/analyze.py [--out build/xlat]
Writes analysis.txt (report) and analysis.pkl (for the C generator).
"""
import argparse
import collections
import os
import pickle
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from nesasm import Assembler, BANK_SIZE  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

# SMB3's MMC3 setup: $8000 and $E000 are fixed, $A000 and $C000 switch.
FIXED = {0x8000: 30, 0xE000: 31}

N, Z, C, V = 1, 2, 4, 8
ALL = N | Z | C | V
FLAG_NAMES = ((N, "N"), (Z, "Z"), (C, "C"), (V, "V"))

# Flags each instruction reads and writes (the NES 2A03 has no decimal mode).
READS = {"ADC": C, "SBC": C, "ROL": C, "ROR": C, "BCC": C, "BCS": C,
         "BEQ": Z, "BNE": Z, "BMI": N, "BPL": N, "BVC": V, "BVS": V, "PHP": ALL}
WRITES = {}
for _m in ("LDA", "LDX", "LDY", "TAX", "TAY", "TXA", "TYA", "TSX", "PLA", "INX", "INY",
           "DEX", "DEY", "INC", "DEC", "AND", "ORA", "EOR"):
    WRITES[_m] = N | Z
for _m in ("ADC", "SBC"):
    WRITES[_m] = ALL
for _m in ("CMP", "CPX", "CPY", "ASL", "LSR", "ROL", "ROR"):
    WRITES[_m] = N | Z | C
WRITES.update({"BIT": N | Z | V, "CLC": C, "SEC": C, "CLV": V, "PLP": ALL, "RTI": ALL})
BRANCH = {"BCC", "BCS", "BEQ", "BNE", "BMI", "BPL", "BVC", "BVS"}
SYMBOL = re.compile(r"\.?[A-Za-z_][\w.]*")


def flag_str(f):
    return "".join(name for bit, name in FLAG_NAMES if f & bit) or "-"


def cname(name):
    return re.sub(r"[^A-Za-z0-9_]", "_", name)


class Analysis:
    def __init__(self, asm):
        self.asm = asm
        self.notes = collections.defaultdict(list)   # category -> list of strings
        self.code = {}          # (bank, pc) -> instruction item
        self.data_owner = {}    # (bank, pc) -> data item
        self.window = {}        # bank -> base address of its window
        for it in asm.items:
            b = it["bank"]
            if b is None:
                continue
            if it["kind"] == "ins":
                self.code[(b, it["pc"])] = it
                self.window.setdefault(b, it["pc"] & 0xE000)
            elif it["kind"] in ("data", "word"):
                for i in range(len(it["data"])):
                    self.data_owner[(b, it["pc"] + i)] = it
        self.items_by_addr = {}
        for it in asm.items:
            if it["bank"] is not None:
                self.items_by_addr.setdefault((it["bank"], it["pc"]), it)
        self.prev_ins = {}      # (bank, pc) -> instruction that falls through into it
        for a, it in self.code.items():
            self.prev_ins[(a[0], a[1] + it["size"])] = it

    # ---- address resolution ---------------------------------------------------

    @staticmethod
    def where(it):
        return "%s:%d (bank %d $%04X)" % (it["file"], it["line"], it["bank"], it["pc"])

    def symbol_bank(self, expr):
        """Bank of the label an operand names, if it is a plain label."""
        if not expr or not re.match(r"^\s*\.?[A-Za-z_][\w.]*\s*$", expr):
            return None
        sym = self.asm.symbols.get(expr.strip())
        return sym[1] if sym else None

    def resolve(self, bank, addr, expr=None):
        """Bank holding CPU address addr, seen from code or data in 'bank',
        or None if it depends on the mapping at run time."""
        win = addr & 0xE000
        if win in FIXED:
            return FIXED[win]
        b = self.symbol_bank(expr)
        if b is not None and self.window.get(b) == win:
            return b
        if self.window.get(bank) == win:
            return bank
        return None

    def words_from(self, bank, addr):
        """(expression, value) of the .word entries of a table starting at
        bank:addr, up to the next labelled item or non-word item."""
        out, a, first = [], addr, True
        while True:
            it = self.items_by_addr.get((bank, a))
            if not it or it["kind"] != "word" or (it["labels"] and not first):
                return out
            for k, expr in enumerate(it["exprs"]):
                out.append((expr, it["data"][2 * k] | (it["data"][2 * k + 1] << 8)))
            a += len(it["data"])
            first = False

    # ---- entry points and dispatch tables ---------------------------------------

    def find_entries(self):
        self.entries = {}       # (bank, pc) -> reason
        prg = self.asm.prg
        for vec, name in ((0xFFFA, "NMI"), (0xFFFC, "RESET"), (0xFFFE, "IRQ")):
            off = 31 * BANK_SIZE + (vec & 0x1FFF)
            addr = prg[off] | (prg[off + 1] << 8)
            self.entries[(FIXED[addr & 0xE000], addr)] = "vector " + name
        self.vectors = dict(self.entries)

        for a, it in self.code.items():
            if it["mnem"] == "JSR" and (it["expr"] or "").strip() != "DynJump":
                tb = self.resolve(a[0], it["value"], it["expr"])
                if tb is not None and (tb, it["value"]) in self.code:
                    self.entries.setdefault((tb, it["value"]), "JSR")
                elif tb is not None:
                    self.notes["JSR target is not code"].append("%s JSR %s" % (self.where(it), it["expr"]))

        # Code addresses stored in data (.word tables).
        for it in self.asm.items:
            if it["kind"] != "word" or it["bank"] is None:
                continue
            for k, expr in enumerate(it["exprs"]):
                m = re.match(r"^\s*(\.?[A-Za-z_][\w.]*)\s*([-+]\s*\d+)?\s*$", expr)
                if not m:
                    continue
                sym = self.asm.symbols.get(m.group(1))
                if not sym or sym[1] is None or (sym[1], sym[0]) not in self.code:
                    continue
                self.entries.setdefault((sym[1], sym[0]), "code pointer in data")
                if m.group(2):
                    self.notes["Code pointer with an offset (RTS-style dispatch?)"].append(
                        "%s .word %s" % (self.where(it), expr))

        # Immediates that take the address of code (#LOW(Label) / #HIGH(Label)).
        for it in self.code.values():
            if it["mode"] != "imm" or not it["expr"]:
                continue
            m = re.match(r"^\s*(LOW|HIGH)\s*\(\s*(\.?[A-Za-z_][\w.]*)\s*([-+]\s*\d+)?\s*\)\s*$",
                         it["expr"], re.I)
            if m:
                sym = self.asm.symbols.get(m.group(2))
                if sym and sym[1] is not None and (sym[1], sym[0]) in self.code:
                    self.entries.setdefault((sym[1], sym[0]), "address taken by immediate")
                    self.notes["Code address built from immediates"].append(
                        "%s #%s" % (self.where(it), it["expr"]))

    def find_dispatch(self):
        """Targets of each JSR DynJump and JMP [ptr]."""
        self.dispatch = {}
        for a, it in self.code.items():
            if it["mnem"] == "JSR" and (it["expr"] or "").strip() == "DynJump":
                words = self.words_from(a[0], a[1] + 3)
                tgts = [(self.resolve(a[0], v, e), v) for e, v in words]
                self.dispatch[a] = [t for t in tgts if t in self.code]
                if len(self.dispatch[a]) != len(words):
                    self.notes["DynJump table entries that are not code"].append(
                        "%s: %d of %d entries" % (self.where(it), len(words) - len(self.dispatch[a]), len(words)))
            elif it["mnem"] == "JMP" and it["mode"] == "ind":
                table = self.find_table(a)
                tgts = []
                if table:
                    value, tbank = self.asm.symbols[table]
                    banks = [tbank] if tbank is not None else \
                        [b for b, w in self.window.items() if w == value & 0xE000]
                    for b in banks:
                        for e, v in self.words_from(b, value):
                            t = (self.resolve(b, v, e), v)
                            if t in self.code:
                                tgts.append(t)
                self.dispatch[a] = sorted(set(tgts))
                for t in self.dispatch[a]:
                    self.entries.setdefault(t, "indirect jump target")
                self.notes["JMP [ptr] (indirect jumps)"].append(
                    "%s JMP [%s]  table %s: %d targets" % (self.where(it), it["expr"], table or "UNKNOWN",
                                                          len(self.dispatch[a])))

    def find_mapped_calls(self):
        """JSR/JMP to a switchable window whose bank is only known at run
        time: every bank with code at that address is a possible target."""
        for a, it in self.code.items():
            if it["mnem"] not in ("JSR", "JMP") or it["mode"] != "abs":
                continue
            if (it["expr"] or "").strip() == "DynJump":
                continue
            if self.resolve(a[0], it["value"], it["expr"]) is not None:
                continue
            v = it["value"]
            cands = sorted((b, v) for b, w in self.window.items() if w == v & 0xE000 and (b, v) in self.code)
            self.dispatch[a] = cands
            for t in cands:
                self.entries.setdefault(t, "target of a mapping-dependent call")
            self.notes["Calls whose bank depends on the mapping"].append(
                "%s %s %s: candidates in banks %s" % (self.where(it), it["mnem"], it["expr"],
                                                      ", ".join(str(t[0]) for t in cands)))

    def find_table(self, a):
        """The table a JMP [ptr] loads its pointer from: the nearest earlier
        'LDA Table(+n),X/Y' in the same bank."""
        pc = a[1]
        for _ in range(12):
            prev = self.prev_ins.get((a[0], pc))
            if not prev:
                return None
            pc = prev["pc"]
            if prev["mnem"] == "LDA" and prev["mode"] in ("abs", "absx", "absy") and prev["expr"]:
                name = re.sub(r"\s*\+\s*\d+\s*$", "", prev["expr"].strip())
                if name in self.asm.symbols:
                    return name
        return None

    # ---- routines -------------------------------------------------------------------

    def successors(self, a):
        """(kind, target) pairs: fall, branch, jump, call, end, dispatch."""
        it = self.code[a]
        mn, b, pc = it["mnem"], a[0], a[1]
        nxt = (b, pc + it["size"])
        if mn in ("RTS", "RTI"):
            return [("end", None)]
        if mn == "JMP":
            if it["mode"] == "ind":
                return [("dispatch", None)]
            tb = self.resolve(b, it["value"], it["expr"])
            if tb is None:
                return [("dispatch", None)]
            return [("jump", (tb, it["value"]))]
        if mn in BRANCH:
            return [("branch", (b, it["value"])), ("fall", nxt)]
        if mn == "JSR":
            if (it["expr"] or "").strip() == "DynJump":
                return [("dispatch", None)]
            tb = self.resolve(b, it["value"], it["expr"])
            if tb is None:
                return [("calln", None), ("fall", nxt)]
            return [("call", (tb, it["value"])), ("fall", nxt)]
        return [("fall", nxt)]

    def build_routines(self):
        entries = set(self.entries)
        for _ in range(50):
            owner, conflicts = {}, set()
            for e in sorted(entries):
                stack = [e]
                while stack:
                    a = stack.pop()
                    if a in owner:
                        if owner[a] != e:
                            conflicts.add(a)
                        continue
                    if a not in self.code:
                        continue
                    owner[a] = e
                    for kind, t in self.successors(a):
                        if kind in ("fall", "branch", "jump") and t is not None:
                            if t in entries and t != e:
                                continue          # tail call into another routine
                            if kind == "jump" and t[0] != a[0]:
                                conflicts.add(t)  # jump into another bank: its own routine
                                continue
                            stack.append(t)
            new = conflicts - entries
            if not new:
                break
            for a in new:
                self.entries.setdefault(a, "shared code or jump target")
            entries |= new
        self.owner = owner
        self.routines = collections.defaultdict(list)
        for a, e in owner.items():
            self.routines[e].append(a)
        for e in self.routines:
            self.routines[e].sort()

    def routine_name(self, e):
        labels = self.code[e]["labels"]
        for lab in labels:
            if "." not in lab:
                return cname(lab)
        return cname(labels[0]) if labels else "L%02d_%04X" % e

    # ---- checks on flow --------------------------------------------------------------

    def branch_always(self, it):
        """True if the last instruction before this branch that sets the
        flag it tests is a load of a constant that makes it always taken
        (e.g. LDA #$C0, STA ..., BNE). Also SEC/CLC before BCS/BCC."""
        tested = {"BNE": Z, "BEQ": Z, "BPL": N, "BMI": N, "BCC": C, "BCS": C}.get(it["mnem"])
        if not tested:
            return False
        prev = self.prev_ins.get((it["bank"], it["pc"]))
        for _ in range(8):
            if not prev:
                return False
            if WRITES.get(prev["mnem"], 0) & tested or prev["mnem"] in ("JSR", "PLP", "RTS", "RTI", "JMP"):
                break
            prev = self.prev_ins.get((prev["bank"], prev["pc"]))
        else:
            return False
        mn = prev["mnem"]
        if mn in ("SEC", "CLC"):
            return (it["mnem"] == "BCS") == (mn == "SEC")
        if mn == "ORA" and prev["mode"] == "imm":
            # ORA with a constant: the result has at least the constant's bits set
            v = prev["value"] & 0xFF
            return (it["mnem"] == "BNE" and v != 0) or (it["mnem"] == "BMI" and v >= 0x80)
        if mn not in ("LDA", "LDX", "LDY") or prev["mode"] != "imm":
            return False
        v = prev["value"] & 0xFF
        return {"BNE": v != 0, "BEQ": v == 0, "BPL": v < 0x80, "BMI": v >= 0x80}.get(it["mnem"], False)

    def check_flow(self):
        self.always_taken = set()
        for e, addrs in self.routines.items():
            for a in addrs:
                it = self.code[a]
                for kind, t in self.successors(a):
                    if kind in ("fall", "branch") and t is not None and t not in self.code:
                        if kind == "fall" and it["mnem"] in BRANCH and self.branch_always(it):
                            self.always_taken.add(a)
                            self.notes["Branch always taken, fall-through is data (OK)"].append(
                                "%s %s %s" % (self.where(it), it["mnem"], it["expr"]))
                        else:
                            what = "data" if t in self.data_owner else "nothing"
                            self.notes["Flow runs into data or past code"].append(
                                "%s %s -> $%04X (%s)" % (self.where(it), it["mnem"], t[1], what))
                    if kind in ("jump", "call") and t is None:
                        self.notes["Jump/call target bank depends on mapping"].append(
                            "%s %s %s" % (self.where(it), it["mnem"], it["expr"]))
                    if kind == "jump" and t is not None and t not in self.code:
                        self.notes["JMP target is not code"].append("%s JMP %s" % (self.where(it), it["expr"]))

        # Unreached code: referenced labels suggest a missed entry point.
        referenced = set()
        for it in self.asm.items:
            if it["bank"] is None:
                continue
            if it["kind"] == "ins" and (it["bank"], it["pc"]) not in self.owner:
                continue
            text = it.get("expr") or ""
            if it["kind"] == "word":
                text = " ".join(it["exprs"])
            elif it["kind"] == "data":
                text = it["source"]
            referenced.update(SYMBOL.findall(text))
        self.unreached = sorted(a for a in self.code if a not in self.owner)
        runs, cur = [], []
        for a in self.unreached:
            if cur and (a[0] != cur[-1][0] or a[1] != cur[-1][1] + self.code[cur[-1]]["size"]):
                runs.append(cur)
                cur = []
            cur.append(a)
        if cur:
            runs.append(cur)
        self.missed = []
        for run in runs:
            labels = [lab for a in run for lab in self.code[a]["labels"]]
            refs = [lab for lab in labels if lab in referenced or lab.split(".")[-1] in referenced]
            first = self.code[run[0]]
            line = "%s: %d instructions%s" % (self.where(first), len(run),
                                              (", labels " + ", ".join(labels[:3])) if labels else "")
            if refs:
                self.missed.append(run)
                self.notes["Unreached code with referenced labels (missed entry?)"].append(line)
            else:
                self.notes["Unreached code, no references (dead)"].append(line)

    def stack_tricks(self):
        """Follow the pushes and pulls through each routine. A pull at depth
        0 takes the return address (unwinding or inline data). Also pairs
        each PHP with the PLP instructions that restore it (php_plp)."""
        self.unwinders = {}
        self.odd_rts = set()              # routines with an RTS at another depth (pushed returns, say)
        self.php_plp = collections.defaultdict(set)
        for e, addrs in self.routines.items():
            depth = {e: 0}
            contents = {e: ()}            # addresses of the pushes on the stack
            work = [e]
            pulls_ret = []
            while work:
                a = work.pop()
                it = self.code[a]
                d = depth[a]
                stk = contents[a]
                mn = it["mnem"]
                if mn in ("PHA", "PHP"):
                    d += 1
                    stk = stk + (a,)
                elif mn in ("PLA", "PLP"):
                    if d == 0:
                        pulls_ret.append(a)
                    if stk:
                        if mn == "PLP" and self.code[stk[-1]]["mnem"] == "PHP":
                            self.php_plp[stk[-1]].add(a)
                        stk = stk[:-1]
                    d -= 1
                if mn == "RTS" and d not in (0, -2):
                    self.odd_rts.add(e)
                    self.notes["RTS with unusual stack depth"].append(
                        "%s in %s: depth %+d at RTS" % (self.where(it), self.routine_name(e), d))
                for kind, t in self.successors(a):
                    if kind in ("fall", "branch", "jump") and self.owner.get(t) == e:
                        if t not in depth:
                            depth[t] = d
                            contents[t] = stk
                            work.append(t)
                        elif depth[t] != d:
                            self.notes["Stack depth differs between paths"].append(
                                "%s in %s (%+d vs %+d)" % (self.where(self.code[t]), self.routine_name(e),
                                                           depth[t], d))
            if pulls_ret:
                self.unwinders[e] = pulls_ret
                self.notes["Routines that pull their return address"].append(
                    "%s at %s (%d pulls)" % (self.routine_name(e), self.where(self.code[e]), len(pulls_ret)))

    # ---- flags ---------------------------------------------------------------------------

    def exits(self, e):
        """For each instruction of routine e that leaves it: (address, kind,
        targets). kind: 'ret' (RTS), 'rti', 'tail' (jump or fall into
        another routine), 'dispatch', 'unknown'."""
        out = []
        for a in self.routines[e]:
            it = self.code[a]
            for kind, t in self.successors(a):
                if kind == "end":
                    out.append((a, "ret" if it["mnem"] == "RTS" else "rti", []))
                elif kind == "dispatch":
                    out.append((a, "dispatch", self.dispatch.get(a, [])))
                elif kind in ("fall", "branch", "jump"):
                    if t is None:
                        out.append((a, "unknown", []))
                    elif self.owner.get(t) != e and t in self.routines:
                        out.append((a, "tail", [t]))
        return out

    def must_writes(self):
        """Flags each routine writes on every path from entry to return."""
        mw = {e: ALL for e in self.routines}
        changed = True
        while changed:
            changed = False
            for e, addrs in self.routines.items():
                written = {e: 0}
                stable = False
                while not stable:
                    stable = True
                    for a in addrs:
                        if a not in written:
                            continue
                        out = written[a] | self.effect(a, mw)
                        for kind, t in self.successors(a):
                            if kind in ("fall", "branch", "jump") and self.owner.get(t) == e:
                                new = out if t not in written else written[t] & out
                                if written.get(t) != new:
                                    written[t] = new
                                    stable = False
                result = ALL
                for a, kind, tgts in self.exits(e):
                    if a not in written:
                        continue
                    out = written[a] | self.effect(a, mw)
                    if kind == "ret":
                        result &= out
                    elif kind in ("tail", "dispatch") and tgts:
                        common = ALL
                        for t in tgts:
                            common &= mw[t]
                        result &= out | common
                    elif kind in ("dispatch", "unknown"):
                        result &= out
                if result != mw[e]:
                    mw[e] = result
                    changed = True
        self.must_write = mw

    def may_writes(self):
        """Flags each routine writes on at least one path (including through
        calls, tail calls and dispatch)."""
        may = {e: 0 for e in self.routines}
        changed = True
        while changed:
            changed = False
            for e, addrs in self.routines.items():
                f = 0
                for a in addrs:
                    it = self.code[a]
                    f |= WRITES.get(it["mnem"], 0)
                    for kind, t in self.successors(a):
                        if kind == "call" and t in may:
                            f |= may[t]
                        elif kind == "calln":
                            for t2 in self.dispatch.get(a, []):
                                f |= may.get(t2, 0)
                        elif kind in ("fall", "branch", "jump") and t in may and self.owner.get(t) != e:
                            f |= may[t]
                        elif kind == "dispatch":
                            for t2 in self.dispatch.get(a, []):
                                f |= may.get(t2, 0)
                if f != may[e]:
                    may[e] = f
                    changed = True
        self.may_write = may

    def effect(self, a, mw):
        """Flags instruction a always writes (a JSR: what its callee always writes)."""
        it = self.code[a]
        if it["mnem"] == "JSR":
            kind, t = self.successors(a)[0]
            if kind == "calln":
                tgts = self.dispatch.get(a, [])
                common = ALL if tgts else 0
                for t2 in tgts:
                    common &= mw.get(t2, 0)
                return common
            return mw.get(t, 0) if kind == "call" else 0
        return WRITES.get(it["mnem"], 0)

    def liveness(self, carried=None):
        """Interprocedural backward liveness of N, Z, C, V.
        live_in[e]: flags routine e reads before writing them.
        exit_live[e]: flags needed when routine e returns.
        A JSR uses live_in(callee) and kills only must_write(callee).

        Flags needed after a call that the callee never writes pass
        through it: they are not in its exit_live (the C back end keeps the
        flags in globals, which a callee leaves alone). carried(e, t, kind)
        says when callee t must hand back all of them itself (exit_live
        gets them, and so live_in where t does not write them): kind is
        "tail" (a jump to another routine), "dispatch" (a tail through a
        table) or "call" (a JSR, "calln" through a table). The 8086 back
        end keeps the flags in the CPU and carries them in AH: a tail call
        has no code of the caller after it to put them back, nor does a
        call through asm_call (from C, or through a table), which stores AH
        in all the flag globals (gen_asm.py)."""
        def need_of(e, t, kind, live):
            return live if carried and carried(e, t, kind) else live & may[t]
        live_in = collections.defaultdict(int)
        exit_live = collections.defaultdict(int)
        mw, may = self.must_write, self.may_write
        self.live_after = {}
        changed, rounds = True, 0
        while changed and rounds < 100:
            changed = False
            rounds += 1
            for e, addrs in self.routines.items():
                after = {a: 0 for a in addrs}
                before = {a: 0 for a in addrs}
                stable = False
                while not stable:
                    stable = True
                    for a in reversed(addrs):
                        it = self.code[a]
                        mn = it["mnem"]
                        out = 0
                        succ = self.successors(a)
                        for kind, t in succ:
                            if kind in ("fall", "branch", "jump"):
                                if self.owner.get(t) == e:
                                    out |= before[t]
                                elif t is not None and t in self.routines:
                                    # tail call: t returns to our caller. Flags
                                    # needed there that t may leave untouched
                                    # pass through t, so they are live here too.
                                    out |= live_in[t] | (exit_live[e] & ~mw[t])
                                    need = need_of(e, t, "tail", exit_live[e])
                                    if exit_live[t] | need != exit_live[t]:
                                        exit_live[t] |= need
                                        changed = True
                                elif t is not None and t not in self.code:
                                    pass                              # into data: never executed
                                else:
                                    out |= ALL                        # unknown
                            elif kind == "end":
                                out |= exit_live[e] if mn == "RTS" else 0
                            elif kind == "dispatch":
                                tgts = self.dispatch.get(a, [])
                                if not tgts:
                                    out |= ALL
                                for t in tgts:
                                    out |= live_in[t] | (exit_live[e] & ~mw[t])   # as a tail call
                                    need = need_of(e, t, "dispatch", exit_live[e])
                                    if exit_live[t] | need != exit_live[t]:
                                        exit_live[t] |= need
                                        changed = True
                        if mn == "JSR" and succ[0][0] == "calln":
                            tgts = self.dispatch.get(a, [])
                            common = ALL if tgts else 0
                            inn = 0 if tgts else ALL
                            for t in tgts:
                                common &= mw[t]
                                inn |= live_in[t]
                                need = need_of(e, t, "calln", out)
                                if exit_live[t] | need != exit_live[t]:
                                    exit_live[t] |= need
                                    changed = True
                            inn |= out & ~common
                        elif mn == "JSR" and succ[0][0] == "call":
                            t = succ[0][1]
                            if t in self.routines:
                                need = need_of(e, t, "call", out)
                                if exit_live[t] | need != exit_live[t]:
                                    exit_live[t] |= need
                                    changed = True
                                inn = (out & ~mw[t]) | live_in[t]
                            else:
                                inn = ALL
                        elif mn == "PHP" and a in self.php_plp:
                            # reads only what is live after the PLPs that restore it
                            saved = 0
                            for p in self.php_plp[a]:
                                saved |= after.get(p, ALL) & ALL
                            inn = out | saved
                        else:
                            inn = (out & ~WRITES.get(mn, 0)) | READS.get(mn, 0)
                        if after[a] != out or before[a] != inn:
                            after[a], before[a] = out, inn
                            stable = False
                if live_in[e] != before[e]:
                    live_in[e] = before[e]
                    changed = True
                self.live_after.update(after)
        self.live_in, self.exit_live, self.live_rounds = live_in, exit_live, rounds

    # ---- report --------------------------------------------------------------------------

    def report(self):
        out = []
        out.append("SMB3 translation analysis")
        out.append("=" * 25)
        out.append("Instructions: %d; in routines: %d; unreached: %d" % (
            len(self.code), len(self.owner), len(self.unreached)))
        reasons = collections.Counter(self.entries[e] for e in self.routines)
        out.append("Routines: %d (%s)" % (len(self.routines), ", ".join(
            "%d %s" % (n, r) for r, n in reasons.most_common())))
        sizes = sorted(len(v) for v in self.routines.values())
        out.append("Routine size: median %d, largest %d instructions" % (sizes[len(sizes) // 2], sizes[-1]))

        writers = [a for a in self.owner if WRITES.get(self.code[a]["mnem"], 0)]
        produced = sum(bin(WRITES[self.code[a]["mnem"]]).count("1") for a in writers)
        needed = sum(bin(WRITES[self.code[a]["mnem"]] & self.live_after.get(a, ALL)).count("1") for a in writers)
        dead_all = sum(1 for a in writers if not (WRITES[self.code[a]["mnem"]] & self.live_after.get(a, ALL)))
        out.append("Flag liveness (%d rounds): %d of %d flag results are ever read (%.0f%%); "
                   "%d of %d flag-writing instructions need no flags at all" % (
                       self.live_rounds, needed, produced, 100.0 * needed / produced, dead_all, len(writers)))
        reads_in = collections.Counter(flag_str(self.live_in[e]) for e in self.routines)
        out.append("Routines that read flags set by their caller: %d (%s)" % (
            sum(1 for e in self.routines if self.live_in[e]),
            ", ".join("%s: %d" % (k, n) for k, n in reads_in.most_common() if k != "-")))
        rets = collections.Counter(flag_str(self.exit_live[e]) for e in self.routines)
        out.append("Routines whose callers read flags they return: %d (%s)" % (
            sum(1 for e in self.routines if self.exit_live[e]),
            ", ".join("%s: %d" % (k, n) for k, n in rets.most_common() if k != "-")))
        out.append("")
        out.append("Routines that read flags set by their caller:")
        for e in sorted(self.routines):
            if self.live_in[e]:
                out.append("  %-34s %s  %s" % (self.routine_name(e), flag_str(self.live_in[e]),
                                              self.where(self.code[e])))
        out.append("Routines whose callers read flags they return:")
        for e in sorted(self.routines):
            if self.exit_live[e]:
                out.append("  %-34s %s  %s" % (self.routine_name(e), flag_str(self.exit_live[e]),
                                              self.where(self.code[e])))
        out.append("")
        out.append("Entry vectors: " + ", ".join("%s = bank %d $%04X" % (v, k[0], k[1])
                                                for k, v in sorted(self.vectors.items(), key=lambda x: x[1])))
        out.append("")
        order = ["Routines that pull their return address", "RTS with unusual stack depth",
                 "Stack depth differs between paths", "JMP [ptr] (indirect jumps)",
                 "DynJump table entries that are not code",
                 "Jump/call target bank depends on mapping", "JSR target is not code",
                 "JMP target is not code", "Flow runs into data or past code",
                 "Branch always taken, fall-through is data (OK)",
                 "Code address built from immediates", "Code pointer with an offset (RTS-style dispatch?)",
                 "Unreached code with referenced labels (missed entry?)",
                 "Unreached code, no references (dead)"]
        for cat in order + [c for c in self.notes if c not in order]:
            items = self.notes.get(cat)
            if not items:
                continue
            out.append("%s: %d" % (cat, len(items)))
            for s in items[:80]:
                out.append("  " + s)
            if len(items) > 80:
                out.append("  ... %d more" % (len(items) - 80))
            out.append("")
        return "\n".join(out)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out", default=os.path.join(ROOT, "build", "xlat"))
    args = ap.parse_args()
    os.makedirs(args.out, exist_ok=True)

    asm = Assembler(ROOT)
    asm.assemble()
    an = Analysis(asm)
    an.find_entries()
    an.find_dispatch()
    an.find_mapped_calls()
    an.build_routines()
    an.check_flow()
    an.stack_tricks()
    an.must_writes()
    an.may_writes()
    an.liveness()
    text = an.report()
    with open(os.path.join(args.out, "analysis.txt"), "w") as f:
        f.write(text + "\n")
    with open(os.path.join(args.out, "analysis.pkl"), "wb") as f:
        pickle.dump(dict(entries=an.entries, routines=dict(an.routines), owner=an.owner,
                         live_after=an.live_after, live_in=dict(an.live_in),
                         exit_live=dict(an.exit_live), must_write=an.must_write,
                         dispatch=an.dispatch, unwinders=an.unwinders, vectors=an.vectors,
                         always_taken=an.always_taken), f)
    print("\n".join(text.split("\n")[:11]))
    print("... full report in", os.path.join(args.out, "analysis.txt"))


if __name__ == "__main__":
    main()
