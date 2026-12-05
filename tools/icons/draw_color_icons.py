"""Draw the built-in icon set as real multi-colour ICO files.

The SVG sources under assets/icons/src describe the same artwork for hosts
that have librsvg. This renderer keeps the Windows/WSL build self-contained:
PIL draws the icons at 128x128, downsamples them to every size the ICO
carries, and writes 32-bit BGRA images with an empty AND mask.

Run from the repository root:  python3 tools/icons/draw_color_icons.py
"""

import os
import struct

from PIL import Image, ImageDraw

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
OUT = os.path.join(ROOT, "assets", "icons")
SIZES = (32, 24, 20, 16)
SS = 4
BASE = 32 * SS


def s(v):
    return int(round(v * SS))


def box(x, y, w, h):
    return (s(x), s(y), s(x + w), s(y + h))


def canvas():
    return Image.new("RGBA", (BASE, BASE), (0, 0, 0, 0))


def rr(d, x, y, w, h, r, fill, outline=None, width=1):
    d.rounded_rectangle(box(x, y, w, h), radius=s(r), fill=fill,
                        outline=outline, width=s(width))


def circle(d, cx, cy, r, fill, outline=None, width=1):
    d.ellipse(box(cx - r, cy - r, r * 2, r * 2), fill=fill,
              outline=outline, width=s(width))


def line(d, pts, color, width=2, joint="curve"):
    d.line([(s(x), s(y)) for x, y in pts], fill=color, width=s(width), joint=joint)


def files(im):
    d = ImageDraw.Draw(im)
    d.polygon([(s(3), s(9)), (s(12), s(9)), (s(15), s(12)), (s(28), s(12)),
               (s(28), s(26)), (s(3), s(26))], fill=(46, 115, 214, 255))
    rr(d, 3, 11, 25, 15, 3, (63, 143, 234, 255))
    d.rectangle(box(3, 14, 25, 3), fill=(203, 232, 255, 130))
    d.polygon([(s(3), s(9)), (s(12), s(9)), (s(15), s(12)), (s(3), s(12))],
              fill=(127, 196, 255, 255))
    rr(d, 6, 20, 11, 2, 1, (255, 255, 255, 200))
    rr(d, 6, 24, 7, 1.5, 0.75, (255, 255, 255, 110))


def tasks(im):
    d = ImageDraw.Draw(im)
    rr(d, 3, 4, 26, 24, 5, (30, 41, 59, 255))
    rr(d, 6, 8, 4, 16, 2, (96, 165, 250, 255))
    rr(d, 13, 8, 4, 11, 2, (52, 211, 153, 255))
    rr(d, 20, 8, 4, 19, 2, (251, 191, 36, 255))
    for x, c in ((8, (248, 113, 113, 255)), (15, (251, 191, 36, 255)),
                 (22, (52, 211, 153, 255))):
        circle(d, x, 6.5, 1.4, c)
    line(d, [(6, 26), (26, 26)], (148, 163, 184, 255), 1.5)


def settings(im):
    d = ImageDraw.Draw(im)
    circle(d, 16, 16, 11, (79, 70, 229, 255))
    for i in range(8):
        import math
        a = i * math.pi / 4
        cx, cy = 16 + math.cos(a) * 12, 16 + math.sin(a) * 12
        circle(d, cx, cy, 3.1, (129, 140, 248, 255))
    circle(d, 16, 16, 6.5, (224, 231, 255, 255))
    circle(d, 16, 16, 3.4, (67, 56, 202, 255))
    circle(d, 14.4, 14, 1.3, (255, 255, 255, 220))


def net(im):
    d = ImageDraw.Draw(im)
    circle(d, 16, 16, 12.5, (37, 99, 235, 255))
    circle(d, 16, 14, 12, (56, 189, 248, 255))
    d.polygon([(s(8), s(9)), (s(13), s(11)), (s(18), s(13)),
               (s(24), s(11)), (s(27), s(15)), (s(20), s(17)),
               (s(13), s(19)), (s(8), s(17))], fill=(52, 211, 153, 255))
    d.polygon([(s(10), s(22)), (s(16), s(21)), (s(23), s(23)),
               (s(20), s(28)), (s(13), s(28))], fill=(34, 197, 94, 240))
    d.ellipse(box(10.8, 3.5, 10.4, 25), outline=(224, 242, 254, 220), width=s(1.3))
    line(d, [(4, 16), (28, 16)], (224, 242, 254, 200), 1.2)
    line(d, [(6, 10.5), (26, 10.5)], (224, 242, 254, 170), 1.2)
    line(d, [(6, 21.5), (26, 21.5)], (224, 242, 254, 170), 1.2)
    circle(d, 16, 16, 12, (191, 219, 254, 255), outline=(191, 219, 254, 255))


def devices(im):
    d = ImageDraw.Draw(im)
    rr(d, 2, 5, 21, 14, 2.5, (30, 41, 59, 255))
    rr(d, 4, 7, 17, 10, 1, (37, 99, 235, 255))
    line(d, [(9, 14), (12, 11), (14.5, 13), (18.5, 8)], (236, 254, 255, 255), 1.4)
    d.polygon([(s(9), s(19)), (s(17), s(19)), (s(18), s(22)), (s(8), s(22))],
              fill=(51, 65, 85, 255))
    line(d, [(7, 25), (19, 25)], (71, 85, 105, 255), 2)
    rr(d, 23, 13, 7, 14, 2, (245, 158, 11, 255))
    rr(d, 24, 15, 5, 10, 1, (253, 230, 138, 255))
    circle(d, 26.5, 26, 0.8, (255, 247, 237, 255))


def term(im):
    d = ImageDraw.Draw(im)
    rr(d, 2, 4, 28, 24, 4, (17, 24, 39, 255))
    line(d, [(2, 9), (30, 9)], (71, 85, 105, 255), 1)
    for x, c in ((6, (248, 113, 113, 255)), (9.5, (251, 191, 36, 255)),
                 (13, (52, 211, 153, 255))):
        circle(d, x, 6.7, 1.1, c)
    line(d, [(7, 14), (11, 17.5), (7, 21)], (74, 222, 128, 255), 2.2)
    line(d, [(14, 21), (24, 21)], (103, 232, 249, 255), 2.2)


def power(im):
    d = ImageDraw.Draw(im)
    circle(d, 16, 17, 12, (220, 38, 38, 255))
    circle(d, 16, 17, 8.4, (127, 29, 29, 255))
    line(d, [(16, 5.5), (16, 13.5)], (255, 255, 255, 255), 3.2)
    d.arc(box(10.6, 11.4, 10.8, 10.8), 320, 220, fill=(255, 255, 255, 255), width=s(3))


def search(im):
    d = ImageDraw.Draw(im)
    circle(d, 14, 14, 9.5, (96, 165, 250, 255))
    circle(d, 14, 14, 6.3, (239, 246, 255, 220))
    line(d, [(20.5, 20.5), (28, 28)], (30, 58, 138, 255), 3.4)
    line(d, [(10.5, 11.5), (15.5, 9.7)], (255, 255, 255, 220), 1.6)


def netwired(im):
    d = ImageDraw.Draw(im)
    rr(d, 12, 5, 19, 14, 2.5, (15, 23, 42, 255))
    rr(d, 14, 7, 15, 10, 1, (56, 189, 248, 255))
    line(d, [(18, 12), (25, 12)], (224, 242, 254, 255), 1.6)
    line(d, [(21.5, 19), (21.5, 24)], (245, 158, 11, 255), 2.6)
    line(d, [(16, 27), (27, 27)], (245, 158, 11, 255), 2.6)
    rr(d, 3, 10, 7, 6, 1.5, (251, 191, 36, 255))
    rr(d, 5, 11, 3, 4, 0.5, (254, 243, 199, 255))
    line(d, [(3, 12), (1, 12)], (245, 158, 11, 255), 1.6)
    line(d, [(3, 14), (1, 14)], (245, 158, 11, 255), 1.6)


def speaker(d, color):
    d.polygon([(s(5), s(12)), (s(10), s(12)), (s(17), s(7)),
               (s(17), s(25)), (s(10), s(20)), (s(5), s(20))], fill=color)


def volume(im, waves):
    d = ImageDraw.Draw(im)
    speaker(d, (34, 211, 238, 255))
    pts = [(20, 12, 26, 20), (24, 9, 29, 23), (28, 6, 32, 26)]
    cols = [(59, 130, 246, 255), (96, 165, 250, 255), (147, 197, 253, 255)]
    for i in range(waves):
        x0, y0, x1, y1 = pts[i]
        d.arc(box(x0, y0, x1 - x0, y1 - y0), 270, 90, fill=cols[i], width=s(2.4))


def mute(im):
    d = ImageDraw.Draw(im)
    speaker(d, (148, 163, 184, 255))
    line(d, [(20, 11), (28, 21)], (239, 68, 68, 255), 3)
    line(d, [(28, 11), (20, 21)], (239, 68, 68, 255), 3)


def wifi(im, off=False):
    d = ImageDraw.Draw(im)
    arcs = [((4, 12, 24, 18), (59, 130, 246, 255)),
            ((8.5, 17, 15, 13), (56, 189, 248, 255)),
            ((13, 22, 6, 6), (34, 211, 238, 255))]
    for (x, y, w, h), c in arcs:
        d.arc(box(x, y, w, h), 200, 340, fill=(100, 116, 139, 255) if off else c,
              width=s(3))
    circle(d, 16, 27, 2.6, (148, 163, 184, 255) if off else (52, 211, 153, 255))
    if off:
        line(d, [(5, 5), (27, 27)], (239, 68, 68, 255), 3)


def setup(im):
    d = ImageDraw.Draw(im)
    rr(d, 3, 3, 26, 26, 7, (13, 148, 136, 255))
    rr(d, 5, 5, 22, 22, 5, (94, 234, 212, 255))
    line(d, [(16, 8), (16, 20)], (255, 255, 255, 255), 3)
    line(d, [(11, 16), (16, 21), (21, 16)], (255, 255, 255, 255), 3)
    line(d, [(9, 25), (23, 25)], (204, 251, 241, 255), 2)


def start(im):
    d = ImageDraw.Draw(im)
    d.polygon([(s(8), s(6)), (s(28), s(3)), (s(30), s(21)), (s(25), s(22)),
               (s(24), s(9)), (s(8), s(11))], fill=(1, 47, 92, 255))
    rr(d, 3, 10, 24, 19, 4, (0, 140, 219, 255))
    rr(d, 5, 12, 20, 15, 3, (8, 189, 245, 255))
    for cx in (7, 10, 13):
        circle(d, cx, 14, 1.1, (255, 255, 255, 255))
    line(d, [(15, 14), (18, 14), (22, 19), (22, 14), (24, 14)],
         (255, 255, 255, 255), 2.6)


DRAW = {
    "files": files, "tasks": tasks, "settings": settings, "net": net,
    "devices": devices, "term": term, "power": power, "search": search,
    "net-wired": netwired, "volume": lambda im: volume(im, 2),
    "volume-1": lambda im: volume(im, 1),
    "volume-2": lambda im: volume(im, 2),
    "volume-3": lambda im: volume(im, 3),
    "volume-mute": mute, "wifi": lambda im: wifi(im, False),
    "wifi-off": lambda im: wifi(im, True), "setup": setup, "start": start,
}


def ico_image(px, rgba):
    mask_stride = ((px + 31) // 32) * 4
    r, g, b, a = rgba.split()
    raw = Image.merge("RGBA", (b, g, r, a)).tobytes()
    xored = b"".join(raw[y * px * 4:(y + 1) * px * 4] for y in range(px - 1, -1, -1))
    hdr = struct.pack("<IiiHHIIiiII", 40, px, px * 2, 1, 32, 0,
                      len(xored) + mask_stride * px, 0, 0, 0, 0)
    return hdr + xored + bytes(mask_stride * px)


def build(name, fn):
    big = canvas()
    fn(big)
    images = []
    for px in SIZES:
        small = big.resize((px, px), Image.LANCZOS)
        images.append((px, ico_image(px, small)))
    offset = 6 + 16 * len(images)
    entries, payload = bytearray(), bytearray()
    for px, blob in images:
        entries += struct.pack("<BBBBHHII", px % 256, px % 256, 0, 0, 1, 32,
                               len(blob), offset + len(payload))
        payload += blob
    with open(os.path.join(OUT, name + ".ico"), "wb") as f:
        f.write(struct.pack("<HHH", 0, 1, len(images)))
        f.write(entries)
        f.write(payload)
    print("%-12s %6d bytes" % (name + ".ico", 6 + len(entries) + len(payload)))


for name, fn in DRAW.items():
    build(name, fn)
print("icons:", len(DRAW))
