"""The places of the DOS game's cheat menu, from the world maps in the
disassembly: the reference for src/dos/warps.c, which works them out the
same way at start from the ROM's data (SMB3.BIN), since the game holds
none of it. `lockstep -w` prints the game's; its first 9 lines are what
this prints.

Each world's map tables (PRG/maps/WorldNS.asm) list the places on the map
that lead somewhere: the row and tileset (ByRowType), the screen and
column (ByScrCol), the level's layout and objects. The game finds the
entry for Mario's position by searching from the screen's first entry for
the first one in his row, then on from there for the first one in his
column (Map_PrepareLevel, PRG012), so an entry whose position finds
another entry first cannot be reached; those are left out. What the menu
calls each place comes from the map tile there (WorldNL.asm): the level
panels 1-10, fortresses, Toad houses, spade panels, and so on; places
under map objects (Hammer Bros, World 8's ships) by their layout. World 9
(the Warp Zone) gives the pipe to each world, for the warp between worlds.

Usage: python tools/warptab.py [--all]   (--all: every entry, also those left out)
"""
import argparse
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from levelruns import table  # noqa: E402

# kinds of places (warps.h WK_*), in the order the menu lists them
KINDS = ["PANEL", "FORT", "TOWER", "QUICKSAND", "PYRAMID", "PLANT", "HAND", "TANK", "NAVY", "AIRSHIP",
         "CASTLE", "TOAD", "SPADE"]
# map tiles that name a place (smb3.asm TILE_*)
TILE_KIND = {0x67: "FORT", 0xEB: "FORT", 0x50: "TOAD", 0xE0: "TOAD", 0xE8: "SPADE", 0x5F: "TOWER",
             0x68: "QUICKSAND", 0x69: "PYRAMID", 0xCC: "CASTLE", 0xE6: "HAND"}
TILE_KINGS_CASTLE = 0xC9
# places under map objects, by their layout label (World 7's piranha
# plants and World 8's tanks, ships and the like). The airships of Worlds
# 1-7 are not in the tables: the game enters one through Map_EnterViaID
# (2), which overrides the place found for Mario's position; the menu
# puts him on the king's castle for that.
LAYOUT_KIND = {"W7I1L": "PLANT", "W7I2L": "PLANT", "W8T1L": "TANK", "W8T2L": "TANK", "W8BSL": "NAVY",
               "W8AirshipL": "AIRSHIP"}


def map_tiles(world):
    """The world map's tiles: screens of 9 rows of 16, one after another."""
    with open(os.path.join(ROOT, "PRG", "maps", "World%dL.asm" % world), encoding="latin-1") as f:
        text = f.read()
    vals = []
    for line in text.split("\n"):
        m = re.match(r"\s*\.byte\s+(.*)", line.split(";")[0])
        if m:
            vals += [int(v.strip()[1:], 16) for v in m.group(1).split(",") if v.strip()]
    return vals


def entries(world):
    with open(os.path.join(ROOT, "PRG", "maps", "World%dS.asm" % world), encoding="latin-1") as f:
        text = f.read()
    rows = [int(v[1:], 16) for v in table(text, world, "ByRowType")]
    cols = [int(v[1:], 16) for v in table(text, world, "ByScrCol")]
    lays = table(text, world, "LevelLayout") if world != 9 else [""] * len(rows)
    # where each screen's entries begin (W<n>_InitIndex: the labels
    # W<n>_ByRowType_S2.._S4 within the table)
    starts, pos, inside = {}, 0, False
    for line in text.split("\n"):
        line = line.split(";")[0]
        if re.match(r"\s*W%d_ByScrCol:" % world, line):
            break
        lm = re.match(r"\s*W%d_ByRowType(_S\d)?:(.*)" % world, line)
        if lm:
            inside = True
            starts[lm.group(1) or "_S1"] = pos
            line = lm.group(2)
        dm = re.match(r"\s*\.byte\s+(.*)", line)
        if inside and dm:
            pos += len([v for v in dm.group(1).split(",") if v.strip()])
    starts = [starts["_S%d" % s] for s in range(1, 5)]
    assert pos == len(rows), (world, pos, len(rows))
    tiles = map_tiles(world)
    out = []
    for i, (r, c, lay) in enumerate(zip(rows, cols, lays)):
        y, x, xhi = r & 0xF0, (c & 0x0F) << 4, c >> 4
        # the game's search for this position
        j = starts[xhi] if xhi < 4 else 0
        while j < len(rows) and (rows[j] & 0xF0) != y:
            j += 1
        while j < len(cols) and cols[j] != c:
            j += 1
        reachable = j == i
        k = xhi * 144 + ((y >> 4) - 2) * 16 + (c & 0x0F)
        tile = tiles[k] if 0 <= k < len(tiles) else None
        out.append(dict(index=i, y=y, x=x, xhi=xhi, type=r & 0x0F, layout=lay, tile=tile, reachable=reachable))
    return out


def kind_of(e):
    if e["layout"] in LAYOUT_KIND:
        return LAYOUT_KIND[e["layout"]]
    t = e["tile"]
    if t is not None and 0x03 <= t <= 0x0C:
        return "PANEL"
    return TILE_KIND.get(t)


def build():
    worlds = []
    for w in range(1, 9):
        places, seen = [], set()
        for e in entries(w):
            k = kind_of(e)
            if not e["reachable"] or not k or (e["y"], e["x"], e["xhi"]) in seen:
                continue
            seen.add((e["y"], e["x"], e["xhi"]))
            places.append(dict(e, kind=k, num=e["tile"] - 2 if k == "PANEL" else 0, via=0))
        if w < 8:
            castle = next(e for e in entries(w) if e["tile"] == TILE_KINGS_CASTLE)
            places.append(dict(castle, kind="AIRSHIP", num=0, via=2))
        # order: the panels by number, then the other kinds in KINDS order, by map position
        places.sort(key=lambda p: (KINDS.index(p["kind"]), p["num"], p["xhi"], p["x"], p["y"]))
        n = {}
        for p in places:
            if p["kind"] != "PANEL":
                n[p["kind"]] = n.get(p["kind"], 0) + 1
                p["num"] = n[p["kind"]]
        for p in places:                    # (a kind there is one of: no number)
            if p["kind"] != "PANEL" and n[p["kind"]] == 1:
                p["num"] = 0
        worlds.append(places)
    pipes = []
    w9 = [e for e in entries(9) if e["reachable"]]
    for d in range(8):
        e = next(e for e in w9 if e["type"] == d)
        pipes.append(e)
    return worlds, pipes


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--list", action="store_true", help="(the default)")
    ap.add_argument("--all", action="store_true", help="every entry, also those left out")
    args = ap.parse_args()
    if args.all:
        for w in range(1, 10):
            for e in entries(w):
                print("W%d #%02d %02X,%02X,%X tile %s type %X %-10s %s %s" % (
                    w, e["index"], e["y"], e["x"], e["xhi"], "%02X" % e["tile"] if e["tile"] is not None else "--",
                    e["type"], e["layout"], "reach" if e["reachable"] else "-----", kind_of(e) or ""))
        return 0
    worlds, pipes = build()
    for w, places in enumerate(worlds, 1):
        print("World %d: %s" % (w, ", ".join("%s%s" % (p["kind"], p["num"] or "") for p in places)))
    print("Warp Zone pipes: " + ", ".join("%02X,%02X,%X" % (e["y"], e["x"], e["xhi"]) for e in pipes))
    return 0


if __name__ == "__main__":
    sys.exit(main())
