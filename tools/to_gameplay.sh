#!/bin/bash
# Launch the work copy and drive it unattended into the first level (r1m1):
# profile already exists -> New Game -> difficulty Select -> skip intro text.
# Click positions are given for 1024x768 and scaled to r_width/r_height from config.cfg.
# usage: to_gameplay.sh <seconds> <capture frames, e.g. "12000,16000"> [extra HTA_KEYS] [extra HTA_CURSOR] [extra HTA_MOUSE]
. "$(dirname "$0")/common.sh"
CFG="$HTA_GAME_DIR/data/config.cfg"
W=$(grep -o 'r_width="[0-9]*"' "$CFG" | grep -o '[0-9]*'); W=${W:-1024}
H=$(grep -o 'r_height="[0-9]*"' "$CFG" | grep -o '[0-9]*'); H=${H:-768}
sx() { echo $(( $1 * W / 1024 )); }
sy() { echo $(( $1 * H / 768 )); }
NGX=$(sx 838); NGY=$(sy 223); SLX=$(sx 512); SLY=$(sy 444)
K="9000:0x01,9300:0x01,9600:0x1c${3:+,$3}"
C="2500:$NGX:$NGY,2550:$NGX:$((NGY+1)),2590:$NGX:$NGY,2800:$SLX:$SLY,2850:$SLX:$((SLY+1)),2890:$SLX:$SLY${4:+,$4}"
M="2600:0:0:1,2610:0:0:0,2900:0:0:1,2910:0:0:0${5:+,$5}"
exec "$HTA_REPO/tools/run_game.sh" "$1" "$2" "$K" "$M" "$C"
