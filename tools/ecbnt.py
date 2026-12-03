"""Reader for the m3d 'ecbnt,t' chunk container used by .gam and .tile files.

Layout (little endian):
  char[8]  magic = b"ecbnt,t" + version byte
  u32      chunk_count
  chunk_count * { u32 type; u32 size; u32 offset; u32 reserved }
  ... chunk payloads at the given absolute offsets
"""
import struct

MAGIC = b"ecbnt,t"


class Chunk:
    __slots__ = ("type", "size", "offset", "reserved", "data")

    def __init__(self, type_, size, offset, reserved, data):
        self.type, self.size, self.offset, self.reserved, self.data = type_, size, offset, reserved, data

    def __repr__(self):
        return f"Chunk(type=0x{self.type:x}, size={self.size}, off=0x{self.offset:x})"


def read(path_or_bytes):
    data = path_or_bytes if isinstance(path_or_bytes, (bytes, bytearray)) else open(path_or_bytes, "rb").read()
    if data[:7] != MAGIC:
        raise ValueError("not an ecbnt container")
    version = data[7]
    (count,) = struct.unpack_from("<I", data, 8)
    chunks = []
    for i in range(count):
        t, s, o, r = struct.unpack_from("<4I", data, 12 + 16 * i)
        if o + s > len(data):
            raise ValueError(f"chunk {i} type 0x{t:x} out of bounds")
        chunks.append(Chunk(t, s, o, r, data[o:o + s]))
    return version, chunks
