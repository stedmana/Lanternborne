#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# cpusamp.sh OUT [secs]: every ~5 s log cluster cur/max frequency and a few thermal zones (cpu/gpu/xo) to OUT (read-only adb).
# Start it next to a benchmark run to see whether the CPU was throttled. Zone names vary by device; the list below is for Snapdragon.
HERE=$(cd -- "$(dirname -- "$0")" && pwd)
. "$HERE/../lib.sh"; export MSYS_NO_PATHCONV=1
bb_pick_device || exit 2; A=$ADB S=$SERIAL
[ -n "${1:-}" ] || { sed -n '2,5p' "$0"; exit 1; }
end=$(( $(date +%s) + ${2:-1500} ))
while [ $(date +%s) -lt $end ]; do
 echo "t=$(date +%s) $("$A" -s $S shell 'for p in 0 3 7; do echo -n "p$p $(cat /sys/devices/system/cpu/cpufreq/policy$p/scaling_cur_freq 2>/dev/null)/$(cat /sys/devices/system/cpu/cpufreq/policy$p/scaling_max_freq 2>/dev/null) "; done; for z in /sys/class/thermal/thermal_zone*; do t=$(cat $z/type); case $t in xo-therm|cpu-1-0|cpuss-0|gpuss-0) echo -n "$t=$(cat $z/temp) ";; esac; done' | tr -d '\r\n')" >> "$1"
 sleep 4
done
