#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# profile-when.sh NAME: start next to a benchmark run; waits for the first "bench: summary" line (the camera lap is over, the replay
# starts), waits 20 s more, then profiles the game's threads for 60 s with tprof.py into runs/NAME-tprof.{txt,json}.
HERE=$(cd -- "$(dirname -- "$0")" && pwd)
. "$HERE/../lib.sh"; export MSYS_NO_PATHCONV=1
bb_pick_device || exit 2; A=$ADB S=$SERIAL P=$BB_PKG R=${BB_RUNS:-$BB_OUT/bench/runs}; mkdir -p "$R"
[ -n "${1:-}" ] || { sed -n '2,4p' "$0"; exit 1; }
until "$A" -s $S shell "run-as $P grep -a -c 'bench: summary' files/bbport/logs/android-game.log" 2>/dev/null | grep -q '^[1-9]'; do sleep 5; done
sleep 20
ADB=$A BB_PKG=$P python3 -I "$HERE/tprof.py" $S 60 "$R/$1-tprof.json" > "$R/$1-tprof.txt" 2>&1
