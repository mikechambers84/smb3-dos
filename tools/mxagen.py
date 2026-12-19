"""Generate src/render/mxa.asm: the Mode X renderer's 8086 routines.

    python tools/mxagen.py

mx_tile8c       decode a tile into a tile cache slot (pitch 2, see mx.c)
mx_latch_batch  draw cached tiles by VGA latch copies
mx_latch_block  copy a block of VRAM, all four planes, by latch copies
mx_sprite_run   draw a run of a sprite's rows (sprite_run in mx.c)
mx_cells        draw cells of a run of a row from the tile cache (cells in mx.c)
mx_sprites      draw the usual sprites, the rest left to sprites() in mx.c
mx_clear_claims clear the claim bytes the sprites used

The last four are written out in tools/mxa_sprite.asm.

tile_proc() can also make a version that decodes straight into a page
(pitch MX_PITCH), which the renderer used before the tile cache.

The C versions in mx.c are the reference and are what the PC tools run.
"""
import os

PITCH = 72                      # MX_PITCH in mx.h
MX_CACHE = 48 * PITCH           # MX_CACHE in mx.h: the tile cache, after the status area
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "src", "render", "mxa.asm")
SPRITE = os.path.join(ROOT, "tools", "mxa_sprite.asm")


def ins(op, args="", comment=""):
    s = "        %-8s%s" % (op, args)
    if comment:
        s = "%-35s; %s" % (s, comment) if len(s) < 35 else s + " ; " + comment
    return s.rstrip()


def tile_proc(name, pitch, what):
    """Decode 64 pixels into a stack buffer, then write each plane's two
    columns with fixed displacements (row r at r * pitch)."""
    L = []
    L.append("; %s: dx:si = the tile's 16 pattern bytes (8 rows of colour bit 0," % name)
    L.append("; then 8 of bit 1), di = VRAM address of its top left pixel (plane 0)")
    L.append("; %s, bl = palette base (0, 4, 8, 12). Pixel value: 0 for colour 0," % what)
    L.append("; else palette base + colour. Decodes the 64 pixels column by column")
    L.append("; into a buffer on the stack, then writes each plane's two columns")
    L.append("; (pixels k and k + 4) with fixed displacements. Sequencer index 2")
    L.append("; must be selected.")
    L.append("%s proc far" % name)
    L.append(ins("push", "bp"))
    L.append(ins("push", "ds"))
    L.append(ins("mov", "ds, dx"))
    L.append(ins("sub", "sp, 64"))
    L.append(ins("mov", "bp, sp", "px[k * 8 + r] at ss:[bp]"))
    for r in range(8):
        L.append(ins("mov", "dl, [si + %d]" % r, "row %d: colour bit 0" % r))
        L.append(ins("mov", "dh, [si + %d]" % (r + 8), "       colour bit 1"))
        for k in range(8):
            L.append(ins("xor", "al, al"))
            L.append(ins("shl", "dh, 1"))
            L.append(ins("rcl", "al, 1"))
            L.append(ins("shl", "dl, 1"))
            L.append(ins("rcl", "al, 1", "al = colour of pixel %d" % k))
            L.append(ins("mov", "ah, al"))
            L.append(ins("neg", "ah"))
            L.append(ins("sbb", "ah, ah", "ff if colour > 0"))
            L.append(ins("and", "ah, bl"))
            L.append(ins("or", "al, ah"))
            L.append(ins("mov", "ss:[bp + %d], al" % (k * 8 + r)))
    L.append(ins("mov", "ax, 0A000h"))
    L.append(ins("mov", "es, ax"))
    for plane in range(4):
        L.append(ins("mov", "dx, 3C5h"))
        L.append(ins("mov", "al, %d" % (1 << plane), "plane %d" % plane))
        L.append(ins("out", "dx, al"))
        for half in range(2):
            k = plane + 4 * half
            for r in range(8):
                L.append(ins("mov", "al, ss:[bp + %d]" % (k * 8 + r)))
                L.append(ins("mov", "es:[di + %d], al" % (r * pitch + half)))
    L.append(ins("add", "sp, 64"))
    L.append(ins("pop", "ds"))
    L.append(ins("pop", "bp"))
    L.append(ins("ret"))
    L.append("%s endp" % name)
    return L


def latch_proc():
    """Cached tiles to the screen: for each (source, destination) pair, 16
    byte moves in write mode 1, each of which copies all four planes
    through the VGA latches. Source rows are 2 bytes apart, destination
    rows PITCH."""
    L = []
    L.append("; mx_latch_batch: si = list of cx (> 0) word pairs (cache slot address,")
    L.append("; destination address) in DGROUP, read through ss (= ds in this")
    L.append("; model) while ds and es point at VRAM. Leaves write mode 0, the")
    L.append("; sequencer index at 2 and all planes enabled.")
    L.append("mx_latch_batch proc far")
    L.append(ins("push", "bp"))
    L.append(ins("push", "ds"))
    L.append(ins("mov", "dx, 3CEh"))
    L.append(ins("mov", "ax, 4105h", "graphics mode: write mode 1"))
    L.append(ins("out", "dx, ax"))
    L.append(ins("mov", "dx, 3C4h"))
    L.append(ins("mov", "ax, 0F02h", "map mask: all planes"))
    L.append(ins("out", "dx, ax"))
    L.append(ins("mov", "bp, si"))
    L.append(ins("mov", "ax, 0A000h"))
    L.append(ins("mov", "ds, ax"))
    L.append(ins("mov", "es, ax"))
    L.append("lb_next:")
    L.append(ins("mov", "si, [bp]", "the cached tile"))
    L.append(ins("mov", "di, [bp + 2]", "where it goes"))
    L.append(ins("add", "bp, 4"))
    for r in range(8):
        L.append(ins("movsb"))
        L.append(ins("movsb"))
        if r < 7:
            L.append(ins("add", "di, %d" % (PITCH - 2)))
    L.append(ins("loop", "lb_next"))
    L.append(ins("mov", "dx, 3CEh"))
    L.append(ins("mov", "ax, 4005h", "write mode 0"))
    L.append(ins("out", "dx, ax"))
    L.append(ins("pop", "ds"))
    L.append(ins("pop", "bp"))
    L.append(ins("ret"))
    L.append("mx_latch_batch endp")
    return L


def block_proc():
    """A block of VRAM to another place, four pixels a byte"""
    L = []
    L.append("; mx_latch_block: si = source, di = destination, cx = bytes (> 0), in")
    L.append("; VRAM. Leaves write mode 0, the sequencer index at 2 and all planes")
    L.append("; enabled.")
    L.append("mx_latch_block proc far")
    L.append(ins("push", "ds"))
    L.append(ins("mov", "dx, 3CEh"))
    L.append(ins("mov", "ax, 4105h", "graphics mode: write mode 1"))
    L.append(ins("out", "dx, ax"))
    L.append(ins("mov", "dx, 3C4h"))
    L.append(ins("mov", "ax, 0F02h", "map mask: all planes"))
    L.append(ins("out", "dx, ax"))
    L.append(ins("mov", "ax, 0A000h"))
    L.append(ins("mov", "ds, ax"))
    L.append(ins("mov", "es, ax"))
    L.append(ins("rep", "movsb"))
    L.append(ins("mov", "dx, 3CEh"))
    L.append(ins("mov", "ax, 4005h", "write mode 0"))
    L.append(ins("out", "dx, ax"))
    L.append(ins("pop", "ds"))
    L.append(ins("ret"))
    L.append("mx_latch_block endp")
    return L


def main():
    L = []
    L.append("; Tile drawing for the Mode X renderer (mx.c), 8086 instructions only")
    L.append("; (Open Watcom WASM, medium model), fully unrolled. Generated by")
    L.append("; tools/mxagen.py: edit that, not this. The C versions in mx.c are the")
    L.append("; reference and are used on the PC.")
    L.append("")
    L.append(".8086")
    L.append(".model medium")
    L.append("")
    L.append(".code")
    L.append("public mx_tile8c, mx_latch_batch, mx_latch_block, mx_sprite_run, mx_cells, mx_sprites, mx_clear_claims")
    L.append("")
    L += tile_proc("mx_tile8c", 2, "in the tile cache (rows 2 bytes apart)")
    L.append("")
    L += latch_proc()
    L.append("")
    L += block_proc()
    L.append("")
    with open(SPRITE) as f:
        L += (f.read().replace("PITCH", str(PITCH)).replace("MX_CACHE", str(MX_CACHE))
              .rstrip(chr(10)).split(chr(10)))
    L.append("")
    L.append("end")
    with open(OUT, "w", newline="\r\n") as f:
        f.write(chr(10).join(L) + chr(10))
    print("wrote", OUT, len(L), "lines")


if __name__ == "__main__":
    main()
