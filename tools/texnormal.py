#!/usr/bin/env python3
"""Tangent-space normal maps from the HD texture library (docs/LOOK_PLAN.md, L1).

For every out/texrep/hd/<hash>.png this writes <hash>_n.png next to it (RGBA8, A = 255, at most
512 px): a height field from the luminance with the low frequencies removed (so lighting and colour
gradients do not become slopes), Sobel gradients, a per-class strength.  The host (hdtex.c) loads
the _n file with the colour texture.  Skipped: hashes in exclude.txt, interface / effects /
sky / faces / logos (by the file names in manifest.tsv), textures that are almost flat, textures
that are already normal maps.  Needs numpy and PIL only.

usage: tools/texnormal.py [--force] [--size 512] [hash ...]"""
import os, sys, numpy as np
from PIL import Image

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
REP = os.path.join(ROOT, "out", "texrep")
HD = os.path.join(REP, "hd")
SKIP_DIRS = ("if/", "fx/", "weathertexs", "masks", "logos", "clans", "sky", "cloud", "lens", "glow", "flare", "particle")
# (prefix, strength): the first match wins
CLASSES = (("tiles/", 0.7), ("models/textures/", 0.9), ("textures/", 0.8), ("models/objects", 0.9),
           ("models/vehicles", 0.8), ("models/guns", 0.6))
# by words in the file name: hard, coarse materials get more relief, fine loose ones (sand, dust, grass) less
HARD = ("brick", "stone", "rock", "cliff", "wall", "wood", "plank", "board", "concrete", "beton", "metal", "iron", "rust", "kirpich", "stena")
SOFT = ("sand", "dust", "dirt", "soil", "ground", "grass", "gravel", "desert", "field", "pesok", "zemlya", "trava")


def read_list(path):
    s = set()
    if os.path.exists(path):
        for ln in open(path):
            t = ln.split("#")[0].split()
            if t:
                s.add(t[0])
    return s


def read_manifest():
    m = {}
    p = os.path.join(REP, "manifest.tsv")
    if os.path.exists(p):
        for i, ln in enumerate(open(p)):
            f = ln.rstrip("\n").split("\t")
            if i and len(f) >= 11:
                m[f[0]] = (f[10].lower(), int(f[8] or 0), int(f[9] or 0))
    return m


def blur(a, sigma):
    """gaussian blur with wrap-around (the textures tile), by FFT"""
    h, w = a.shape
    fy = np.fft.fftfreq(h)[:, None]
    fx = np.fft.fftfreq(w)[None, :]
    g = np.exp(-2 * (np.pi * sigma) ** 2 * (fx * fx + fy * fy))
    return np.fft.ifft2(np.fft.fft2(a) * g).real


def make(path, size):
    im = Image.open(path).convert("RGBA")
    w, h = im.size
    k = min(1.0, size / max(w, h))
    if k < 1:
        im = im.resize((max(8, round(w * k)), max(8, round(h * k))), Image.LANCZOS)
    a = np.asarray(im, dtype=np.float32) / 255.0
    rgb = a[..., :3]
    mean = rgb.reshape(-1, 3).mean(0)
    if abs(mean[0] - 0.5) < 0.08 and abs(mean[1] - 0.5) < 0.08 and mean[2] > 0.8:
        return None, "already a normal map"
    lum = rgb @ np.array([0.299, 0.587, 0.114], np.float32)
    hh, ww = lum.shape
    hgt = lum - blur(lum, max(hh, ww) / 14.0)
    hgt = hgt + 0.5 * (blur(hgt, 1.0) - hgt) * 0 # (no extra smoothing: the PNGs are upscaled already)
    sd = float(hgt.std())
    if sd < 0.012:
        return None, "flat"
    hgt = hgt / max(sd, 0.03)
    hgt = np.clip(hgt, -3, 3)
    # two scales, the coarse one dominates: large soft relief instead of fine grain ("orange peel")
    sc = max(hh, ww) / 512.0
    coarse = blur(hgt, 3.0 * sc)
    fine = blur(hgt, 1.2 * sc) - coarse
    hgt = coarse + 0.25 * fine
    hgt = hgt / max(float(hgt.std()), 1e-3)
    p = np.pad(hgt, 1, mode="wrap")
    gx = (p[:-2, 2:] + 2 * p[1:-1, 2:] + p[2:, 2:] - p[:-2, :-2] - 2 * p[1:-1, :-2] - p[2:, :-2]) / 8.0
    gy = (p[2:, :-2] + 2 * p[2:, 1:-1] + p[2:, 2:] - p[:-2, :-2] - 2 * p[:-2, 1:-1] - p[:-2, 2:]) / 8.0
    return (gx, gy), None


def main():
    args = sys.argv[1:]
    force = "--force" in args
    size = 512
    if "--size" in args:
        i = args.index("--size")
        size = int(args[i + 1])
        del args[i:i + 2]
    args = [a for a in args if not a.startswith("--")]
    excl = read_list(os.path.join(REP, "exclude.txt"))
    man = read_manifest()
    files = sorted(f for f in os.listdir(HD) if f.endswith(".png") and not f.endswith("_n.png"))
    if args:
        files = [f for f in files if f[:-4] in args]
    n_ok = n_skip = 0
    why = {}
    for f in files:
        hsh = f[:-4]
        out = os.path.join(HD, hsh + "_n.png")
        src = os.path.join(HD, f)
        if not force and os.path.exists(out) and os.path.getmtime(out) >= os.path.getmtime(src):
            n_ok += 1
            continue
        name, atest, blend = man.get(hsh, ("", 0, 0))
        reason = None
        strength = 0.8
        if hsh in excl: reason = "excluded"
        elif any(d in name for d in SKIP_DIRS): reason = "interface/effect"
        elif atest > 0: reason = "cut-out"
        elif blend > 0: reason = "blended"
        else:
            for pre, s in CLASSES:
                if pre in name:
                    strength = s
                    break
            if any(w in name for w in HARD): strength *= 1.5
            elif any(w in name for w in SOFT): strength *= 0.55
        if not reason:
            g, reason = make(src, size)
        if reason:
            why[reason] = why.get(reason, 0) + 1
            n_skip += 1
            if os.path.exists(out): os.remove(out)
            continue
        gx, gy = g
        k = 0.5 * strength # slope per unit of normalised height gradient
        nx, ny, nz = -gx * k, -gy * k, np.ones_like(gx)
        l = np.sqrt(nx * nx + ny * ny + nz * nz)
        enc = np.stack([nx / l, ny / l, nz / l], -1) * 0.5 + 0.5
        out_a = np.dstack([np.clip(enc * 255 + 0.5, 0, 255).astype(np.uint8), np.full(gx.shape, 255, np.uint8)])
        Image.fromarray(out_a, "RGBA").save(out, optimize=False)
        n_ok += 1
    print("normal maps: %d written/kept, %d skipped %s" % (n_ok, n_skip, why))


main()
