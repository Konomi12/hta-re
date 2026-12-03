import os
#!/usr/bin/env python3
"""Survey PE binaries: sections, imports, exports, RTTI class names, source file refs.
usage: pe_survey.py <file.exe|dll> [...]"""
import re
import sys
from collections import Counter

import pefile


def survey(path):
    pe = pefile.PE(path)
    data = open(path, "rb").read()
    print(f"\n######## {path.split('/')[-1]}  ({len(data)} bytes)")
    fh = pe.FILE_HEADER
    oh = pe.OPTIONAL_HEADER
    print(f"timestamp=0x{fh.TimeDateStamp:08x} linker={oh.MajorLinkerVersion}.{oh.MinorLinkerVersion} "
          f"imagebase=0x{oh.ImageBase:08x} entry=0x{oh.AddressOfEntryPoint:08x}")
    for s in pe.sections:
        print(f"  section {s.Name.rstrip(b'\0').decode(errors='replace'):8} vsize=0x{s.Misc_VirtualSize:08x} "
              f"raw=0x{s.SizeOfRawData:08x} entropy={s.get_entropy():.2f}")
    if hasattr(pe, "DIRECTORY_ENTRY_DEBUG"):
        for d in pe.DIRECTORY_ENTRY_DEBUG:
            e = getattr(d, "entry", None)
            if e is not None and hasattr(e, "PdbFileName"):
                print(f"  PDB: {e.PdbFileName.rstrip(b'\0').decode(errors='replace')}")
    # Rich header -> compiler toolchain
    rich = pe.parse_rich_header()
    if rich:
        ids = Counter()
        vals = rich["values"]
        for i in range(0, len(vals), 2):
            comp = vals[i]
            ids[(comp >> 16, comp & 0xFFFF)] += vals[i + 1]
        print("  rich (prodid,build):count ->", ", ".join(f"{p},{b}:{c}" for (p, b), c in ids.most_common(8)))
    if hasattr(pe, "DIRECTORY_ENTRY_IMPORT"):
        for imp in pe.DIRECTORY_ENTRY_IMPORT:
            names = [i.name.decode() if i.name else f"#{i.ordinal}" for i in imp.imports]
            print(f"  import {imp.dll.decode():20} {len(names):4} e.g. {', '.join(names[:6])}")
    if hasattr(pe, "DIRECTORY_ENTRY_EXPORT"):
        ex = [e.name.decode() if e.name else f"#{e.ordinal}" for e in pe.DIRECTORY_ENTRY_EXPORT.symbols]
        print(f"  exports ({len(ex)}): {', '.join(ex[:40])}")
    rtti = sorted(set(m.decode() for m in re.findall(rb"\.\?A[VU]([A-Za-z0-9_@?$]+)@@", data)))
    print(f"  RTTI classes: {len(rtti)}")
    srcs = sorted(set(m.decode().lower() for m in re.findall(rb"[A-Za-z0-9_\-\\/:. ]{1,120}\.(?:cpp|c|h|hpp|inl)\b", data)))
    print(f"  source-file strings: {len(srcs)}")
    return rtti, srcs


if __name__ == "__main__":
    for p in sys.argv[1:]:
        rtti, srcs = survey(p)
        base = p.split("/")[-1]
        with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "notes", f"{base}.rtti.txt"), "w") as f:
            f.write("\n".join(rtti))
        with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "notes", f"{base}.sources.txt"), "w") as f:
            f.write("\n".join(srcs))
