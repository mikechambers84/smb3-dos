"""A model of NESASM 3, as far as this disassembly uses it.

Assembles smb3.asm into the 32 PRG banks and records every instruction and
data block with its bank, CPU address, labels and source line. The C
translator works from that record. Checking the banks byte for byte
against the original ROM proves the record is complete and correct.

NESASM rules that matter here:
  * Zero page addressing only with an explicit '<' (LDA <Temp); otherwise
    absolute, even for addresses below $100.
  * [expr],Y and [expr,X] are the indirect modes; JMP [expr] is indirect.
  * Labels start in column 0 (colon optional) or end with ':' anywhere.
    Labels starting with '.' are local to the previous global label.
  * Macros use \\1-\\9; .func defines an expression function.
  * .ds advances the location counter (zero-filled in ROM).
"""
import os
import re

# ---------------------------------------------------------------------------
# 6502 opcodes (official only)

_MODES = ("imm", "zp", "zpx", "abs", "absx", "absy", "indx", "indy")


def _alu(*codes):
    return dict(zip(_MODES, codes))


OPCODES = {
    "ADC": _alu(0x69, 0x65, 0x75, 0x6D, 0x7D, 0x79, 0x61, 0x71),
    "AND": _alu(0x29, 0x25, 0x35, 0x2D, 0x3D, 0x39, 0x21, 0x31),
    "CMP": _alu(0xC9, 0xC5, 0xD5, 0xCD, 0xDD, 0xD9, 0xC1, 0xD1),
    "EOR": _alu(0x49, 0x45, 0x55, 0x4D, 0x5D, 0x59, 0x41, 0x51),
    "LDA": _alu(0xA9, 0xA5, 0xB5, 0xAD, 0xBD, 0xB9, 0xA1, 0xB1),
    "ORA": _alu(0x09, 0x05, 0x15, 0x0D, 0x1D, 0x19, 0x01, 0x11),
    "SBC": _alu(0xE9, 0xE5, 0xF5, 0xED, 0xFD, 0xF9, 0xE1, 0xF1),
    "STA": {"zp": 0x85, "zpx": 0x95, "abs": 0x8D, "absx": 0x9D, "absy": 0x99, "indx": 0x81, "indy": 0x91},
    "ASL": {"acc": 0x0A, "zp": 0x06, "zpx": 0x16, "abs": 0x0E, "absx": 0x1E},
    "LSR": {"acc": 0x4A, "zp": 0x46, "zpx": 0x56, "abs": 0x4E, "absx": 0x5E},
    "ROL": {"acc": 0x2A, "zp": 0x26, "zpx": 0x36, "abs": 0x2E, "absx": 0x3E},
    "ROR": {"acc": 0x6A, "zp": 0x66, "zpx": 0x76, "abs": 0x6E, "absx": 0x7E},
    "INC": {"zp": 0xE6, "zpx": 0xF6, "abs": 0xEE, "absx": 0xFE},
    "DEC": {"zp": 0xC6, "zpx": 0xD6, "abs": 0xCE, "absx": 0xDE},
    "BIT": {"zp": 0x24, "abs": 0x2C},
    "CPX": {"imm": 0xE0, "zp": 0xE4, "abs": 0xEC},
    "CPY": {"imm": 0xC0, "zp": 0xC4, "abs": 0xCC},
    "LDX": {"imm": 0xA2, "zp": 0xA6, "zpy": 0xB6, "abs": 0xAE, "absy": 0xBE},
    "LDY": {"imm": 0xA0, "zp": 0xA4, "zpx": 0xB4, "abs": 0xAC, "absx": 0xBC},
    "STX": {"zp": 0x86, "zpy": 0x96, "abs": 0x8E},
    "STY": {"zp": 0x84, "zpx": 0x94, "abs": 0x8C},
    "JMP": {"abs": 0x4C, "ind": 0x6C},
    "JSR": {"abs": 0x20},
}
BRANCHES = {"BCC": 0x90, "BCS": 0xB0, "BEQ": 0xF0, "BMI": 0x30,
            "BNE": 0xD0, "BPL": 0x10, "BVC": 0x50, "BVS": 0x70}
IMPLIED = {"BRK": 0x00, "CLC": 0x18, "CLD": 0xD8, "CLI": 0x58, "CLV": 0xB8,
           "DEX": 0xCA, "DEY": 0x88, "INX": 0xE8, "INY": 0xC8, "NOP": 0xEA,
           "PHA": 0x48, "PHP": 0x08, "PLA": 0x68, "PLP": 0x28, "RTI": 0x40,
           "RTS": 0x60, "SEC": 0x38, "SED": 0xF8, "SEI": 0x78, "TAX": 0xAA,
           "TAY": 0xA8, "TSX": 0xBA, "TXA": 0x8A, "TXS": 0x9A, "TYA": 0x98}
MNEMONICS = set(OPCODES) | set(BRANCHES) | set(IMPLIED)
SIZE = {"imp": 1, "acc": 1, "imm": 2, "zp": 2, "zpx": 2, "zpy": 2, "indx": 2, "indy": 2,
        "rel": 2, "abs": 3, "absx": 3, "absy": 3, "ind": 3}

_DOTTED = {".byte", ".db", ".word", ".dw", ".ds", ".org", ".bank", ".include",
           ".incchr", ".data", ".code", ".zp", ".bss", ".inesprg", ".ineschr",
           ".inesmap", ".inesmir", ".macro", ".endm", ".func"}
# NESASM also accepts directives without the dot (e.g. "org $D800").
DIRECTIVES = _DOTTED | {d[1:] for d in _DOTTED} | {"if", "else", "endif", "fail"}

BANK_SIZE = 0x2000


class AsmError(Exception):
    pass


class Undefined(Exception):
    pass


# ---------------------------------------------------------------------------
# Expressions

_TOKEN = re.compile(r"""
    \s*(?:
      (?P<hex>\$[0-9A-Fa-f]+) |
      (?P<bin>%[01]+) |
      (?P<dec>\d+) |
      (?P<name>\.?[A-Za-z_][A-Za-z0-9_.]*) |
      (?P<op><<|>>|<=|>=|==|!=|&&|\|\||[-+*/%&|^~!<>(),=])
    )""", re.X)

_BINARY = {
    "||": 1, "&&": 2, "|": 3, "^": 4, "&": 5, "==": 6, "=": 6, "!=": 6,
    "<": 7, ">": 7, "<=": 7, ">=": 7, "<<": 8, ">>": 8, "+": 9, "-": 9,
    "*": 10, "/": 10, "%": 10,
}


def tokenize(text):
    pos, out = 0, []
    text = text.rstrip()
    while pos < len(text):
        m = _TOKEN.match(text, pos)
        if not m or m.end() == pos:
            raise AsmError("bad expression: %r" % text)
        pos = m.end()
        kind = m.lastgroup
        out.append((kind, m.group(kind)))
    return out


def split_args(text):
    """Split at top-level commas (not inside parentheses, brackets or quotes)."""
    args, depth, cur, quote = [], 0, "", False
    for ch in text:
        if ch == '"':
            quote = not quote
        if not quote:
            if ch in "([":
                depth += 1
            elif ch in ")]":
                depth -= 1
            elif ch == "," and depth == 0:
                args.append(cur.strip())
                cur = ""
                continue
        cur += ch
    if cur.strip() or args:
        args.append(cur.strip())
    return args


def substitute(text, args):
    """Replace \\1-\\9 with macro or function arguments."""
    return re.sub(r"\\([1-9])", lambda m: args[int(m.group(1)) - 1] if int(m.group(1)) <= len(args) else "", text)


# ---------------------------------------------------------------------------

class Assembler:
    def __init__(self, root):
        self.root = root
        self.files = {}
        self.prg = bytearray(b"\xFF" * (32 * BANK_SIZE))    # NESASM fills unused space with $FF
        self.written = bytearray(32 * BANK_SIZE)
        self.symbols = {}        # name -> (value, bank or None)
        self.macros = {}         # name -> list of (file, line, text)
        self.funcs = {}          # name -> body text
        self.items = []          # pass 2 record
        self.warnings = []

    # ---- source files -------------------------------------------------------

    def read(self, name):
        path = os.path.join(self.root, name)
        if not os.path.exists(path) and os.path.exists(path + ".asm"):
            path += ".asm"
        if path not in self.files:
            with open(path, encoding="latin-1") as f:
                self.files[path] = f.read().split("\n")
        return os.path.relpath(path, self.root).replace("\\", "/"), self.files[path]

    # ---- symbols and expressions ---------------------------------------------

    def full_name(self, name):
        if name.startswith("."):
            return self.scope + name
        return name

    def define(self, name, value, bank=None):
        name = self.full_name(name)
        if self.passno == 1:
            if name in self.symbols and self.symbols[name][0] != value:
                raise AsmError("symbol %s redefined" % name)
            self.symbols[name] = (value, bank)
        elif self.symbols.get(name, (None,))[0] != value:
            raise AsmError("phase error: %s was %s, now %s" % (name, self.symbols.get(name), value))
        if not name.startswith(".") and "." not in name and bank is not None:
            pass

    def lookup(self, name):
        full = self.full_name(name)
        if full in self.symbols:
            return self.symbols[full]
        raise Undefined(full)

    def eval(self, text, need=False):
        """Evaluate an expression. In pass 1 an undefined symbol gives 0
        unless need is set (then Undefined propagates)."""
        try:
            toks = tokenize(text)
            self._toks, self._pos = toks, 0
            v = self._expr(0)
            if self._pos != len(toks):
                raise AsmError("trailing junk in expression %r" % text)
            return v
        except Undefined:
            if self.passno == 1 and not need:
                return 0
            raise

    def _peek(self):
        return self._toks[self._pos] if self._pos < len(self._toks) else (None, None)

    def _next(self):
        t = self._peek()
        self._pos += 1
        return t

    def _expr(self, minprec):
        left = self._unary()
        while True:
            kind, val = self._peek()
            if kind != "op" or val not in _BINARY or _BINARY[val] < minprec + 1:
                return left
            prec = _BINARY[val]
            self._next()
            right = self._expr(prec)
            left = self._apply(val, left, right)

    @staticmethod
    def _apply(op, a, b):
        if op == "+": return a + b
        if op == "-": return a - b
        if op == "*": return a * b
        if op == "/": return int(a / b) if b else 0
        if op == "%": return a % b
        if op == "<<": return a << b
        if op == ">>": return a >> b
        if op == "&": return a & b
        if op == "|": return a | b
        if op == "^": return a ^ b
        if op in ("==", "="): return int(a == b)
        if op == "!=": return int(a != b)
        if op == "<": return int(a < b)
        if op == ">": return int(a > b)
        if op == "<=": return int(a <= b)
        if op == ">=": return int(a >= b)
        if op == "&&": return int(bool(a) and bool(b))
        if op == "||": return int(bool(a) or bool(b))
        raise AsmError("operator " + op)

    def _unary(self):
        kind, val = self._next()
        if kind == "op":
            if val == "-": return -self._unary()
            if val == "+": return self._unary()
            if val == "~": return ~self._unary()
            if val == "!": return int(not self._unary())
            if val == "<": return self._unary() & 0xFF
            if val == ">": return (self._unary() >> 8) & 0xFF
            if val == "(":
                v = self._expr(0)
                if self._next() != ("op", ")"):
                    raise AsmError("missing )")
                return v
            raise AsmError("unexpected %r" % val)
        if kind == "hex": return int(val[1:], 16)
        if kind == "bin": return int(val[1:], 2)
        if kind == "dec": return int(val)
        if kind == "name":
            if self._peek() == ("op", "("):
                return self._call(val)
            return self.lookup(val)[0]
        raise AsmError("unexpected end of expression")

    def _call(self, name):
        self._next()                                   # (
        start = self._pos
        depth = 1
        while depth:
            kind, val = self._next()
            if kind is None:
                raise AsmError("missing ) in call to " + name)
            if val == "(": depth += 1
            if val == ")": depth -= 1
        arg_toks = self._toks[start:self._pos - 1]
        upper = name.upper()
        saved = (self._toks, self._pos)
        try:
            if upper in ("LOW", "HIGH", "BANK"):
                self._toks, self._pos = arg_toks, 0
                if upper == "BANK":
                    kind, val = arg_toks[0]
                    sym = self.lookup(val)
                    return sym[1] if sym[1] is not None else 0
                v = self._expr(0)
                return v & 0xFF if upper == "LOW" else (v >> 8) & 0xFF
            if name in self.funcs:
                text = "".join(v for _, v in arg_toks)
                body = substitute(self.funcs[name], split_args(text))
                self._toks, self._pos = tokenize(body), 0
                return self._expr(0)
            raise Undefined(name + "()")
        finally:
            self._toks, self._pos = saved

    # ---- output ----------------------------------------------------------------

    def emit(self, data):
        if self.section == "code" and self.pc >= 0x8000:
            off = self.pc & (BANK_SIZE - 1)
            if off + len(data) > BANK_SIZE:
                raise AsmError("bank %d overflow at $%04X" % (self.bank, self.pc))
            base = self.bank * BANK_SIZE + off
            if self.passno == 2:
                for i, b in enumerate(data):
                    if self.written[base + i]:
                        self.warnings.append("%s:%d: overwrites bank %d $%04X" % (
                            self.cur_file, self.cur_line, self.bank, self.pc + i))
                    self.prg[base + i] = b & 0xFF
                    self.written[base + i] = 1
        self.pc += len(data)

    def code_bank(self):
        return self.bank if self.section == "code" and self.pc >= 0x8000 else None

    # ---- statements ---------------------------------------------------------------

    def assemble(self, top="smb3.asm"):
        for self.passno in (1, 2):
            self.bank, self.section, self.pc = 0, "code", 0
            self.pcs = {"code": 0, "data": 0}
            self.scope = ""
            self.cond = []
            self.pending_labels = []
            self.macro_site = None
            if self.passno == 2:
                self.macros, self.funcs = {}, {}
            name, lines = self.read(top)
            self.run_lines(name, lines)

    def run_lines(self, fname, lines, macro=None):
        i = 0
        while i < len(lines):
            text = lines[i]
            self.cur_file, self.cur_line = fname, i + 1
            i += 1
            try:
                skip = self.statement(text, fname, lines, i, macro)
            except AsmError as e:
                raise AsmError("%s:%d: %s\n    %s" % (fname, i, e, text.strip()))
            except Undefined as e:
                raise AsmError("%s:%d: undefined symbol %s\n    %s" % (fname, i, e, text.strip()))
            if skip:
                i = skip

    def statement(self, text, fname, lines, nexti, macro):
        code = self.strip_comment(text)
        if not code.strip():
            return None
        active = all(self.cond)
        first = code.split(None, 1)[0]
        low = first.lower()
        if low in ("if", "else", "endif"):
            if low == "if":
                self.cond.append(bool(self.eval(code.split(None, 1)[1], need=True)) if active else False)
            elif low == "else":
                self.cond[-1] = not self.cond[-1]
            else:
                self.cond.pop()
            return None
        if not active:
            return None

        # constant: NAME = expr
        m = re.match(r"^\s*([A-Za-z_.][\w.]*)\s*=\s*(.+)$", code)
        if m:
            self.define(m.group(1), self.eval(m.group(2), need=self.passno == 2))
            return None

        label, rest = None, code
        m = re.match(r"^\s*(\.?[A-Za-z_][\w.]*):(.*)$", code)
        if m:
            label, rest = m.group(1), m.group(2)
        elif not code[0].isspace():
            word = code.split(None, 1)
            if word[0].lower() not in DIRECTIVES and word[0].upper() not in MNEMONICS:
                label, rest = word[0], (word[1] if len(word) > 1 else "")
        m = re.match(r"\s*(\S*)\s*(.*)$", rest)
        op, operand = m.group(1), m.group(2).strip()
        if "." + op.lower() in _DOTTED and op not in self.macros:
            op = "." + op
        lop = op.lower()

        if lop == ".macro":
            body, j = [], nexti
            while self.strip_comment(lines[j]).split(None, 1)[:1] != [".endm"] and \
                    self.strip_comment(lines[j]).strip().lower() != ".endm":
                body.append(lines[j])
                j += 1
            self.macros[label] = body
            return j + 1
        if lop == ".func":
            self.funcs[label] = operand
            return None

        if label:
            if not label.startswith("."):
                self.scope = label
            self.define(label, self.pc, self.code_bank())
            self.pending_labels.append(self.full_name(label))
        if not op:
            return None
        self.operation(op, operand, fname)
        return None

    @staticmethod
    def strip_comment(text):
        out, quote = [], False
        for ch in text:
            if ch == '"':
                quote = not quote
            elif ch == ";" and not quote:
                break
            out.append(ch)
        return "".join(out).rstrip()

    def record(self, kind, **kw):
        if self.passno == 2:
            # Inside a macro, report the line that invoked it.
            fname, line = self.macro_site or (self.cur_file, self.cur_line)
            kw.update(kind=kind, bank=self.code_bank(), pc=self.pc, file=fname,
                      line=line, labels=self.pending_labels)
            self.items.append(kw)
        self.pending_labels = []

    def operation(self, op, operand, fname):
        lop = op.lower()
        if op in self.macros:
            args = []
            for a in split_args(operand):
                # NESASM keeps an index suffix with its operand: in
                # "SUB [Ptr],Y" or "ADD Table,X", \1 is the whole operand.
                if a.upper() in ("X", "Y") and args:
                    args[-1] += "," + a
                else:
                    args.append(a)
            body = [substitute(t, args) for t in self.macros[op]]
            saved = (self.cur_file, self.cur_line)
            outer_site = self.macro_site
            if outer_site is None:
                self.macro_site = saved
            self.run_lines(fname, body, macro=op)
            self.macro_site = outer_site
            self.cur_file, self.cur_line = saved
            return
        if lop in (".byte", ".db"):
            data = []
            for a in split_args(operand):
                if a.startswith('"'):
                    data.extend(a[1:-1].encode("latin-1"))
                else:
                    data.append(self.eval(a) & 0xFF)
            self.record("data", data=data, source=operand)
            self.emit(data)
        elif lop in (".word", ".dw"):
            data, exprs = [], split_args(operand)
            for a in exprs:
                v = self.eval(a) & 0xFFFF
                data += [v & 0xFF, v >> 8]
            self.record("word", data=data, source=operand, exprs=exprs)
            self.emit(data)
        elif lop == ".ds":
            n = self.eval(operand, need=True)
            self.record("ds", size=n)
            self.emit([0] * n)
        elif lop == ".org":
            self.pc = self.eval(operand, need=True)
        elif lop == ".bank":
            self.pcs[self.section] = self.pc
            self.bank = self.eval(operand, need=True)
            self.section = "code"
        elif lop in (".data", ".code", ".zp", ".bss"):
            self.pcs[self.section] = self.pc
            self.section = "data" if lop != ".code" else "code"
            self.pc = self.pcs[self.section]
        elif lop == ".include":
            name, lines = self.read(operand.strip('"'))
            self.run_lines(name, lines)
        elif lop in (".incchr", ".inesprg", ".ineschr", ".inesmap", ".inesmir"):
            pass
        elif lop == "fail":
            raise AsmError("fail: " + operand)
        elif op.upper() in MNEMONICS:
            self.instruction(op.upper(), operand)
        else:
            raise AsmError("unknown operation %r" % op)

    def instruction(self, mn, operand):
        expr, mode = None, None
        o = operand.replace(" ", "").replace("\t", "")
        if mn in IMPLIED:
            mode = "imp"
        elif mn in BRANCHES:
            mode, expr = "rel", operand
        elif o in ("", "A"):
            mode = "acc"
        elif o.startswith("#"):
            mode, expr = "imm", operand.strip()[1:]
        elif o.startswith("[") and o.upper().endswith("],Y"):
            mode, expr = "indy", o[1:-3]
        elif o.startswith("[") and o.upper().endswith(",X]"):
            mode, expr = "indx", o[1:-3]
        elif o.startswith("[") and o.endswith("]"):
            mode, expr = "ind", o[1:-1]
        else:
            zp = o.startswith("<")
            body = o[1:] if zp else o
            idx = ""
            if body.upper().endswith(",X") or body.upper().endswith(",Y"):
                idx, body = body[-1].lower(), body[:-2]
            mode, expr = ("zp" if zp else "abs") + idx, body

        table = OPCODES.get(mn, {})
        if mode == "imp":
            opcode = IMPLIED[mn]
        elif mode == "rel":
            opcode = BRANCHES[mn]
        else:
            if mode not in table:
                raise AsmError("%s has no %s mode" % (mn, mode))
            opcode = table[mode]

        value = self.eval(expr) if expr is not None else None
        size = SIZE[mode]
        if mode == "rel":
            target = value
            delta = target - (self.pc + 2)
            if self.passno == 2 and not -128 <= delta <= 127:
                raise AsmError("branch out of range")
            data = [opcode, delta & 0xFF]
        elif size == 1:
            data = [opcode]
        elif size == 2:
            data = [opcode, value & 0xFF]
        else:
            data = [opcode, value & 0xFF, (value >> 8) & 0xFF]
        self.record("ins", mnem=mn, mode=mode, value=value, expr=expr, size=size)
        self.emit(data)
