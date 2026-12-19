"""Read a sampling profile from the DOS games (SMB3 -R [F], src/dos/sprof.c)
and name where the time went, from the link map.

Usage: python tools/sprof.py SAMPLES.BIN [--map SMB3.MAP] [--top N]

The map must be the one linked with the EXE that made the samples: by
default an SMB3.MAP in the same folder as SAMPLES.BIN (copy it there with
the EXE), else build/dos/SMB3.MAP, which a later build replaces.

Each count is where the CPU was at one of the real-time clock's interrupts
(1,024 a second): a 32-byte piece of resident code (by its offset from the
program's load address) or of an overlay section (by its offset in it). A
piece is named by the public symbol at or before its middle, and that
symbol's module; code with interrupts off is not seen (the timer
interrupt's handler measures its own time, in the file's header). Prints
ms a frame by group of modules, then the symbols that take the most.
"""
import argparse
import bisect
import collections
import os
import re
import struct
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# module (object file name without .obj) -> group
GROUPS = [
    (r"bank\d\d$", "translated game code"),
    (r"native$", "game routines in the port's own code (native.c)"),
    (r"(asmcall|cpu|tables)$", "runtime (asm_call, cpu.c)"),
    (r"hw_stub$", "PPU/APU stub (hw_stub.c)"),
    (r"apu$", "PPU/APU stub (hw_stub.c)"),
    (r"frame$", "frame model (frame.c)"),
    (r"(mx|mxa|modex|chr_dos|nespal)$", "renderer"),
    (r"vflip$", "vflip.c (mostly vf_wait: waiting for a flip)"),
    (r"(dosmain|cheats|preload|sprof|warps|assets|timer|adlib|opl|vflip)$", "DOS front end"),
]


def group_of(module):
    for pat, g in GROUPS:
        if re.match(pat, module):
            return g
    if module.startswith("(overlay manager)"):
        return "overlay manager"
    return "C library"


def parse_map(path):
    """resident code symbols [(address, name, module)], each section's
    [(offset, name, module)], resident code segment ranges"""
    res, secs = [], {}
    code_ranges = []
    section, sec_base, module = None, 0, None
    seg_re = re.compile(r"^(\S+)\s+(CODE|_OVLCODE)\s+\S*\s+([0-9a-f]{4}):([0-9a-f]{4})\s+([0-9a-f]+)\s*$")
    sym_re = re.compile(r"^([0-9a-f]{4}):([0-9a-f]{4})[*+s]*\s+(\S+)\s*$")   # (s: static, option statics)
    in_segments = False
    with open(path) as f:
        for line in f:
            if line.startswith("Segment ") and "Class" in line:
                in_segments = True
                continue
            m = re.match(r"Overlay section (\d+) address ([0-9a-f]{4}):([0-9a-f]{4})", line)
            if m:
                section = int(m.group(1))
                sec_base = int(m.group(2), 16) * 16 + int(m.group(3), 16)
                secs.setdefault(section, [])
                continue
            m = re.match(r"Module: (.*?)\((.*)\)\s*$", line)
            if m:
                inner = m.group(2)
                module = os.path.splitext(os.path.basename(inner.replace("\\", "/")))[0]
                if "wovl" in m.group(1).lower() or "ovl" in module.lower() and "clib" not in m.group(1).lower():
                    pass
                continue
            if in_segments:
                m = seg_re.match(line)
                if m and not re.match(r"bank\d\d_TEXT", m.group(1)) or (
                        m and int(m.group(1)[4:6]) in (26, 28, 30, 31)):
                    a = int(m.group(3), 16) * 16 + int(m.group(4), 16)
                    code_ranges.append((a, a + int(m.group(5), 16), m.group(1)))
            m = sym_re.match(line)
            if m and module:
                a = int(m.group(1), 16) * 16 + int(m.group(2), 16)
                if section is None:
                    res.append((a, m.group(3), module))
                else:
                    secs[section].append((a - sec_base, m.group(3), module))
    res.sort()
    for k in secs:
        secs[k].sort()
    return res, secs, code_ranges


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("samples")
    ap.add_argument("--map", help="the EXE's link map (default: SMB3.MAP beside SAMPLES.BIN, "
                    "else build/dos/SMB3.MAP)")
    ap.add_argument("--top", type=int, default=40)
    args = ap.parse_args()

    d = open(args.samples, "rb").read()
    if d[:4] != b"SPRF":
        print("not a SAMPLES.BIN")
        return 1
    h = struct.unpack("<18H", d[4:40])
    rate, first = h[1], h[2] | h[3] << 16
    frames, samples = h[4] | h[5] << 16, h[6] | h[7] << 16
    below, above, elsewhere = h[8] | h[9] << 16, h[10] | h[11] << 16, h[12] | h[13] << 16
    isr = h[14] | h[15] << 16
    nres, nsec = h[16], h[17]
    paras = struct.unpack("<%dH" % nsec, d[40:40 + 2 * nsec])
    at = 40 + 2 * nsec
    total = nres + sum((p + 1) // 2 for p in paras)
    counts = struct.unpack("<%dH" % total, d[at:at + 2 * total])

    if not args.map:
        args.map = os.path.join(os.path.dirname(os.path.abspath(args.samples)), "SMB3.MAP")
        if not os.path.exists(args.map):
            args.map = os.path.join(ROOT, "build", "dos", "SMB3.MAP")
            print("(map: %s, the latest build's: right only if it made these samples)" % args.map)
    res, secs, code_ranges = parse_map(args.map)
    res_addr = [a for a, _, _ in res]
    # the overlay manager's code: the _OVLCODE segment
    ovl = [(a, b) for a, b, n in code_ranges if n == "_TEXT" and False]

    ms = 1000.0 / rate / max(frames, 1)          # ms a frame for one count
    by_sym = collections.Counter()
    by_group = collections.Counter()

    def name_res(a):
        i = bisect.bisect_right(res_addr, a) - 1
        if i < 0:
            return "(before any symbol)", "?"
        return res[i][1], res[i][2]

    for b in range(nres):
        c = counts[b]
        if c:
            sym, mod = name_res(b * 32 + 16)
            by_sym[(sym, mod)] += c
            by_group[group_of(mod)] += c
    base = nres
    for k in range(nsec):
        n = (paras[k] + 1) // 2
        syms = secs.get(k + 1, [])
        offs = [o for o, _, _ in syms]
        for j in range(n):
            c = counts[base + j]
            if not c:
                continue
            i = bisect.bisect_right(offs, j * 32 + 16) - 1
            sym, mod = (syms[i][1], syms[i][2]) if i >= 0 else ("(section %d)" % (k + 1), "bank?")
            by_sym[(sym, mod)] += c
            by_group[group_of(mod)] += c
        base += n
    by_group["DOS and drivers (below the program)"] += below
    by_group["BIOS (A000h and above)"] += above
    by_group["elsewhere in the program"] += elsewhere

    print("%s: frames %d-%d, %d samples (%d a second), %.2f ms a frame in all" % (
        os.path.basename(args.samples), first, first + frames, samples, rate, samples * ms))
    print("timer interrupt's handler (not sampled): %.2f ms a frame" % (isr / 1193.182 / max(frames, 1)))
    print("\nby group (ms a frame):")
    for g, c in by_group.most_common():
        print("  %6.2f  %5.1f%%  %s" % (c * ms, 100.0 * c / samples, g))
    print("\nby symbol (ms a frame):")
    for (sym, mod), c in by_sym.most_common(args.top):
        print("  %6.2f  %5.1f%%  %-34s %s" % (c * ms, 100.0 * c / samples, sym, mod))
    return 0


if __name__ == "__main__":
    sys.exit(main())
