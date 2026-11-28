#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# shotcheck.sh: screenshot regression check on a device (TEST package only, BB_PKG).
#
# Plays the standard camera route (walk.bbcam) once with BB_BENCH_SHOTS at fixed points, takes a screenshot where the camera stands
# still, stores the shots under sets/<LABEL>/ and compares them with reference runs (imgdiff.py: ffmpeg's SSIM plus a 64x36 tile
# difference and an edge-detail ratio; needs ffmpeg on PATH, no PIL/numpy). A missing object, a black patch or a wrong effect
# lights tiles up; the same settings twice agree. The stills are game screenshots: sets/ lives under $BB_SHOTS (default
# $BB_OUT/shots) and is never committed.
#
#   bash shotcheck.sh run LABEL "SETTINGS" ["GAME ENV"]     play and store sets/LABEL/shot-N.png   (SETTINGS: bbport.ini keys, e.g. "model_lod=0")
#   bash shotcheck.sh check REF LABEL "SETTINGS" ["ENV"]    run LABEL (as above), then compare with the set REF; exit 1 on a difference
#   bash shotcheck.sh compare REF LABEL                     compare two stored sets (no device needed)
#
# SETTINGS are added to the benchmark's base settings (preset=3, gsr2, 60 fps, show_fps=0 ...); they are put back afterwards, together with
# ab.env, bbport.ini and the save files (benchrun.sh backs them up first).
# Environment: SHOTS (default "6,18,30,42,54,66,78": seconds into the 88 s route), HOLD_MS (4000), AOT=official|test (official: the app-built library; test: files/bbport/aot-test/libbbaot.so
# of the test package), APK=<apk>. How "different" is decided (compare; calibration: CONTRIBUTING.md):
#   - detail ratio: the edge energy of a shot divided by the mean of the reference runs' (imgdiff.py). Model detail (model_lod=2: foliage,
#     props, far models simpler or gone) lowers it in every shot; run-to-run noise (grain, TAA, moving enemies) does not. The run differs when
#     the mean over the shots is below DETAIL_MEAN (0.93; same settings: 0.96..1.04, model_lod=2: 0.89).
#   - broken shot: more than TILES_BROKEN (120) of the 2304 tiles of a 64x36 grid differ by more than TILE (12) from every reference run
#     (a black patch, a missing character, a corrupted effect), or SSIM below SSIM_BROKEN (0.60), or a detail ratio below DETAIL_SHOT (0.75).
#   More reference runs of the same settings (REF1,REF2,...) make it less noisy.
HERE=$(cd -- "$(dirname -- "$0")" && pwd)
. "$HERE/../lib.sh"
export MSYS_NO_PATHCONV=1 BB_LOCK_OWNER=${BB_LOCK_OWNER:-shotcheck}
BENCH=$HERE/../bench
W=${BB_SHOTS:-$BB_OUT/shots}; mkdir -p "$W"; cd "$W" || exit 1
SHOTS=${SHOTS:-6,18,30,42,54,66,78} HOLD_MS=${HOLD_MS:-4000}
TILE=${TILE:-12} TILES_BROKEN=${TILES_BROKEN:-120} SSIM_BROKEN=${SSIM_BROKEN:-0.60} DETAIL_SHOT=${DETAIL_SHOT:-0.75} DETAIL_MEAN=${DETAIL_MEAN:-0.93}
P=$BB_PKG
case "${AOT:-official}" in
  official) aot=/data/data/$P/files/bbport/aot/libbbaot.so ;;
  test) aot=/data/data/$P/files/bbport/aot-test/libbbaot.so ;;
  *) echo "AOT=official|test"; exit 1 ;;
esac

run_set() { # LABEL "SETTINGS" ["ENV"]
  local label=$1 settings=$2 env=${3:-} dir=sets/$1 n
  mkdir -p "$dir" runs
  rm -f runs/shot-$label-*
  # No draws skipped while a pipeline still compiles (the first lap compiles everything), so the stills show the complete frame.
  SHOTS=$SHOTS SHOT_HOLD_MS=$HOLD_MS CAM=$BENCH/routes/walk.bbcam NOINPUT=1 LAPS=1 \
    BASE_KV="preset=3 output_res=native upscaler=gsr2 aspect_ratio=auto fps_limit=60 frame_generation=0 gpu_driver=auto hdr_output=0 lsfg_multiplier=0 show_fps=0 $settings" \
    BB_RUNS=$PWD/runs bash "$BENCH/benchrun.sh" "shot-$label" "BB_AOT=$aot BB_SKIP_UNCOMPILED=0 $env" || { echo "run $label failed"; return 1; }
  n=0
  for f in runs/shot-$label-shot-*.png; do
    [ -f "$f" ] || continue
    n=$((n+1)); cp "$f" "$dir/shot-$n.png"
  done
  cp runs/shot-$label-game.log "$dir/game.log" 2>/dev/null
  printf 'settings: %s\nenv: %s\nshots: %s\napk: %s\nwhen: %s\n' "$settings" "$env" "$SHOTS" "${APK:-newest}" "$(date '+%F %T')" > "$dir/info.txt"
  want=$(( $(printf '%s' "$SHOTS" | tr -cd ',' | wc -c) + 1 ))
  echo "== set $label: $n of $want shots in $dir"
  [ "$n" = "$want" ]
}

compare_sets() { # REF[,REF2,...] LABEL: REF may be several runs of the same settings (more references = less noise)
  local refs=$1 new=sets/$2 i bad=0 line ssim tiles ratio r first rr args flag sum=0 n=0 mean
  IFS=, read -r -a rr <<<"$refs"; first=${rr[0]}
  [ -d "sets/$first" ] && [ -d "$new" ] || { echo "no such set: sets/$first or $new"; return 2; }
  echo "== compare $2 against ${refs}: a shot is BROKEN when more than $TILES_BROKEN of 2304 tiles differ by > $TILE from every reference, its SSIM is below $SSIM_BROKEN or its detail ratio below $DETAIL_SHOT; the run differs when a shot is broken or the mean detail ratio is below $DETAIL_MEAN"
  for r in sets/$first/shot-*.png; do
    i=${r##*shot-}; i=${i%.png}
    if [ ! -f "$new/shot-$i.png" ]; then echo "  shot $i: MISSING in $2"; bad=$((bad+1)); continue; fi
    args=(); for x in "${rr[@]}"; do [ -f "sets/$x/shot-$i.png" ] && args+=("sets/$x/shot-$i.png"); done
    line=$(python3 -I "$HERE/imgdiff.py" "$new/shot-$i.png" "${args[@]}" --tile "$TILE") || { echo "  shot $i: imgdiff failed"; bad=$((bad+1)); continue; }
    ssim=${line#ssim=}; ssim=${ssim%% *}; tiles=${line#*tiles=}; tiles=${tiles%% *}; ratio=${line##*detail_ratio=}
    sum=$(awk -v a="$sum" -v b="$ratio" 'BEGIN{print a+b}'); n=$((n+1))
    flag=ok
    if [ "$tiles" -gt "$TILES_BROKEN" ] || awk -v s="$ssim" -v m="$SSIM_BROKEN" -v d="$ratio" -v dm="$DETAIL_SHOT" 'BEGIN{exit !(s<m || d<dm)}'; then flag=BROKEN; bad=$((bad+1)); fi
    echo "  shot $i: $flag  $line"
  done
  mean=$(awk -v a="$sum" -v n="$n" 'BEGIN{printf "%.3f", n ? a/n : 0}')
  if awk -v m="$mean" -v t="$DETAIL_MEAN" 'BEGIN{exit !(m<t)}'; then bad=$((bad+1)); echo "  mean detail ratio $mean < $DETAIL_MEAN: less model/texture detail than the reference (lower LOD, missing geometry)"; else echo "  mean detail ratio $mean"; fi
  [ $bad = 0 ] && echo "== $2 matches $refs" || echo "== $2 DIFFERS from $refs ($bad finding(s))"
  [ $bad = 0 ]
}

case "${1:-}" in
  run) shift; [ $# -ge 2 ] || { sed -n '2,25p' "$0"; exit 1; }; run_set "$@" ;;
  check) shift; [ $# -ge 3 ] || { sed -n '2,25p' "$0"; exit 1; }; ref=$1; shift; run_set "$@" && compare_sets "$ref" "$1" ;;
  compare) shift; compare_sets "$@" ;;
  *) sed -n '2,25p' "$0"; exit 1 ;;
esac
