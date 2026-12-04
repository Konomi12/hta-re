#!/usr/bin/env python3
"""Extract 2D textures (level 0) from hta-vk command streams into a texture library.

    .venv/bin/python tools/texdump.py [-o out/texrep] [stream ...]

Writes <out>/src/<hash>.png (RGBA) and <out>/manifest.tsv (atest/blend: draws
that had the texture on stage 0 with alpha test only / with alpha blending, used
by texupscale.sh to tell cut-outs from soft or non-opacity alpha). The output is game
data: it stays under out/ and never goes into git.

The hash is shared with the host (docs/FX_PLAN.md, FX3a) and must not change:
FNV-1a 64 over format, w, h (u32 LE), then level 0 packed tightly (no pitch
padding; block formats: ceil(w/4) blocks per row, ceil(h/4) rows).
"""
import argparse
import os
import struct
import sys

import numpy as np
from PIL import Image

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
STREAMS = ['game/hta_stream.bin', 'out/pan_stream/hta_stream.bin', 'out/drive_stream/hta_stream.bin',
           'out/start_stream/hta_stream.bin', 'out/menu_stream/hta_stream.bin']
MIN_SIZE = 64  # skip textures smaller than this in both dimensions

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


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('streams', nargs='*', help='default: the recordings listed in docs/FX_PLAN.md')
    ap.add_argument('-o', '--out', default=os.path.join(ROOT, 'out/texrep'))
    args = ap.parse_args()
    ops = stream_ops()

    src = os.path.join(args.out, 'src')
    os.makedirs(src, exist_ok=True)
    found = {}  # hash -> manifest entry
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
                                         'count': 0, 'streams': [], 'atest': 0, 'blend': 0}
                digest_of[tid] = digest
                e['count'] += 1
                if name not in e['streams']:
                    e['streams'].append(name)
        print(f'{name}: {len(found) - before} new textures, {len(found)} total', flush=True)

    with open(os.path.join(args.out, 'manifest.tsv'), 'w') as f:
        f.write('hash\tw\th\tformat\tformat_name\talpha\tcount\tstreams\tatest\tblend\n')
        for digest, e in sorted(found.items()):
            f.write(f"{digest}\t{e['w']}\t{e['h']}\t{e['fmt']}\t{NAMES[e['fmt']]}\t{e['alpha']}\t"
                    f"{e['count']}\t{','.join(e['streams'])}\t{e['atest']}\t{e['blend']}\n")


if __name__ == '__main__':
    main()
