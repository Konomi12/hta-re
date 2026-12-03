#!/usr/bin/env python3
"""Apply the render resolution chosen in the Vulkan window's F1 menu (game/hta_vk.cfg: render_w/render_h)
to the game's config (data/config.cfg r_width/r_height) before the game starts. The game cannot change
its resolution while running; FSR/DLSS in hta-vk upscale to the window/monitor size."""
import os, re, sys
root = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'game')
cfg = os.path.join(root, 'hta_vk.cfg')
gcfg = os.path.join(root, 'data', 'config.cfg')
if not os.path.exists(cfg) or not os.path.exists(gcfg):
    sys.exit(0)
vals = dict(l.strip().split('=', 1) for l in open(cfg) if '=' in l and not l.startswith('#'))
w, h = vals.get('render_w'), vals.get('render_h')
if not (w and h):
    sys.exit(0)
data = open(gcfg, 'rb').read()
data = re.sub(rb'r_width="\d+"', b'r_width="%s"' % w.encode(), data)
data = re.sub(rb'r_height="\d+"', b'r_height="%s"' % h.encode(), data)
open(gcfg, 'wb').write(data)
print(f'apply_render_scale: game renders at {w}x{h} (output {vals.get("output_w")}x{vals.get("output_h")}, upscaler {vals.get("upscaler")})')
