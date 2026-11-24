#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Host check of the lifter (Linux/WSL, g++ >= 11, python3, spirv-val from spirv-tools):
#   tools/lifter_lab/run.sh <CUSA03173 folder> [work dir] [profile]
# Builds tools/lifter_lab/lifter_lab against gpu/shim/lifter, lifts every program of the game's
# shader bundles (read in place, never copied) and runs spirv-val (Vulkan 1.3) on every module.
# The lifted modules go to <work dir> (default /tmp/lifter_lab), outside the repository.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../.." && pwd)"
game="${1:?usage: run.sh <CUSA03173 folder> [work dir] [profile]}"
work="${2:-/tmp/lifter_lab}"
profile="${3:-turnip}"
mkdir -p "$work"
g++ -std=c++20 -O2 -Wall -Wextra -Wno-unused-parameter -o "$work/lifter_lab" \
    -I"$root/gpu/shim" \
    -I"$root/gpu/third_party/sirit/externals/SPIRV-Headers/include" \
    "$here/lifter_lab.cpp" "$root"/gpu/shim/lifter/gcn_decode.cpp "$root"/gpu/shim/lifter/lift*.cpp
out="$work/$profile"
rm -rf "$out"
python3 "$here/stream_programs.py" "$game" | "$work/lifter_lab" "$out" --profile "$profile"
if ! command -v spirv-val >/dev/null; then
    echo "spirv-val not found (apt install spirv-tools): modules not validated"
    exit 0
fi
# Dword uniform buffers need uniformBufferStandardLayout (the renderer requires it for them).
val_flags=(--target-env vulkan1.3)
if [ "$profile" = turnip-ubo ]; then
    val_flags+=(--uniform-buffer-standard-layout)
fi
pass=0
fail=0
: > "$work/$profile-spirv-val.txt"
for f in "$out"/*.spv; do
    if msg="$(spirv-val "${val_flags[@]}" "$f" 2>&1)"; then
        pass=$((pass + 1))
    else
        fail=$((fail + 1))
        printf '%s: %s\n' "$(basename "$f")" "$(printf '%s' "$msg" | head -n 2 | tr '\n' ' ')" >> "$work/$profile-spirv-val.txt"
    fi
done
echo "spirv-val (vulkan1.3): $pass pass, $fail fail (details: $work/$profile-spirv-val.txt)"
