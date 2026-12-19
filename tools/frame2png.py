"""Turn lockstep -V picture dumps into PNGs.

Usage: python tools/frame2png.py FILE.idx ...   (256x240 NES colour indices)
For each fNNNNN_c.idx with a matching fNNNNN_ref.idx, also writes
fNNNNN_cmp.png: translated game | agnes | differences (white), 2x size.
Colours from tools/nespal.py (the project's NES palette).
"""
import os
import struct
import sys
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import nespal  # noqa: E402


def write_png(path, width, height, pixels, dac):
    """An 8-bit paletted PNG; dac: 768 bytes, 6-bit VGA values"""
    rgb = bytes(min(255, v * 4 + (v >> 4)) for v in dac)

    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)

    raw = b"".join(b"\x00" + bytes(pixels[y * width:(y + 1) * width]) for y in range(height))
    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 3, 0, 0, 0))
    png += chunk(b"PLTE", rgb)
    png += chunk(b"IDAT", zlib.compress(raw, 9))
    png += chunk(b"IEND", b"")
    open(path, "wb").write(png)


def load(path):
    with open(path, "rb") as f:
        return f.read()


def main():
    dac = []
    for r, g, b in nespal.nes_palette_rgb():                # 6-bit VGA DAC values
        dac += [r >> 2, g >> 2, b >> 2]
    dac += [63, 63, 63] + [0] * (768 - len(dac) - 3)        # 64: white (differences)
    for path in sys.argv[1:]:
        img = load(path)
        out = os.path.splitext(path)[0] + ".png"
        write_png(out, 256, 240, img, bytes(dac))
        if path.endswith("_c.idx") and os.path.exists(path[:-6] + "_ref.idx"):
            ref = load(path[:-6] + "_ref.idx")
            w = 256 * 3 + 16
            pix = bytearray(w * 240 * 4)
            for y in range(240):
                for x in range(256):
                    a, b = img[y * 256 + x] & 63, ref[y * 256 + x] & 63
                    for i, c in enumerate((a, b, 64 if a != b else 0x0F)):
                        px = i * (256 + 8) + x
                        for dy in (0, 1):
                            for dx in (0, 1):
                                pix[(y * 2 + dy) * w * 2 + px * 2 + dx] = c
            write_png(path[:-6] + "_cmp.png", w * 2, 480, bytes(pix), bytes(dac))
    return 0


if __name__ == "__main__":
    sys.exit(main())
