#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# burst.sh OUT: fast per-thread stat samples (30 s) of the running game (bb-probe) via run-as, to OUT. Analyse with your own script
# (fields: tid, name, utime, stime per sample; "@T" lines are uptime stamps).
HERE=$(cd -- "$(dirname -- "$0")" && pwd)
. "$HERE/../lib.sh"; export MSYS_NO_PATHCONV=1
bb_pick_device || exit 2; A=$ADB S=$SERIAL P=$BB_PKG
[ -n "${1:-}" ] || { sed -n '2,4p' "$0"; exit 1; }
pid=$($A -s $S shell pidof bb-probe | tr -d '\r')
$A -s $S shell "run-as $P sh -c 'end=\$((\$(cut -d. -f1 /proc/uptime)+30)); while [ \$(cut -d. -f1 /proc/uptime) -lt \$end ]; do echo @T \$(cut -d. -f1 /proc/uptime); cat /proc/$pid/task/*/stat 2>/dev/null | cut -d\" \" -f1,2,14,15; done'" | tr -d '\r' > "$1"
