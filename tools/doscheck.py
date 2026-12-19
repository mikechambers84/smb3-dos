"""Check the 16-bit DOS build against the PC build on a sample of levels.

Each level is entered as in tools/levelruns.py (-W, -M, random input -z) by
both programs: build/pc/smb3pc.exe directly, build/dos/SMB3DOS.EXE in one
DOSBox-X session at full speed. Their first two report lines (frames, NMIs,
RAM hash; WRAM hash) must be equal. This exercises the
dynamic overlay manager with each level's mix of banks.

Usage: python tools/doscheck.py [--per-world N] [--frames F] [--seed S]
  --per-world  levels per world, of different tilesets where possible
               (default 3)

Build first: tools/build_pc.py smb3pc and tools/build_dos.py.
"""
import argparse
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import levelruns  # noqa: E402

PC = os.path.join(ROOT, "build", "pc", "smb3pc.exe")
DOSDIR = os.path.join(ROOT, "build", "dos")


def pick(per_world):
    out = []
    for w in range(1, 9):
        seen, lv = set(), []
        for x in levelruns.levels(w):
            if x["tileset"] not in seen and x["layout"] not in ("$0000",):
                seen.add(x["tileset"])
                lv.append(x)
        out += lv[:per_world]
    return out


def args_for(lv, frames, seed):
    return [str(frames), "-W", str(lv["world"]),
            "-M", "%X,%X,%X,%X" % (lv["y"], lv["x"], lv["xhi"], lv["tile"]), "-z", str(seed)]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--per-world", type=int, default=3)
    ap.add_argument("--frames", type=int, default=7000)
    ap.add_argument("--seed", type=int, default=1)
    args = ap.parse_args()

    todo = pick(args.per_world)
    cmds = []
    for lv in todo:
        name = "W%d_%02d.TXT" % (lv["world"], lv["index"])
        cmds.append("SMB3DOS.EXE %s > %s" % (" ".join(args_for(lv, args.frames, args.seed)), name))
        if os.path.exists(os.path.join(DOSDIR, name)):
            os.remove(os.path.join(DOSDIR, name))
    print("running %d levels in DOSBox-X (one session)..." % len(todo))
    sys.stdout.flush()
    subprocess.run([sys.executable, os.path.join(ROOT, "tools", "dosrun.py"), "max", DOSDIR] + cmds,
                   capture_output=True, text=True)

    bad = 0
    for lv in todo:
        pc = subprocess.run([PC] + args_for(lv, args.frames, args.seed), capture_output=True, text=True,
                            cwd=os.path.join(ROOT, "build", "pc")).stdout.splitlines()[:2]
        try:
            with open(os.path.join(DOSDIR, "W%d_%02d.TXT" % (lv["world"], lv["index"]))) as f:
                dos = f.read().splitlines()[:2]
        except OSError:
            dos = ["(no output)"]
        # (the DOS builds leave out the hardware access counts: compared
        # without them)
        strip = lambda ls: [re.sub(r"(PPU|APU) writes [0-9]+, ", "", l) for l in ls]
        same = strip(pc) == strip(dos)
        bad += not same
        print("W%d #%02d %-11s %-6s %s" % (lv["world"], lv["index"],
              levelruns.TILESETS.get(lv["tileset"], str(lv["tileset"])), lv["layout"],
              "same" if same else "DIFFERENT"))
        if not same:
            print("    PC:  " + " | ".join(pc))
            print("    DOS: " + " | ".join(dos))
    print("%d levels, %d different" % (len(todo), bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
