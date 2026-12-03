#!/usr/bin/env python3
"""Summarize an hta-vk command stream (hta_stream.bin)."""
import collections, re, struct, sys
names = {}
for line in open(__file__.rsplit('/', 2)[0] + '/vk/host/stream.h'):
    m = re.match(r'\s*(ST_[A-Z_]+)\s*(=\s*(\d+))?,', line)
    if m:
        names[int(m.group(3)) if m.group(3) else max(names) + 1] = m.group(1)
d = open(sys.argv[1], 'rb').read()
magic, ver = struct.unpack_from('<II', d)
pos = 8
cnt = collections.Counter(); size = collections.Counter(); frames = []
draws_per_frame = collections.Counter(); cur = None; rts = collections.Counter(); rt = None; bb = None
while pos + 8 <= len(d):
    op, n = struct.unpack_from('<II', d, pos); pos += 8
    nm = names.get(op, str(op)); cnt[nm] += 1; size[nm] += n
    if nm == 'ST_FRAME': cur = struct.unpack_from('<I', d, pos)[0]; frames.append(cur)
    if nm == 'ST_BACKBUFFER': bb = struct.unpack_from('<4I', d, pos)
    if nm == 'ST_SET_RT':
        i, s = struct.unpack_from('<II', d, pos)
        if i == 0: rt = s
    if nm in ('ST_DRAW', 'ST_DRAW_INDEXED'):
        draws_per_frame[cur] += 1; rts['backbuffer' if bb and rt == bb[0] else hex(rt or 0)] += 1
    pos += n
print('frames', frames, 'backbuffer', bb and (hex(bb[0]), bb[1], bb[2], bb[3]))
print('draws/frame', dict(draws_per_frame)); print('draws per RT', dict(rts))
for k, v in cnt.most_common(): print(f'{k:18} {v:7} {size[k]/1e6:8.2f} MB')
