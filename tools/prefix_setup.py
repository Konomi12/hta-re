#!/usr/bin/env python3
"""Make sure the game prefix never grabs/locks the pointer.

In window-only Vulkan mode the D3D9 window is off-screen and input comes from the Vulkan window.
If Wine still grabs/locks the pointer for that window, Xwayland receives a pointer lock for a
window without a surface and crashes (taking every X11 app with it). Run before starting the game;
does nothing while wineserver is running (it would overwrite the registry on exit)."""
import os, subprocess, sys

reg = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'prefix', 'user.reg')
if not os.path.exists(reg) or subprocess.run(['pgrep', '-x', 'wineserver'], capture_output=True).returncode == 0:
    sys.exit(0)
s = open(reg, encoding='utf-8', errors='surrogateescape').read()
lines = s.split('\n')
changed = False
try:
    i = next(k for k, l in enumerate(lines) if l.startswith('[Software\\\\Wine\\\\X11 Driver]'))
    j = i + 1
    while j < len(lines) and lines[j] and not lines[j].startswith('['):
        j += 1
    sec = lines[i + 1:j]
    for key in ('"GrabFullscreen"="N"', '"GrabPointer"="N"'):
        if key not in sec:
            sec = [l for l in sec if not l.startswith(key.split('=')[0])] + [key]
            changed = True
    lines[i + 1:j] = sec
except StopIteration:
    lines += ['', '[Software\\\\Wine\\\\X11 Driver] 1788731408', '"GrabFullscreen"="N"', '"GrabPointer"="N"']
    changed = True
s = '\n'.join(lines)
if '"MouseWarpOverride"="disable"' not in s:
    s = s.rstrip('\n') + '\n\n[Software\\\\Wine\\\\DirectInput] 1788731408\n"MouseWarpOverride"="disable"\n'
    changed = True
if changed:
    open(reg, 'w', encoding='utf-8', errors='surrogateescape').write(s)
    print('prefix_setup: pointer grab disabled in', reg)
