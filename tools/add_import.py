#!/usr/bin/env python3
"""Add an import of <dll>!<func> to a 32-bit PE by appending a new section that holds a
copy of the import directory plus one new descriptor. The original file is not modified.

usage: add_import.py in.exe out.exe htamod.dll htamod_init
"""
import struct
import sys

import pefile


def align(x, a):
    return (x + a - 1) // a * a


def main():
    src, dst, dll, func = sys.argv[1:5]
    pe = pefile.PE(src)
    if any(d.dll.lower() == dll.lower().encode() for d in pe.DIRECTORY_ENTRY_IMPORT):
        sys.exit(f"{src} already imports {dll}")
    opt = pe.OPTIONAL_HEADER
    salign, falign = opt.SectionAlignment, opt.FileAlignment
    last = pe.sections[-1]
    sec_rva = align(last.VirtualAddress + max(last.Misc_VirtualSize, last.SizeOfRawData), salign)
    sec_raw = align(len(pe.__data__), falign)

    imp_dir = opt.DATA_DIRECTORY[1]
    old = pe.get_data(imp_dir.VirtualAddress, imp_dir.Size)
    ndesc = 0
    while old[ndesc * 20:ndesc * 20 + 20] != b"\0" * 20:
        ndesc += 1
    descs = old[: ndesc * 20]

    # layout inside new section
    table_off = 0
    table_size = (ndesc + 2) * 20
    ilt_off = align(table_size, 8)
    iat_off = ilt_off + 8
    hint_off = iat_off + 8
    hint = struct.pack("<H", 0) + func.encode() + b"\0"
    name_off = align(hint_off + len(hint), 2)
    body_len = name_off + len(dll) + 1

    body = bytearray(align(body_len, falign))
    body[table_off:table_off + ndesc * 20] = descs
    new_desc = struct.pack("<IIIII", sec_rva + ilt_off, 0, 0, sec_rva + name_off, sec_rva + iat_off)
    body[ndesc * 20:ndesc * 20 + 20] = new_desc
    struct.pack_into("<I", body, ilt_off, sec_rva + hint_off)
    struct.pack_into("<I", body, iat_off, sec_rva + hint_off)
    body[hint_off:hint_off + len(hint)] = hint
    body[name_off:name_off + len(dll)] = dll.encode()

    # section header (must fit before first section's raw data)
    sh_off = pe.sections[-1].get_file_offset() + 40
    if sh_off + 40 > pe.sections[0].PointerToRawData:
        sys.exit("no room for another section header")
    sh = struct.pack("<8sIIIIIIHHI", b".htamod", body_len, sec_rva, len(body), sec_raw,
                     0, 0, 0, 0, 0xC0000040)  # initialized data, read, write (IAT is written)
    data = bytearray(pe.__data__)
    data[sh_off:sh_off + 40] = sh
    data = data[:sec_raw].ljust(sec_raw, b"\0") + body

    pe2 = pefile.PE(data=bytes(data))
    pe2.FILE_HEADER.NumberOfSections += 1
    pe2.OPTIONAL_HEADER.SizeOfImage = align(sec_rva + body_len, salign)
    pe2.OPTIONAL_HEADER.DATA_DIRECTORY[1].VirtualAddress = sec_rva
    pe2.OPTIONAL_HEADER.DATA_DIRECTORY[1].Size = (ndesc + 1) * 20
    # bound imports would be stale
    pe2.OPTIONAL_HEADER.DATA_DIRECTORY[11].VirtualAddress = 0
    pe2.OPTIONAL_HEADER.DATA_DIRECTORY[11].Size = 0
    pe2.write(dst)
    print(f"{dst}: added {dll}!{func}, section at RVA {sec_rva:#x}")


if __name__ == "__main__":
    main()
