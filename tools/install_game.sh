#!/bin/bash
# Make a modded work copy of Hard Truck Apocalypse for hta-re (the original install is not touched).
# usage: tools/install_game.sh ["/path/to/Hard Truck Apocalypse"]
# needs: python3 with pefile (pip install --user pefile), rsync
set -e
. "$(dirname "$0")/common.sh"
SRC="${1:-$HOME/.local/share/Steam/steamapps/common/Hard Truck Apocalypse}"
[ -f "$SRC/hta.exe" ] || { echo "hta.exe not found in $SRC - pass the game folder as the first argument"; exit 1; }
DST="$HTA_GAME_DIR"
echo "copying $SRC -> $DST"
mkdir -p "$DST"
rsync -a --exclude 'hta.exe' "$SRC/" "$DST/"
cp "$SRC/hta.exe" "$DST/hta_orig.exe"
cd "$DST"
# the original plugins become *_orig.dll, our proxies take their names
[ -f dxrender9_orig.dll ] || mv dxrender9.dll dxrender9_orig.dll
[ -f input_di8_orig.dll ] || mv input_di8.dll input_di8_orig.dll
cp "$HTA_REPO/proxy/dxrender9.dll" "$HTA_REPO/proxy/input_di8.dll" "$HTA_REPO/proxy/htamod.dll" .
cp "$HTA_REPO/notes/irenderer_vtable.tsv" . 2>/dev/null || true
# hta.exe imports htamod.dll (mod loader, keep-active) - written as a new file next to the original
$HTA_PY "$HTA_REPO/tools/add_import.py" hta_orig.exe hta.exe htamod.dll htamod_init
mkdir -p mods
# windowed: the Vulkan window is the real output
sed -i 's/r_fullScreen="true"/r_fullScreen="false"/' data/config.cfg || true
echo "done - start with: tools/play_vulkan.sh"
