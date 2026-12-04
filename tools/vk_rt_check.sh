#!/bin/bash
# Replay with ray tracing and all effects on the CPU device (lavapipe) under core and synchronisation
# validation; fails on any validation error. Covers the start of ray tracing (main menu -> 3D scene,
# frames 1405-1420 of out/start_stream, if that recording exists) and gameplay (game/hta_stream.bin).
# Not covered: DLSS and the window (see HTA_VK_VALIDATE=1 on a live run).
set -e
cd "$(dirname "$0")/.."
export VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json HTA_VK_DEVICE=cpu HTA_VK_VALIDATE=1
export VK_KHRONOS_VALIDATION_VALIDATE_SYNC=true HTA_VK_FENCE_S=300
export HTA_VK_RT=2 HTA_VK_FOG=4 HTA_VK_GRADE=1 HTA_VK_HDTEX=1
make -s -C vk/host shaders hta_vk
mkdir -p out/rtcheck
streams="game/hta_stream.bin"
if [ -f out/start_stream/hta_stream.bin ]; then
    python3 tools/stream_cut.py 1405 out/start_stream/hta_stream.bin out/rtcheck/transition.bin
    streams="out/rtcheck/transition.bin $streams"
fi
fail=0
for s in $streams; do
    log=out/rtcheck/$(basename "$s" .bin).log
    rc=0; timeout 900 vk/host/hta_vk "$s" /nonexistent/x . > "$log" 2>&1 || rc=$?
    errs=$(grep -c "Validation Error" "$log" || true)
    frames=$(grep -c "^rt: frame [0-9]*: AS" "$log" || true)
    echo "$s: exit $rc, validation errors $errs, ray traced frames $frames"
    { [ $rc = 0 ] && [ "$errs" = 0 ] && [ "$frames" -gt 0 ]; } || fail=1
done
rm -f out/rtcheck/transition.bin
[ $fail = 0 ] && echo PASS || { echo FAIL; exit 1; }
