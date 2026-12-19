"""Assemble smb3.asm with the NESASM model and compare with smb3.nes.

Usage: python tools/xlat/check_asm.py [--rom smb3.nes]

Prints per-bank results and, for mismatches, the source lines involved.
"""
import argparse
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from nesasm import Assembler, BANK_SIZE  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--rom", default=os.path.join(ROOT, "smb3.nes"))
    args = ap.parse_args()

    t = time.time()
    asm = Assembler(ROOT)
    asm.assemble()
    rom = open(args.rom, "rb").read()
    prg = rom[16:16 + 32 * BANK_SIZE]
    print("assembled in %.1f s: %d items, %d symbols, %d macros, %d functions" % (
        time.time() - t, len(asm.items), len(asm.symbols), len(asm.macros), len(asm.funcs)))
    for w in asm.warnings[:10]:
        print("warning:", w)

    # Map ROM offsets to the item that wrote them, for reporting.
    owner = {}
    for it in asm.items:
        if it["bank"] is None:
            continue
        size = it.get("size") if it["kind"] in ("ins", "ds") else len(it["data"])
        base = it["bank"] * BANK_SIZE + (it["pc"] & (BANK_SIZE - 1))
        for i in range(size):
            owner[base + i] = it

    bad_total = 0
    for b in range(32):
        lo, hi = b * BANK_SIZE, (b + 1) * BANK_SIZE
        diffs = [i for i in range(lo, hi) if asm.prg[i] != prg[i]]
        unwritten = sum(1 for i in range(lo, hi) if not asm.written[i])
        bad_total += len(diffs)
        status = "OK" if not diffs else "%d bytes differ" % len(diffs)
        print("bank %2d: %s (%d bytes not written by source)" % (b, status, unwritten))
        for i in diffs[:5]:
            it = owner.get(i)
            where = "%s:%d" % (it["file"], it["line"]) if it else "(no source)"
            print("    offset $%05X ($%04X): got $%02X, ROM $%02X  %s" % (
                i, 0x8000 | (i & 0x1FFF), asm.prg[i], prg[i], where))
    print("TOTAL: %s" % ("byte-exact" if not bad_total else "%d bytes differ" % bad_total))
    return 1 if bad_total else 0


if __name__ == "__main__":
    sys.exit(main())
