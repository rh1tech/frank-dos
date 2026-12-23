#!/usr/bin/env python3
"""The app's icon (1024 px): a DOS prompt that has caught speed. Then:
npx tauri icon icon.png"""
import sys
from PIL import Image, ImageDraw
N = 1024
im = Image.new('RGBA', (N, N), (0, 0, 0, 0))
bg = Image.new('RGBA', (N, N))
d = ImageDraw.Draw(bg)
for y in range(N):
    t = y / N
    d.line([(0, y), (N, y)], fill=(int(24 + 10 * t), int(66 - 34 * t), int(214 - 90 * t), 255))
m = Image.new('L', (N, N), 0)
ImageDraw.Draw(m).rounded_rectangle([92, 92, 932, 932], 188, fill=255)
im.paste(bg, (0, 0), m)
d = ImageDraw.Draw(im)
P = 40          # one "pixel"
def cells(x, y, rows, col):
    for r, row in enumerate(rows):
        for c, ch in enumerate(row):
            if ch == '#':
                d.rectangle([x + c * P, y + r * P, x + (c + 1) * P - 1, y + (r + 1) * P - 1], fill=col)
cells(392, 312, ['##.....', '.##....', '..##...', '...##..', '....##.', '...##..', '..##...', '.##....', '##.....'], (255, 255, 255))
cells(632, 672, ['#####'], (255, 214, 64))
for y, x0, x1 in ((392, 192, 352), (472, 232, 432), (552, 192, 392), (632, 252, 352)):  # (the wind behind it)
    d.rectangle([x0, y, x1 - 1, y + 23], fill=(130, 190, 255, 255))
im.save(sys.argv[1] if len(sys.argv) > 1 else 'icon.png')
