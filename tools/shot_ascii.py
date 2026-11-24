"""Render a screenshot as coarse ASCII so layout can be judged in text.

    python3 tools/shot_ascii.py .shots/s1.png [cols] [rows]

Luminance maps to a 10-step ramp; the result shows blocks, gutters, and
whether anything is drawn under the system bars (the top rows of the image).
"""
import sys
from PIL import Image

path = sys.argv[1]
cols = int(sys.argv[2]) if len(sys.argv) > 2 else 100
rows = int(sys.argv[3]) if len(sys.argv) > 3 else 45

im = Image.open(path).convert("L")
im = im.resize((cols, rows), Image.BOX)
px = im.load()
ramp = " .:-=+*#%@"
for y in range(rows):
    line = "".join(ramp[min(len(ramp) - 1, px[x, y] * len(ramp) // 256)]
                   for x in range(cols))
    print("%3d|%s" % (y, line))

# a colour census: the palette actually painted, which is what "themed" means
rgb = Image.open(path).convert("RGB").resize((cols, rows), Image.BOX)
cnt = {}
for y in range(rows):
    for x in range(cols):
        c = rgb.getpixel((x, y))
        cnt[c] = cnt.get(c, 0) + 1
print("\ntop colours:", sorted(cnt.items(), key=lambda kv: -kv[1])[:8])
