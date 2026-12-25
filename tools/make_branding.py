#!/usr/bin/env python3
"""Builds the installer's wizard images, the setup icon and the host's About logo from the logo in assets/,
each picture (not the icon) also in a December version, and the three programs' December icons (festive.py).
Usage (WSL): python3 tools/make_branding.py"""
import math
import os
import random
from PIL import Image, ImageDraw
import festive

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
LOGO = os.path.join(REPO, "assets", "logo.png")            # square, icons above the wordmark
ICONS = os.path.join(REPO, "assets", "logo-icons.png")     # square, icons only
WIDE = os.path.join(REPO, "assets", "logo-wide.png")       # icons left of the wordmark
ABOUT_WIDTH = 480                                          # What's new and About show it unscaled (Qt 5.3 rich text scales roughly)
OUT = os.path.join(REPO, "installer", "images")

# Inno Setup's sizes per display scale (100 % to 250 %)
LARGE = [(164, 314), (192, 386), (246, 459), (273, 556), (328, 628), (355, 700), (410, 797)]
SMALL = [(55, 55), (64, 68), (83, 80), (92, 97), (110, 106), (119, 123), (138, 140)]
TOP, BOTTOM = (46, 50, 56), (24, 26, 30)                  # the welcome panel's gradient
ICO_SIZES = [16, 24, 32, 48, 64, 128, 256]


def gradient(w, h):
    img = Image.new("RGB", (w, h))
    px = img.load()
    for y in range(h):
        t = y / max(1, h - 1)
        c = tuple(round(a + (b - a) * t) for a, b in zip(TOP, BOTTOM))
        for x in range(w):
            px[x, y] = c
    return img


def fit(src, size):
    return src.resize((size, size), Image.LANCZOS)


def snowfall(img):
    """Still flakes and a snow bank at the bottom of the welcome panel."""
    k, rng = 4, random.Random(5)
    layer = Image.new("RGBA", (img.width * k, img.height * k), (0, 0, 0, 0))
    d = ImageDraw.Draw(layer)
    unit = img.width * k / 164
    for _ in range(95):
        x, y, r = rng.random() * layer.width, rng.random() * layer.height, rng.choice((0.5, 0.7, 0.9, 1.3)) * unit
        d.ellipse((x - r, y - r, x + r, y + r), fill=(235, 242, 255, rng.randint(90, 210)))
    for color, base, wave in (((150, 172, 204, 255), 0.93, 0.013), ((236, 243, 253, 255), 0.95, 0.010)):
        top = [(x, layer.height * (base + wave * math.sin(x / (21 * unit) + base * 40) + wave * 0.5 * math.sin(x / (9 * unit)))) for x in range(0, layer.width + 1, k)]
        d.polygon(top + [(layer.width, layer.height), (0, layer.height)], fill=color)
    img.alpha_composite(layer.resize(img.size, Image.LANCZOS))


def pictures(logo, icons, wide, december):
    tag = "festive-" if december else ""
    large, small = [], []
    for w, h in LARGE:
        img = gradient(w, h).convert("RGBA")
        if december:
            snowfall(img)
        s = round(w * 0.96)
        img.alpha_composite(fit(logo, s), ((w - s) // 2, round(h * 0.30 - s / 2)))
        name = f"wizard-{tag}{w}x{h}.bmp"
        img.convert("RGB").save(os.path.join(OUT, name))
        large.append(name)
    for w, h in SMALL:
        img = Image.new("RGBA", (w, h), (255, 255, 255, 255))
        s = min(w, h)
        img.alpha_composite(fit(icons, s), ((w - s) // 2, (h - s) // 2))
        name = f"wizard-small-{tag}{w}x{h}.bmp"
        img.convert("RGB").save(os.path.join(OUT, name))
        small.append(name)
    wide = wide.crop(wide.getbbox())
    h = round(wide.height * ABOUT_WIDTH / wide.width)
    wide.resize((ABOUT_WIDTH, h), Image.LANCZOS).save(os.path.join(OUT, "MTPlugins-logo-festive.png" if december else "MTPlugins-logo.png"))
    return large, small


def main():
    os.makedirs(OUT, exist_ok=True)
    logo = Image.open(LOGO).convert("RGBA")
    icons = Image.open(ICONS).convert("RGBA")
    wide = Image.open(WIDE).convert("RGBA")
    large, small = pictures(logo, icons, wide, False)
    pictures(*(festive.decorate(img, os.path.basename(path)) for img, path in ((logo, LOGO), (icons, ICONS), (wide, WIDE))), True)
    festive.icon_files(os.path.join(REPO, "assets"), os.path.join(REPO, "src"))
    icons.save(os.path.join(OUT, "MTPlugins.ico"), sizes=[(s, s) for s in ICO_SIZES])
    print("WizardImageFile=" + ",".join("images\\" + n for n in large))
    print("WizardSmallImageFile=" + ",".join("images\\" + n for n in small))


if __name__ == "__main__":
    main()
