"""Run the lockstep check in every level of Worlds 1-8.

Each level is entered from its world map: lockstep starts the world from
the game's debug menu (-W), puts Mario on the level's map position (-M,
from the world's ByRowType/ByScrCol tables in PRG/maps/WorldNS.asm) and
presses A; then random input plays (-z). Levels that share a layout and
object set (hammer brother battles, Toad houses) are run once.

Usage: python tools/levelruns.py [--frames N] [--seed S] [--jobs J]
                                 [--world W ...] [--list]
  --jobs    runs at a time (default: a quarter of the CPU cores)
  --frames  frames per run, including about 1460 to enter the level
            (default 4500)
  --seed    random input seed (default 1)
  --list    only list the levels
  --lockstep-args  extra lockstep arguments, e.g. "-B banks.bin"

Each run works in build/levelruns/sSEED/wW_NN/ (output in out.txt, ram.bin and
ref_ram.bin). Build lockstep first (tools/build_pc.py lockstep).
"""
import argparse
import concurrent.futures
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LOCKSTEP = os.path.join(ROOT, "build", "pc", "lockstep.exe")
ROM = os.path.join(ROOT, "smb3.nes")
OUT = os.path.join(ROOT, "build", "levelruns")

# names from the disassembly comments; "?" = not confirmed there
TILESETS = {1: "plains", 2: "fortress", 3: "hills", 4: "high-up", 5: "plant", 6: "water?",
            7: "toad house", 8: "pipe?", 9: "desert?", 10: "airship", 11: "giant?", 12: "ice",
            13: "sky?", 14: "underground", 15: "bonus", 16: "spade game", 17: "N-spade"}
TILE_TOADHOUSE, TILE_SPADEBONUS = 0x50, 0xE8


def table(text, world, name):
    """Values of the table W<world>_<name>, across its _S2.._S4 parts."""
    m = re.search(r"^W%d_%s:(.*?)(?=^W%d_(?!%s)|\Z)" % (world, name, world, name), text, re.S | re.M)
    vals = []
    for line in m.group(1).split("\n"):
        line = line.split(";")[0]
        line = re.sub(r"^\s*W%d_%s_S\d:" % (world, name), "", line)
        dm = re.match(r"\s*\.(byte|word)\s+(.*)", line)
        if dm:
            vals += [v.strip() for v in dm.group(2).split(",") if v.strip()]
    return vals


def levels(world):
    with open(os.path.join(ROOT, "PRG", "maps", "World%dS.asm" % world), encoding="latin-1") as f:
        text = f.read()
    rows, cols = table(text, world, "ByRowType"), table(text, world, "ByScrCol")
    objs, lays = table(text, world, "ObjSets"), table(text, world, "LevelLayout")
    assert len(rows) == len(cols) == len(objs) == len(lays), (world, len(rows), len(cols), len(objs), len(lays))
    seen, out = set(), []
    for i, (r, c, o, l) in enumerate(zip(rows, cols, objs, lays)):
        if (o, l) in seen:
            continue
        seen.add((o, l))
        r, c = int(r[1:], 16), int(c[1:], 16)
        tile = 0x66
        if l == "TOADL":
            tile = TILE_TOADHOUSE
        elif o == "$0001":
            tile = TILE_SPADEBONUS
        out.append(dict(world=world, index=i, y=r & 0xF0, x=(c & 0x0F) << 4, xhi=c >> 4,
                        tileset=r & 0x0F, layout=l, objects=o, tile=tile))
    return out


def run(lv, frames, seed, extra=()):
    d = os.path.join(OUT, "s%d" % seed, "w%d_%02d" % (lv["world"], lv["index"]))
    os.makedirs(d, exist_ok=True)
    cmd = [LOCKSTEP, ROM, str(frames), "-r", "-n", "5", "-W", str(lv["world"]),
           "-M", "%X,%X,%X,%X" % (lv["y"], lv["x"], lv["xhi"], lv["tile"]), "-z", str(seed), "-w", "070A"] + list(extra)
    r = subprocess.run(cmd, cwd=d, capture_output=True, text=True)
    text = r.stdout + r.stderr
    with open(os.path.join(d, "out.txt"), "w") as f:
        f.write(" ".join(cmd) + "\n" + text)
    # the first tileset after the map (00) once Mario was put on the level
    entered = [int(m.group(2), 16) for m in re.finditer(r"frame (\d+): \$070A Level_Tileset = C ([0-9A-F]+)", text)
               if int(m.group(1)) > 1400 and m.group(2) != "00"]
    lv = dict(lv)
    lv["entered"] = entered[0] if entered else None
    s = re.search(r"frames (\d+): (\d+) compared, (\d+) lag frames .*?, (\d+) with differences", text)
    lv["lags"] = int(s.group(3)) if s else None
    pm = re.search(r"pictures: (\d+) compared, (\d+) differ", text)
    lv["pics"] = "pics %s/%s" % (pm.group(2), pm.group(1)) if pm else ""
    mm = re.search(r"Mode X: (\d+) compared with nesref, (\d+) differ", text)
    if mm:
        lv["pics"] += " modex %s/%s" % (mm.group(2), mm.group(1))
    lv["diffs"] = int(s.group(4)) if s else None
    problems = [l for l in text.splitlines()
                if "TRAP" in l or "control flow differs" in l or "did not reach" in l or "not idle" in l
                or "stopped" in l or re.match(r"frame \d+ \(wait", l)]
    lv["problems"] = problems
    lv["ok"] = r.returncode == 0 and not problems
    return lv


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--frames", type=int, default=4500)
    ap.add_argument("--seed", type=int, default=1)
    # a quarter of the cores by default: all of them makes the machine loud and slow
    ap.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 4) // 4))
    ap.add_argument("--world", type=int, action="append")
    ap.add_argument("--list", action="store_true")
    ap.add_argument("--lockstep-args", default="", help="extra lockstep arguments, e.g. \"-B banks.bin\"")
    args = ap.parse_args()

    todo = [lv for w in (args.world or range(1, 9)) for lv in levels(w)]
    if args.list:
        for lv in todo:
            print("W%d #%02d  row %02X col %02X scr %d  %-11s %-6s %s" % (
                lv["world"], lv["index"], lv["y"], lv["x"], lv["xhi"],
                TILESETS.get(lv["tileset"], "%d" % lv["tileset"]), lv["layout"], lv["objects"]))
        print("%d levels" % len(todo))
        return 0
    if not os.path.exists(LOCKSTEP):
        print("build lockstep first: python tools/build_pc.py lockstep")
        return 2

    bad = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        for lv in pool.map(lambda lv: run(lv, args.frames, args.seed, args.lockstep_args.split()), todo):
            ts = lv["entered"]
            status = "ok" if lv["ok"] else "DIFFERS" if lv["diffs"] else "PROBLEM"
            if not lv["ok"]:
                bad += 1
            print("W%d #%02d %-6s %-11s entered %-11s lags %-3s %s %s" % (
                lv["world"], lv["index"], lv["layout"], TILESETS.get(lv["tileset"], str(lv["tileset"])),
                TILESETS.get(ts, "-" if ts is None else str(ts)), lv["lags"], status, lv["pics"]))
            for p in lv["problems"][:3]:
                print("    " + p)
            sys.stdout.flush()
    print("%d runs, %d with problems (details in build/levelruns/s%d/*/out.txt)" % (len(todo), bad, args.seed))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
