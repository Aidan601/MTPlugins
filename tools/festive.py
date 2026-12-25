#!/usr/bin/env python3
"""December versions of the logos in assets/ (Santa hat, snow, lights, wreath), drawn in units of the Radiant plate.
make_branding.py uses decorate(), run this file alone for a preview: python3 tools/festive.py <out dir>"""
import math
import os
import random
import sys
from PIL import Image, ImageChops, ImageDraw, ImageFilter

SS = 2                                                     # overlay supersampling
# plate left, top, size in each logo, then the wordmark's box (None = icons only)
LAYOUT = {
    "logo-wide.png": ((286, 150, 472), (1005, 280, 2000, 495)),
    "logo.png": ((321, 141, 434), (80, 665, 950, 855)),
    "logo-icons.png": ((322, 262, 442), None),
}
BULBS = [(255, 70, 60), (70, 205, 90), (255, 205, 60), (75, 160, 255)]


def bezier(points, steps=40):
    out = []
    for i in range(0, len(points) - 1, 3):
        a, b, c, d = points[i:i + 4]
        for k in range(steps):
            t = k / steps
            u = 1 - t
            out.append(tuple(u**3 * a[j] + 3 * u * u * t * b[j] + 3 * u * t * t * c[j] + t**3 * d[j] for j in (0, 1)))
    return out + [points[-1]]


class Pen:
    """Draws in plate units on a supersampled layer."""

    def __init__(self, size, plate):
        self.size, self.plate = size, plate
        self.layer = Image.new("RGBA", (size[0] * SS, size[1] * SS), (0, 0, 0, 0))
        self.draw = ImageDraw.Draw(self.layer)
        self.unit = plate[2] * SS

    def at(self, p):
        return ((self.plate[0] + p[0] * self.plate[2]) * SS, (self.plate[1] + p[1] * self.plate[2]) * SS)

    def poly(self, points, fill):
        self.draw.polygon([self.at(p) for p in points], fill=fill)

    def dot(self, p, r, fill):
        x, y = self.at(p)
        r *= self.unit
        self.draw.ellipse((x - r, y - r, x + r, y + r), fill=fill)

    def line(self, points, width, fill):
        pts = [self.at(p) for p in points]
        w = max(1, round(width * self.unit))
        self.draw.line(pts, fill=fill, width=w, joint="curve")
        for x, y in (pts[0], pts[-1]):
            self.draw.ellipse((x - w / 2, y - w / 2, x + w / 2, y + w / 2), fill=fill)

    def onto(self, img, shadow=0.0):
        if shadow:
            alpha = self.layer.getchannel("A").filter(ImageFilter.GaussianBlur(0.02 * self.unit)).point(lambda v: round(v * shadow))
            dark = Image.new("RGBA", self.layer.size, (0, 0, 0, 0))
            dark.putalpha(ImageChops.offset(alpha, 0, round(0.012 * self.unit)))
            img.alpha_composite(dark.resize(self.size, Image.LANCZOS))
        img.alpha_composite(self.layer.resize(self.size, Image.LANCZOS))


def spin(points, center, degrees):
    c, s = math.cos(math.radians(degrees)), math.sin(math.radians(degrees))
    return [(center[0] + (x - center[0]) * c - (y - center[1]) * s, center[1] + (x - center[0]) * s + (y - center[1]) * c) for x, y in points]


def hat(img, plate, c=(1.112, 0.60), degrees=8):
    """c = the middle of the brim, by default on the monkey's forehead."""
    pen = Pen(img.size, plate)
    turn = lambda pts: spin(pts, c, degrees)
    rel = lambda pts: turn([(c[0] + x, c[1] + y) for x, y in pts])
    body = [(-0.205, 0.0), (-0.20, -0.17), (-0.10, -0.32), (0.03, -0.335), (0.15, -0.35), (0.25, -0.27), (0.285, -0.115),
            (0.25, -0.13), (0.225, -0.14), (0.20, -0.135), (0.215, -0.09), (0.215, -0.04), (0.205, 0.0)]
    outline, red = (92, 8, 14, 255), (206, 28, 34, 255)
    curve = bezier(rel(body))
    pen.line(curve, 0.018, outline)
    pen.poly(curve, red)
    # light from the upper left, shade on the fold
    shade = Pen(img.size, plate)
    shade.poly(bezier(rel([(0.02, 0.0), (0.09, -0.10), (0.13, -0.19), (0.12, -0.27), (0.20, -0.25), (0.25, -0.20), (0.27, -0.12),
                           (0.25, -0.13), (0.225, -0.14), (0.20, -0.135), (0.215, -0.09), (0.215, -0.04), (0.205, 0.0)])), (120, 6, 16, 150))
    shade.poly(bezier(rel([(-0.17, -0.03), (-0.165, -0.15), (-0.10, -0.27), (0.0, -0.305), (-0.07, -0.23), (-0.11, -0.13), (-0.115, -0.03)])), (255, 120, 110, 130))
    shade.layer = shade.layer.filter(ImageFilter.GaussianBlur(0.012 * pen.unit))
    shade.layer.putalpha(ImageChops.multiply(shade.layer.getchannel("A"), pen.layer.getchannel("A")))
    pen.layer.alpha_composite(shade.layer)
    pen.draw = ImageDraw.Draw(pen.layer)
    rng = random.Random(4)
    tufts = [(rel([(-0.225 + 0.45 * i / 12, 0.012 * math.cos(i * 1.9) - 0.035 * (1 - ((i - 6) / 6) ** 2) + 0.02)])[0], 0.046 + 0.006 * rng.random()) for i in range(13)]
    pom = rel([(0.285, -0.075)])[0]
    puffs = [((pom[0] + 0.032 * math.cos(a), pom[1] + 0.032 * math.sin(a)), 0.036) for a in [k * math.tau / 7 for k in range(7)]] + [(pom, 0.05)]
    for group in (tufts, puffs):
        for p, r in group:
            pen.dot(p, r + 0.008, (120, 132, 150, 255))
        for p, r in group:
            pen.dot((p[0], p[1] + 0.006), r, (205, 214, 228, 255))
        for p, r in group:
            pen.dot((p[0] - 0.004, p[1] - 0.006), r * 0.86, (250, 252, 255, 255))
    pen.onto(img, 0.55)


def lights(img, plate):
    pen = Pen(img.size, plate)
    # two swags from corner to corner of the plate
    wire = []
    for a, b, dip in ((0.045, 0.50, 0.12), (0.50, 0.955, 0.12)):
        for i in range(25):
            t = i / 24
            wire.append((a + (b - a) * t, 0.075 + dip * 4 * t * (1 - t)))
    pen.line(wire, 0.013, (24, 58, 34, 255))
    glow = Pen(img.size, plate)
    for n, i in enumerate((3, 8, 13, 18, 23, 29, 34, 39, 44)):
        x, y = wire[i]
        c = BULBS[n % 4]
        glow.dot((x, y + 0.045), 0.06, c + (150,))
        pen.poly([(x - 0.013, y), (x + 0.013, y), (x + 0.013, y + 0.022), (x - 0.013, y + 0.022)], (30, 72, 44, 255))
        drop = bezier([(x, y + 0.016), (x + 0.036, y + 0.022), (x + 0.032, y + 0.062), (x, y + 0.088), (x - 0.032, y + 0.062), (x - 0.036, y + 0.022), (x, y + 0.016)])
        pen.poly(drop, tuple(round(v * 0.72) for v in c) + (255,))
        pen.poly([(x + (px - x) * 0.74, y + 0.047 + (py - y - 0.047) * 0.76) for px, py in drop], c + (255,))
        pen.dot((x - 0.009, y + 0.038), 0.008, (255, 255, 255, 230))
    glow.layer = glow.layer.filter(ImageFilter.GaussianBlur(0.022 * pen.unit))
    glow.onto(img)
    pen.onto(img, 0.5)


def wreath(img, plate):
    pen, c = Pen(img.size, plate), (-0.331, 0.424)         # the rocket's porthole
    rng = random.Random(11)
    for ring, green in ((0.108, (18, 78, 40)), (0.100, (34, 122, 58)), (0.094, (66, 160, 80))):
        for k in range(26):
            a = k * math.tau / 26 + rng.random() * 0.2
            tip = 0.034 if ring > 0.105 else 0.026
            base = (c[0] + ring * math.cos(a), c[1] + ring * math.sin(a))
            lean = a + 0.9 * (1 if k % 2 else -1)
            pen.line([base, (base[0] + tip * math.cos(lean), base[1] + tip * math.sin(lean))], 0.017, green + (255,))
    for k in range(6):
        a = k * math.tau / 6 + 0.25
        if abs(math.sin(a) - 1) < 0.2:
            continue
        p = (c[0] + 0.104 * math.cos(a), c[1] + 0.104 * math.sin(a))
        pen.dot(p, 0.017, (150, 14, 22, 255))
        pen.dot((p[0] - 0.003, p[1] - 0.003), 0.012, (232, 48, 48, 255))
    b = (c[0], c[1] + 0.108)
    for side in (-1, 1):
        tail = [(b[0], b[1]), (b[0] + side * 0.052, b[1] + 0.082), (b[0] + side * 0.018, b[1] + 0.078)]
        pen.poly(tail, (160, 14, 24, 255))
        loop = bezier([b, (b[0] + side * 0.03, b[1] - 0.055), (b[0] + side * 0.095, b[1] - 0.04), (b[0] + side * 0.078, b[1] + 0.002),
                       (b[0] + side * 0.09, b[1] + 0.045), (b[0] + side * 0.03, b[1] + 0.045), b])
        pen.line(loop, 0.008, (120, 8, 16, 255))
        pen.poly(loop, (216, 30, 38, 255))
    pen.dot(b, 0.021, (120, 8, 16, 255))
    pen.dot(b, 0.016, (240, 62, 62, 255))
    pen.onto(img, 0.5)


def snow(img, source, box, unit, depth, drip, seed):
    """Snow on the upward edges of source inside box: a rounded cap per run of columns, thinner at its ends."""
    left, top, right, bottom = box
    alpha = source.getchannel("A").load()
    rng = random.Random(seed)
    edge = []
    for x in range(left, right):
        y = next((y for y in range(top, bottom) if alpha[x, y] > 200), None)
        edge.append(y)
    # nothing lies on steep edges
    reach = max(2, round(0.012 * unit))
    flat = []
    for i, y in enumerate(edge):
        near = [e for e in edge[max(0, i - reach):i + reach + 1] if e is not None and y is not None and abs(e - y) < 0.05 * unit]
        flat.append(y if near and max(near) - min(near) <= 1.5 * reach else None)
    edge = flat
    runs, start = [], 0
    for i in range(1, len(edge) + 1):
        if i == len(edge) or edge[i] is None or edge[i - 1] is None or abs(edge[i] - edge[i - 1]) > 0.02 * unit:
            if edge[start] is not None and i - start > 0.05 * unit:
                runs.append((start, i))
            start = i
    layer = Image.new("RGBA", (img.width * SS, img.height * SS), (0, 0, 0, 0))
    d = ImageDraw.Draw(layer)
    for color, grow, dy in (((128, 146, 172, 255), 0.007, 0.004), ((206, 220, 238, 255), 0.0, 0.006), ((252, 254, 255, 255), -0.006, -0.006)):
        rnd = random.Random(seed)
        for a, b in runs:
            n = b - a
            phase, drips = rnd.random() * 9, [(rnd.uniform(0.12, 0.88) * n, rnd.uniform(0.5, 1.0)) for _ in range(max(1, round(n / (0.17 * unit))))]
            over = min(0.012 * unit, 0.1 * n)
            up, down = [], []
            for k in range(0, 61):
                t = k / 60
                i = min(n - 1, max(0, round(t * (n - 1))))
                x = left + a + t * (n - 1) + (2 * t - 1) * (over + grow * unit)
                y = edge[a + i]
                bulge = max(0.0, 1 - abs(2 * t - 1) ** 3.2)
                wave = 0.82 + 0.18 * math.sin(phase + t * n / (0.055 * unit))
                up.append((x * SS, (y - depth * unit * bulge * wave - grow * unit + dy * unit) * SS))
                hang = sum(s * math.exp(-((t * n - p) / (0.022 * unit)) ** 2) for p, s in drips)
                down.append((x * SS, (y + unit * (0.012 + drip * hang) * min(1, bulge * 1.6) + grow * unit + dy * unit * 0.5) * SS))
            d.polygon(up + down[::-1], fill=color)
    img.alpha_composite(layer.resize(img.size, Image.LANCZOS))


def decorate(img, name):
    plate, word = LAYOUT[name]
    source, out = img.copy(), img.copy()
    px, py, size = plate
    lights(out, plate)
    snow(out, source, (px + 4, py - 6, px + size - 4, py + round(size * 0.12)), size, 0.062, 0.055, 3)
    wreath(out, plate)
    hat(out, plate)
    if word:
        snow(out, source, word, size, 0.036, 0.034, 8)
    return out


# program icons: scale and place of the original on the square, then the hat (brim middle, degrees, size against the logo's)
ICONS = {
    "radiant": (0.82, (0.0, 0.18), (0.62, 0.315), 14, 0.98),
    "ape": (0.88, (0.05, 0.14), (0.495, 0.36), 6, 1.10),
    "launcher": (0.82, (0.18, 0.18), (0.315, 0.325), -42, 0.74),
}
ICO_SIZES = [16, 20, 24, 32, 40, 48, 64, 128, 256]


def icon(src, name, details):
    n = 512
    scale, at, brim, degrees, grow = ICONS[name]
    out = Image.new("RGBA", (n, n), (0, 0, 0, 0))
    side = round(n * scale)
    out.alpha_composite(src.resize((side, side), Image.NEAREST if src.width < 256 else Image.LANCZOS), (round(at[0] * n), round(at[1] * n)))
    if details and name == "radiant":
        lights(out, (round(at[0] * n), round(at[1] * n + 0.12 * n), side))
    if details and name == "launcher":
        unit = 1.0 * n * scale                             # the porthole sits at 0.30, 0.31 of the original
        wreath(out, (at[0] * n + 0.30 * side + 0.331 * unit, at[1] * n + 0.31 * side - 0.424 * unit, unit))
    unit = grow * n
    hat(out, (brim[0] * n - 0.5 * unit, brim[1] * n - 0.5 * unit, unit), (0.5, 0.5), degrees)
    return out


def icon_files(assets, out):
    for name in ICONS:
        src = Image.open(os.path.join(assets, f"icon-{name}.png")).convert("RGBA")
        plain, full = icon(src, name, False), icon(src, name, True)
        frames = [(full if s >= 48 else plain).resize((s, s), Image.LANCZOS) for s in ICO_SIZES]
        frames[-1].save(os.path.join(out, f"festive-{name}.ico"), sizes=[(s, s) for s in ICO_SIZES], append_images=frames[:-1])


if __name__ == "__main__":
    here = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "assets")
    os.makedirs(sys.argv[1], exist_ok=True)
    for logo in LAYOUT:
        decorate(Image.open(os.path.join(here, logo)).convert("RGBA"), logo).save(os.path.join(sys.argv[1], logo))
