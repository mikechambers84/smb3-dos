"""Run DOS commands in DOSBox-X at a chosen machine speed, then close it.

Usage:
    python tools/dosrun.py MACHINE DIR "COMMAND" ["COMMAND" ...]

MACHINE is a speed preset (DOSBox-X's own "Emulate CPU speed" values) or
"max". DIR is mounted as C:. The commands run in order from a RUN.BAT written
into DIR, which ends with EXIT so DOSBox-X closes itself.

The window opens minimized and without taking the focus, so runs started
while you work don't come up over it or take keys meant for something else
(--show for an ordinary window). DOSBox-X starts with -defaultconf, so your own dosbox-x.conf and its
[autoexec] section are not loaded and stay untouched.

Set DOSBOX_X to the executable if it is not C:\\DOSBox-X\\dosbox-x.exe.
"""
import argparse
import os
import subprocess
import sys

MACHINES = {
    #          cputype  cycles         fpu
    "8088": ("8086", "fixed 240", "false"),    # 8088 XT 4.77 MHz
    "286":  ("286", "fixed 1510", "false"),    # 286 12 MHz
    "386":  ("386", "fixed 6075", "false"),    # 386DX 33 MHz, no 387
    "486":  ("486", "fixed 23880", "true"),    # 486DX2 66 MHz
    "max":  ("486", "max", "true"),            # as fast as the host allows
}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("machine", choices=sorted(MACHINES))
    ap.add_argument("dir", help="folder to mount as C:")
    ap.add_argument("commands", nargs="+", help="DOS commands to run in order")
    ap.add_argument("--timeout", type=int, default=600, help="seconds before DOSBox-X is killed")
    ap.add_argument("--set", action="append", default=[], metavar="SECTION KEY=VALUE",
                    help="an extra DOSBox-X setting, e.g. \"dosbox machine=cga\" (repeatable)")
    ap.add_argument("--show", action="store_true",
                    help="open DOSBox-X as an ordinary window, in front, instead of minimized")
    ap.add_argument("--disk", type=int, default=0,
                    help="hard disk throughput in bytes a second, as a real machine's (default 0: no limit)")
    args = ap.parse_args()

    dosbox = os.environ.get("DOSBOX_X", r"C:\DOSBox-X\dosbox-x.exe")
    folder = os.path.abspath(args.dir)
    bat = os.path.join(folder, "RUN.BAT")
    with open(bat, "w", newline="\r\n") as f:
        f.write("@ECHO OFF\n")
        for c in args.commands:
            f.write(c + "\n")
        f.write("EXIT\n")

    cputype, cycles, fpu = MACHINES[args.machine]
    cmd = [dosbox, "-defaultconf", "-fastlaunch", "-nopromptfolder",
           "-set", "dosbox quit warning=false",
           "-set", "cpu core=normal",
           "-set", "cpu cputype=" + cputype,
           "-set", "cpu cycles=" + cycles,
           "-set", "cpu fpu=" + fpu,
           "-set", "dos hard drive data rate limit=%d" % args.disk]
    for extra in args.set:
        cmd += ["-set", extra]
    cmd.append(bat)
    print("DOSBox-X %s (%s, %s cycles, fpu %s): %d command(s)" % (args.machine, cputype, cycles, fpu, len(args.commands)))
    start = None
    if os.name == "nt" and not args.show:
        start = subprocess.STARTUPINFO()
        start.dwFlags |= subprocess.STARTF_USESHOWWINDOW
        start.wShowWindow = 7       # SW_SHOWMINNOACTIVE: minimized, focus left where it is
    try:
        subprocess.run(cmd, timeout=args.timeout, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                       startupinfo=start)
    except subprocess.TimeoutExpired:
        print("DOSBox-X did not finish within %d s and was closed" % args.timeout)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
