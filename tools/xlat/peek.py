"""Print named RAM variables from a ram.bin dump (2 KB RAM + 8 KB WRAM)
written by the PC test program.

Usage: python tools/xlat/peek.py ram.bin NAME [NAME ...]
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from nesasm import Assembler  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def main():
    data = open(sys.argv[1], "rb").read()
    asm = Assembler(ROOT)
    asm.assemble()
    for name in sys.argv[2:]:
        addr = asm.symbols[name][0]
        if addr < 0x800:
            v = data[addr]
        elif 0x6000 <= addr < 0x8000:
            v = data[0x800 + addr - 0x6000]
        else:
            print("%-24s $%04X (not RAM)" % (name, addr))
            continue
        print("%-24s $%04X = $%02X (%d)" % (name, addr, v, v))


if __name__ == "__main__":
    main()
