"""Generate the desktop icon atlas (48x48 RGBA) for the shell.

The shell used to draw each application as a coloured rounded square with the
first letter of its name, which reads as a placeholder rather than a product.
This script paints proper pictograms with Pillow (4x supersampled, then
Lanczos-downsampled so the edges are smooth), and emits them as a C table that
desktop.c includes directly.

Run:  python tools/gen_icons.py
"""

import math
import os

from PIL import Image, ImageDraw

SIZE = 48
SS = 4                      # supersampling factor
C = SIZE * SS

OUT = os.path.join(os.path.dirname(__file__), "..", "user", "programs",
                   "icon_data.c")


def canvas():
    return Image.new("RGBA", (C, C), (0, 0, 0, 0))


def rrect(d, box, r, fill):
    x0, y0, x1, y1 = box
    if x1 - x0 < 2 * r:
        r = (x1 - x0) // 2
    if y1 - y0 < 2 * r:
        r = (y1 - y0) // 2
    d.rectangle([x0 + r, y0, x1 - r, y1], fill=fill)
    d.rectangle([x0, y0 + r, x1, y1 - r], fill=fill)
    d.ellipse([x0, y0, x0 + 2 * r, y0 + 2 * r], fill=fill)
    d.ellipse([x1 - 2 * r, y0, x1, y0 + 2 * r], fill=fill)
    d.ellipse([x0, y1 - 2 * r, x0 + 2 * r, y1], fill=fill)
    d.ellipse([x1 - 2 * r, y1 - 2 * r, x1, y1], fill=fill)


def vgrad(base, box, r, top, bottom):
    """Vertical gradient clipped to a rounded rectangle."""
    w, h = box[2] - box[0], box[3] - box[1]
    layer = Image.new("RGBA", (w, h))
    d = ImageDraw.Draw(layer)
    for y in range(h):
        t = y / max(1, h - 1)
        col = tuple(int(top[i] + (bottom[i] - top[i]) * t) for i in range(3))
        d.line([(0, y), (w, y)], fill=col + (255,))
    mask = Image.new("L", (w, h), 0)
    rrect(ImageDraw.Draw(mask), (0, 0, w - 1, h - 1), r, 255)
    base.paste(layer, (box[0], box[1]), mask)


def s(v):
    """Scale a coordinate from the 48px design grid to the canvas."""
    return int(round(v * SS))


def box(x0, y0, x1, y1):
    return [s(x0), s(y0), s(x1), s(y1)]


def icon_terminal():
    im = canvas()
    d = ImageDraw.Draw(im)
    vgrad(im, box(4, 4, 44, 44), s(10), (0x24, 0x2D, 0x3C), (0x0E, 0x13, 0x1B))
    rrect(d, box(4, 4, 44, 44), s(10), None)
    d.rounded = None
    # inner hairline so the tile separates from a dark wallpaper
    rrect(d, box(4, 4, 44, 44), s(10), (0x3E, 0x4E, 0x68, 255))
    rrect(d, box(5, 5, 43, 43), s(9), (0x1B, 0x23, 0x30, 255))
    # prompt: chevron + underscore
    pts = [(s(14), s(18)), (s(21), s(24)), (s(14), s(30))]
    d.line(pts, fill=(0x5A, 0xE0, 0xA0, 255), width=s(2.2), joint="curve")
    rrect(d, box(25, 28, 34, 30.4), s(1.2), (0x5A, 0xE0, 0xA0, 255))
    return im


def icon_files():
    im = canvas()
    d = ImageDraw.Draw(im)
    rrect(d, box(5, 11, 23, 21), s(3), (0xF6, 0xC8, 0x6A, 255))
    vgrad(im, box(5, 17, 43, 41), s(4), (0xFF, 0xD0, 0x6B), (0xE0, 0x96, 0x25))
    rrect(d, box(5, 17, 43, 41), s(4), None)
    d.rectangle([s(5), s(19), s(43), s(19.6)], fill=(0xFF, 0xE6, 0xA8, 255))
    return im


def icon_editor():
    im = canvas()
    d = ImageDraw.Draw(im)
    vgrad(im, box(9, 5, 39, 43), s(3.5), (0xFF, 0xFF, 0xFF), (0xE4, 0xEB, 0xF6))
    # folded corner
    d.polygon([(s(31), s(5)), (s(39), s(13)), (s(31), s(13))],
              fill=(0xC3, 0xD2, 0xE8, 255))
    for i, w in enumerate((18, 22, 14)):
        y = 20 + i * 6
        rrect(d, box(15, y, 15 + w, y + 2.4), s(1.2), (0x4C, 0x7B, 0xD9, 255))
    return im


def icon_slides():
    im = canvas()
    d = ImageDraw.Draw(im)
    vgrad(im, box(5, 8, 43, 40), s(4), (0xFF, 0xFF, 0xFF), (0xE8, 0xEC, 0xF4))
    # header band: rounded at the top like the frame, squared off at the bottom
    vgrad(im, box(5, 8, 43, 16), s(4), (0xF0, 0x74, 0x4A), (0xE4, 0x63, 0x3A))
    d.rectangle([s(5), s(12), s(43), s(16)], fill=(0xE4, 0x63, 0x3A, 255))
    # little chart
    bars = [(13, 30, 8), (24, 24, 14), (35, 20, 18)]
    cols = [(0xE4, 0x63, 0x3A), (0xF2, 0xA0, 0x3D), (0x57, 0xB7, 0xE8)]
    for (x, top, bottom), col in zip(bars, cols):
        rrect(d, box(x, top, x + 6, bottom), s(1.5), col + (255,))
    return im


def icon_browser():
    im = canvas()
    cx = cy = 24
    d = ImageDraw.Draw(im)
    # disc
    vgrad(im, box(5, 5, 43, 43), s(19), (0x59, 0x9C, 0xF7), (0x1D, 0x58, 0xBE))
    mask = Image.new("L", (C, C), 0)
    ImageDraw.Draw(mask).ellipse([s(5), s(5), s(43), s(43)], fill=255)
    disc = Image.new("RGBA", (C, C), (0, 0, 0, 0))
    disc.paste(im, (0, 0), mask)
    im = disc
    d = ImageDraw.Draw(im)
    white = (255, 255, 255, 235)
    d.ellipse([s(5), s(5), s(43), s(43)], outline=white, width=s(1.4))
    d.ellipse([s(16.5), s(5), s(31.5), s(43)], outline=white, width=s(1.2))
    for y in (16, 24, 32):
        d.line([(s(6.5), s(y)), (s(41.5), s(y))], fill=white, width=s(1.2))
    return im


def icon_tasks():
    im = canvas()
    d = ImageDraw.Draw(im)
    vgrad(im, box(9, 8, 39, 43), s(4), (0xF7, 0xFA, 0xFF), (0xDF, 0xE7, 0xF4))
    rrect(d, box(16, 4, 32, 12), s(3), (0x94, 0xA8, 0xC4, 255))
    for i in range(3):
        y = 18 + i * 7
        d.line([(s(14), s(y)), (s(16.5), s(y + 2.5)), (s(21), s(y - 2.5))],
               fill=(0x2E, 0x7B, 0xE0, 255), width=s(1.8), joint="curve")
        rrect(d, box(23, y - 1.2, 35, y + 1.2), s(1), (0xB6, 0xC4, 0xD9, 255))
    return im


def icon_settings():
    im = canvas()
    d = ImageDraw.Draw(im)
    cx = cy = 24
    r_out, r_root, teeth = 19.5, 14.5, 8
    pts = []
    step = 2 * math.pi / teeth
    for i in range(teeth):
        a = i * step
        for frac, r in ((0.02, r_root), (0.20, r_root), (0.30, r_out),
                        (0.55, r_out), (0.65, r_root)):
            ang = a + step * frac
            pts.append((s(cx + r * math.cos(ang)), s(cy + r * math.sin(ang))))
    d.polygon(pts, fill=(0xA3, 0xB6, 0xD1, 255))
    d.ellipse([s(cx - 13), s(cy - 13), s(cx + 13), s(cy + 13)],
              fill=(0xA3, 0xB6, 0xD1, 255))
    # shaft highlight + bore
    d.ellipse([s(cx - 5.5), s(cy - 5.5), s(cx + 5.5), s(cy + 5.5)],
              fill=(0x0E, 0x14, 0x20, 255))
    return im


def icon_system():
    im = canvas()
    d = ImageDraw.Draw(im)
    rrect(d, box(4, 9, 44, 33), s(4), (0x3B, 0x54, 0x74, 255))
    rrect(d, box(6, 11, 42, 31), s(3), (0x0C, 0x14, 0x1F, 255))
    pts = [(9, 22), (15, 22), (18, 16), (22, 27), (26, 19), (29, 22), (39, 22)]
    d.line([(s(x), s(y)) for x, y in pts], fill=(0x35, 0xE0, 0xC0, 255),
           width=s(2.2), joint="curve")
    rrect(d, box(21, 33, 27, 39), s(1), (0x3B, 0x54, 0x74, 255))
    rrect(d, box(16, 38, 32, 41), s(1.5), (0x3B, 0x54, 0x74, 255))
    return im


def icon_lgy():
    im = canvas()
    d = ImageDraw.Draw(im)
    # isometric package
    d.polygon([(s(24), s(6)), (s(42), s(15)), (s(24), s(24)), (s(6), s(15))],
              fill=(0xC4, 0xB2, 0xFF, 255))
    d.polygon([(s(6), s(15)), (s(24), s(24)), (s(24), s(42)), (s(6), s(33))],
              fill=(0x8C, 0x6E, 0xEA, 255))
    d.polygon([(s(42), s(15)), (s(24), s(24)), (s(24), s(42)), (s(42), s(33))],
              fill=(0x6E, 0x52, 0xD8, 255))
    d.line([(s(24), s(24)), (s(24), s(42))], fill=(0x5B, 0x42, 0xBE, 255),
           width=s(1.2))
    return im


def icon_calc():
    im = canvas()
    d = ImageDraw.Draw(im)
    vgrad(im, box(8, 4, 40, 44), s(5), (0xFD, 0xFE, 0xFF), (0xDF, 0xE7, 0xF4))
    rrect(d, box(12, 8, 36, 18), s(2), (0x1C, 0x27, 0x39, 255))
    for row in range(3):
        for col in range(3):
            x = 12 + col * 8.5
            y = 22 + row * 7
            col_rgb = (0x7F, 0xA5, 0xD8, 255) if (row, col) != (2, 2) else \
                      (0x3B, 0x82, 0xF6, 255)
            rrect(d, box(x, y, x + 6, y + 5), s(1.4), col_rgb)
    return im


def icon_pictures():
    im = canvas()
    d = ImageDraw.Draw(im)
    mask = Image.new("L", (C, C), 0)
    rrect(ImageDraw.Draw(mask), box(5, 9, 43, 41), s(4), 255)
    scene = Image.new("RGBA", (C, C), (0, 0, 0, 0))
    sd = ImageDraw.Draw(scene)
    # sky
    for y in range(s(9), s(41)):
        t = (y - s(9)) / max(1, s(32))
        col = (int(0x6F + (0xBF - 0x6F) * t),
               int(0xB6 + (0xD8 - 0xB6) * t),
               int(0xF0 + (0xF2 - 0xF0) * t))
        sd.line([(0, y), (C, y)], fill=col + (255,))
    # sun
    sd.ellipse([s(29), s(14), s(37), s(22)], fill=(0xFF, 0xDE, 0x7A, 255))
    # hills
    sd.polygon([(s(5), s(41)), (s(19), s(22)), (s(31), s(41))],
               fill=(0x3F, 0x7D, 0x5C, 255))
    sd.polygon([(s(21), s(41)), (s(33), s(26)), (s(43), s(41))],
               fill=(0x2F, 0x63, 0x4A, 255))
    im.paste(scene, (0, 0), mask)
    d = ImageDraw.Draw(im)
    d.ellipse([s(5), s(9), s(43), s(41)], outline=(0xFF, 0xFF, 0xFF, 235),
              width=s(1.6))
    return im


ICONS = [
    ("Terminal", icon_terminal),
    ("Files", icon_files),
    ("Editor", icon_editor),
    ("Slides", icon_slides),
    ("Browser", icon_browser),
    ("Tasks", icon_tasks),
    ("Settings", icon_settings),
    ("System", icon_system),
    ("LGY", icon_lgy),
    ("Calculator", icon_calc),
    ("Pictures", icon_pictures),
]


def main():
    rows = []
    for name, fn in ICONS:
        im = fn().resize((SIZE, SIZE), Image.BOX)
        px = im.load()
        words = []
        for y in range(SIZE):
            for x in range(SIZE):
                r, g, b, a = px[x, y]
                words.append("0x%02X%02X%02X%02X" % (a, r, g, b))
        rows.append((name, words))

    with open(OUT, "w", encoding="utf-8") as f:
        f.write("/* Generated by tools/gen_icons.py - do not edit by hand.\n"
                " * %d icons, %dx%d, 0xAARRGGBB, straight alpha. */\n\n"
                % (len(rows), SIZE, SIZE))
        f.write("#define ICON_ATLAS_SIZE %d\n" % SIZE)
        f.write("#define ICON_ATLAS_COUNT %d\n\n" % len(rows))
        f.write("static const u32 g_icon_atlas[ICON_ATLAS_COUNT]"
                "[ICON_ATLAS_SIZE * ICON_ATLAS_SIZE] = {\n")
        for name, words in rows:
            f.write("    { /* %s */\n        " % name)
            for i, w in enumerate(words):
                f.write(w + ",")
                if (i + 1) % 12 == 0:
                    f.write("\n        ")
            f.write("\n    },\n")
        f.write("};\n\n")
        f.write("static const char *const g_icon_names[ICON_ATLAS_COUNT]"
                " __attribute__((unused)) = {\n")
        for name, _ in rows:
            f.write('    "%s",\n' % name)
        f.write("};\n")

    print("wrote", OUT, os.path.getsize(OUT), "bytes")


if __name__ == "__main__":
    main()
