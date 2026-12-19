"""Compare two SMB3_TRACE files (src/pc/main.c): the first frame whose RAM or
WRAM hash differs.

Usage: python tools/tracecmp.py A.BIN B.BIN
"""
import struct
import sys


def load(path):
    data = open(path, "rb").read()
    return [struct.unpack_from("<HH", data, i) for i in range(0, len(data) - 3, 4)]


def main():
    a, b = load(sys.argv[1]), load(sys.argv[2])
    n = min(len(a), len(b))
    for i in range(n):
        if a[i] != b[i]:
            what = " and ".join(w for w, k in (("RAM", 0), ("WRAM", 1)) if a[i][k] != b[i][k])
            print("frame %d: %s differ (%04X %04X / %04X %04X)" % (i + 1, what, a[i][0], a[i][1], b[i][0], b[i][1]))
            return 1
    print("%d frames the same%s" % (n, "" if len(a) == len(b) else " (lengths %d, %d)" % (len(a), len(b))))
    return 0


if __name__ == "__main__":
    sys.exit(main())
