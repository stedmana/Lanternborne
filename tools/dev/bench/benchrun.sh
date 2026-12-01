#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# benchrun.sh: the in-game benchmark on an Android device (TEST package only, BB_PKG, default com.stedmana.lanternborne.test).
# Details and the whole process: CONTRIBUTING.md ("In-game automated testing").
#
#   bash benchrun.sh NAME ["ENV ..."] [NAME "ENV" ...]    bench runs (ENV: space separated BB_X=1 pairs for the game)
#   bash benchrun.sh --queue FILE                         NAME|ENV lines; a run is done once runs/NAME-bench.csv exists
#   bash benchrun.sh --record cam|input|both NAME         record a route / an input sequence by hand on the device
#   bash benchrun.sh --record stops NAME                  record a stops route (docs/BENCH_NOCLIP_PLAN.md): fly the free camera, hold L3 + Triangle
#                                                         0.5 s to put the hunter there (one stop each), L3 + R3 saves routes/NAME.bbstops.
#                                                         Forces the settings debug_camera=1 and cheat_health=1 (put back afterwards)
#   STOPS=routes/NAME.bbstops bash benchrun.sh RUN        play a stops route instead of CAM / INPUT: per stop a warp, STOP_SETTLE_S (5) unmeasured,
#                                                         then STOP_S (30) measured with the camera turning around the hunter (directly at 18 degrees a second, else the right stick at ORBIT_RX, 230); LAPS repeats
#                                                         the list; windows stop1, stop2, ...; cheat_health=1 is forced
#   bash benchrun.sh --check-save                         verify saves/<SAVE> (default bench-ref) against its manifest.sha256, no device
#   bash benchrun.sh --pull-save NAME                     copy the test package's CURRENT save into saves/NAME (game stopped); a new
#                                                         reference save: then write its manifest.sha256 and README.md (see saves/README.md)
#
# Files: routes/ (route.bbcam, walk.bbcam, walk.bbinput: recorded by us; boss.bbinput if you record one; CAM= / INPUT= / STOPS= name others),
# saves/<name>/ (the reference save: the files of savedata/1/CUSA00207/SPRJ0005; SAVE=<name>, default bench-ref, or BB_SAVE_DIR),
# the APK (APK=<file>, else the newest *<suffix>*.apk under $BB_OUT, the output of build-apk.sh).
# Environment: LAPS (2), SHOTS ("" or "5,12"), SHOT_HOLD_MS (2500), BOOT_S (55: title screen), NAV (button presses from
# the title to the game), SETTLE_S (25: loading after NAV, before the benchmark starts),
# BENCH_TIMEOUT (900 s after the start), GOD (1: infinite health, the test package's cheat_health), NOINPUT=1 (camera only),
# NOCAM=1 (input only), FRAME_LOG=1 (also a per-frame CSV), TL=input|lap1|all (timeline), GATE=0 (skip the battery/GPU gate;
# BB_GATE_BATT=50 minimum charge, BB_GATE_GPUCLK=<Hz> demands that max_gpuclk), XO_MAX/COOL_MAX (cool-down, off by default),
# BASE_KV (the settings written to bbport.ini for the run), FREECAM=1 (--record: turn the game's free camera setting on).
# BB_ACTIVITY (the launcher activity class, default com.ducvd89.bloodborne.MainActivity: the Java package name), BB_RUNS (output folder, default $BB_OUT/bench/runs), BB_DEVICE_LOCK / BB_LOCK_OWNER (tools/dev/lib.sh).
# Output per run in runs/: NAME-game.log, NAME-bench.log (the "bench:" lines), NAME-bench.csv (one row per lap + input),
# NAME-shot-<lap>-<n>.png, and a row per window appended to runs/bench-all.csv.
# Before the first change the package's ab.env, bbport.ini and save files are copied (to $BB_OUT/bench/userstate-*/) and put back
# exactly when the run ends or is interrupted.
HERE=$(cd -- "$(dirname -- "$0")" && pwd)
. "$HERE/../lib.sh"
cd "$HERE" || exit 1
export MSYS_NO_PATHCONV=1
ROOT=$HERE ROUTES=$HERE/routes R=${BB_RUNS:-$BB_OUT/bench/runs}
SAVE=${SAVE:-bench-ref} SAVE_DIR=${BB_SAVE_DIR:-$BB_DEV_DIR/saves/$SAVE}
P=$BB_PKG
bb_require_test_pkg || exit 1
case ${1:-} in --check-save|-h|--help) ;; *) bb_pick_device || exit 2; A=$ADB S=$SERIAL ;; esac
O=${BB_LOCK_OWNER:-bench}
XO_MAX=${XO_MAX:-999000} COOL_MAX=${COOL_MAX:-0}   # no cool-down by default (faster over perfect); XO_MAX=52000 COOL_MAX=900 brings it back
BASE_KV=${BASE_KV:-"preset=3 output_res=native upscaler=gsr2 aspect_ratio=auto fps_limit=60 frame_generation=0 gpu_driver=auto hdr_output=0 lsfg_multiplier=0 show_fps=0"}
CAM=${CAM:-$ROUTES/route.bbcam} INPUT=${INPUT:-$ROUTES/boss.bbinput}
STOPS=${STOPS:-} STOP_S=${STOP_S:-30} STOP_SETTLE_S=${STOP_SETTLE_S:-5} ORBIT_RX=${ORBIT_RX:-230}   # STOPS=<file.bbstops>: a stops route (BB_BENCH_STOPS)
LAPS=${LAPS:-2} SHOTS=${SHOTS:-} SHOT_HOLD_MS=${SHOT_HOLD_MS:-2500}
BOOT_S=${BOOT_S:-55} SETTLE_S=${SETTLE_S:-25} BENCH_TIMEOUT=${BENCH_TIMEOUT:-900}
NAV=${NAV:-'press down; press cross; sleep 4; press cross'}
GOD=${GOD:-1}
BDIR=files/bbport/bench                         # inside the test package (BB_BENCH_* relative names resolve here)
SAVE_REL=files/bbport/user/savedata/1/CUSA00207/SPRJ0005
mkdir -p "$R"

ad() { "$A" -s $S "$@"; }
sh_() { "$A" -s $S shell "$@" | tr -d '\r'; }
ra() { "$A" -s $S shell "run-as $P sh -c '$*'" | tr -d '\r'; }
setenv() { local s="" kv; for kv in $(printf '%s' "$1" | tr -d '\r'); do [ -n "$kv" ] && s="${s}export $kv; "; done; ad shell "run-as $P sh -c 'printf \"%s\ntrue\n\" \"$s\" > files/bbport/ab.env; cat files/bbport/ab.env'" | tr -d '\r'; }
pad() { ad shell "run-as $P sh -c 'printf \"%s\n\" \"$*\" > files/bbport/android-pad.state.tmp && mv files/bbport/android-pad.state.tmp files/bbport/android-pad.state'"; }
press() { pad "$1"; sleep ${2:-0.25}; pad ""; sleep ${3:-0.6}; }
launch() { ad shell am start -n $P/${BB_ACTIVITY:-com.ducvd89.bloodborne.MainActivity} >/dev/null; }
stopg() { ad shell am force-stop $P; }
gpid() { sh_ "pidof bb-probe"; }
shot() { ad exec-out screencap -p > "$1"; }
have_dev() { "$A" devices | grep -q "^$S[[:space:]]*device"; }
xo() { sh_ 'for z in /sys/class/thermal/thermal_zone*; do [ "$(cat $z/type)" = xo-therm ] && cat $z/temp; done' | head -1; }
gate() { sh_ 'p=$(cat /sys/class/kgsl/kgsl-3d0/max_pwrlevel 2>/dev/null); c=$(cat /sys/class/kgsl/kgsl-3d0/max_gpuclk 2>/dev/null); echo $(cat /sys/class/power_supply/battery/capacity) $(dumpsys battery | sed -n "s/^  status: //p") ${p:--} ${c:--}'; }
# battery charge >= BB_GATE_BATT, charging (status 2), GPU not capped (kgsl max_pwrlevel 0; skipped when absent), BB_GATE_GPUCLK if set
gate_ok() { [ "${GATE:-1}" = 0 ] && return 0; set -- $(gate); [ "${1:-0}" -ge "${BB_GATE_BATT:-50}" ] && [ "${2:-0}" = 2 ] && { [ "${3:--}" = - ] || [ "$3" = 0 ]; } && { [ -z "${BB_GATE_GPUCLK:-}" ] || [ "${4:--}" = "$BB_GATE_GPUCLK" ]; }; }
wait_batt() { while ! gate_ok; do have_dev || { echo "   device $S not on adb $(date +%T); stop"; exit 2; }; echo "   gate not met ($(gate)) $(date +%T); poll in 10 min"; sleep 600; done; }
cool() { [ "${GATE:-1}" = 0 ] && return; local t0=$(date +%s); while :; do local x=$(xo); [ "${x:-0}" -lt $XO_MAX ] && { echo "   xo=$x after $(( $(date +%s)-t0 ))s cool-down"; return; }; [ $(( $(date +%s)-t0 )) -gt $COOL_MAX ] && { echo "   xo=$x still hot after $COOL_MAX s, running anyway"; return; }; sleep 30; done; }

# --- settings of the test package (bbport.ini), remembered and restored ---
declare -A ORIG
ini_get() { ra "grep ^$1= files/bbport/bbport.ini" | head -1 | cut -d= -f2-; }
ini_set() { # key value: remembers the first value seen
  local k=$1 v=$2 cur; cur=$(ini_get $k)
  [ -z "${ORIG[$k]+x}" ] && ORIG[$k]=${cur:-__none__}
  [ "$cur" = "$v" ] && return 0
  if [ -n "$cur" ]; then ra "sed -i s/^$k=.*/$k=$v/ files/bbport/bbport.ini"; else ra "echo $k=$v >> files/bbport/bbport.ini"; fi
  echo "   setting $k: '${cur:-<none>}' -> $v"
}
ini_restore() { local k; for k in "${!ORIG[@]}"; do
  if [ "${ORIG[$k]}" = __none__ ]; then ra "sed -i /^$k=/d files/bbport/bbport.ini"; else ra "sed -i s/^$k=.*/$k=${ORIG[$k]}/ files/bbport/bbport.ini"; fi; done; ORIG=(); }
base_settings() { local kv; for kv in $BASE_KV; do ini_set ${kv%%=*} ${kv#*=}; done; { [ "$GOD" = 1 ] || [ -n "$STOPS" ]; } && ini_set cheat_health 1; return 0; }

# --- Atlas map off for the run, put back as it was ---
ATLAS_WAS=
atlas_off() { ATLAS_WAS=$(ra 'grep -o "atlas_enabled\" value=\"[a-z]*" shared_prefs/bloodborne.xml' | sed 's/.*=.//'); echo "   atlas was: ${ATLAS_WAS:-?}"
  ad shell "run-as $P sed -i 's/\(atlas_enabled. value=.\)true/\1false/' shared_prefs/bloodborne.xml"; }
atlas_restore() { [ "$ATLAS_WAS" = true ] && ad shell "run-as $P sed -i 's/\(atlas_enabled. value=.\)false/\1true/' shared_prefs/bloodborne.xml"; ATLAS_WAS=; }

# --- files into / out of the test package (through /data/local/tmp; own file names only) ---
push_file() { # local file, path inside the package
  local f=$1 dest=$2 tmp=/data/local/tmp/bench-$$-$(basename "$2")
  ad push "$(cygpath -w "$f")" $tmp >/dev/null || return 1
  ad shell "run-as $P sh -c 'mkdir -p $(dirname "$dest") && cp $tmp $dest'"; ad shell rm -f $tmp
  [ "$(ra "wc -c < $dest")" = "$(wc -c < "$f" | tr -d ' ')" ] || { echo "   push of $f failed"; return 1; }
}
pull_file() { ad exec-out "run-as $P cat $1" > "$2"; }
save_files() { ls "$SAVE_DIR" 2>/dev/null | grep -v -e '^manifest\.sha256$' -e '^README\.md$'; }
check_save() { [ -f "$SAVE_DIR/manifest.sha256" ] || { echo "   no $SAVE_DIR/manifest.sha256"; return 1; }; (cd "$SAVE_DIR" && sha256sum -c manifest.sha256 >/dev/null 2>&1) || { echo "   $SAVE_DIR does not match its manifest.sha256 (changed or damaged)"; return 1; }; }
stage_save() { # the bench save: staged once per session in the package, copied over the game's save dir before each run
  local f n=0
  [ -n "$(save_files)" ] || { echo "   no test save in $SAVE_DIR (the run starts from the package's current save)"; return 0; }
  check_save || return 1
  ra "[ -d files/bbport/user/savedata-prebench ] || cp -r files/bbport/user/savedata files/bbport/user/savedata-prebench; rm -rf files/bbport/user/savedata-bench; mkdir -p files/bbport/user/savedata-bench"
  for f in $(save_files); do push_file "$SAVE_DIR/$f" files/bbport/user/savedata-bench/$f || return 1; n=$((n+1)); done
  echo "   bench save '$SAVE' staged: $n files"
}
restore_save() { [ -n "$(save_files)" ] || return 0
  ra "mkdir -p $SAVE_REL; rm -f $SAVE_REL/*; cp files/bbport/user/savedata-bench/* $SAVE_REL/"; }

# --- the user's own state of the test package: ab.env, bbport.ini and the save files, copied before the first change and put back exactly ---
USB=$BB_OUT/bench/userstate-$(date +%Y%m%d-%H%M%S) USB_DONE=0
backup_user_state() {
  [ $USB_DONE = 1 ] && return 0
  mkdir -p "$USB/save"
  pull_file files/bbport/ab.env "$USB/ab.env"; pull_file files/bbport/bbport.ini "$USB/bbport.ini"
  local f n=0
  for f in $(ra "ls $SAVE_REL"); do pull_file "$SAVE_REL/$f" "$USB/save/$f"; n=$((n+1)); done
  if [ -s "$USB/ab.env" ] && [ -s "$USB/bbport.ini" ]; then
    echo "   user state backed up in $USB: ab.env, bbport.ini, $n save files"; USB_DONE=1
  else echo "   could not back up ab.env/bbport.ini; stop"; return 1; fi
}
restore_user_state() {
  [ $USB_DONE = 1 ] || return 0
  push_file "$USB/ab.env" files/bbport/ab.env; push_file "$USB/bbport.ini" files/bbport/bbport.ini
  # The test package must keep its BB_AOT line (the original benchrun.sh leaves ab.env without it when it cleans up): put it back when the backup lacks it.
  if ! ra "grep -q BB_AOT files/bbport/ab.env" 2>/dev/null; then
    ra "echo export BB_AOT=/data/data/$P/files/bbport/aot-test/libbbaot.so\; > files/bbport/ab.env; echo true >> files/bbport/ab.env"
    echo "   ab.env had no BB_AOT line (another script's cleanup): written back"
  fi
  if ls "$USB"/save/* >/dev/null 2>&1; then
    ra "mkdir -p $SAVE_REL; rm -f $SAVE_REL/*"
    local f; for f in "$USB"/save/*; do push_file "$f" $SAVE_REL/$(basename "$f"); done
  fi
  echo "   user state restored (ab.env $(ra 'wc -c < files/bbport/ab.env') bytes, bbport.ini $(ra 'wc -c < files/bbport/bbport.ini') bytes, save $(ra "ls $SAVE_REL" | wc -l) files)"
  USB_DONE=0
}

APK=${APK:-$(ls -t "$BB_OUT"/*/*"${P##*.}"*.apk "$BB_OUT"/*"${P##*.}"*.apk 2>/dev/null | head -1)}
prep() {
  backup_user_state || return 1
  [ -n "$APK" ] && [ -f "$APK" ] || { echo "   no APK (build one with tools/dev/build-apk.sh or set APK=)"; return 1; }
  case "$(basename "$APK")" in *"${P##*.}"*) ;; *) echo "   refusing $APK: not a test APK (its name lacks '${P##*.}')"; return 1;; esac
  echo "   install: $(ad install -r -t "$(cygpath -w "$APK")" | tail -1)"
  echo "   version: $(sh_ "dumpsys package $P | grep -m1 versionName" | sed 's/.*=//')"
  base_settings
}
push_bench_files() { # the route and the input sequence into files/bbport/bench/
  ra "mkdir -p $BDIR"
  if [ -n "$STOPS" ]; then
    [ -f "$STOPS" ] || { echo "   no stops route $STOPS (record one: benchrun.sh --record stops NAME)"; return 1; }
    push_file "$STOPS" $BDIR/stops.bbstops || return 1
    return 0
  fi
  if [ "${NOCAM:-0}" != 1 ]; then [ -f "$CAM" ] || { echo "   no camera path $CAM (record one: benchrun.sh --record cam route)"; return 1; }; push_file "$CAM" $BDIR/route.bbcam || return 1; fi
  if [ "${NOINPUT:-0}" != 1 ] && [ -f "$INPUT" ]; then push_file "$INPUT" $BDIR/boss.bbinput || return 1; else NOINPUT=1; fi
}

held=0
cleanup() { if [ $held = 1 ]; then stopg; ini_restore; atlas_restore; restore_user_state; bb_lock_release $O; held=0; fi; }
trap 'echo "   killed $(date +%T)"; cleanup; exit 1' TERM INT HUP
take_lock() { # purpose
  while :; do
    wait_batt; cool
    bb_lock_wait $O 45 "$1" 240 || { echo "no lock; stop"; exit 1; }
    held=1
    gate_ok && return 0
    echo "   gate dropped after lock ($(gate))"; bb_lock_release $O; held=0
  done
}

csv_from_log() { # NAME: NAME-bench.log -> NAME-bench.csv, appended to bench-all.csv
  local name=$1 out=$R/$1-bench.csv
  echo "run,window,frames,dur_s,fps,low1_fps,p99_ms,sd_ms,max_ms,gpu_busy_pct,gpu_kgsl_pct,gpuclk_mhz" > "$out"
  grep -a '^bench: summary ' "$R/$name-bench.log" | awk -v run="$name" '{ for (i=3;i<=NF;i++) { split($i,kv,"="); v[kv[1]]=kv[2] }
    printf "%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s\n", run, v["window"], v["frames"], v["dur_s"], v["fps"], v["low1_fps"], v["p99_ms"], v["sd_ms"], v["max_ms"], v["gpu_busy_pct"], v["gpu_kgsl_pct"], v["gpuclk_mhz"] }' >> "$out"
  [ -f "$R/bench-all.csv" ] || head -1 "$out" > "$R/bench-all.csv"
  tail -n +2 "$out" >> "$R/bench-all.csv"
}

run_bench() { # NAME "ENV"
  local name=$1 env=$2 out=$R/$1 t0 shots_seen=0 n done_=0 why="" first lines lap poll=5
  echo "== $name: $env ($(date +%T))"
  stopg; sleep 3
  push_bench_files || return 1
  restore_save
  local benv="BB_BENCH_NOSTATS=1"  # no BB_FRAME_STATS: its 10 s memory report hitches (cpu.md); measure like normal play
  if [ -n "$STOPS" ]; then
    benv="$benv BB_BENCH_STOPS=play:stops.bbstops BB_BENCH_LAPS=$LAPS BB_BENCH_STOP_S=$STOP_S BB_BENCH_SETTLE_S=$STOP_SETTLE_S BB_BENCH_ORBIT_RX=$ORBIT_RX"
    # the route takes laps * stops * (settle + window); BENCH_TIMEOUT is the minimum
    local need=$(( LAPS * $(grep -c "^stop " "$STOPS") * (STOP_S + STOP_SETTLE_S) + 180 ))
    [ $need -gt $BENCH_TIMEOUT ] && BENCH_TIMEOUT=$need
  else
    [ "${NOCAM:-0}" != 1 ] && benv="$benv BB_BENCH_CAM=play:route.bbcam BB_BENCH_LAPS=$LAPS"
    [ "${NOINPUT:-0}" != 1 ] && benv="$benv BB_BENCH_INPUT=play:boss.bbinput"
  fi
  [ -n "$SHOTS" ] && benv="$benv BB_BENCH_SHOTS=$SHOTS BB_BENCH_SHOT_HOLD_MS=$SHOT_HOLD_MS"
  [ "${FRAME_LOG:-0}" = 1 ] && benv="$benv BB_FRAME_LOG=/data/data/$P/files/bbport/logs/frames.csv"
  # TL=input|lap1|all: BB_TIMELINE of that bench window (BB_TIMELINE_WINDOWS), pulled to runs/NAME-tl.txt
  [ -n "${TL:-}" ] && benv="$benv BB_TIMELINE=/data/data/$P/files/bbport/tl.txt BB_TIMELINE_WINDOWS=$TL BB_TIMELINE_CAP=${TL_CAP:-3500000}"
  setenv "$benv $env" > "$out-env.txt"
  ra "od -c files/bbport/ab.env" > "$out-env-od.txt"
  if grep -qF '\r' "$out-env-od.txt" || grep -q '^export ;' "$out-env.txt"; then echo "   ab.env is malformed; run skipped"; return 1; fi
  pad "lx=128 ly=128 rx=128 ry=128"
  ad shell input keyevent KEYCODE_WAKEUP
  ad logcat -c
  echo "gate $(gate) xo $(xo) $(date +%T)" > "$out-gate.txt"
  launch; sleep $BOOT_S
  eval "$NAV"
  sleep $SETTLE_S
  first=$(ra 'grep -a "^bench: " files/bbport/logs/android-game.log | head -3')
  case "$first" in
    *"bench: on"*) ;;
    *) echo "   the game did not report 'bench: on' (is the APK a build with this branch, and libbbaot.so with the BBSC hook catalog?):"; echo "$first";;
  esac
  pad "bench_go"; sleep 1; pad "lx=128 ly=128 rx=128 ry=128"
  t0=$(date +%s)
  [ -n "$SHOTS" ] && poll=1
  while :; do
    lines=$(ra 'grep -a "^bench: " files/bbport/logs/android-game.log')
    n=$(printf '%s\n' "$lines" | grep -c '^bench: shot ')
    while [ $shots_seen -lt $n ]; do
      shots_seen=$((shots_seen+1))
      lap=$(printf '%s\n' "$lines" | grep '^bench: shot ' | sed -n "${shots_seen}p" | sed 's/.* lap \([0-9]*\).*/\1/')
      shot "$out-shot-${lap:-1}-$shots_seen.png"; echo "   shot $shots_seen (lap ${lap:-1})"
    done
    printf '%s\n' "$lines" | grep -q '^bench: done' && { done_=1; break; }
    [ -z "$(gpid)" ] && { why="the game process is gone"; break; }
    [ $(( $(date +%s)-t0 )) -gt $BENCH_TIMEOUT ] && { why="timeout after $BENCH_TIMEOUT s"; break; }
    have_dev || { why="device lost"; break; }
    sleep $poll
  done
  sleep 2
  ra 'grep -a "^bench: " files/bbport/logs/android-game.log' > "$out-bench.log"
  ra 'cat files/bbport/logs/android-game.log' > "$out-game.log"
  [ "${FRAME_LOG:-0}" = 1 ] && ra 'cat files/bbport/logs/frames.csv' > "$out-frames.csv"
  if [ -n "${TL:-}" ]; then sleep 3; pull_file files/bbport/tl.txt "$out-tl.txt"; ra 'rm -f files/bbport/tl.txt'; fi
  ad logcat -d > "$out-logcat.txt"
  echo "xo_end $(xo) gate_end $(gate) done=$done_ ${why:+why=$why}" >> "$out-gate.txt"
  stopg
  if [ $done_ = 1 ]; then
    csv_from_log "$name"
    echo "   done; $out-bench.csv:"; cat "$out-bench.csv"
  else
    echo "   NOT FINISHED: $why (see $out-bench.log and $out-game.log)"; return 3
  fi
}

record_session() { # cam|input|both|stops NAME
  local kind=${1:-} name=${2:-} benv="BB_FRAME_STATS=1" t0 want=0 got=0
  case $kind in cam|both) benv="$benv BB_BENCH_CAM=record:$name.bbcam"; want=$((want+1));; esac
  case $kind in input|both) benv="$benv BB_BENCH_INPUT=record:$name.bbinput"; want=$((want+1));; esac
  case $kind in stops) benv="$benv BB_BENCH_STOPS=record:$name.bbstops"; want=1;; esac
  if [ $want = 0 ] || [ -z "$name" ]; then echo "usage: benchrun.sh --record cam|input|both|stops NAME"; exit 1; fi
  take_lock "bench: recording a route by hand (test package only)"
  prep || { cleanup; exit 1; }
  [ "${FREECAM:-0}" = 1 ] || [ "$kind" = stops ] && ini_set debug_camera 1   # a stops recording flies the free camera
  [ "$kind" = stops ] && ini_set cheat_health 1                                 # and the hunter must not die while it stands there
  stopg; sleep 3
  stage_save && restore_save
  ra "mkdir -p $BDIR; rm -f $BDIR/$name.bbcam $BDIR/$name.bbinput $BDIR/$name.bbstops"
  setenv "$benv" > /dev/null
  pad "lx=128 ly=128 rx=128 ry=128"
  ad shell input keyevent KEYCODE_WAKEUP
  launch
  if [ "$kind" = stops ]; then cat <<MSG
   The game is starting. On the device: load the test save and stand where the route should begin.
   Fly with the free camera (Cross + L3 toggles it) to a spot to measure. Hold L3 + Triangle for 0.5 s: the hunter is put where the camera
   is, the view goes back to the hunter and the spot is saved as the next stop ("bench: stop N saved", toast on screen). Cross + L3 again
   to fly on, repeat. Hold L3 + R3 for 1.5 s and let go to finish: the stops are written ("bench: record stops stop").
   This script waits up to 35 minutes for that line, then copies the file to $ROUTES/$name.bbstops (commit it as described in CONTRIBUTING.md).
MSG
  else cat <<MSG
   The game is starting. On the device: load the test save and stand where the route should begin.
   Hold L3 + R3 (both stick clicks) for 1.5 s, then let go: recording starts ("bench: recording" in the log).
   Fly the route (or play), hold L3 + R3 again for 1.5 s and let go: it stops and writes the file(s).
   With FREECAM=1 the game's free camera is available (toggle it with Cross + L3).
   This script waits up to 35 minutes for the stop line, then copies the file(s) to $ROUTES (commit them as described in CONTRIBUTING.md).
MSG
  fi
  t0=$(date +%s)
  while :; do
    got=$(ra 'grep -a "^bench: record .* stop" files/bbport/logs/android-game.log' | grep -c 'wrote\|nothing written\|FAILED')
    [ "$got" -ge $want ] && break
    [ -z "$(gpid)" ] && [ $(( $(date +%s)-t0 )) -gt 120 ] && { echo "   the game is gone"; break; }
    [ $(( $(date +%s)-t0 )) -gt 2100 ] && { echo "   time is up"; break; }
    have_dev || { echo "   device lost"; break; }
    sleep 5
  done
  ra 'grep -a "^bench: " files/bbport/logs/android-game.log' | tee "$R/record-$name.log"
  case $kind in cam|both) pull_file $BDIR/$name.bbcam "$ROUTES/$name.bbcam"; if [ -s "$ROUTES/$name.bbcam" ]; then echo "   -> $ROUTES/$name.bbcam"; else echo "   no camera file"; rm -f "$ROUTES/$name.bbcam"; fi;; esac
  case $kind in stops) pull_file $BDIR/$name.bbstops "$ROUTES/$name.bbstops"; if [ -s "$ROUTES/$name.bbstops" ]; then echo "   -> $ROUTES/$name.bbstops"; else echo "   no stops file"; rm -f "$ROUTES/$name.bbstops"; fi;; esac
  case $kind in input|both) pull_file $BDIR/$name.bbinput "$ROUTES/$name.bbinput"; if [ -s "$ROUTES/$name.bbinput" ]; then echo "   -> $ROUTES/$name.bbinput"; else echo "   no input file"; rm -f "$ROUTES/$name.bbinput"; fi;; esac
  cleanup
}

pull_save() { # NAME: the package's current save -> saves/NAME (a new reference save; never run this on a save you play)
  local name=${1:-} dir f n=0
  [ -n "$name" ] || { echo "usage: benchrun.sh --pull-save NAME  (writes saves/NAME; then write its manifest.sha256 and README.md)"; exit 1; }
  dir=$BB_DEV_DIR/saves/$name
  [ -n "$(gpid)" ] && { echo "the game is running; stop it first (the save is written while it plays)"; exit 1; }
  [ -e "$dir" ] && { echo "$dir already exists; pick a new name (reference saves are never overwritten)"; exit 1; }
  mkdir -p "$dir"
  for f in $(ra "ls $SAVE_REL"); do pull_file "$SAVE_REL/$f" "$dir/$f"; n=$((n+1)); done
  (cd "$dir" && sha256sum $(ls | grep -v -e '^manifest\.sha256$' -e '^README\.md$') > manifest.sha256)
  echo "pulled $n files into $dir: $(ls "$dir" | tr '
' ' ')"
  echo "now write $dir/README.md (in-game place, character state, the route that uses it) and add it to saves/README.md"
}

# ---- main ----
case "${1:-}" in
  --record) shift; record_session "$@"; exit 0;;
  --pull-save) shift; pull_save "$@"; exit 0;;
  --check-save) check_save && echo "save '$SAVE' matches its manifest.sha256" && exit 0; exit 1;;
  -h|--help) sed -n '2,32p' "$0"; exit 0;;
esac
if [ "${1:-}" = --queue ]; then
  q=$2; set --
  while IFS='|' read -r n e; do n=$(printf %s "$n" | tr -d '\r'); e=$(printf %s "$e" | tr -d '\r'); [ -z "$n" ] && continue; [ -f "$R/$n-bench.csv" ] && continue; set -- "$@" "$n" "$e"; done < "$q"
  echo "queue: $(( $# / 2 )) runs left"
fi
[ $# -ge 1 ] || { sed -n '2,32p' "$0"; exit 1; }
while [ $# -ge 1 ]; do
  name=$1 env=${2:-}; shift; [ $# -ge 1 ] && shift
  take_lock "bench: in-game benchmark runs (test package only)"
  prep || { cleanup; exit 1; }
  atlas_off
  stage_save || { cleanup; exit 1; }
  have_dev || { echo "   device $S lost before $name; stop"; cleanup; exit 2; }
  run_bench "$name" "$env"
  rc=$?
  cleanup   # force-stop, settings and Atlas back, ab.env reset, lock released
  [ $rc = 3 ] && continue
  [ $rc != 0 ] && { echo "run $name failed ($rc); stop"; exit $rc; }
done
echo "bench done $(date +%T)"
