#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# walkcheck.sh: does the controller replay (walk.bbinput) follow the camera route (walk.bbcam)? Runs the camera route once with stills at
# 30/60/85 s, then the replay twice with inshots.sh taking stills at the same times after the replay starts; compare the pictures by eye
# (drift of the replay shows as a different place). Needs APK=<apk> (a test APK; the same one for all three runs).
#   APK=<apk> bash walkcheck.sh
HERE=$(cd -- "$(dirname -- "$0")" && pwd)
[ -n "${APK:-}" ] || { sed -n '2,7p' "$0"; exit 1; }
export APK
CAM=$HERE/routes/walk.bbcam NOINPUT=1 LAPS=2 SHOTS=30,60,85 bash "$HERE/benchrun.sh" W-cam ""
for n in W-in1 W-in2; do
  bash "$HERE/inshots.sh" $n &
  NOCAM=1 INPUT=$HERE/routes/walk.bbinput bash "$HERE/benchrun.sh" $n ""
  wait
done
echo "walkcheck done $(date +%T)"
