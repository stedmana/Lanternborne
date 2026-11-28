#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# inshots.sh NAME: while an input-replay run plays (started by benchrun.sh), screenshot at 30/60/85 s after the input replay starts
# (drift check, used by walkcheck.sh). Read-only adb apart from screencap.
HERE=$(cd -- "$(dirname -- "$0")" && pwd)
. "$HERE/../lib.sh"; export MSYS_NO_PATHCONV=1
bb_pick_device || exit 2; A=$ADB S=$SERIAL P=$BB_PKG R=${BB_RUNS:-$BB_OUT/bench/runs}; n=${1:?usage: inshots.sh NAME}
mkdir -p "$R"
t0=$(date +%s)
until "$A" -s $S shell "run-as $P grep -a -m1 '^bench: input start' files/bbport/logs/android-game.log" 2>/dev/null | grep -q '^bench: input start'; do
  sleep 1; [ $(( $(date +%s)-t0 )) -gt 1500 ] && { echo "no input start seen"; exit 1; }; done
ts=$(date +%s); echo "input start seen $(date +%T)"
for at in 30 60 85; do while [ $(( $(date +%s)-ts )) -lt $at ]; do sleep 0.5; done; "$A" -s $S exec-out screencap -p > "$R/$n-in-$at.png"; echo "shot $at"; done
