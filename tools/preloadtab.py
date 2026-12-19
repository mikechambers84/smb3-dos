"""The DOS game's preload table (src/dos/preload_tab.h, for src/dos/preload.c):
for each value of Level_Tileset, the overlay banks whose code the scenes with
that tileset ran, and the CHR banks the Mode X renderer read in them, in the
level runs, most used first.

Make the runs with the traces (lockstep -B and -H, the Mode X renderer):

    python tools/levelruns.py --frames 6000 --lockstep-args "-B banks.bin -H chr.bin -V 1 -X"
    python tools/preloadtab.py build/levelruns/s1

A scene starts at each change of Level_Tileset ($070A) from frame 1400 (the
map, where lockstep -M has put Mario), as the game sees it (preload.c). A
bank is listed if at least CODE_SHARE of the tileset's scenes ran code in it
(CHR_SHARE of them read the CHR bank). Tried over the 180 levels, the table
made from half of them tested on the other half (per 1,000 frames): overlay
loads after a scene's first 8 frames from 2.0 to 0.3 with a 231 KB area,
with about as many loads in all (2.1 at scene changes, against 2.0 now;
from 17.4 to 13.5 with 176 KB, where some scenes' code does not fit); CHR
loads with 24 slots from 6.2 to 0.9 (9.5 at scene changes, against 1.7). A
lower share loads more banks at the scene change that the scene then does
not use (code at 5%: 3.6 loads at scene changes, 0.1 later); a higher one
leaves more loads to the middle of the scene (CHR at 60%: 2.9).

Usage: python tools/preloadtab.py [--map build/dos/SMB3.MAP] [--out F] DIR...
"""
import argparse
import glob
import os
import re
import struct
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
from build_dos import RESIDENT_BANKS          # noqa: E402
from levelruns import TILESETS                # noqa: E402

START = 1400            # the map, Mario put there (lockstep -M)
CODE_SHARE = 0.25
CHR_SHARE = 0.40
CHR_SLOTS = 24          # the VGA build's CHR cache (chr_dos.c)


def scenes(d):
    """(tileset, first frame, end frame, [bank masks], [CHR bank sets]) of each scene of a run"""
    with open(os.path.join(d, "banks.bin"), "rb") as f:
        b = f.read()
    with open(os.path.join(d, "chr.bin"), "rb") as f:
        c = f.read()
    with open(os.path.join(d, "out.txt")) as f:
        text = f.read()
    n = min(len(b) // 4, len(c) // 32)
    masks = struct.unpack("<%dI" % n, b[:n * 4])
    changes = [(int(m.group(1)), int(m.group(2), 16))
               for m in re.finditer(r"frame (\d+): \$070A Level_Tileset = C ([0-9A-F]+)", text)]
    starts = sorted({START} | {f for f, _ in changes if START <= f < n})
    out = []
    for i, s in enumerate(starts):
        e = starts[i + 1] if i + 1 < len(starts) else n
        ts = None
        for f, t in changes:
            if f <= s:
                ts = t
        code, chr_ = set(), set()
        for f in range(s, e):
            code.update(k for k in range(32) if masks[f] >> k & 1 and k not in RESIDENT_BANKS)
            row = c[f * 32:(f + 1) * 32]
            chr_.update(k for k in range(256) if row[k >> 3] >> (k & 7) & 1)
        out.append((ts, e - s, code, chr_))
    return out


def ranked(counts, frames, nsc, share):
    """the banks used by at least share of the scenes, most used first"""
    keep = [k for k, v in counts.items() if v >= share * nsc]
    return sorted(keep, key=lambda k: (-counts[k], -frames[k], k))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--map", default=os.path.join(ROOT, "build", "dos", "SMB3.MAP"),
                    help="link map for the code sizes in the comments")
    ap.add_argument("--out", default=os.path.join(ROOT, "src", "dos", "preload_tab.h"))
    ap.add_argument("dirs", nargs="+")
    args = ap.parse_args()

    runs = sorted(d for root in args.dirs for d in glob.glob(os.path.join(root, "*"))
                  if all(os.path.exists(os.path.join(d, f)) for f in ("banks.bin", "chr.bin", "out.txt")))
    if not runs:
        print("no runs with banks.bin, chr.bin and out.txt")
        return 1
    size = [0] * 32
    if os.path.exists(args.map):
        with open(args.map) as f:
            for line in f:
                m = re.match(r"bank(\d\d)_TEXT\s+\S+\s+\S*\s+[0-9a-f]{4}:[0-9a-f]{4}\s+([0-9a-f]+)", line)
                if m:
                    size[int(m.group(1))] += int(m.group(2), 16)

    per = {}            # tileset: [scenes, code counts, code frames, CHR counts, CHR frames]
    nscenes = 0
    for d in runs:
        for ts, nf, code, chr_ in scenes(d):
            if ts is None:
                continue
            p = per.setdefault(ts, [0, {}, {}, {}, {}])
            p[0] += 1
            nscenes += 1
            for k in code:
                p[1][k] = p[1].get(k, 0) + 1
                p[2][k] = p[2].get(k, 0) + nf
            for k in chr_:
                p[3][k] = p[3].get(k, 0) + 1
                p[4][k] = p[4].get(k, 0) + nf
    ntiles = max(per) + 1
    code_w = max(1, max(len(ranked(p[1], p[2], p[0], CODE_SHARE)) for p in per.values())) + 1
    chr_w = CHR_SLOTS + 1

    lines = ["/* Generated by tools/preloadtab.py from the level runs' traces (%d runs, %d scenes). Do not edit." % (
                 len(runs), nscenes),
             " * For each value of Level_Tileset: the overlay banks whose code its scenes ran (used by at least",
             " * %d%% of them) and the CHR banks (1 KB) the Mode X renderer read in them (at least %d%%, at most" % (
                 CODE_SHARE * 100, CHR_SHARE * 100),
             " * %d: the CHR cache's slots), most used first; 0xFF ends a list. (src/dos/preload.c) */" % CHR_SLOTS,
             "#define PRELOAD_TILESETS %d" % ntiles,
             "#define PRELOAD_CODE_MAX %d" % code_w,
             "#define PRELOAD_CHR_MAX %d" % chr_w,
             ""]

    def row(vals, width):
        return "{" + ", ".join(str(v) for v in vals + [255] * (width - len(vals))) + "}"

    code_rows, chr_rows = [], []
    for ts in range(ntiles):
        name = TILESETS.get(ts, "map" if ts == 0 else "-")
        if ts in per:
            p = per[ts]
            code = ranked(p[1], p[2], p[0], CODE_SHARE)
            chr_ = ranked(p[3], p[4], p[0], CHR_SHARE)[:CHR_SLOTS]
            note = "%d scenes, %d KB" % (p[0], sum(size[k] for k in code) // 1024)
        else:
            code, chr_, note = [], [], "no scenes"
        code_rows.append("    %s,     /* %d %s: %s */" % (row(code, code_w), ts, name, note))
        chr_rows.append("    %s,     /* %d %s */" % (row(chr_, chr_w), ts, name))
    lines += ["static const uint8_t __far preload_code[PRELOAD_TILESETS][PRELOAD_CODE_MAX] = {"]
    lines += code_rows + ["};", ""]
    lines += ["static const uint8_t __far preload_chr[PRELOAD_TILESETS][PRELOAD_CHR_MAX] = {"]
    lines += chr_rows + ["};", ""]
    with open(args.out, "w") as f:
        f.write("\n".join(lines))
    print("wrote %s: %d tilesets from %d runs, %d scenes" % (
        os.path.relpath(args.out, ROOT), ntiles, len(runs), nscenes))
    return 0


if __name__ == "__main__":
    sys.exit(main())
