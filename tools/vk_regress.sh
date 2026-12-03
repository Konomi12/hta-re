#!/bin/bash
# Replay game/hta_stream.bin with the Vulkan host on the CPU (lavapipe, validation on) and
# compare every frame with the exact D3D9 reference recorded alongside (hta_ref_*.bgra).
# Fails if validation reports errors or a frame differs by more than MAX (mean abs, 0-255).
set -e
cd "$(dirname "$0")/.."
MAX=${MAX:-2.0}
export VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json HTA_VK_DEVICE=cpu HTA_VK_VALIDATE=1
make -s -C vk/host shaders hta_vk
timeout 900 vk/host/hta_vk game/hta_stream.bin out/vkregress . > out/vkregress.log 2>&1
errs=$(grep -c "Validation Error" out/vkregress.log || true)
echo "validation errors: $errs"
fail=0
[ "$errs" = 0 ] || fail=1
ls game/hta_ref_*.bgra >/dev/null 2>&1 || { echo "no reference frames (game/hta_ref_*.bgra)"; echo FAIL; exit 1; }
for ref in game/hta_ref_*.bgra; do
    f=$(basename "$ref" .bgra); f=${f#hta_ref_}
    d=$(.venv/bin/python tools/vk_compare.py "$ref" "out/vkregress/vk_frame_$f.ppm" | awk '/mean abs diff/{print $4}')
    echo "frame $f: mean abs diff $d"
    awk -v d="$d" -v m="$MAX" 'BEGIN{exit !(d > m)}' && fail=1
done
[ $fail = 0 ] && echo PASS || { echo FAIL; exit 1; }
