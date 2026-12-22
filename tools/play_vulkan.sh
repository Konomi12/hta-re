#!/bin/bash
# Play Hard Truck Apocalypse through the hta-vk Vulkan renderer (window-only, input from the Vulkan window).
# F1 in the Vulkan window: upscaler (FSR 1), render quality, sharpness, VSync, fullscreen, FPS limit.
# GPU: HTA_VK_DEVICE=discrete (default) | integrated | cpu
. "$(dirname "$0")/common.sh"
cd "$HTA_REPO"
DEV=${HTA_VK_DEVICE:-discrete}
case $DEV in
  integrated) export VK_ICD_FILENAMES=$(ls /usr/share/vulkan/icd.d/intel_icd*.json /usr/share/vulkan/icd.d/radeon_icd*.json 2>/dev/null | head -1) ;;
  cpu)        export VK_ICD_FILENAMES=$(ls /usr/share/vulkan/icd.d/lvp_icd*.json | head -1) ;;
esac
[ -x vk/host/hta_vk ] || make -s -C vk/host shaders hta_vk || exit 1
python3 tools/prefix_setup.py
rm -f /dev/shm/hta_vk_ring
mkdir -p out
HTA_VK_DEVICE=$DEV vk/host/hta_vk --live "$HTA_REPO" 2> >(tee out/play_host.log >&2) &   # log: out/play_host.log
HOST=$!
for i in $(seq 50); do [ -e /dev/shm/hta_vk_ring ] && break; sleep 0.1; done
sleep 0.5   # host writes game/hta_vk.cfg (render size for the chosen F1 quality) on start
python3 tools/apply_render_scale.py
cd "$HTA_GAME_DIR"
HTA_STREAM=live HTA_STREAM_PERF=1 umu-run ./hta.exe &
GAME=$!
# closing the window ends the host only; the game would go on without a picture
wait -n "$HOST" "$GAME"
if ! kill -0 $HOST 2>/dev/null; then
    for i in $(seq 6); do kill -0 $GAME 2>/dev/null || break; sleep 0.5; done
    kill -0 $GAME 2>/dev/null && pkill -x hta.exe
    for i in $(seq 20); do kill -0 $GAME 2>/dev/null || break; sleep 0.5; done
fi
kill $HOST 2>/dev/null
wait $HOST 2>/dev/null
