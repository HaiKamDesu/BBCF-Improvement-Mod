#!/usr/bin/env python3
"""Labels an eval sheet made by `hatauto_harness sheet` and saves it as PNG.

    python3 tools/hat/sheet_labels.py <sheet.ppm> <list.txt> <out.png> [cols] [cell] [title]

list.txt is the harness's input: "sprite x8 [label words...]". The words after the 8 numbers
are printed under the sprite name; a word "WRONG" or "OK" tints the cell's frame red or green.
"""
import sys
from PIL import Image, ImageDraw

src, listPath, out = sys.argv[1], sys.argv[2], sys.argv[3]
cols = int(sys.argv[4]) if len(sys.argv) > 4 else 8
cell = int(sys.argv[5]) if len(sys.argv) > 5 else 200
title = sys.argv[6] if len(sys.argv) > 6 else ''
img = Image.open(src).convert('RGB')
items = []
for line in open(listPath):
    w = line.split()
    if len(w) >= 9:
        items.append((w[0], ' '.join(w[9:])))
top = 26 if title else 0
canvas = Image.new('RGB', (img.width, img.height + top), (20, 20, 24))
canvas.paste(img, (0, top))
d = ImageDraw.Draw(canvas)
if title:
    d.text((6, 6), title, fill=(235, 235, 240))
for n, (name, label) in enumerate(items):
    x, y = (n % cols) * cell, (n // cols) * cell + top
    frame = None
    if 'WRONG' in label.split():
        frame = (255, 70, 60)
    elif 'OK' in label.split():
        frame = (90, 210, 110)
    if frame:
        d.rectangle([x + 1, y + 1, x + cell - 2, y + cell - 2], outline=frame, width=3)
    d.rectangle([x + 3, y + 3, x + 6 + 6 * max(len(name), 1), y + 15], fill=(0, 0, 0))
    d.text((x + 5, y + 3), name, fill=(240, 240, 240))
    if label:
        d.rectangle([x + 3, y + cell - 17, x + 6 + 6 * len(label), y + cell - 4], fill=(0, 0, 0))
        d.text((x + 5, y + cell - 17), label, fill=(255, 220, 120))
canvas.save(out)
print(out, canvas.size)
