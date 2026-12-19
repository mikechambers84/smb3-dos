"""NES master palette, generated from a model of the 2C02's NTSC signal.

Based on the well-known signal-level approach (as in Bisqwit's palette
generator): each colour is a square wave between two voltage levels with a
phase set by the hue, decoded as YIQ and converted to RGB.
"""
import math

# Composite signal levels: low and high voltage for each luma row.
_LEVELS = (0.350, 0.518, 0.962, 1.550,   # signal low
           1.094, 1.506, 1.962, 1.962)   # signal high
_BLACK = 0.518
_WHITE = 1.962


def _colour(index, hue_shift=4.0, saturation=1.6, gamma=2.2 / 1.8):
    hue = index & 0x0F
    level = (index >> 4) & 3 if hue < 0x0E else 1
    lo = _LEVELS[level + 4 * (hue == 0x0)]
    hi = _LEVELS[level + 4 * (hue < 0x0D)]
    y = i = q = 0.0
    for p in range(12):
        spot = hi if (hue + p) % 12 < 6 else lo
        v = (spot - _BLACK) / (_WHITE - _BLACK)
        ang = math.pi * (p + hue_shift) / 6.0
        y += v
        i += v * math.cos(ang)
        q += v * math.sin(ang)
    y /= 12.0
    i = i / 12.0 * saturation
    q = q / 12.0 * saturation
    r = y + 0.946882 * i + 0.623557 * q
    g = y - 0.274788 * i - 0.635691 * q
    b = y - 1.108545 * i + 1.709007 * q

    def clamp(x):
        x = max(0.0, x)
        return max(0, min(255, int(round(255.0 * (x ** gamma)))))

    return clamp(r), clamp(g), clamp(b)


def nes_palette_rgb(pal_file=None):
    """64 (r, g, b) tuples, 0-255.

    With pal_file, read a standard 192-byte emulator .pal file instead.
    The generated default (hue shift 4.0, saturation 1.6) was tuned so that
    $16 is red, $1A green, $12 blue and $27 orange.
    """
    if pal_file:
        data = open(pal_file, "rb").read()[:192]
        return [tuple(data[i * 3:i * 3 + 3]) for i in range(64)]
    return [_colour(c) for c in range(64)]
