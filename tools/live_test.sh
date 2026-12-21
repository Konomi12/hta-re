#!/bin/bash
# Unattended LIVE test of the look effects: the game itself, not a replay.
# usage: live_test.sh <save slot> <seconds> <out dir> [ENV=VAL ...]
# Loads the save, plays INPUT (HTA_VK_INPUT_SCRIPT syntax), writes every SNAP-th frame to <out dir> (default 200).
# The user's settings are used as they are, except for a window instead of fullscreen and no frame limit; the file is put back at the end.
. "$(dirname "$0")/common.sh"
slot=$1; secs=$2; o=$(realpath -m "$3"); shift 3
pgrep -x hta.exe >/dev/null && { echo "the game is already running - not touching it" >&2; exit 2; }
mkdir -p "$o"
cfg="$HTA_GAME_DIR/hta_vk.cfg"; bak="$o/hta_vk.cfg.bak"
cp "$cfg" "$bak" || exit 1
trap 'cp "$bak" "$cfg"' EXIT
sed -i 's/^fullscreen=.*/fullscreen=0/;s/^fps_limit=.*/fps_limit=0/' "$cfg"
rm -f /dev/shm/hta_vk_ring
cd "$HTA_REPO"
env HTA_VK_DEVICE=${DEV:-discrete} HTA_VK_SNAP=${SNAP:-200} HTA_VK_SNAPDIR="$o" HTA_VK_INPUT_SCRIPT="$INPUT" "$@" vk/host/hta_vk --live "$HTA_REPO" > "$o/host.log" 2>&1 &
host=$!
for i in $(seq 50); do [ -e /dev/shm/hta_vk_ring ] && break; sleep 0.1; done
sleep 0.5
HTA_STREAM=live tools/load_save.sh "$slot" "$secs" "" > "$o/game.log" 2>&1
kill $host 2>/dev/null; wait $host 2>/dev/null
echo "frames: $(ls "$o"/*.ppm 2>/dev/null | wc -l)  Xid: $(journalctl -k --since "-$((secs+20))s" 2>/dev/null | grep -c Xid)"
