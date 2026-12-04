#!/usr/bin/env python3
"""Make a recording quick to replay: keep every resource and state record, but drop the drawing of all
frames before `first`, so that the replay starts rendering there.

    tools/stream_cut.py <first frame> <in: hta_stream.bin> <out>
"""
import struct
import sys

DROP = {1, 2, 8, 17, 18, 33}  # ST_FRAME, ST_PRESENT, ST_CLEAR, ST_DRAW, ST_DRAW_INDEXED, ST_STRETCH (vk/host/stream.h)

first, src, dst = int(sys.argv[1]), sys.argv[2], sys.argv[3]
data = open(src, 'rb').read()
pos, frame = 8, 0
with open(dst, 'wb') as out:
    out.write(data[:8])
    while pos + 8 <= len(data):
        op, n = struct.unpack_from('<II', data, pos)
        if pos + 8 + n > len(data):
            break
        if op == 1:
            frame = struct.unpack_from('<I', data, pos + 8)[0]
        if frame >= first or op not in DROP:
            out.write(data[pos:pos + 8 + n])
        pos += 8 + n
