"""Build the PC test programs with Open Watcom's 32-bit compiler.

Usage: python tools/build_pc.py [--opt] [--no-checks] [targets...]
  --opt        optimise (-ox); default is -od for fast builds
  --no-checks  leave out the debug checks (SMB3_CHECKS)
  targets      smb3pc (translated game, stub hardware), smb3ref (original
               ROM in the agnes reference emulator), lockstep (both side by
               side, compared every frame); default: all

Output in build/pc/. Run tools/xlat/gen_c.py first for smb3pc and lockstep
(lockstep also reads build/gen/debug_syms.txt at run time).
"""
import argparse
import concurrent.futures
import glob
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WATCOM = os.environ.get("WATCOM", r"C:\WATCOM")
CORE = os.path.join(ROOT, "src", "core")
PC = os.path.join(ROOT, "src", "pc")
RENDER = os.path.join(ROOT, "src", "render")
GEN = os.path.join(ROOT, "build", "gen")
OUT = os.path.join(ROOT, "build", "pc")


def targets():
    gen = sorted(glob.glob(os.path.join(GEN, "*.c")))
    core = sorted(glob.glob(os.path.join(CORE, "*.c")))
    return {
        "smb3pc": core + gen + [os.path.join(PC, f) for f in ("hw_stub.c", "frame.c", "main.c")],
        # SMB3.BIN for the DOS game from the player's ROM (tools/mkbin.c)
        "mkbin": [os.path.join(ROOT, "tools", "mkbin.c")],
        "smb3ref": [os.path.join(PC, "agnes_ref.c"), os.path.join(PC, "refrun.c")],
        "lockstep": core + gen + [os.path.join(PC, f) for f in
                                  ("hw_stub.c", "frame.c", "nesref.c", "agnes_ref.c", "lockstep.c")]
                    + [os.path.join(ROOT, "src", "dos", "warps.c")]
                    + [os.path.join(RENDER, f) for f in ("mx.c", "cga.c", "vgasim.c", "chr_pc.c", "nespal.c")],
    }


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--opt", action="store_true")
    ap.add_argument("--no-checks", action="store_true")
    ap.add_argument("--gen", help="generated C from this folder (default build/gen)")
    ap.add_argument("--out", help="output folder (default build/pc)")
    ap.add_argument("--cflags", default="", help="extra compiler options, e.g. -dSMB3_PROFILE")
    ap.add_argument("targets", nargs="*")
    args = ap.parse_args()
    global GEN, OUT
    if args.gen:
        GEN = os.path.abspath(args.gen)
    if args.out:
        OUT = os.path.abspath(args.out)

    env = dict(os.environ)
    env["WATCOM"] = WATCOM
    env["INCLUDE"] = os.path.join(WATCOM, "h") + ";" + os.path.join(WATCOM, "h", "nt")
    # wlink finds its system definitions (wlink.lnk) through PATH
    env["PATH"] = os.path.join(WATCOM, "binnt64") + ";" + os.path.join(WATCOM, "binnt") + ";" + env["PATH"]
    wcc = os.path.join(WATCOM, "binnt64", "wcc386.exe")
    wlink = os.path.join(WATCOM, "binnt64", "wlink.exe")

    out = OUT
    objdir = os.path.join(out, "obj")
    os.makedirs(objdir, exist_ok=True)
    flags = ["-zq", "-bt=nt", "-w1", "-ox" if args.opt else "-od", "-i=" + CORE, "-i=" + GEN, "-i=" + PC, "-i=" + RENDER,
             "-i=" + os.path.join(ROOT, "src", "dos")]
    if not args.no_checks:
        flags.append("-dSMB3_CHECKS")
    flags += args.cflags.split()

    tg = targets()
    wanted = args.targets or list(tg)
    sources = sorted({s for t in wanted for s in tg[t]})

    def compile_one(src):
        obj = os.path.join(objdir, os.path.splitext(os.path.basename(src))[0] + ".obj")
        extra = ["-za99", "-ox"] if os.path.basename(src) == "agnes_ref.c" else []
        r = subprocess.run([wcc] + flags + extra + [src, "-fo=" + obj], env=env, capture_output=True, text=True)
        msg = "\n".join(l for l in (r.stdout + r.stderr).splitlines() if "W124" not in l)
        return src, obj, r.returncode, msg.strip()

    objs, failed = {}, 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count() or 4) as pool:
        for src, obj, rc, msg in pool.map(compile_one, sources):
            objs[src] = obj
            if msg:
                print("%s:\n%s" % (os.path.relpath(src, ROOT), "\n".join(msg.splitlines()[:20])))
            if rc:
                failed += 1
    if failed:
        print("%d file(s) failed to compile" % failed)
        return 1

    for t in wanted:
        exe = os.path.join(out, t + ".exe")
        lnk = os.path.join(out, t + ".lnk")
        with open(lnk, "w") as f:
            f.write("system nt\noption quiet\noption stack=256k\nname %s\n" % exe)
            for s in tg[t]:
                f.write("file %s\n" % objs[s])
        r = subprocess.run([wlink, "@" + lnk], env=env, capture_output=True, text=True)
        if r.returncode:
            print((r.stdout + r.stderr).strip()[:3000])
            return 1
        print("built", os.path.relpath(exe, ROOT))
    return 0


if __name__ == "__main__":
    sys.exit(main())
