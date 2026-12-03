#!/bin/sh
# Build the proxy DLLs (MinGW i686) and install them into ../game
set -e
cd "$(dirname "$0")"
python3 gen_thunks.py rnd 347 > thunks.S
python3 gen_dev_thunks.py 119 > dev_thunks.S
CC="i686-w64-mingw32-gcc -O2 -Wall -Wno-format-truncation -fno-strict-aliasing -shared -static-libgcc"
$CC -o dxrender9.dll dxrender9_proxy.c stream.c thunks.S dev_thunks.S dxrender9.def -Wl,--enable-stdcall-fixup
$CC -o input_di8.dll input_di8_proxy.c input_di8.def
$CC -o htamod.dll htamod.c
cp dxrender9.dll input_di8.dll htamod.dll ../game/
