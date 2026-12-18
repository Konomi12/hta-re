#!/bin/bash
# usage: tools/look_run.sh <stream dir> <out dir> [ENV=VAL ...]
# Replays a stream on the RTX (HD textures, synchronous) and keeps only the frames that have a hta_ref_*.bgra
# beside the stream (the replay would write every frame: 10 MB each). Frames come out as <out>/<frame>.png.
cd "$(dirname "$0")/.."
st=$1; o=$2; shift 2
mkdir -p "$o"
export VK_ICD_FILENAMES=${ICD:-/usr/share/vulkan/icd.d/nvidia_icd.json} HTA_VK_DEVICE=${DEV:-discrete} HTA_VK_HDTEX=1 HTA_VK_HDSYNC=1
keep=$(ls "$st"/hta_ref_*.bgra 2>/dev/null | sed 's/.*hta_ref_//;s/.bgra//' | tr '\n' ' ')
[ -n "$LAST" ] && keep=$(echo $keep | tr ' ' '\n' | tail -n "$LAST" | tr '\n' ' ')
env "$@" timeout ${TMO:-1500} vk/host/hta_vk "$st/hta_stream.bin" "$o" . > "$o.log" 2>&1 &
pid=$!
while kill -0 $pid 2>/dev/null; do
    for f in "$o"/vk_frame_*.ppm; do
        [ -e "$f" ] || continue
        n=${f##*vk_frame_}; n=${n%.ppm}
        case " $keep " in *" $n "*) ;; *) rm -f "$f";; esac
    done
    sleep 0.3
done
for f in "$o"/vk_frame_*.ppm; do
    [ -e "$f" ] || continue
    n=${f##*vk_frame_}; n=${n%.ppm}
    case " $keep " in *" $n "*) python3 -c "from PIL import Image;Image.open('$f').save('$o/$n.png')"; rm -f "$f";; *) rm -f "$f";; esac
done
echo "$o: $(ls "$o"/*.png 2>/dev/null | wc -l) frames, exit status in $o.log"
