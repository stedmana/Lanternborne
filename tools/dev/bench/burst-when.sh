#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# burst-when.sh NAME: start next to a benchmark run; waits for the first "bench: summary" line, then runs burst.sh into runs/NAME-burst.txt.
HERE=$(cd -- "$(dirname -- "$0")" && pwd)
. "$HERE/../lib.sh"; export MSYS_NO_PATHCONV=1
bb_pick_device || exit 2; A=$ADB S=$SERIAL P=$BB_PKG R=${BB_RUNS:-$BB_OUT/bench/runs}; mkdir -p "$R"
[ -n "${1:-}" ] || { sed -n '2,3p' "$0"; exit 1; }
until $A -s $S shell "run-as $P grep -a -c 'bench: summary' files/bbport/logs/android-game.log" 2>/dev/null | grep -q '^[1-9]'; do sleep 3; done
bash "$HERE/burst.sh" "$R/$1-burst.txt"
