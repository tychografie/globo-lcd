#!/usr/bin/env python3
"""Draw web/icon.png, the Home Screen icon: the boot screen's globe on cobalt.
   pip install pillow; python3 tools/icon.py; python3 web/embed.py"""
import math, pathlib
from PIL import Image, ImageDraw

N, S = 180, 6                                          # drawn 6x, scaled down
im = Image.new("RGB", (N * S, N * S), (35, 80, 255))
d  = ImageDraw.Draw(im)
ink, r, tilt, turn = (12, 12, 16), 58 * S, math.radians(20), 0.45
c = N * S / 2

def line(points, w):
    run = []
    for lat, lon in points + [(None, None)]:
        z2 = -1
        if lat is not None:
            x, y, z = math.cos(lat) * math.sin(lon), math.sin(lat), math.cos(lat) * math.cos(lon)
            y2, z2 = y * math.cos(tilt) - z * math.sin(tilt), y * math.sin(tilt) + z * math.cos(tilt)
        if z2 > 0: run.append((c + r * x, c - r * y2)); continue
        if len(run) > 1: d.line(run, ink, w, "curve")
        run = []

for m in range(8): line([((t / 90 - .5) * math.pi, turn + m * math.pi / 4) for t in range(91)], 5 * S)
for p in (-1, 0, 1): line([(p * math.pi / 4, t / 90 * math.tau) for t in range(91)], 5 * S)
d.ellipse((c - r - 4 * S, c - r - 4 * S, c + r + 4 * S, c + r + 4 * S), outline=ink, width=8 * S)
im.resize((N, N), Image.LANCZOS).quantize(16).save(pathlib.Path(__file__).parent.parent / "web/icon.png", optimize=True)
