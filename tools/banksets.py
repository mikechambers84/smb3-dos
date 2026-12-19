"""How much translated code each frame needs, for planning code banking in
16-bit DOS.

Reads the per-frame bank masks that lockstep -B writes (levelruns.py
--lockstep-args "-B banks.bin" puts one in each run's folder) and the code
size of each bank from the DOS link map (tools/build_dos.py), then reports
the code each frame touches and simulates an overlay area of several sizes
that keeps the most recently used banks (loads per 1,000 frames).

Usage: python tools/banksets.py [--map build/dos/SMB3DOS.MAP] [--from F] DIR...
  --from F  ignore frames before F (default 1460: start-up and the menu)
"""
import argparse
import glob
import os
import re
import struct
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def bank_sizes(mapf):
    sizes = [0] * 32
    with open(mapf) as f:
        for line in f:
            m = re.match(r"bank(\d\d)_TEXT\s+\S+\s+\S*\s+[0-9a-f]{4}:[0-9a-f]{4}\s+([0-9a-f]+)", line)
            if m:
                sizes[int(m.group(1))] += int(m.group(2), 16)
    return sizes


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--map", default=os.path.join(ROOT, "build", "dos", "SMB3DOS.MAP"))
    ap.add_argument("--from", dest="start", type=int, default=1460)
    ap.add_argument("dirs", nargs="+")
    args = ap.parse_args()
    size = bank_sizes(args.map)

    runs = []
    for d in args.dirs:
        for fn in sorted(glob.glob(os.path.join(d, "**", "banks.bin"), recursive=True)):
            with open(fn, "rb") as f:
                data = f.read()
            masks = list(struct.unpack("<%dI" % (len(data) // 4), data))[args.start:]
            runs.append((fn, masks))
    frames = [m for _, ms in runs for m in ms]
    if not frames:
        print("no banks.bin found")
        return 1

    def kb(mask):
        return sum(size[b] for b in range(32) if mask >> b & 1) / 1024

    per = sorted(kb(m) for m in frames)
    n = len(per)
    print("%d runs, %d frames" % (len(runs), n))
    print("code touched per frame: median %.0f KB, 95%% %.0f KB, 99%% %.0f KB, max %.0f KB" % (
        per[n // 2], per[n * 95 // 100], per[n * 99 // 100], per[-1]))
    always = ~0
    for m in frames:
        always &= m
    print("banks in every frame: %s (%.0f KB)" % (
        " ".join(str(b) for b in range(32) if always >> b & 1), kb(always)))
    use = [sum(1 for m in frames if m >> b & 1) for b in range(32)]
    print("frames using each bank (%%), code KB:")
    print("  " + "  ".join("%d:%d%%/%dK" % (b, use[b] * 100 // n, size[b] // 1024)
                           for b in range(32) if use[b]))
    worst = max(runs, key=lambda r: max(kb(m) for m in r[1]) if r[1] else 0)
    union = 0
    for m in worst[1]:
        union |= m
    print("largest single frame in %s; that run uses %.0f KB in all" % (os.path.dirname(worst[0]), kb(union)))

    # overlay area that keeps the most recently used banks, per run (a
    # level is entered fresh each run); banks 30 and 31 are fixed, not in it
    print("overlay area (banks 0-29, least recently used out): loads per 1,000 frames")
    for cap in (128, 144, 160, 176, 184, 192, 200, 208, 224, 232, 240, 256):
        loads = loaded_kb = 0
        for _, ms in runs:
            cache = []                      # most recent last
            for m in ms:
                for b in range(30):
                    if not m >> b & 1:
                        continue
                    if b in cache:
                        cache.remove(b)
                        cache.append(b)
                        continue
                    loads += 1
                    loaded_kb += size[b] / 1024
                    cache.append(b)
                    while sum(size[x] for x in cache) > cap * 1024 and len(cache) > 1:
                        cache.pop(0)
        print("  %3d KB: %7.1f loads, %8.0f KB loaded" % (cap, loads * 1000 / n, loaded_kb * 1000 / n))
    return 0


if __name__ == "__main__":
    sys.exit(main())
