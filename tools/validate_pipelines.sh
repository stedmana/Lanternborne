#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Pipeline validation gate (from Lantern Engine, tools/validate_pipelines.sh, S5-47): the game on Mesa's
# software Vulkan driver (lavapipe) with the Khronos validation layer, so what the shader compiler and the
# pipeline cache hand a GPU driver is proven valid Vulkan before a release. Phone drivers (Adreno's own,
# Turnip) end the process or misdraw on invalid usage that desktop drivers let pass; lavapipe plus the layer
# reports it on any PC, WSL included.
#
#   tools/validate_pipelines.sh <phase> [seconds]
#
# Phases, in this order the first time:
#   profile  an empty cache: the game writes this GPU's shader profile (run it, then warmup or play)
#   warmup   a start that builds every cached pipeline under validation (after one play run)
#   play     a start from an empty cache: pipelines compiled in play, under validation
# Lantern's "seed" phase (a player's cache recompiled with bb-shader-lab) is left out: Android has no shader
# lab yet. A player's cache folder can still be checked by copying it to $work/gpu/cache/ and running warmup.
#
# What it covers: the shader recompiler, the pipeline cache and every pipeline the desktop (glibc, x86-64) build
# makes. What it does not: the Android-only paths (Adreno/Turnip workarounds, the AHB swapchain, the ARM64 SRT
# interpreter); those need a phone with the validation layer (adb: debug.vulkan.layers).
#
# Needs: the desktop build (build.sh: out/bb-probe, out/gpu), mesa-vulkan-drivers and vulkan-validationlayers
# (Ubuntu: apt-get install mesa-vulkan-drivers vulkan-validationlayers), BB_GAME_DIR (the player's game folder),
# a display (DISPLAY, or WSLg). Writes only under $BB_VALIDATE_DIR (default /tmp/bb-validate).
#
# Result: "validation errors: N" with the most frequent VUIDs; exit status 0 when N is 0, 1 otherwise, 2 for a
# usage error. A release should have 0 in both warmup and play.
set -uo pipefail
phase=${1:-warmup}
seconds=${2:-300}
root=$(cd -- "$(dirname -- "$0")/.." && pwd)
work=${BB_VALIDATE_DIR:-/tmp/bb-validate}
cache=$work/gpu/cache
: "${BB_GAME_DIR:?set BB_GAME_DIR to the game folder}"
mkdir -p "$work/data" "$cache"
export BB_DATA_DIR=$work/data BB_GPU_USER_DIR=$work/gpu BB_UPSCALER=none
export SDL_VIDEODRIVER=${SDL_VIDEODRIVER:-x11} DISPLAY=${DISPLAY:-:0}

case $phase in
profile)
    rm -rf "$cache"
    mkdir -p "$cache"
    ;;
play)
    # An empty cache that keeps the profile (the game folder's own: */profile.*).
    keep=$(mktemp -d)
    found=0
    for folder in "$cache"/*/; do
        [[ -d $folder ]] || continue
        name=$(basename -- "$folder")
        for profile in "$folder"profile.*; do
            [[ -f $profile ]] || continue
            mkdir -p "$keep/$name" && cp "$profile" "$keep/$name/" && found=1
        done
    done
    (( found )) || { rm -rf "$keep"; echo "run the profile phase first"; exit 2; }
    rm -rf "$cache"
    mv "$keep" "$cache"
    ;;
warmup) ;;
*) echo "phase: profile, warmup or play"; exit 2 ;;
esac

validating=0
if [[ $phase == warmup || $phase == play ]]; then
    validating=1
    export VK_LOADER_LAYERS_ENABLE='*validation'
    export VK_LAYER_SETTINGS_PATH=$work/vk_layer_settings.txt
    cat > "$VK_LAYER_SETTINGS_PATH" <<SETTINGS
khronos_validation.validate_core = true
khronos_validation.validate_sync = false
khronos_validation.thread_safety = true
khronos_validation.report_flags = error
khronos_validation.debug_action = VK_DBG_LAYER_ACTION_LOG_MSG
khronos_validation.log_filename = $work/validation.txt
khronos_validation.enable_message_limit = true
khronos_validation.duplicate_message_limit = 1000
SETTINGS
    rm -f "$work/validation.txt"
fi
cd "$root"
# run.sh --software picks lavapipe (VK_DRIVER_FILES) and turns implicit layers off; the validation layer is
# enabled explicitly above.
timeout --signal=KILL "$seconds" bash run.sh --software > "$work/$phase.log" 2>&1
echo "game exit $? ($phase); log $work/$phase.log"
grep -E 'GPU cache|^GPU: [^ ]+ .*driver|STOP' "$work/$phase.log" | head -12
(( validating )) || exit 0
errors=0
if [[ -f $work/validation.txt ]]; then
    errors=$(grep -c 'Validation Error' "$work/validation.txt")
    echo "validation errors: $errors ($work/validation.txt)"
    grep -o 'VUID-[A-Za-z0-9_-]*' "$work/validation.txt" | sort | uniq -c | sort -rn | head -20
else
    echo "validation errors: 0"
fi
(( errors == 0 ))
