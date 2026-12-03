#!/bin/bash
# Run the work copy of the game under Proton for N seconds with proxy env vars.
# usage: run_game.sh <seconds> [HTA_CAPTURE] [HTA_KEYS] [HTA_MOUSE] [HTA_CURSOR]
. "$(dirname "$0")/common.sh"
cd "$HTA_GAME_DIR" || exit 1
# never interfere with a game the user is playing (tests end with pkill)
if pgrep -x hta.exe >/dev/null; then echo "run_game.sh: hta.exe already running (user playing?) - refusing to start a test" >&2; exit 2; fi
python3 "$HTA_REPO/tools/prefix_setup.py"
rm -f shot_*.bmp shot_*.png
export HTA_CAPTURE="$2" HTA_KEYS="$3" HTA_MOUSE="$4" HTA_CURSOR="$5"
(timeout $(( $1 + 30 )) umu-run ./hta.exe > "$HTA_REPO/run_proton.log" 2>&1 &)
sleep "$1"
pkill -x hta.exe
sleep 3
for f in shot_*.bmp; do [ -e "$f" ] && $HTA_PY -c "import sys;from PIL import Image;Image.open(sys.argv[1]).save(sys.argv[1][:-4]+'.png')" "$f" && rm "$f"; done
ls shot_*.png 2>/dev/null
grep '^# frame' render_trace.log 2>/dev/null | head
