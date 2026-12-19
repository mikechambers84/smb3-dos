"""Where the 8086 assembly back end's time goes: each 6502 instruction's
count in a profiling run (the PC build: profpc.txt) times the length of its
usual path in the generated assembly (asmcost.txt, written by gen_c.py
--asm). DOSBox-X's 286 and 386 presets charge about one cycle an
instruction, so this estimates the cycles of the translated code itself;
the C helpers it calls (rd, hw_w2007, ...) are counted as calls, not
cycles, and listed apart.

Usage: python tools/asmcost.py PROFPC.TXT ASMCOST.TXT [--routines N]

  1. python tools/xlat/gen_c.py --profile --out build/genprof
     python tools/build_pc.py --opt --no-checks --gen build/genprof
         --out build/pcprof --cflags=-dSMB3_PROFILE smb3pc
     (in build/pcprof) SMB3_PROF_FROM=1500 smb3pc 3000 -W 1 -M 20,40,0,66 -z 1
  2. python tools/xlat/gen_c.py --asm all --out build/genall
  3. python tools/asmcost.py build/pcprof/profpc.txt build/genall/asmcost.txt
"""
import argparse
import collections


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("profpc")
    ap.add_argument("asmcost")
    ap.add_argument("--routines", type=int, default=25)
    args = ap.parse_args()

    frames, count, calls = 1, {}, {}
    for line in open(args.profpc):
        p = line.split()
        if p[0] == "frames":
            frames = int(p[1])
        elif p[0] == "A":
            count[int(p[1], 16)] = int(p[2])
        elif p[0] == "C":
            calls[int(p[1], 16)] = int(p[2])

    names = {}
    by_kind = collections.Counter()
    kind_n = collections.Counter()
    by_routine = collections.Counter()
    helpers = collections.Counter()
    total = n6502 = 0
    owner = None
    for line in open(args.asmcost):
        p = line.split()
        b, pc, mnem, rest = int(p[0], 16), int(p[1], 16), p[2], p[3:]
        key = b << 16 | pc
        if mnem == "entry":
            owner = key
            n = calls.get(key, 0)
            kind = "(routine entry)"
            cost = int(rest[0])
            hs = []
        else:
            n = count.get(key, 0)
            kind = "%s %s" % (mnem, rest[0])
            cost = int(rest[1])
            hs = rest[2:]
            n6502 += n
        c = n * cost
        total += c
        by_kind[kind] += c
        kind_n[kind] += n
        by_routine[owner] += c
        for hname in hs:
            helpers[hname] += n
    print("frames %d: 6502 instructions a frame %d, 8086 instructions a frame (usual paths) %d, %.2f each"
          % (frames, n6502 / frames, total / frames, total / max(n6502, 1)))
    print("\nby instruction kind (8086 instructions a frame, share, 6502 instructions a frame, 8086 each):")
    for k, c in by_kind.most_common(30):
        print("  %7d %5.1f%%  %-22s %6d  %5.1f" % (c / frames, 100.0 * c / total, k, kind_n[k] / frames,
                                                   c / max(kind_n[k], 1)))
    print("\nC helpers called (calls a frame):")
    for hname, n in helpers.most_common():
        print("  %7d  %s" % (n / frames, hname))
    print("\nby routine (8086 instructions a frame, share, address):")
    for r, c in by_routine.most_common(args.routines):
        print("  %7d %5.1f%%  %02X:%04X" % (c / frames, 100.0 * c / total, r >> 16, r & 0xFFFF))


if __name__ == "__main__":
    main()
