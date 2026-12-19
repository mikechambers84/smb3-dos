"""Build the translated game as a 16-bit DOS program with Open Watcom.

Usage: python tools/build_dos.py [--checks] [--jobs J] [targets...]
  --checks   build with the debug checks (SMB3_CHECKS: stack checks, trace)
  targets    smb3dos (the translated game with stub hardware, like smb3pc;
             headless, for size, speed and the RAM hash), smb3 (the game
             with the Mode X renderer and keyboard), smb3cga (the game on
             CGA), mkbin (SMB3.BIN for the games from the player's ROM);
             default: all

8086 code (-0), medium model (far code, near data), optimised (-ox), traceable
stack frames for the dynamic overlay manager (-of), no
stack checks (-s). ROM data is far (ROMDATA in cpu.h and routines.h). Output
in build/dos/: SMB3DOS.EXE and SMB3DOS.MAP. Run tools/xlat/gen_c.py first.
"""
import argparse
import concurrent.futures
import glob
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WATCOM = os.environ.get("WATCOM", r"C:\WATCOM")
CORE = os.path.join(ROOT, "src", "core")
PC = os.path.join(ROOT, "src", "pc")
GEN = os.path.join(ROOT, "build", "gen")
RENDER = os.path.join(ROOT, "src", "render")


def targets():
    # (generated banks in C or 8086 assembly: gen_c.py --asm)
    gen = sorted(glob.glob(os.path.join(GEN, "*.c")) + glob.glob(os.path.join(GEN, "*.asm")))
    core = sorted(glob.glob(os.path.join(CORE, "*.c")) + glob.glob(os.path.join(CORE, "*.asm")))
    # the games: the ROM's data arrays empty, filled from SMB3.BIN at start
    # (src/dos/assets.c; tools/mkbin.c makes the file from the player's ROM)
    game_gen = [x for x in gen if not os.path.basename(x).startswith("romstore")] + \
        sorted(glob.glob(os.path.join(GEN, "loaded", "romspace*.c")))
    dos = os.path.join(ROOT, "src", "dos")
    return {
        "SMB3DOS": core + gen + [os.path.join(PC, f) for f in ("hw_stub.c", "frame.c", "main.c")],
        # the game with graphics: Mode X renderer, CHR from the ROM file, keyboard
        # (link order: the small modules first, into the first 64 KB code
        # frame with the resident banks, so the frame of the C library and
        # the overlay manager also holds the 17 KB of overlay vectors)
        "SMB3": core + [os.path.join(RENDER, "chr_dos.c")]
                + [os.path.join(dos, f) for f in ("modex.c", "timer.c")]
                + game_gen + [os.path.join(PC, f) for f in ("hw_stub.c", "frame.c")]
                + [os.path.join(RENDER, f) for f in ("mx.c", "mxa.asm", "nespal.c")]
                + [os.path.join(dos, f) for f in ("adlib.c", "vflip.c", "assets.c", "warps.c", "cheats.c",
                                                  "preload.c", "sprof.c", "dosmain.c")],
        # the game on CGA: 320x200 in 4 colours (cga.c), the same game code
        "SMB3CGA": core + [os.path.join(RENDER, "chr_dos.c")]
                + [os.path.join(dos, "timer.c")]
                + game_gen + [os.path.join(PC, f) for f in ("hw_stub.c", "frame.c")]
                + [os.path.join(RENDER, f) for f in ("cga.c", "cgaa.asm", "nespal.c")]
                + [os.path.join(dos, f) for f in ("adlib.c", "vflip.c", "assets.c", "warps.c", "cheats.c",
                                                  "sprof.c", "dosmain.c")],
        # SMB3.BIN from the player's ROM (its layout: GEN's romlayout.h)
        "MKBIN": [os.path.join(ROOT, "tools", "mkbin.c")],
    }


# Files compiled again for a target, with its defines, into objects of
# their own (name_suffix.obj): the front end's CGA variant, and its CHR
# cache (smaller: the CGA renderer's buffers take the memory)
TARGET_VARIANTS = {"SMB3CGA": ("cga", ("-dSMB3_CGA",), ("cheats.c", "dosmain.c", "chr_dos.c"))}


def variant_of(target, src):
    v = TARGET_VARIANTS.get(target)
    return v if v and os.path.basename(src) in v[2] else None


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--checks", action="store_true")
    ap.add_argument("--cflags", default="", help="extra compiler options")
    ap.add_argument("--gen-flags", default="-oa", help="extra compiler options for the generated game code")
    ap.add_argument("--gen", help="the generated game code from this folder (default build/gen; "
                                  "gen_c.py --asm --out build/genasm for banks in assembly)")
    ap.add_argument("--stack", type=int, default=8, help="stack size in KB")
    ap.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 4) // 4))
    ap.add_argument("--area", type=int, default=None,
                    help="overlay area in KB (0: no overlays, one resident program); default: AREA")
    ap.add_argument("targets", nargs="*")
    args = ap.parse_args()
    global GEN
    if args.gen:
        GEN = os.path.abspath(args.gen)

    env = dict(os.environ)
    env["WATCOM"] = WATCOM
    env["INCLUDE"] = os.path.join(WATCOM, "h")
    env["PATH"] = os.path.join(WATCOM, "binnt64") + ";" + os.path.join(WATCOM, "binnt") + ";" + env["PATH"]
    wcc = os.path.join(WATCOM, "binnt64", "wcc.exe")
    wlink = os.path.join(WATCOM, "binnt64", "wlink.exe")

    out = os.path.join(ROOT, "build", "dos")
    objdir = os.path.join(out, "obj")
    os.makedirs(objdir, exist_ok=True)
    # -of: traceable stack frames. The dynamic overlay manager walks the stack
    # to redirect returns into a section it evicts while a routine in it is
    # still active; without them it corrupts the stack (the first gameplay
    # frame of World 1-1 hung: banks 0, 4, 5, 7, 8 and 29 in one call chain).
    # (-dHW_NO_COUNTS: the hardware access counts are for the PC tools)
    flags = ["-zq", "-bt=dos", "-0", "-mm", "-ox", "-of", "-s", "-w1", "-dHW_NO_COUNTS",
             "-i=" + CORE, "-i=" + GEN, "-i=" + PC, "-i=" + RENDER, "-i=" + os.path.join(ROOT, "src", "dos")] + args.cflags.split()
    if args.checks:
        flags.append("-dSMB3_CHECKS")

    tg = targets()
    wanted = [t.upper() for t in args.targets] or list(tg)
    jobs = sorted({(s, variant_of(t, s)) for t in wanted for s in tg[t]}, key=lambda j: (j[0], j[1] is not None))

    def compile_one(job):
        src, variant = job
        name = os.path.splitext(os.path.basename(src))[0] + ("_" + variant[0] if variant else "")
        obj = os.path.join(objdir, name + ".obj")
        if src.endswith(".asm") and os.path.dirname(os.path.abspath(src)) == GEN:
            os.makedirs(os.path.join(out, "asm"), exist_ok=True)
            rc, msg = assemble_generated(os.path.join(WATCOM, "binnt64", "wasm.exe"), src, obj, env,
                                         os.path.join(out, "asm"))
            return job, obj, rc, msg.strip()
        if src.endswith(".asm"):
            cmd = [os.path.join(WATCOM, "binnt64", "wasm.exe"), "-zq", "-0", src, "-fo=" + obj]
        else:
            # (the generated game code: relaxed alias checking, so globals
            # such as A stay in registers between statements; it touches
            # memory only through its globals and arrays, never by pointer)
            extra = args.gen_flags.split() if os.path.dirname(os.path.abspath(src)) == GEN else []
            if variant:
                extra = extra + list(variant[1])
            cmd = [wcc] + flags + extra + [src, "-fo=" + obj]
        r = subprocess.run(cmd, env=env, capture_output=True, text=True)
        msg = "\n".join(l for l in (r.stdout + r.stderr).splitlines() if "W124" not in l)
        return job, obj, r.returncode, msg.strip()

    objs, failed = {}, 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        for job, obj, rc, msg in pool.map(compile_one, jobs):
            objs[job] = obj
            if msg:
                print("%s:\n%s" % (os.path.relpath(job[0], ROOT), "\n".join(msg.splitlines()[:20])))
            if rc:
                failed += 1
    if failed:
        print("%d file(s) failed to compile" % failed)
        return 1

    for t in wanted:
        exe = os.path.join(out, t + ".EXE")
        mapf = os.path.join(out, t + ".MAP")
        lnk = os.path.join(out, t + ".LNK")
        with open(lnk, "w") as f:
            # (statics: static functions in the map too, for tools/sprof.py)
            f.write("system dos\noption quiet\noption stack=%dk\noption map=%s\noption statics\nname %s\n" % (
                args.stack, mapf, exe))
            # (code frames of at most 40 KB: the overlay manager's frame must
            # also hold the overlay vectors, about 17 KB)
            if t in ("SMB3", "SMB3CGA"):
                f.write("option packcode=40k\n")
            area = args.area if args.area is not None else AREA.get(t, 0)
            over = [x for x in tg[t] if area and is_overlay(x)]
            pre_over, pre_root = {}, None
            if t in PRELOAD:
                pre_over, pre_root = preload_stubs(objdir, [bank_of(x) for x in over], env,
                                                   os.path.join(WATCOM, "binnt64", "wasm.exe"))
            for x in tg[t]:
                if x not in over:
                    f.write("file %s\n" % objs[(x, variant_of(t, x))])
            if pre_root:
                f.write("file %s\n" % pre_root)
            if over:
                # dynamic overlay manager: each bank's code is a section,
                # loaded into an area that keeps the most recently used
                # (with its preload entry, where the program has them)
                f.write("option dynamic\noption area=%d\nbegin\n" % (area * 1024))
                if not pre_over:
                    f.write("    autosection\n")
                for x in over:
                    if pre_over:
                        f.write("    section file %s, %s\n" % (objs[(x, None)], pre_over[bank_of(x)]))
                    else:
                        f.write("    file %s\n" % objs[(x, None)])
                f.write("end\n")
        r = subprocess.run([wlink, "@" + lnk], env=env, capture_output=True, text=True)
        if r.returncode:
            print((r.stdout + r.stderr).strip()[:3000])
            return 1
        print("built %s (%d bytes)" % (os.path.relpath(exe, ROOT), os.path.getsize(exe)))
        summarise_map(mapf)
    return 0


# Banks whose routines run in every frame (tools/banksets.py) stay resident;
# the code of every other bank is an overlay section.
RESIDENT_BANKS = {26, 28, 30, 31}

# The overlay area each program is linked with, in KB. SMB3: the least the
# game runs in without loading banks all the time (about 29 loads per 1,000
# frames over all levels; tools/banksets.py), so that it starts in 538 KB;
# at start it adds the free memory it finds to the area (dosmain.c), and
# from about 200 KB in all banks load only at scene changes (3 per 1,000
# frames). SMB3CGA: 16 KB less (its renderer's buffers are bigger), so
# that it starts in 576 KB; with 608 KB free the area grows to 183 KB.
# SMB3DOS (the headless test): fixed at 232 KB.
AREA = {"SMB3": 176, "SMB3CGA": 160, "SMB3DOS": 232}


def bank_of(src):
    m = re.match(r"bank(\d\d)\.(c|asm)$", os.path.basename(src))
    return int(m.group(1)) if m else None


def is_overlay(src):
    b = bank_of(src)
    return b is not None and b not in RESIDENT_BANKS


# Programs that load a scene's banks when it starts (src/dos/preload.c),
# through a preload entry in each bank.
PRELOAD = {"SMB3"}


def preload_stubs(objdir, over_banks, env, wasm):
    """The preload entries bank_preload_NN() of banks 0-31 (src/dos/preload.c
    calls them): far procedures that only return. An overlay bank's is
    linked into its section, in its code segment, so that calling it
    (through its overlay vector) loads the section and marks it used; the
    other banks' are resident and do nothing. Returns ({bank: object},
    the resident object)."""
    d = os.path.join(objdir, "preload")
    os.makedirs(d, exist_ok=True)

    def stub(name, seg, banks):
        src = os.path.join(d, name + ".asm")
        lines = ["; Generated by tools/build_dos.py: preload entries (src/dos/preload.c)",
                 ".8086", ".model medium", ".code %s" % seg if seg else ".code"]
        for b in banks:                         # (the C name, as Open Watcom spells a function)
            lines += ["public bank_preload_%02d_" % b, "bank_preload_%02d_ proc far" % b, "        ret",
                      "bank_preload_%02d_ endp" % b]
        with open(src, "w") as f:
            f.write("\n".join(lines + ["end", ""]))
        obj = os.path.join(d, name + ".obj")
        r = subprocess.run([wasm, "-zq", "-0", src, "-fo=" + obj], env=env, capture_output=True, text=True)
        if r.returncode:
            raise SystemExit("%s: %s" % (src, (r.stdout + r.stderr).strip()))
        return obj

    objs = {b: stub("pre%02d" % b, "bank%02d_TEXT" % b, [b]) for b in over_banks}
    return objs, stub("preres", None, [b for b in range(32) if b not in objs])


# Conditional jumps in the generated assembly. WASM extends one that is out
# of short range into "jNcc +3 / jmp target", and may then emit that jmp in
# its short form (2 bytes) without changing the +3: the condition then lands
# one byte into the next instruction (World 1's fortress hung entering Boom
# Boom's room: "pop [bx+si]" from the middle of "mov cl,[bx+0520h]"). So
# every conditional jump goes to WASM as "jcc short target", and each one it
# reports out of range (E043, at the target label for a forward jump; E002
# for a backward one) is extended here, with a label: "jNcc short skip / jmp
# target / skip:". (A short jump WASM never extends: in range or an error.)
JCC_INVERSE = {"jz": "jnz", "jnz": "jz", "je": "jne", "jne": "je", "js": "jns", "jns": "js",
               "jc": "jnc", "jnc": "jc", "jb": "jae", "jae": "jb", "jnb": "jb", "jnae": "jae",
               "jbe": "ja", "ja": "jbe", "jna": "ja", "jnbe": "jbe", "jl": "jge", "jge": "jl",
               "jnl": "jl", "jnge": "jge", "jle": "jg", "jg": "jle", "jng": "jg", "jnle": "jle",
               "jo": "jno", "jno": "jo", "jp": "jnp", "jnp": "jp", "jpe": "jpo", "jpo": "jpe"}
JCC_LINE = re.compile(r"^(\s+)(j[a-z]+)\s+(?:short\s+)?([A-Za-z_$@?][\w$@?]*)\s*$")
LABEL_LINE = re.compile(r"^([A-Za-z_$@?][\w$@?]*):")


def assemble_generated(wasm, src, obj, env, workdir):
    """Assemble a generated bank with every conditional jump short, extending
    those out of range with a label (see JCC_INVERSE). Returns (returncode,
    messages)."""
    lines = open(src).read().split("\n")
    long_labels, long_lines = set(), set()
    base = os.path.splitext(os.path.basename(src))[0]
    tmp = os.path.join(workdir, base + ".asm")
    for _ in range(30):
        out, origin, n = [], [], 0
        for i, line in enumerate(lines):
            m = JCC_LINE.match(line)
            if m and m.group(2) in JCC_INVERSE:
                ind, op, target = m.groups()
                if i in long_lines or target in long_labels:
                    n += 1
                    out += ["%s%s short JX_%d" % (ind, JCC_INVERSE[op], n), "%sjmp %s" % (ind, target), "JX_%d:" % n]
                    origin += [i, i, i]
                else:
                    out.append("%s%s short %s" % (ind, op, target))
                    origin.append(i)
                continue
            out.append(line)
            origin.append(i)
        with open(tmp, "w") as f:
            f.write("\n".join(out))
        r = subprocess.run([wasm, "-zq", "-0", tmp, "-fo=" + obj], env=env, capture_output=True, text=True)
        text = r.stdout + r.stderr
        # E043 out of range (at the target, for a forward jump); E002 for a
        # backward one (a near conditional jump would need a 386)
        far, others = [], []
        for l in text.splitlines():
            m = re.search(r"\((\d+)\): Error! (E\d+)", l)
            if not m:
                continue
            ln = int(m.group(1))
            if m.group(2) == "E043" or (m.group(2) == "E002" and JCC_LINE.match(out[ln - 1])):
                far.append(ln)
            else:
                others.append(l)
        if others:
            return 1, "\n".join(others)
        if not far:
            return r.returncode, text
        for ln in far:
            i = origin[ln - 1]
            lm = LABEL_LINE.match(lines[i])
            if lm:
                long_labels.add(lm.group(1))        # (a forward jump: reported at its target)
            else:
                long_lines.add(i)
    return 1, "%s: conditional jumps still out of range after 30 passes" % src


def summarise_map(mapf):
    """Total size by segment class from the wlink map."""
    sizes = {}
    with open(mapf) as f:
        for line in f:
            m = re.match(r"(\S+)\s+(\S+)\s+(\S*)\s+([0-9a-f]{4}:[0-9a-f]{4})\s+([0-9a-f]+)\s*$", line)
            if not m:
                continue
            cls = m.group(2)
            b = re.match(r"bank(\d\d)_TEXT$", m.group(1))
            if b and int(b.group(1)) not in RESIDENT_BANKS:
                cls = "overlays"
            sizes[cls] = sizes.get(cls, 0) + int(m.group(5), 16)
    for cls, n in sorted(sizes.items(), key=lambda x: -x[1]):
        print("  %-12s %7d bytes (%d KB)" % (cls, n, n // 1024))
    root = sum(n for c, n in sizes.items() if c != "overlays")
    print("  resident     %7d bytes (%d KB), plus the overlay area" % (root, root // 1024))


if __name__ == "__main__":
    sys.exit(main())
