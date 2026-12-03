#!/bin/bash
# Launch the work copy and drive it unattended into the first level (r1m1):
# profile already exists -> New Game -> difficulty Select -> skip intro text.
# usage: to_gameplay.sh <seconds> <capture frames, e.g. "12000,16000"> [extra HTA_KEYS] [extra HTA_CURSOR] [extra HTA_MOUSE]
K="9000:0x01,9300:0x01,9600:0x1c${3:+,$3}"
C="2500:838:223,2550:838:224,2590:838:223,2800:512:444,2850:512:445,2890:512:444${4:+,$4}"
M="2600:0:0:1,2610:0:0:0,2900:0:0:1,2910:0:0:0${5:+,$5}"
exec /home/konomi/hta-re/tools/run_game.sh "$1" "$2" "$K" "$M" "$C"
