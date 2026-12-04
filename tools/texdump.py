#!/usr/bin/env python3
"""Extract 2D textures (level 0) into a texture library, from hta-vk command streams
or from the game's own DDS / TGA files.

    .venv/bin/python tools/texdump.py [-o out/texrep] [stream ...]
    .venv/bin/python tools/texdump.py [-o out/texrep] --files [game/data]

Both modes merge into the same manifest: each refreshes its own columns and keeps
what the other one wrote, and the lines the host appended (HTA_VK_TEXDUMP). The file mode also appends to exclude.txt (interface,
cursors, normal maps, effects, text) for textures that have no HD image yet.

Writes <out>/src/<hash>.png (RGBA) and <out>/manifest.tsv (atest/blend: draws
that had the texture on stage 0 with alpha test only / with alpha blending, used
by texupscale.sh to tell cut-outs from soft or non-opacity alpha). The output is game
data: it stays under out/ and never goes into git.

The hash is shared with the host (docs/FX_PLAN.md, FX3a) and must not change:
FNV-1a 64 over format, w, h (u32 LE), then level 0 packed tightly (no pitch
padding; block formats: ceil(w/4) blocks per row, ceil(h/4) rows).
"""
import argparse
import csv
import multiprocessing
import os
import re
import struct
import sys

import numpy as np
from PIL import Image

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
STREAMS = ['game/hta_stream.bin', 'out/pan_stream/hta_stream.bin', 'out/drive_stream/hta_stream.bin',
           'out/start_stream/hta_stream.bin', 'out/menu_stream/hta_stream.bin']
MIN_SIZE = 64  # skip textures smaller than this in both dimensions
COLUMNS = ['hash', 'w', 'h', 'format', 'format_name', 'alpha', 'count', 'streams', 'atest', 'blend', 'files']

def fourcc(s):
    return struct.unpack('<I', s.encode())[0]


BLOCK = {fourcc('DXT1'): 8, fourcc('DXT2'): 16, fourcc('DXT3'): 16, fourcc('DXT4'): 16, fourcc('DXT5'): 16}
PLAIN = {21: 4, 22: 4, 23: 2, 24: 2, 25: 2, 26: 2, 28: 1, 50: 1, 51: 2}  # D3DFMT -> bytes per texel
NAMES = {21: 'A8R8G8B8', 22: 'X8R8G8B8', 23: 'R5G6B5', 24: 'X1R5G5B5', 25: 'A1R5G5B5', 26: 'A4R4G4B4',
         28: 'A8', 50: 'L8', 51: 'A8L8', **{f: struct.pack('<I', f).decode() for f in BLOCK}}


def stream_ops():
    """ST_* numbers from the header, so a renumbered stream.h cannot silently break us."""
    ops, last = {}, 0
    for line in open(os.path.join(ROOT, 'vk/host/stream.h')):
        s = line.strip()
        if not s.startswith('ST_') or ',' not in s:
            continue
        name = s.split(',')[0]
        if '=' in name:
            name, v = (x.strip() for x in name.split('='))
            last = int(v)
        else:
            last += 1
        ops[name] = last
    return ops


def fnv1a64(data):
    h = 0xcbf29ce484222325
    for b in data:
        h = ((h ^ b) * 0x100000001b3) & 0xffffffffffffffff
    return h


def pack_level0(fmt, w, h, pitch, data):
    """Level 0 rows without pitch padding, or None if the record is too short."""
    if fmt in BLOCK:
        row, rows = (w + 3) // 4 * BLOCK[fmt], (h + 3) // 4
    else:
        row, rows = w * PLAIN[fmt], h
    if pitch < row or len(data) < pitch * (rows - 1) + row:
        return None
    if pitch == row:
        return bytes(data[:row * rows])
    return b''.join(bytes(data[y * pitch:y * pitch + row]) for y in range(rows))


def unpack565(c):
    r, g, b = (c >> 11) & 31, (c >> 5) & 63, c & 31
    return np.stack([(r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2)], -1)


def decode_blocks(fmt, w, h, data):
    bw, bh, bs = (w + 3) // 4, (h + 3) // 4, BLOCK[fmt]
    n = bw * bh
    blk = np.frombuffer(data, np.uint8).reshape(n, bs)
    col = blk[:, bs - 8:]
    c = col[:, :4].copy().view('<u2').astype(np.int32)  # (n, 2)
    p0, p1 = unpack565(c[:, 0]), unpack565(c[:, 1])
    pal = np.zeros((n, 4, 4), np.int32)
    pal[..., 3] = 255
    pal[:, 0, :3], pal[:, 1, :3] = p0, p1
    pal[:, 2, :3] = (2 * p0 + p1) // 3
    pal[:, 3, :3] = (p0 + 2 * p1) // 3
    if fmt == fourcc('DXT1'):
        three = c[:, 0] <= c[:, 1]
        pal[three, 2, :3] = (p0[three] + p1[three]) // 2
        pal[three, 3] = 0
    bits = col[:, 4:].copy().view('<u4')[:, 0]
    idx = (bits[:, None] >> (2 * np.arange(16, dtype=np.uint32))) & 3
    px = pal[np.arange(n)[:, None], idx]  # (n, 16, 4)

    if fmt in (fourcc('DXT2'), fourcc('DXT3')):
        a = blk[:, :8]
        px[..., 3] = np.stack([a & 15, a >> 4], -1).reshape(n, 16).astype(np.int32) * 17
    elif fmt in (fourcc('DXT4'), fourcc('DXT5')):
        a0, a1 = blk[:, 0].astype(np.int32), blk[:, 1].astype(np.int32)
        ap = np.zeros((n, 8), np.int32)
        ap[:, 0], ap[:, 1] = a0, a1
        eight = a0 > a1
        for i in range(1, 7):
            ap[:, i + 1] = np.where(eight, ((7 - i) * a0 + i * a1) // 7, ap[:, i + 1])
        for i in range(1, 5):
            ap[:, i + 1] = np.where(eight, ap[:, i + 1], ((5 - i) * a0 + i * a1) // 5)
        ap[:, 6] = np.where(eight, ap[:, 6], 0)
        ap[:, 7] = np.where(eight, ap[:, 7], 255)
        abits = np.zeros(n, np.uint64)
        for i in range(6):
            abits |= blk[:, 2 + i].astype(np.uint64) << np.uint64(8 * i)
        aidx = (abits[:, None] >> (3 * np.arange(16, dtype=np.uint64))) & np.uint64(7)
        px[..., 3] = ap[np.arange(n)[:, None], aidx.astype(np.intp)]

    img = px.astype(np.uint8).reshape(bh, bw, 4, 4, 4).transpose(0, 2, 1, 3, 4).reshape(bh * 4, bw * 4, 4)
    return img[:h, :w]


def decode(fmt, w, h, data):
    """Tightly packed level 0 -> (h, w, 4) RGBA8, channel mapping as in the host's tex_format()."""
    if fmt in BLOCK:
        return decode_blocks(fmt, w, h, data)
    out = np.full((h, w, 4), 255, np.uint8)
    if fmt in (21, 22):
        a = np.frombuffer(data, np.uint8).reshape(h, w, 4)
        out[..., :3] = a[..., 2::-1]
        if fmt == 21:
            out[..., 3] = a[..., 3]
    elif PLAIN[fmt] == 2 and fmt != 51:
        v = np.frombuffer(data, '<u2').reshape(h, w).astype(np.uint32)
        if fmt == 23:
            out[..., :3] = unpack565(v)
        elif fmt in (24, 25):
            for i, s in enumerate((10, 5, 0)):
                c = (v >> s) & 31
                out[..., i] = (c << 3) | (c >> 2)
            if fmt == 25:
                out[..., 3] = (v >> 15) * 255
        else:  # A4R4G4B4
            for i, s in enumerate((8, 4, 0, 12)):
                out[..., i] = ((v >> s) & 15) * 17
    elif fmt == 28:
        out[..., :3] = 0
        out[..., 3] = np.frombuffer(data, np.uint8).reshape(h, w)
    elif fmt == 50:
        out[..., :3] = np.frombuffer(data, np.uint8).reshape(h, w, 1)
    else:  # A8L8
        a = np.frombuffer(data, np.uint8).reshape(h, w, 2)
        out[..., :3] = a[..., :1]
        out[..., 3] = a[..., 1]
    return out


def records(path):
    with open(path, 'rb') as f:
        magic, ver = struct.unpack('<II', f.read(8))
        if magic != 0x4b565448 or ver != 1:
            sys.exit(f'{path}: not an hta-vk stream (version 1)')
        while True:
            hdr = f.read(8)
            if len(hdr) < 8:
                return
            op, n = struct.unpack('<II', hdr)
            payload = f.read(n)
            if len(payload) < n:
                return  # truncated recording
            yield op, memoryview(payload)


def file_level0(path):
    """(format, w, h, packed level 0) as the game hands the file to Direct3D, or a reason to skip.
    Checked against the recordings: DDS data goes through unchanged; 24-bit sources (DDS or TGA)
    become X8R8G8B8 with a zero X byte (D3DX conversion), 32-bit TGA becomes A8R8G8B8."""
    with open(path, 'rb') as f:
        d = f.read()
    if d[:4] == b'DDS ':  # also many files named .tga
        h, w = struct.unpack_from('<II', d, 12)
        flags, cc, bits, rmask, _g, _b, amask = struct.unpack_from('<I4s5I', d, 80)
        if struct.unpack_from('<I', d, 112)[0] & 0x200200:  # cube or volume
            return 'cube/volume'
        if flags & 4:
            fmt = struct.unpack('<I', cc)[0]
            if fmt not in BLOCK:
                return 'unknown format'
        elif bits == 32 and rmask == 0xff0000:
            fmt = 21 if amask else 22
        elif bits == 24 and rmask == 0xff0000:
            fmt = 22
        elif bits == 16 and rmask in (0xf00, 0xf800, 0x7c00):
            fmt = {0xf00: 26, 0xf800: 23, 0x7c00: 25 if amask else 24}[rmask]
        else:
            return 'unknown format'
        if fmt in BLOCK:
            n = (w + 3) // 4 * ((h + 3) // 4) * BLOCK[fmt]
        else:
            n = w * h * (bits // 8)
        data = d[128:128 + n]
        if len(data) < n:
            return 'truncated'
        if bits == 24 and not flags & 4:
            data = to_bgrx(np.frombuffer(data, np.uint8).reshape(h, w, 3))
    else:
        try:
            im = Image.open(path)
            im.load()
        except Exception:  # PIL raises many types for damaged files
            return 'unreadable'
        w, h = im.size
        if im.mode == 'RGB':
            fmt, data = 22, to_bgrx(np.asarray(im)[..., ::-1])
        elif im.mode == 'RGBA':
            fmt, data = 21, np.asarray(im)[..., [2, 1, 0, 3]].tobytes()
        else:
            return 'unknown format'
    if max(w, h) < MIN_SIZE:
        return 'small'
    return fmt, w, h, data


def to_bgrx(bgr):
    out = np.zeros(bgr.shape[:2] + (4,), np.uint8)
    out[..., :3] = bgr
    return out.tobytes()


def is_normal_map(img):
    """Unit vectors pointing mostly out of the surface, with no mean tilt."""
    rgb = img[..., :3].astype(np.float32)
    v = rgb / 127.5 - 1
    unit = (np.abs(np.sqrt((v * v).sum(-1)) - 1) < 0.15) & (v[..., 2] > 0.3)
    return bool(unit.mean() > 0.5 and (np.abs(rgb[..., :2].mean((0, 1)) - 128) < 20).all())


# Paths (relative to game/data, lower case) whose textures keep the original.
EXCLUDE_PATHS = [
    (r'^if/', 'interface (HUD, fonts, icons, menu frames, maps)'),
    (r'^cursors/', 'cursor'),
    (r'^profiles/', 'profile picture'),
    (r'^fx/(?!wood/|rock/|decals/|protectors/)', 'soft effect (particles, flare, smoke)'),
    (r'^weathertexs/(skythunder|lightning|rain|snow)', 'weather effect'),
    (r'^textures/', 'shader data (waves, noise, film grain, rain)'),
    (r'(^|/)(prefab)?grid\.dds$|(^|/)mask\.dds$', 'editor / data texture'),
    (r'^maps/', 'level minimap / light map'),
    (r'light_?map', 'light map'),
    (r'(bump\d*|wheel\d+b)\.(dds|tga)$', 'bump / normal map'),
    (r'^models/logos/|logotip', 'faction logo with lettering'),
    (r'/(nadtrassnik_detail|tribuna|book(_n)?|tobacco|rr_sign|roket[^/]*|later|key2?|mol|cd1|fot|fence_vova|'
     r'metal_elements_barre[^/]*)\.(dds|tga)$', 'text on texture'),
    (r'/(lokatr|map|proba|snap)\.(dds|tga)$', 'editor / data texture'),
    (r'stars', 'star field (upscaling would remove the stars)'),
]


def exclude_reason(files, img):
    low = [f.lower() for f in files]
    for pattern, reason in EXCLUDE_PATHS:
        if any(re.search(pattern, f) for f in low):
            return reason
    if is_normal_map(img):
        return 'normal map'
    if max(img.shape[:2]) >= 2048:
        return 'already 2048 px or larger'
    return None


def file_one(job):
    path, src = job
    got = file_level0(path)
    if isinstance(got, str):
        return path, got
    fmt, w, h, data = got
    digest = f'{fnv1a64(struct.pack("<III", fmt, w, h) + data):016x}'
    png = os.path.join(src, digest + '.png')
    if os.path.exists(png):
        img = np.asarray(Image.open(png).convert('RGBA'))
    else:
        img = decode(fmt, w, h, data)
        tmp = f'{png}.{os.getpid()}.tmp'  # two files may hold the same texture
        Image.fromarray(img, 'RGBA').save(tmp, 'PNG')
        os.replace(tmp, png)
    return path, (digest, w, h, fmt, int(img[..., 3].min() < 255))


def load_manifest(path):
    found = {}
    if os.path.exists(path):
        for r in csv.DictReader(open(path), delimiter='\t'):
            found[r['hash']] = {'w': int(r['w']), 'h': int(r['h']), 'fmt': int(r['format']), 'alpha': int(r['alpha']),
                                'count': int(r['count']), 'streams': [x for x in r['streams'].split(',') if x],
                                'atest': int(r['atest']), 'blend': int(r['blend']),
                                'files': [x for x in (r.get('files') or '').split(';') if x]}
    return found


def save_manifest(path, found):
    with open(path + '.tmp', 'w') as f:
        f.write('\t'.join(COLUMNS) + '\n')
        for digest, e in sorted(found.items()):
            if not e['count'] and not e['files']:
                continue
            f.write(f"{digest}\t{e['w']}\t{e['h']}\t{e['fmt']}\t{NAMES.get(e['fmt'], e['fmt'])}\t{e['alpha']}\t{e['count']}\t"
                    f"{','.join(e['streams'])}\t{e['atest']}\t{e['blend']}\t{';'.join(e['files'])}\n")
    os.replace(path + '.tmp', path)


def scan_files(root, out, src, found):
    paths = sorted(os.path.join(d, f) for d, _, fs in os.walk(root) for f in fs if f.lower().endswith(('.dds', '.tga')))
    for e in found.values():
        e['files'] = []
    skipped, npot = {}, 0
    with multiprocessing.Pool() as pool:
        for path, got in pool.imap(file_one, [(p, src) for p in paths], chunksize=4):
            if isinstance(got, str):
                skipped[got] = skipped.get(got, 0) + 1
                continue
            digest, w, h, fmt, alpha = got
            npot += bool(w & (w - 1) or h & (h - 1))
            e = found.setdefault(digest, {'w': w, 'h': h, 'fmt': fmt, 'alpha': alpha, 'count': 0, 'streams': [],
                                          'atest': 0, 'blend': 0, 'files': []})
            e['files'].append(os.path.relpath(path, root).replace(os.sep, '/'))

    exclude = os.path.join(out, 'exclude.txt')
    listed = set()
    if os.path.exists(exclude):
        listed = {line.split('#')[0].strip() for line in open(exclude)}
    added = {}
    with open(exclude, 'a') as f:
        for digest, e in sorted(found.items()):
            if not e['files'] or digest in listed or os.path.exists(os.path.join(out, 'hd', digest + '.png')):
                continue
            reason = exclude_reason(e['files'], np.asarray(Image.open(os.path.join(src, digest + '.png'))))
            if reason:
                f.write(f"{digest} # {reason}: {e['files'][0]}\n")
                added[reason] = added.get(reason, 0) + 1

    in_files = [e for e in found.values() if e['files']]
    in_streams = [e for e in found.values() if e['count']]
    hit = sum(bool(e['files']) for e in in_streams)
    print(f'{len(paths)} files -> {len(in_files)} textures; skipped {skipped}; {npot} with non-power-of-two size')
    if in_streams:
        print(f'hash check: {hit} of {len(in_streams)} textures seen in recordings come from a file '
              f'({100 * hit / len(in_streams):.1f} %)')
    print(f'exclude.txt: added {sum(added.values())} {added}')


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('streams', nargs='*', help='default: the recordings listed in docs/FX_PLAN.md')
    ap.add_argument('-o', '--out', default=os.path.join(ROOT, 'out/texrep'))
    ap.add_argument('--files', nargs='?', const=os.path.join(ROOT, 'game/data'), metavar='DIR',
                    help='scan DDS / TGA files (default game/data) instead of recordings')
    args = ap.parse_args()

    src = os.path.join(args.out, 'src')
    os.makedirs(src, exist_ok=True)
    manifest = os.path.join(args.out, 'manifest.tsv')
    found = load_manifest(manifest)  # hash -> manifest entry
    if args.files:
        scan_files(args.files, args.out, src, found)
        save_manifest(manifest, found)
        return
    ops = stream_ops()
    for e in found.values():
        if 'host' in e['streams']:  # dumped by the host (HTA_VK_TEXDUMP): keep, recordings add to it
            e.update(count=1, streams=['host'])
        else:
            e.update(count=0, streams=[], atest=0, blend=0)
    seen = {}  # (fmt, w, h, packed bytes) digest cache: the FNV loop in Python is slow
    for path in args.streams or [os.path.join(ROOT, s) for s in STREAMS]:
        if not os.path.exists(path):
            print(f'{path}: missing, skipped', file=sys.stderr)
            continue
        name = os.path.relpath(os.path.abspath(path), ROOT)
        tex, before = {}, len(found)  # object id -> format of a wanted 2D texture
        digest_of, rs, stage0 = {}, {}, 0
        for op, p in records(path):
            if op == ops['ST_RS']:
                state, value = struct.unpack_from('<II', p)
                rs[state] = value
            elif op == ops['ST_SET_TEXTURE']:
                stage, tid = struct.unpack_from('<II', p)
                if stage == 0:
                    stage0 = tid
            elif op in (ops['ST_DRAW'], ops['ST_DRAW_INDEXED']):
                e = found.get(digest_of.get(stage0))
                if e:
                    if rs.get(27):  # D3DRS_ALPHABLENDENABLE
                        e['blend'] += 1
                    elif rs.get(15):  # D3DRS_ALPHATESTENABLE
                        e['atest'] += 1
            elif op == ops['ST_DEF_TEX']:
                tid, kind, fmt, w, h, _levels, usage, _pool = struct.unpack_from('<8I', p)
                tex.pop(tid, None)
                digest_of.pop(tid, None)
                # usage 1 = render target, 2 = depth/stencil
                if kind == 0 and not usage & 3 and (fmt in BLOCK or fmt in PLAIN) and max(w, h) >= MIN_SIZE:
                    tex[tid] = fmt
            elif op == ops['ST_DESTROY']:
                tid, kind = struct.unpack_from('<II', p)
                if kind == 3:
                    tex.pop(tid, None)
                    digest_of.pop(tid, None)
            elif op == ops['ST_TEX_LEVEL']:
                tid, face, level, w, h, pitch = struct.unpack_from('<6I', p)
                if face or level or not pitch or tid not in tex:
                    continue
                fmt = tex[tid]
                packed = pack_level0(fmt, w, h, pitch, p[24:])
                if packed is None:
                    print(f'{name}: short level 0 for {tid:08x}, skipped', file=sys.stderr)
                    continue
                blob = struct.pack('<III', fmt, w, h) + packed
                digest = seen.get(blob)
                if digest is None:
                    digest = seen[blob] = f'{fnv1a64(blob):016x}'
                e = found.get(digest)
                if e is None:
                    img = decode(fmt, w, h, packed)
                    Image.fromarray(img, 'RGBA').save(os.path.join(src, digest + '.png'))
                    e = found[digest] = {'w': w, 'h': h, 'fmt': fmt, 'alpha': int(img[..., 3].min() < 255),
                                         'count': 0, 'streams': [], 'atest': 0, 'blend': 0, 'files': []}
                digest_of[tid] = digest
                e['count'] += 1
                if name not in e['streams']:
                    e['streams'].append(name)
        print(f'{name}: {len(found) - before} new textures, {len(found)} total', flush=True)

    save_manifest(manifest, found)


if __name__ == '__main__':
    main()
