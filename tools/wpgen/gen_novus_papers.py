#!/usr/bin/env python3
"""Generate the four hand-drawn Novus papers as 1920x1080 glass renders.

The files keep their existing names and wallpaper indices, so the theme's
paper-colour table, WPAPERS.PKG order and the picker stay untouched.
"""

import math
import os
import random

from PIL import Image, ImageDraw, ImageFilter

W, H = 1920, 1080


def lerp(a, b, t):
    return tuple(int(a[i] + (b[i] - a[i]) * t) for i in range(3))


def gradient(top, bottom):
    img = Image.new("RGB", (W, H))
    px = img.load()
    for y in range(H):
        t = y / (H - 1)
        c = lerp(top, bottom, t)
        for x in range(W):
            px[x, y] = c
    return img


def glow_layer(color, blobs, blur):
    layer = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    d = ImageDraw.Draw(layer)
    for cx, cy, rx, ry, a in blobs:
        d.ellipse((cx - rx, cy - ry, cx + rx, cy + ry),
                  fill=(color[0], color[1], color[2], a))
    return layer.filter(ImageFilter.GaussianBlur(blur))


def ribbon(draw, points, width, color):
    for i in range(len(points) - 1):
        draw.line((points[i], points[i + 1]), fill=color, width=width)


def curve(p0, p1, p2, p3, steps=160):
    pts = []
    for i in range(steps + 1):
        t = i / steps
        u = 1 - t
        x = u * u * u * p0[0] + 3 * u * u * t * p1[0] + 3 * u * t * t * p2[0] + t * t * t * p3[0]
        y = u * u * u * p0[1] + 3 * u * u * t * p1[1] + 3 * u * t * t * p2[1] + t * t * t * p3[1]
        pts.append((int(x), int(y)))
    return pts


def bokeh(img, seed, color, count):
    rnd = random.Random(seed)
    layer = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    d = ImageDraw.Draw(layer)
    for _ in range(count):
        x = rnd.randrange(W)
        y = rnd.randrange(H)
        r = rnd.randrange(6, 46)
        a = rnd.randrange(10, 55)
        d.ellipse((x - r, y - r, x + r, y + r),
                  fill=(color[0], color[1], color[2], a))
    return layer.filter(ImageFilter.GaussianBlur(3))


def vignette(img):
    mask = Image.new("L", (W, H), 0)
    d = ImageDraw.Draw(mask)
    d.ellipse((-W // 5, -H // 5, W + W // 5, H + H // 5), fill=255)
    mask = mask.filter(ImageFilter.GaussianBlur(260))
    dark = Image.new("RGB", (W, H), (0, 0, 0))
    return Image.composite(img, dark, mask)


def finish(img, name, seed):
    noise = Image.effect_noise((W, H), 8).convert("L")
    noise = noise.filter(ImageFilter.GaussianBlur(0.4))
    img = Image.composite(img, Image.new("RGB", (W, H), (255, 255, 255)),
                          noise.point(lambda v: 245 + v // 12))
    img = vignette(img)
    out = os.path.join(os.path.dirname(__file__), "..", "..",
                       "assets", "backgrounds-screen", name)
    out = os.path.abspath(out)
    img.save(out, "JPEG", quality=86, optimize=True, progressive=True)
    print("wrote", out)


def polar():
    img = gradient((10, 22, 45), (3, 6, 14))
    img = Image.alpha_composite(img.convert("RGBA"),
                                glow_layer((50, 150, 255),
                                           [(520, 300, 620, 420, 70),
                                            (1950, 1050, 760, 520, 55),
                                            (1300, 700, 400, 300, 40)], 120)).convert("RGB")
    layer = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    d = ImageDraw.Draw(layer)
    for k, (off, wid, alpha) in enumerate(((0, 150, 120), (70, 60, 80), (150, 22, 60))):
        for j in range(3):
            pts = curve((300 + off, 1400 - j * 260), (900, 200 - off),
                        (1700, 1300 + off), (2500, 150 - j * 300))
            ribbon(d, pts, wid, (120, 210, 255, alpha))
    layer = layer.filter(ImageFilter.GaussianBlur(24))
    img = Image.alpha_composite(img.convert("RGBA"), layer).convert("RGB")
    img = Image.alpha_composite(img.convert("RGBA"),
                                bokeh(img, 1, (170, 230, 255), 90)).convert("RGB")
    finish(img, "novus-paper-polar.jpg", 1)


def ring():
    img = gradient((18, 12, 34), (4, 2, 10))
    img = Image.alpha_composite(img.convert("RGBA"),
                                glow_layer((170, 90, 255),
                                           [(1280, 720, 700, 700, 45),
                                            (400, 1100, 500, 300, 50)], 150)).convert("RGB")
    layer = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    d = ImageDraw.Draw(layer)
    for i in range(9):
        r = 180 + i * 110
        box = (1280 - r, 720 - r, 1280 + r, 720 + r)
        d.arc(box, start=200 + i * 8, end=520 + i * 8,
              fill=(210, 170, 255, 120 - i * 8), width=18 + i * 3)
    layer = layer.filter(ImageFilter.GaussianBlur(18))
    img = Image.alpha_composite(img.convert("RGBA"), layer).convert("RGB")
    img = Image.alpha_composite(img.convert("RGBA"),
                                bokeh(img, 2, (230, 190, 255), 70)).convert("RGB")
    finish(img, "novus-paper-ring.jpg", 2)


def strata():
    img = gradient((8, 34, 44), (2, 8, 12))
    img = Image.alpha_composite(img.convert("RGBA"),
                                glow_layer((0, 220, 200),
                                           [(1500, 350, 800, 300, 55),
                                            (700, 1200, 700, 400, 40)], 140)).convert("RGB")
    layer = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    d = ImageDraw.Draw(layer)
    for i in range(12):
        y = 120 + i * 115
        d.polygon([(0, y), (W, y - 180), (W, y - 50), (0, y + 130)],
                  fill=(80, 255, 235, 16 + i * 4))
    for i in range(6):
        pts = curve((-100, 1150 - i * 80), (700, 900 - i * 100),
                    (1800, 1250 - i * 90), (2700, 950 - i * 120))
        ribbon(d, pts, 10 + i * 4, (180, 255, 245, 110))
    layer = layer.filter(ImageFilter.GaussianBlur(20))
    img = Image.alpha_composite(img.convert("RGBA"), layer).convert("RGB")
    finish(img, "novus-paper-strata.jpg", 3)


def lattice():
    img = gradient((12, 18, 38), (3, 5, 12))
    img = Image.alpha_composite(img.convert("RGBA"),
                                glow_layer((90, 120, 255),
                                           [(1900, 300, 500, 500, 50),
                                            (500, 1100, 600, 400, 45)], 150)).convert("RGB")
    layer = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    d = ImageDraw.Draw(layer)
    for i in range(-8, 20):
        x = i * 150
        d.line((x, 0, x + 700, H), fill=(150, 200, 255, 28), width=2)
        d.line((x, H, x + 700, 0), fill=(150, 200, 255, 18), width=1)
    for i in range(40):
        x = (i * 197) % W
        y = (i * 331) % H
        d.rounded_rectangle((x, y, x + 220, y + 140), radius=28,
                            outline=(180, 220, 255, 60), width=2)
    layer = layer.filter(ImageFilter.GaussianBlur(10))
    img = Image.alpha_composite(img.convert("RGBA"), layer).convert("RGB")
    finish(img, "novus-paper-lattice.jpg", 4)


if __name__ == "__main__":
    polar()
    ring()
    strata()
    lattice()
