#!/bin/bash
# HD textures (docs/FX_PLAN.md, FX3a): upscale the library made by tools/texdump.py with Real-ESRGAN.
#
#   tools/texupscale.sh                 every texture in manifest.tsv that is not excluded
#                                       and has no HD image yet (FORCE=1: all of them again)
#   tools/texupscale.sh <hash>...       these, whether or not they exist (try one first)
#
# Works in batches of BATCH textures, so it can be stopped and started again, and stops
# before the free space drops under MINFREE_GB.
#
# out/texrep/src/<hash>.png -> out/texrep/hd/<hash>.png (RGBA), plus out/texrep/compare.png.
# RGB goes through realesrgan-x4plus, alpha is scaled separately with Lanczos (cut-outs are
# re-sharpened around the game's alpha reference), the result is min(x4, 2048 px).
# out/texrep/exclude.txt: "<hash> # reason" lines, those keep the original texture.
# BLEND=0..1 (default below): share of ESRGAN in the colour, the rest is the Lanczos-scaled original.
# COLORFIX: blur radius (original texels) of the correction that puts the original's low
# frequencies - the palette - back into the result; 0 turns it off.
# KEEPX4=1 caches the raw x4 images in out/texrep/work/x4, so another BLEND needs no GPU
# time (about as large as the result, hence off by default).
# The textures are game data: they stay under out/ and never go into git.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
export TEXREP=${TEXREP:-$ROOT/out/texrep}
export BLEND=${BLEND:-0.7} COLORFIX=${COLORFIX:-3} KEEPX4=${KEEPX4:-0} FORCE=${FORCE:-0}
BATCH=${BATCH:-100} MINFREE_GB=${MINFREE_GB:-10}
ESR=$ROOT/ext/realesrgan
PY=$ROOT/.venv/bin/python

[ -x "$ESR/realesrgan-ncnn-vulkan" ] || { echo "missing $ESR/realesrgan-ncnn-vulkan (xinntao/Real-ESRGAN releases)" >&2; exit 1; }
[ -f "$TEXREP/manifest.tsv" ] || { echo "missing $TEXREP/manifest.tsv (run tools/texdump.py first)" >&2; exit 1; }
mkdir -p "$TEXREP/work/x4" "$TEXREP/hd"
exec 9>"$TEXREP/work/lock"
flock -n 9 || { echo "another texupscale.sh is running" >&2; exit 1; }

stage() { "$PY" - "$@" <<'EOF'
import csv, multiprocessing, os, random, sys
import numpy as np
from PIL import Image, ImageDraw

T = os.environ['TEXREP']
BLEND, COLORFIX = float(os.environ['BLEND']), float(os.environ['COLORFIX'])
PAD = 16  # wrap-around border, so that tiling textures stay seamless
MAX = 2048
ALPHA_REF = 105  # the game's cut-out reference value (RT_ALPHA_REF in the host)

mode, only = sys.argv[1], set(sys.argv[2:])
rows = {r['hash']: r for r in csv.DictReader(open(f'{T}/manifest.tsv'), delimiter='\t')}
excluded = set()
if os.path.exists(f'{T}/exclude.txt'):
    excluded = {l.split('#')[0].strip() for l in open(f'{T}/exclude.txt')} - {''}
unknown = only - rows.keys()
if unknown:
    sys.exit(f'not in manifest.tsv: {" ".join(sorted(unknown))}')
FORCE, KEEPX4 = os.environ['FORCE'] != '0', os.environ['KEEPX4'] != '0'
todo = [h for h in rows if (not only or h in only) and h not in excluded]


def load(h):
    return np.asarray(Image.open(f'{T}/src/{h}.png').convert('RGBA'))


def size_of(w, h):
    k = min(4.0, MAX / max(w, h))
    return max(1, round(w * k)), max(1, round(h * k))


def scale(a, size, filt=Image.LANCZOS):
    """Resize one plane or an RGB image. Never RGBA: PIL would premultiply, and here alpha is
    often not opacity (gloss masks), so the colour under alpha 0 matters."""
    return np.asarray(Image.fromarray(a).resize(size, filt))


def wrap_scale(a, size, filt=Image.LANCZOS):
    """scale() that treats the image as tiling (no edge clamping)."""
    h, w = a.shape[:2]
    p = 4
    big = np.pad(a, ((p, p), (p, p)) + ((0, 0),) * (a.ndim - 2), mode='wrap')
    kx, ky = size[0] / w, size[1] / h
    out = scale(big, (round((w + 2 * p) * kx), round((h + 2 * p) * ky)), filt)
    x, y = round(p * kx), round(p * ky)
    return out[y:y + size[1], x:x + size[0]]


def blur(a, sigma):
    """Gaussian blur of an (h, w, 3) float image, wrapping around."""
    r = max(1, int(3 * sigma))
    k = np.exp(-0.5 * (np.arange(-r, r + 1) / sigma) ** 2)
    k /= k.sum()
    for axis in (0, 1):
        a = sum(w * np.roll(a, i, axis) for i, w in zip(range(-r, r + 1), k.astype(np.float32)))
    return a


def is_cutout(r, alpha):
    """Drawn with the alpha test and alpha close to two-valued: foliage, fences, grilles.
    Soft road edges (blended only) and gloss masks (mostly mid values) are not.
    Textures no recording has drawn must be two-valued more clearly."""
    mid = ((alpha > 16) & (alpha < 240)).mean()
    if int(r['count']):
        return int(r['atest']) > 0 and mid < 0.3 and (alpha <= ALPHA_REF).mean() > 0.001
    return mid < 0.12 and (alpha <= ALPHA_REF).mean() > 0.01 and (alpha >= 240).mean() > 0.05


def finish(h):
    """Colour and alpha of one texture; returns (mean colour shift, is a cut-out)."""
    src = load(h)
    sh, sw = src.shape[:2]
    size = size_of(sw, sh)
    rgb = src[..., :3]
    cached = f'{T}/work/x4/{h}.png'
    if os.path.exists(cached):
        x4 = Image.open(cached).convert('RGB')
    else:  # fresh from the GPU: cut the wrap-around border off
        x4 = Image.open(f'{T}/work/out/{h}.png').convert('RGB')
        x4 = x4.crop((PAD * 4, PAD * 4, x4.width - PAD * 4, x4.height - PAD * 4))
        if KEEPX4:
            x4.save(cached)
    x4 = np.asarray(x4)
    hd = (x4 if (x4.shape[1], x4.shape[0]) == size else wrap_scale(x4, size)).astype(np.float32)
    if BLEND < 1:
        hd = BLEND * hd + (1 - BLEND) * wrap_scale(rgb, size)
    if COLORFIX:  # ESRGAN cools and flattens the colours a little: give the large scales back
        down = wrap_scale(np.clip(hd + 0.5, 0, 255).astype(np.uint8), (sw, sh), Image.BOX)
        diff = blur(rgb.astype(np.float32) - down, COLORFIX)
        low = [np.asarray(Image.fromarray(np.pad(diff[..., c], 4, mode='wrap'), 'F')
                          .resize(((sw + 8) * size[0] // sw, (sh + 8) * size[1] // sh), Image.BICUBIC))
               for c in range(3)]
        x, y = 4 * size[0] // sw, 4 * size[1] // sh
        hd = hd + np.stack(low, -1)[y:y + size[1], x:x + size[0]]
    out = np.full((size[1], size[0], 4), 255, np.uint8)
    out[..., :3] = np.clip(hd + 0.5, 0, 255)
    shift = out[..., :3].mean((0, 1)) - rgb.mean((0, 1))
    cut = False
    a = src[..., 3]
    if a.min() < 255:
        big = wrap_scale(a, size)
        if is_cutout(rows[h], a):
            # steepen around the reference value: the outline stays where the original had it
            big = np.clip((big.astype(np.float32) - ALPHA_REF) * (size[0] / sw) + ALPHA_REF + 0.5, 0, 255)
            cut = True
        out[..., 3] = big
    Image.fromarray(out, 'RGBA').save(f'{T}/hd/{h}.png.tmp', 'PNG')
    os.replace(f'{T}/hd/{h}.png.tmp', f'{T}/hd/{h}.png')
    return shift, cut


if mode == 'list':
    print('\n'.join(h for h in todo if only or FORCE or not os.path.exists(f'{T}/hd/{h}.png')))

elif mode == 'prepare':
    for h in todo:
        if not os.path.exists(f'{T}/work/x4/{h}.png'):
            rgb = load(h)[..., :3]
            Image.fromarray(np.pad(rgb, ((PAD, PAD), (PAD, PAD), (0, 0)), mode='wrap')).save(f'{T}/work/in/{h}.png')

elif mode == 'finish':
    with multiprocessing.get_context('fork').Pool(min(8, os.cpu_count())) as pool:
        done = pool.map(finish, todo, chunksize=1)
    s = np.abs(np.array([d[0] for d in done]))
    print(f'{len(todo)} written (BLEND={BLEND} COLORFIX={COLORFIX:g}), {sum(d[1] for d in done)} cut-outs; '
          f'mean colour shift per channel: avg {s.mean():.2f}, max {s.max():.2f} of 255')

elif mode == 'compare':
    done = sorted(only or (h for h in rows if h not in excluded and os.path.exists(f'{T}/hd/{h}.png')))
    pick = random.Random(1).sample(done, min(20, len(done)))
    C, cols = 384, 2  # per pair: 384 px crops at HD pixel scale
    sheet = Image.new('RGB', (cols * (2 * C + 16), -(-len(pick) // cols) * (C + 20)), (24, 24, 24))
    draw = ImageDraw.Draw(sheet)
    bg = (255, 0, 255, 255)
    for i, h in enumerate(pick):
        hd = Image.open(f'{T}/hd/{h}.png').convert('RGBA')
        src = load(h)
        old = Image.merge('RGBA', [Image.fromarray(src[..., c]).resize(hd.size, Image.BILINEAR) for c in range(4)])
        r = rows[h]
        cutout = is_cutout(r, src[..., 3])
        x, y = (i % cols) * (2 * C + 16), (i // cols) * (C + 20)
        w, hh = min(C, hd.width), min(C, hd.height)
        box = ((hd.width - w) // 2, (hd.height - hh) // 2)
        box += (box[0] + w, box[1] + hh)
        for j, im in enumerate((old, hd)):
            if cutout:  # as the alpha test shows it
                keep = im.getchannel('A').point(lambda v: 255 if v > ALPHA_REF else 0)
                im = Image.composite(im, Image.new('RGBA', im.size, bg), keep)
            sheet.paste(im.crop(box).convert('RGB'), (x + j * C, y + 20))
        draw.text((x + 2, y + 5), f"{h} {r['w']}x{r['h']} {r['format_name']} -> {hd.width}x{hd.height}"
                  f"{' cut-out' if cutout else ''}   |  left: original bilinear, right: HD", fill=(230, 230, 230))
    sheet.save(os.environ['COMPARE'])
    print(os.environ['COMPARE'])
EOF
}

start=$SECONDS
list=$(stage list "$@")
todo=()
[ -z "$list" ] || mapfile -t todo <<<"$list"
echo "${#todo[@]} textures to do"
gpu=0
for ((i = 0; i < ${#todo[@]}; i += BATCH)); do
    batch=("${todo[@]:i:BATCH}")
    free=$(df --output=avail -BG "$TEXREP" | tail -n 1 | tr -dc 0-9)
    [ "$free" -ge "$MINFREE_GB" ] || { echo "stopping: only $free GB free (MINFREE_GB=$MINFREE_GB)" >&2; exit 1; }
    rm -rf "$TEXREP/work/in" "$TEXREP/work/out"  # this script's own scratch folders
    mkdir "$TEXREP/work/in" "$TEXREP/work/out"
    stage prepare "${batch[@]}"
    if [ -n "$(ls -A "$TEXREP/work/in")" ]; then
        t=$SECONDS
        "$ESR/realesrgan-ncnn-vulkan" -i "$TEXREP/work/in" -o "$TEXREP/work/out" -m "$ESR/models" \
            -n realesrgan-x4plus -s 4 -f png >"$TEXREP/work/esrgan.log" 2>&1 \
            || { tail -n 20 "$TEXREP/work/esrgan.log" >&2; exit 1; }
        gpu=$((gpu + SECONDS - t))
        # it exits 0 even when single images fail
        for f in "$TEXREP/work/in/"*.png; do
            [ -f "$TEXREP/work/out/${f##*/}" ] || { echo "realesrgan produced no ${f##*/}, see $TEXREP/work/esrgan.log" >&2; exit 1; }
        done
    fi
    stage finish "${batch[@]}"
    echo "progress: $((i + ${#batch[@]})) / ${#todo[@]}, $((SECONDS - start)) s"
done
rm -rf "$TEXREP/work/in" "$TEXREP/work/out"
# a contact sheet of what this run made; an existing compare.png is left alone
if [ $# -eq 0 ] && [ ${#todo[@]} -gt 0 ]; then
    COMPARE=${COMPARE:-$TEXREP/compare.png}
    [ ! -e "$COMPARE" ] || COMPARE=$TEXREP/compare-$(date +%Y%m%d-%H%M%S).png
    COMPARE=$COMPARE stage compare "${todo[@]}"
fi
echo "total: $((SECONDS - start)) s (realesrgan $gpu s)"
