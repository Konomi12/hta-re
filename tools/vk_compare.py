#!/usr/bin/env python3
"""Compare a Vulkan replay frame with the D3D9 capture: mean abs diff, per-region diff, diff heatmap."""
import sys
from PIL import Image, ImageChops
def load(path):
    if path.endswith('.bgra'):
        import struct
        raw = open(path, 'rb').read()
        w, h = struct.unpack_from('<II', raw)
        return Image.frombytes('RGBA', (w, h), raw[8:], 'raw', 'BGRA').convert('RGB')
    return Image.open(path).convert('RGB')
a = load(sys.argv[1])
b = load(sys.argv[2]).resize(a.size)
d = ImageChops.difference(a, b).convert('L')
w, h = a.size
def mean(img): 
    hist = img.histogram(); n = sum(hist); return sum(i * c for i, c in enumerate(hist)) / n
print(f"mean abs diff {mean(d):.2f}")
for name, box in [("sky", (0, int(h*.08), w, int(h*.25))), ("ground", (0, int(h*.6), w, h)), ("truck", (int(w*.33), int(h*.5), int(w*.63), int(h*.85))), ("hud-top", (0, 0, w, int(h*.08)))]:
    print(f"  {name:8} {mean(d.crop(box)):.2f}  vk-d3d mean {mean(b.crop(box).convert('L')) - mean(a.crop(box).convert('L')):+.1f}")
if len(sys.argv) > 3:
    d.point(lambda x: min(255, x * 4)).resize((w // 2, h // 2)).save(sys.argv[3])
