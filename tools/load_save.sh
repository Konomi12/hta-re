#!/bin/bash
# Launch the work copy and drive it unattended into a saved game:
# main menu -> Load game -> the row of that save -> Load. Positions are given for 1024x768 and scaled
# to r_width/r_height from config.cfg; the list is sorted by date, newest first.
# usage: load_save.sh <slot, e.g. 00000003> <seconds> [capture frames] [extra HTA_KEYS] [extra HTA_CURSOR] [extra HTA_MOUSE]
. "$(dirname "$0")/common.sh"
CFG="$HTA_GAME_DIR/data/config.cfg"
W=$(grep -o 'r_width="[0-9]*"' "$CFG" | grep -o '[0-9]*'); W=${W:-1024}
H=$(grep -o 'r_height="[0-9]*"' "$CFG" | grep -o '[0-9]*'); H=${H:-768}
sx() { echo $(( $1 * W / 1024 )); }
sy() { echo $(( $1 * H / 768 )); }
SAVES="$HTA_GAME_DIR/data/profiles/${HTA_PROFILE:-Player}/saves"
SLOT=$1; SECONDS_RUN=$2
[ -f "$SAVES/$SLOT/saveinfo.xml" ] || { echo "load_save.sh: no save $SAVES/$SLOT" >&2; exit 1; }
ROW=$(ls -t "$SAVES"/*/saveinfo.xml | grep -n "/$SLOT/saveinfo.xml" | cut -d: -f1)
ROW=$((ROW - 1))
LGX=$(sx 836); LGY=$(sy 287)                     # main menu: Load game
RWX=$(sx 188); RWY=$(sy $((268 + ROW * 34)))     # the save's row
BTX=$(sx 255); BTY=$(sy 610)                     # Load
click() { echo "$1:$2:$3,$(($1 + 50)):$2:$(($3 + 1)),$(($1 + 90)):$2:$3"; }
C="$(click 2500 $LGX $LGY),$(click 2900 $RWX $RWY),$(click 3100 $BTX $BTY)${5:+,$5}"
M="2600:0:0:1,2610:0:0:0,3000:0:0:1,3010:0:0:0,3200:0:0:1,3210:0:0:0${6:+,$6}"
exec "$HTA_REPO/tools/run_game.sh" "$SECONDS_RUN" "$3" "$4" "$M" "$C"
