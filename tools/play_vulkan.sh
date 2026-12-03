#!/bin/bash
# Play the work copy with the live Vulkan window (hta-vk) next to the game.
# The game keeps running without focus (dxrender9 proxy); close either window to stop.
# GPU for the Vulkan window: HTA_VK_DEVICE=discrete (default, RTX) | integrated | cpu
cd "$(dirname "$0")/.."
DEV=${HTA_VK_DEVICE:-discrete}
case $DEV in
  integrated) ICD=/usr/share/vulkan/icd.d/intel_icd.json ;;
  cpu)        ICD=/usr/share/vulkan/icd.d/lvp_icd.json ;;
  discrete)   ICD=/usr/share/vulkan/icd.d/nvidia_icd.json ;;
esac
make -s -C vk/host shaders hta_vk || exit 1
python3 /home/konomi/hta-re/tools/prefix_setup.py
rm -f /dev/shm/hta_vk_ring
VK_ICD_FILENAMES=$ICD HTA_VK_DEVICE=$DEV vk/host/hta_vk --live . &
HOST=$!
for i in $(seq 50); do [ -e /dev/shm/hta_vk_ring ] && break; sleep 0.1; done
cd game
export WINEPREFIX=$PWD/../prefix GAMEID=umu-285500 HTA_STREAM=live HTA_STREAM_PERF=1  # game-side timing -> game/stream_perf.log
export PROTONPATH=$HOME/.local/share/Steam/compatibilitytools.d/GE-Proton11-6-LinUwUx-Rework
umu-run ./hta.exe
kill $HOST 2>/dev/null
wait $HOST 2>/dev/null
