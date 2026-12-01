#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Builds and runs every test that needs neither the phone, a GPU nor the game's files, and prints one PASS/FAIL/SKIP line per
# test and a summary. x86-64 Linux host (WSL): gcc/g++ (clang++ for the hook trampoline test), python3, a JDK for the Java suites.
#
#   bash tests/run_all.sh [--only REGEX] [--list] [--fail-fast] [--verbose] [--full]   (--full: the slow exhaustive variants)
#
# From Git Bash on the PC, bash run-tests.sh <worktree> (next to build-check.sh) syncs a worktree into WSL and calls this.
# Output (binaries, one log per test) goes to $BB_TESTS_OUT (default out/tests).
# Exit status: 0 when no test failed (a skipped test is not a failure; a known bug is marked expectedFailure in its test).
#
# What is NOT here (needs a GPU, the phone or the game): the Vulkan renderer tests (tests/test_scene_resolution.cpp, test_taa_shader.cpp,
# test_camera_motion.cpp, test_translation_memory.cpp, test_motion_shaders.cpp link libbbgpu and want a Vulkan device), test_online.c
# (the online module), test_guest_cpu.c (arm64 only) and everything that needs the game's files or the Rebuild Tool. tools/dev/run-device-tests.sh
# builds the renderer tests with the NDK and runs them on the phone. test_runtime.c, test_sema.c and the bb-probe of
# tests/test_probe.py are built here against stubs of the GPU library's bbgpu_* entry points (the x86 host runs the guest code itself).
set -uo pipefail
cd -- "$(dirname -- "$0")/.."
ROOT=$PWD
OUT=${BB_TESTS_OUT:-$ROOT/out/tests}
LOGS=$OUT/logs
only= list=0 failfast=0 verbose=0 full=0
while [[ $# -gt 0 ]]; do
    case $1 in
        --only) only=$2; shift ;;
        --list) list=1 ;;
        --fail-fast) failfast=1 ;;
        --verbose|-v) verbose=1 ;;
        --full) full=1 ;;
        *) echo "unknown option $1" >&2; exit 2 ;;
    esac
    shift
done
CC=${CC:-cc}; CXX=${CXX:-c++}
CFLAGS=(-std=c11 -O2 -g -Wall -Wextra -Werror -pthread)
CXXFLAGS=(-std=c++20 -O1 -g -Wall -Wextra -Werror -pthread)
mkdir -p "$OUT/bin" "$LOGS" out
# Tools the build-check setup installed (JDK for the Java suites, ninja/cmake for Zydis) and the dependency tree the repo's scripts expect.
for d in "$HOME/bbtools/jdk/bin" "$HOME/bbtools/bin"; do [[ -d $d ]] && PATH=$d:$PATH; done
for d in "$HOME"/bbtools/cmake-*/bin; do [[ -d $d ]] && PATH=$d:$PATH; done
export PATH
[[ -e .local-deps || ! -d $HOME/bbdeps/local-deps ]] || ln -sfn "$HOME/bbdeps/local-deps" .local-deps

# ---- known bugs: a failing test listed here is reported XFAIL (not a failure of the run); if it passes, XPASS (remove it) ----
declare -A XFAIL=(
    [thd_resend]="Lantern removed the resend of a request on a new connection (thd_session.cpp Perform); Android's copy still resends (see CONTRIBUTING.md, known failures)"
)

# ---- the registry ----
TESTS=()
declare -A DESC
reg() { TESTS+=("$1"); DESC[$1]=$2; }
bin() { printf '%s/bin/%s' "$OUT" "$1"; }

# Each t_<name> function returns 0 (pass), 1 (fail) or 77 (skip, with the reason in $SKIP_REASON).
SKIP_REASON=
skip() { SKIP_REASON=$1; return 77; }

reg mouse_input     "gamepad/mouse stick mapping (gpu/shim/mouse_input.h)"
t_mouse_input() { "$CXX" -std=c++20 -O2 -Wall -Wextra -Werror tests/test_mouse_input.cpp -o "$(bin mouse_input)" && "$(bin mouse_input)"; }

reg file_mods       "guest file operations on a mod overlay and writable saves (src/runtime_file.c)"
t_file_mods() { "$CC" "${CFLAGS[@]}" -Isrc tests/test_file_mods.c -o "$(bin file_mods)" && "$(bin file_mods)"; }

reg content         "AppContent lifecycle, profile, add-on folders (src/runtime_content.c)"
t_content() {
    "$CC" -std=c11 -D_GNU_SOURCE -O2 -g -Wall -Wextra -Werror -I. -Isrc tests/test_content.c src/runtime_content.c -o "$(bin content)" &&
        cp -f "$(bin content)" out/content-test && "$(bin content)"
}

reg atlas           "Hunter's Atlas publisher: position, menu, event flags, game status (src/runtime_atlas.c)"
t_atlas() { "$CC" "${CFLAGS[@]}" -Isrc tests/test_atlas.c -o "$(bin atlas)" && "$(bin atlas)"; }

# Host SDL3 (static, dummy video driver + virtual joystick), built once from the deps sources into ~/bbtests/.cache/sdl3 and shared by
# all worktrees; BB_HOST_SDL3=<prefix> or a system sdl3 (pkg-config) is used when there is one. Sets SDL_INC / SDL_LIB; returns 1 when there is none.
SDL_INC=() SDL_LIB=()
host_sdl3() {
    local prefix=${BB_HOST_SDL3:-}
    SDL_INC=() SDL_LIB=()
    if [[ -z $prefix ]]; then
        if pkg-config --exists sdl3 2>/dev/null; then
            read -r -a SDL_INC <<<"$(pkg-config --cflags sdl3)"; read -r -a SDL_LIB <<<"$(pkg-config --libs sdl3)"; return 0
        fi
        prefix=$HOME/bbtests/.cache/sdl3/prefix
        if [[ ! -f $prefix/lib/libSDL3.a ]]; then
            local src; src=$(ls -d "$HOME"/bbdeps/local-deps/android/bionic-src/SDL3-* 2>/dev/null | tail -n1)
            [[ -n $src && -x $(command -v cmake) && -x $(command -v ninja) ]] || return 1
            local b=$HOME/bbtests/.cache/sdl3/build; mkdir -p "$b"
            cmake -S "$src" -B "$b" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$prefix" -DSDL_SHARED=OFF -DSDL_STATIC=ON                 -DSDL_TESTS=OFF -DSDL_EXAMPLES=OFF -DSDL_UNIX_CONSOLE_BUILD=ON -DSDL_X11=OFF -DSDL_WAYLAND=OFF -DSDL_KMSDRM=OFF -DSDL_OPENGL=OFF                 -DSDL_OPENGLES=OFF -DSDL_VULKAN=OFF -DSDL_RENDER=OFF -DSDL_PIPEWIRE=OFF -DSDL_PULSEAUDIO=OFF -DSDL_ALSA=OFF -DSDL_JACK=OFF                 -DSDL_SNDIO=OFF -DSDL_LIBUDEV=OFF -DSDL_DBUS=OFF -DSDL_IBUS=OFF -DSDL_HIDAPI=ON -DSDL_HIDAPI_LIBUSB=OFF -DSDL_VIRTUAL_JOYSTICK=ON &&
                ninja -C "$b" && ninja -C "$b" install || return 1
        fi
    fi
    SDL_INC=(-I"$prefix/include"); SDL_LIB=("$prefix/lib/libSDL3.a" -ldl)
}

reg pad             "gamepad: pad file ABI, touchpad, controller mapping, keyboard/mouse bindings, camera, focus (src/runtime_pad.c; host SDL3)"
t_pad() {
    host_sdl3 || { skip "no host SDL3 (set BB_HOST_SDL3, or have build-check --setup's SDL3 source + cmake/ninja)"; return; }
    "$CC" "${CFLAGS[@]}" "${SDL_INC[@]}" -I. -Isrc tests/test_pad.c "${SDL_LIB[@]}" -lm -o "$(bin pad)" && SDL_VIDEODRIVER=dummy timeout 120 "$(bin pad)"
}

# The whole runtime (src/runtime*.c, the x86 host runs the guest itself) with the GPU library's bbgpu_* entry points stubbed (return 0): enough
# for test_runtime.c and test_sema.c, which build.sh --test links against the real libbbgpu. The binaries also go to out/ where
# tests/test_runtime.py and test_sema.py (Python wrappers) look for them.
RT_DIR=$OUT/runtime-host RT_READY=0
runtime_host_objs() {
    (( RT_READY )) && return 0
    host_sdl3 || { SKIP_REASON="no host SDL3"; return 1; }
    [[ -f third_party/LibAtrac9/C/src/libatrac9.h ]] || {
        local a; a=$(ls -d "$HOME"/bbbuild/*/third_party/LibAtrac9 2>/dev/null | head -n1)
        [[ -n $a ]] && mkdir -p third_party && ln -sfn "$a" third_party/LibAtrac9
    }
    [[ -f third_party/LibAtrac9/C/src/libatrac9.h ]] || { SKIP_REASON="no LibAtrac9 sources (the submodule; build-check checks it out in ~/bbbuild)"; return 1; }
    rm -rf "$RT_DIR"; mkdir -p "$RT_DIR"
    local s pids=() rc=0
    for s in src/runtime*.c third_party/LibAtrac9/C/src/*.c; do
        "$CC" -std=c11 -O2 -g -w -pthread "${SDL_INC[@]}" -I. -Isrc -c "$s" -o "$RT_DIR/$(basename "${s%.c}").o" & pids+=($!)
    done
    for s in "${pids[@]}"; do wait "$s" || rc=1; done
    (( rc == 0 )) || return 1
    # every bbgpu_/bbnet symbol the runtime imports and nothing here defines: a stub returning 0
    nm -u "$RT_DIR"/*.o | awk '{print $2}' | sort -u > "$RT_DIR/undef.txt"
    nm --defined-only "$RT_DIR"/*.o | awk '$2 ~ /[TDBR]/ {print $3}' | sort -u > "$RT_DIR/def.txt"
    { echo 'long bbgpu_stub_marker;'; comm -23 "$RT_DIR/undef.txt" "$RT_DIR/def.txt" | grep -E '^(bbgpu_|bbnet)' | sed 's/.*/long &() { return 0; }/'; } > "$RT_DIR/stubs.c"
    "$CC" -O1 -c "$RT_DIR/stubs.c" -o "$RT_DIR/zz_stubs.o" || return 1
    RT_READY=1
}
runtime_host_test() { # name source
    runtime_host_objs || { (( $? )) && [[ -n $SKIP_REASON ]] && return 77; return 1; }
    "$CC" -std=c11 -O2 -g -w -pthread -I. -Isrc -c "tests/test_$1.c" -o "$RT_DIR/test_$1.t" 2>&1 &&
        "$CC" -pthread -rdynamic "$RT_DIR"/*.o "$RT_DIR/test_$1.t" "${SDL_LIB[@]}" -lm -o "$(bin $1-test)" || return 1
}
reg net_threads     "host threads of the online module (src/runtime_thread.c)"
t_net_threads() { "$CC" "${CFLAGS[@]}" -I. -Isrc tests/test_net_threads.c src/runtime_thread.c src/runtime_cpu.c -o "$(bin net_threads)" && "$(bin net_threads)"; }

reg tex_home        "textures homed in the GPU (BB_TEX_HOME, src/runtime_memory.c)"
t_tex_home() { "$CC" "${CFLAGS[@]}" -I. -Isrc tests/test_tex_home.c src/runtime_memory.c -o "$(bin tex_home)" && "$(bin tex_home)"; }

reg uma_granules    "UMA granules: promotion, demotion, compaction under a hammer (BB_UMA), 256 KiB and 2 MiB"
t_uma_granules() {
    "$CC" "${CFLAGS[@]}" -I. -Isrc tests/test_uma_granules.c src/runtime_memory.c -o "$(bin uma_granules)" &&
        "$(bin uma_granules)" 256 && "$(bin uma_granules)" 2048
}

reg sync_stress     "guest semaphores and condition variables under many threads: 3 switch combinations plain + 1 under TSan (--full: all 32)"
t_sync_stress() {
    if (( full )); then OUT=$OUT/sync-stress bash tests/run_sync_stress.sh; return; fi
    local d=$OUT/sync-stress; mkdir -p "$d"
    local src=(tests/test_sync_stress.c src/runtime_sema.c src/runtime_mutex.c) rc=0 w p s k
    "$CC" -std=gnu11 -O2 -g -Wall -Wextra -Werror -pthread -Isrc "${src[@]}" -o "$d/plain" || return 1
    "$CC" -std=gnu11 -O1 -g -Wall -Wextra -pthread -fsanitize=thread -Isrc "${src[@]}" -o "$d/tsan" || return 1
    for combo in "plain 0 0 0 0" "plain 1 1 50 1" "plain 0 1 0 1" "tsan 1 0 0 0"; do
        read -r b w p s k <<<"$combo"
        run=("$d/$b"); [[ $b == tsan ]] && run=(setarch "$(uname -m)" -R "$d/$b")
        if BB_SEMA_WAKE_AFTER_UNLOCK=$w BB_SEMA_LOCK_PER_SEMA=$p BB_SEMA_SPIN_US=$s BB_COND_SKIP_IDLE=$k            TSAN_OPTIONS="halt_on_error=1 second_deadlock_stack=1" "${run[@]}" > "$d/log.txt" 2>&1; then echo "ok   $combo"
        else echo "FAIL $combo"; tail -30 "$d/log.txt"; rc=1; fi
    done
    return $rc
}

reg aot_native      "LSE atomics emulator and CPUID model of the native runtime (cpu/guest_cpu_atomics.h, guest_cpu_cpuid.h)"
t_aot_native() { "$CXX" "${CXXFLAGS[@]}" -Icpu tests/test_aot_native.cpp -o "$(bin aot_native)" && "$(bin aot_native)"; }

reg aot_strict      "AOT dispatcher: granular entries, misses log, strict mode, import-trap peephole (cpu/guest_cpu_aot.cpp)"
t_aot_strict() { "$CXX" "${CXXFLAGS[@]}" -Icpu -Isrc tests/test_aot_strict.cpp -ldl -o "$(bin aot_strict)" && "$(bin aot_strict)"; }

reg aot_variants    "AOT patch variants and native hook slots on synthetic tables (cpu/guest_cpu_aot.cpp)"
t_aot_variants() { "$CXX" "${CXXFLAGS[@]}" -Icpu -Isrc tests/test_aot_variants.cpp -ldl -o "$(bin aot_variants)" && "$(bin aot_variants)"; }

reg aot_patchers    "native hook-slot callbacks of the code patchers (frame rate, display, guest guards) vs the x86 stubs"
t_aot_patchers() { bash tests/run_aot_patchers_test.sh; }

reg guest_code_hooks "guest-code hook trampoline executed against fake game functions (needs Zydis: built once from the deps tree)"
t_guest_code_hooks() {
    [[ -f .local-deps/android/bionic-src/zydis-4.1.1/CMakeLists.txt ]] || pkg-config --exists zydis 2>/dev/null ||
        { skip "no Zydis (build-check --setup fetches its source into ~/bbdeps)"; return; }
    command -v ninja >/dev/null || { skip "no ninja"; return; }
    bash tests/run_guest_code_hooks_test.sh
}

reg writetrack      "write tracking: MERGE/DEFER/VERIFY region-state logic (buffer_cache/region_manager.h), plain and ASan/UBSan"
t_writetrack() { TMPDIR=$OUT bash tests/run_writetrack_test.sh; }

reg bench_path      "benchmark camera path file and interpolation (BB_BENCH_PATH)"
t_bench_path() { "$CXX" "${CXXFLAGS[@]}" -I. tests/test_bench_path.cpp -o "$(bin bench_path)" && "$(bin bench_path)"; }

reg isa_oracle      "x86 BMI1/LZCNT/POPCNT results and flags the AOT lifter must give (Intel SDM oracle, run against this CPU)"
t_isa_oracle() {
    grep -qE '\bbmi1\b' /proc/cpuinfo && grep -qE '\babm\b|\blzcnt\b' /proc/cpuinfo || { skip "host CPU lacks BMI1/LZCNT"; return; }
    "$CC" -std=c11 -O2 -g -Wall -Wextra tests/test_isa_flags_oracle.c -o "$(bin isa_oracle)" && "$(bin isa_oracle)"
}

reg cp_decoder      "PM4 command-processor decoder: registers, draws, dispatches, indirect buffers, malformed buffers (gpu/cp)"
t_cp_decoder() { "$CXX" "${CXXFLAGS[@]}" -UNDEBUG -Igpu/cp tests/test_cp_decoder.cpp gpu/cp/cp_decoder.cpp -o "$(bin cp_decoder)" && "$(bin cp_decoder)"; }

reg motion_history  "motion-vector history: ranges, restart, matching, capacity, jitter"
t_motion_history() { "$CXX" "${CXXFLAGS[@]}" -UNDEBUG -I. tests/test_motion_history.cpp -o "$(bin motion_history)" && "$(bin motion_history)"; }

reg ui_composition  "UI composition: menu without camera, HUD, FSR off, viewport scaling"
t_ui_composition() { "$CXX" "${CXXFLAGS[@]}" -UNDEBUG -I. tests/test_ui_composition.cpp -o "$(bin ui_composition)" && "$(bin ui_composition)"; }

reg settings        "bbport.ini keys: the menu saves keep other keys and the menu position (gpu/shim/bbport_settings.cpp)"
t_settings() { "$CXX" "${CXXFLAGS[@]}" -UNDEBUG -I. -Igpu/shim tests/test_settings.cpp gpu/shim/bbport_settings.cpp -o "$(bin settings)" && "$(bin settings)"; }

reg upscaler_support "saved FSR 4 choices are safe before the first frame; FSR 3.1 fallback"
t_upscaler_support() { "$CXX" -std=c++20 -O1 -g -UNDEBUG -Igpu/shim tests/test_upscaler_support.cpp gpu/shim/bbport_settings.cpp -o "$(bin upscaler_support)" && "$(bin upscaler_support)"; }

reg syntax          "every shell script parses (bash -n), every Python file compiles, every XML/JSON file of the repo is well-formed"
t_syntax() {
    local f bad=0 n=0
    while IFS= read -r f; do
        n=$((n+1)); bash -n "$f" 2>"$LOGS/syntax.err" || { echo "bash -n: $f"; cat "$LOGS/syntax.err"; bad=1; }
    done < <(git ls-files '*.sh' 2>/dev/null || find . -name '*.sh' -not -path './out/*' -not -path './.local-deps/*')
    echo "$n shell scripts"
    python3 - <<'PY' || bad=1
import ast, json, subprocess, sys
import xml.etree.ElementTree as ET
try:
    files = subprocess.run(['git', 'ls-files'], capture_output=True, text=True, check=True).stdout.splitlines()
except Exception:
    import pathlib
    files = [str(p) for p in pathlib.Path('.').rglob('*') if p.is_file() and not str(p).startswith(('out', '.local-deps', 'third_party', 'gpu/third_party'))]
bad = 0
counts = {'py': 0, 'xml': 0, 'json': 0}
for f in files:
    if not f or f.startswith(('gpu/third_party/', 'third_party/', 'tools/recomp/')):
        continue
    try:
        if f.endswith('.py'):
            ast.parse(open(f, encoding='utf-8').read(), f); counts['py'] += 1
        elif f.endswith('.xml'):
            ET.parse(f); counts['xml'] += 1
        elif f.endswith('.json') and 'recomp-manifest' not in f:  # (a text format with a .json name)
            json.load(open(f, encoding='utf-8')); counts['json'] += 1
    except Exception as e:
        print('%s: %s' % (f, e)); bad = 1
print('%(py)d python, %(xml)d xml, %(json)d json files' % counts)
sys.exit(bad)
PY
    return $bad
}
reg switches        "BB_* switch registry: code, launch script, app and tools/switches.tsv agree (tools/check_switches.py)"
t_switches() { python3 tools/check_switches.py; }

reg prepare_sync    "tools/android/prepare equals the Rebuild Tool's shared/prepare (only when tools/recomp is checked out)"
t_prepare_sync() {
    [[ -d tools/recomp/shared/prepare ]] || { skip "tools/recomp submodule not in this tree"; return; }
    bash tools/android/check_prepare_sync.sh
}

# ---- tests ported from Lantern Engine (engine/tests): decision logic headers shared with Android, with Lantern's mutant builds ----
# (a mutant build compiles the header with deliberately wrong decisions and the test must catch every one)
LT=(-std=c++20 -O1 -Wall -Wextra -Werror -pthread -include tests/no_dialog.h -I.)
lt_run() { # name source [extra flags...]: plain + mutants build of a Lantern test, both must pass
    local name=$1 src=$2 mut=$3; shift 3
    "$CXX" "${LT[@]}" "$@" "$src" -o "$(bin $name)" && timeout 300 "$(bin $name)" || return 1
    if [[ -n $mut ]]; then
        "$CXX" "${LT[@]}" "-D$mut" "$@" "$src" -o "$(bin $name-mutants)" && timeout 300 "$(bin $name-mutants)" || return 1
    fi
}
reg lt_frame_gen_cap   "Lantern: frame-generation cap decisions (gpu/shim/lantern_frame_gen_cap.h)"
t_lt_frame_gen_cap() { lt_run lt_frame_gen_cap tests/test_frame_gen_cap.cpp ""; }
reg lt_frame_gen_pacing "Lantern: frame-generation pacing, plain and 15+ mutants (gpu/shim/lantern_frame_gen_pacing.h)"
t_lt_frame_gen_pacing() { lt_run lt_frame_gen_pacing tests/test_frame_gen_pacing.cpp LANTERN_FG_PACING_MUTANTS; }
reg lt_vblank_watch    "Lantern: vblank watch (refresh-rate follow, loading bursts), plain and mutants (gpu/shim/lantern_vblank_watch.h)"
t_lt_vblank_watch() { lt_run lt_vblank_watch tests/test_vblank_watch.cpp LANTERN_VBLANK_WATCH_MUTANTS; }
reg lt_upscaler_skips  "Lantern: when the upscaler/post passes are skipped, plain and mutants (renderer_vulkan/upscaler_skips.h)"
t_lt_upscaler_skips() { lt_run lt_upscaler_skips tests/test_upscaler_skips.cpp LANTERN_UPSCALER_SKIPS_MUTANTS; }
reg lt_driver_cache_save "Lantern: driver pipeline-cache save decisions + wiring in vk_pipeline_cache.cpp, plain and mutants"
t_lt_driver_cache_save() { lt_run lt_driver_cache_save tests/test_driver_cache_save.cpp LANTERN_DECISION_MUTANTS; }
reg lt_submit_failures "Lantern: Vulkan submit failure classification (vk_submit_result.h), plain and mutants"
t_lt_submit_failures() {
    lt_run lt_submit_failures tests/test_submit_failures.cpp "" || return 1
    "$CXX" "${LT[@]}" -DLANTERN_TEST_MUTANTS tests/test_submit_failures.cpp -o "$(bin lt_submit_failures_mut)" &&
        timeout 300 "$(bin lt_submit_failures_mut)" --mutants
}
reg lt_scene_proxy     "Lantern: scene proxy release (renderer_vulkan/scene_proxy_release.h)"
t_lt_scene_proxy() { lt_run lt_scene_proxy tests/test_scene_proxy_release.cpp ""; }
reg lt_pipeline_blob   "Lantern: driver pipeline-cache blob container BPBC (renderer_vulkan/pipeline_cache_blob.h)"
t_lt_pipeline_blob() { lt_run lt_pipeline_blob tests/test_pipeline_cache_blob.cpp "" -UNDEBUG; }
reg lt_ring_constants  "Lantern: GX ring constants (gpu/shim/gx/ring_constants.h), plain and mutants"
t_lt_ring_constants() { lt_run lt_ring_constants tests/test_ring_constants.cpp LANTERN_RING_MUTANTS; }
reg lt_gx_records      "Lantern: GX record cache and record hash (gpu/shim/gx/gx_bindings.cpp, gx_record_hash.h)"
t_lt_gx_records() { lt_run lt_gx_records tests/test_gx_records.cpp "" gpu/shim/gx/gx_bindings.cpp; }
reg lt_pacing_stats    "Lantern: frame pacing statistics and frame clock (gpu/shim/lantern_pacing_stats.h, lantern_frame_clock.h)"
t_lt_pacing_stats() { "$CXX" -std=c++23 -O2 -Wall -Wextra -Werror -pthread -include tests/no_dialog.h -I. -Igpu/shim tests/test_pacing_stats.cpp -o "$(bin lt_pacing_stats)" && timeout 300 "$(bin lt_pacing_stats)"; }
reg lt_crash_markers   "Lantern: crash-marker breadcrumbs file (vk_breadcrumbs_note.cpp), plain and mutants (fmt header-only, temp user dir)"
t_lt_crash_markers() {
    local fmt=${BB_FMT_INCLUDE:-$HOME/bbdeps/local-deps/android/bionic-prefix/include}
    [[ -f $fmt/fmt/core.h ]] || { skip "no fmt headers (BB_FMT_INCLUDE, or build-check --setup's deps)"; return; }
    local src=(tests/test_crash_markers.cpp gpu/shadps4/video_core/renderer_vulkan/vk_breadcrumbs_note.cpp gpu/shadps4/common/io_file.cpp
               gpu/shadps4/common/path_util.cpp gpu/shadps4/common/error.cpp gpu/shim/common/logging/log.cpp gpu/shim/common/assert.cpp)
    local mode def
    mkdir -p "$OUT/xdg" "$OUT/crash-markers-user"
    for mode in test mutants; do
        def=(); [[ $mode == mutants ]] && def=(-DBB_MARKER_MUTANTS)
        "$CXX" -std=c++20 -O1 -Wall -Wextra -Wno-unused-parameter -pthread -include tests/no_dialog.h "${def[@]}" -I. -Igpu/shim -Igpu/shadps4             -I"$fmt" -DFMT_HEADER_ONLY "${src[@]}" -o "$(bin lt_crash_markers-$mode)" || return 1
        BB_GPU_USER_DIR=$OUT/crash-markers-user XDG_DATA_HOME=$OUT/xdg timeout 300 "$(bin lt_crash_markers-$mode)" || return 1
    done
}
reg lt_pipeline_compile "Lantern: pipeline compile queue and the draw pipe's drain (renderer_vulkan/pipeline_compile_queue.h, vk_draw_pipe.h)"
t_lt_pipeline_compile() {
    # vk_draw_pipe.h pulls in the writetrack header (xxhash) and fmt/boost/magic_enum: headers from the deps tree build-check --setup made.
    local d=${BB_DEPS_PREFIX:-$HOME/bbdeps/local-deps/android/bionic-prefix} r=${BB_DEPS_ROOT_USR:-$HOME/bbdeps/local-deps/root/usr}
    [[ -f $d/include/xxhash.h && -d $r/include/boost ]] || { skip "no xxhash/boost headers (build-check --setup's deps)"; return; }
    "$CXX" -std=c++20 -O1 -Wall -Wextra -pthread -I. -Igpu/shim -Igpu/shadps4 -Igpu/third_party/gcn/include -I"$d/include" -I"$r/include" -DFMT_HEADER_ONLY         tests/test_pipeline_compile.cpp -o "$(bin lt_pipeline_compile)" && timeout 300 "$(bin lt_pipeline_compile)"
}
reg thd_resend         "Lantern: The Hunter's Dream requests go out once, no resend (gpu/bbnet20/thd/thd_session.cpp)"
t_thd_resend() { lt_run thd_resend tests/test_thd_resend.cpp ""; }

reg runtime         "the runtime: traps, callbacks, guard ABI, mutexes, direct memory, resolver (src/runtime*.c on the x86 host, GPU entry points stubbed)"
t_runtime() { runtime_host_test runtime && cp -f "$(bin runtime-test)" out/runtime-test && timeout 300 "$(bin runtime-test)"; rc=$?; (( rc == 77 )) && return 77; return "$rc"; }
reg sema            "guest semaphores through the runtime's exports (test_sema.c on the x86 host)"
t_sema() { runtime_host_test sema && cp -f "$(bin sema-test)" out/sema-test && timeout 300 "$(bin sema-test)"; rc=$?; (( rc == 77 )) && return 77; return "$rc"; }

reg probe_host      "the native loader (src/probe.c bb-probe, GPU entry points stubbed) for tests/test_probe.py: synthetic x86-64 images, relocations, boundaries"
t_probe_host() {
    runtime_host_objs || { [[ -n $SKIP_REASON ]] && return 77; return 1; }
    "$CC" -std=c11 -O2 -g -w -pthread -no-pie "${SDL_INC[@]}" -I. -Isrc -c src/probe.c -o "$RT_DIR/probe.po" || return 1
    # what probe.c needs on top of the runtime: more GPU entry points and the Vulkan smoke test
    { nm -u "$RT_DIR/probe.po" | awk '{print $2}' | sort -u | comm -23 - "$RT_DIR/def.txt" | grep -E '^(bbgpu_|bbnet|vulkan)' |
        comm -23 - <(nm --defined-only "$RT_DIR/zz_stubs.o" | awk '{print $3}' | sort -u) | sed 's/.*/long &() { return 0; }/'; echo 'long probe_stub_marker;'; } > "$RT_DIR/probe_stubs.c"
    "$CC" -O1 -c "$RT_DIR/probe_stubs.c" -o "$RT_DIR/probe_stubs.po" || return 1
    "$CC" -pthread -no-pie -rdynamic "$RT_DIR"/*.o "$RT_DIR/probe.po" "$RT_DIR/probe_stubs.po" "${SDL_LIB[@]}" -lm -o out/bb-probe
}
reg prepare_host    "bb-prepare (the phone's native game preparation, tools/android/prepare) built for the host; test_prepare_native.py (Python) then compares it with prepare_game.py"
t_prepare_host() {
    # GCC 11 -Werror=format-truncation fires in pyish.cpp (a 96-byte buffer, 78..97 bytes only for a 19-digit position): the
    # directory is kept identical to the Rebuild Tool's shared/prepare, so a wrapper relaxes that one warning instead.
    printf '#!/bin/sh
exec %s -Wno-error=format-truncation "$@"
' "$CXX" > "$OUT/bin/cxx-prepare" && chmod +x "$OUT/bin/cxx-prepare" &&
        CXX=$OUT/bin/cxx-prepare BB_JOBS=8 bash tools/android/build_prepare.sh host
}

# Python (unittest): patches, mods, settings, game check, link_libc, content/runtime wrappers ...
reg python          "Python unit tests (scripts/*.py, run.sh restart logic, mods, patches, settings, game check)"
t_python() {
    # test_content.py wraps out/content-test, built above when that test ran.
    python3 -m unittest discover -s tests -v 2>&1 | tee "$LOGS/python-verbose.log" | tail -n 4 | sed 's/^/    /'
    local rc=${PIPESTATUS[0]}
    return "$rc"
}

# Java (host JDK): the app's mod/PKG code, runtime cleanup, content fixes, native CPU code, plus the parity check against the Python.
reg java_mods       "app Java: ModLoader, ModManager, PkgInstaller, GameCheck, SafeWrite, ContentFixes + parity with the Python"
t_java_mods() {
    command -v javac >/dev/null || { skip "no JDK (build-check/run-tests install one at ~/bbtools/jdk)"; return; }
    BB_TEST_OUT=$OUT/java-mods bash tests/android-mods/run.sh
}
reg java_native_cpu "app Java: libbbaot.json checks, Native CPU state, the phone's AOT build command line and progress"
t_java_native_cpu() {
    command -v javac >/dev/null || { skip "no JDK"; return; }
    BB_TEST_OUT=$OUT/java-native-cpu bash tests/android-native-cpu/run.sh
}

reg java_links      "app Java: ProjectLinks (the one repository the update check and issue form use; empty = not set up)"
t_java_links() {
    command -v javac >/dev/null || { skip "no JDK"; return; }
    BB_TEST_OUT=$OUT/java-links bash tests/android-links/run.sh
}

reg java_report     "app Java: GameExit (the game log's last line: a crash, a kill from outside such as the low memory killer, a restart)"
t_java_report() {
    command -v javac >/dev/null || { skip "no JDK"; return; }
    BB_TEST_OUT=$OUT/java-report bash tests/android-report/run.sh
}

reg java_bench      "app Java: the in-app benchmark (BenchStore: save backup and restore, the pack, the log lines, records, report, compare)"
t_java_bench() {
    command -v javac >/dev/null || { skip "no JDK"; return; }
    BB_TEST_OUT=$OUT/java-bench bash tests/android-bench/run.sh
}

reg android_cache   "run-bionic.sh: the GPU caches live in <game folder>/lanternborne-cache (kept over reinstalls), an old app cache is moved once"
t_android_cache() {
    ln -s / "$OUT/.symlink-probe" 2>/dev/null && [ -L "$OUT/.symlink-probe" ] || { rm -rf "$OUT/.symlink-probe"; skip "no symbolic links here"; return; }
    rm -f "$OUT/.symlink-probe"
    bash tests/android-cache/run.sh
}

reg java_update     "app Java: UpdateCatalog (which GitHub release the update check offers: tag android-<n>, Bloodborne-<n>.apk, no drafts/pre-releases/foreign assets)"
t_java_update() {
    command -v javac >/dev/null || { skip "no JDK"; return; }
    BB_TEST_OUT=$OUT/java-update bash tests/android-update/run.sh; rc=$?
    (( rc == 77 )) && { skip "no org.json jar (offline)"; return; }
    return "$rc"
}

# ---- driver ----
if (( list )); then
    for n in "${TESTS[@]}"; do printf '%-20s %s\n' "$n" "${DESC[$n]}"; done
    exit 0
fi
pass=0 fail=0 skipped=0 xfail=0 xpass=0 failed=()
printf '== tests (%s, %s %s)\n' "$(git rev-parse --short HEAD 2>/dev/null || echo "$(basename "$ROOT")")" "$("$CC" --version | head -n1)" "$(uname -m)"
for n in "${TESTS[@]}"; do
    [[ -z $only || $n =~ $only ]] || continue
    log=$LOGS/$n.log
    SKIP_REASON=
    t0=$SECONDS
    "t_$n" >"$log" 2>&1
    rc=$?
    dt=$((SECONDS - t0))
    case $rc in
        0)  status=PASS; ((pass++)) ;;
        77) status=SKIP; ((skipped++)) ;;
        *)  if [[ -n ${XFAIL[$n]:-} ]]; then status=XFAIL; ((xfail++)); else status=FAIL; ((fail++)); failed+=("$n"); fi ;;
    esac
    [[ $rc == 0 && -n ${XFAIL[$n]:-} ]] && { status=XPASS; ((xpass++)); }
    note=
    [[ $n == python ]] && note=$(grep -E '^(Ran |OK|FAILED)' "$LOGS/python-verbose.log" | tr '
' ' ')
    [[ $status == SKIP ]] && note=$SKIP_REASON
    [[ $status == XFAIL ]] && note="known bug: ${XFAIL[$n]}"
    [[ $status == XPASS ]] && note="passes again: remove it from XFAIL in tests/run_all.sh"
    [[ $status == XFAIL && $verbose == 1 ]] && tail -n 8 "$log" | sed 's/^/        | /'
    printf '%-5s %-20s %4ss  %s\n' "$status" "$n" "$dt" "${note:-${DESC[$n]}}"
    if [[ $status == FAIL ]]; then
        tail -n 25 "$log" | sed 's/^/        | /'
        (( failfast )) && break
    elif (( verbose )); then
        tail -n 5 "$log" | sed 's/^/        | /'
    fi
done
echo "== summary: $pass passed, $fail failed, $skipped skipped, $xfail known bugs (XFAIL)$([[ $xpass -gt 0 ]] && echo ", $xpass XPASS")$([[ $fail -gt 0 ]] && echo " (failed: ${failed[*]})")"
echo "   logs: $LOGS"
(( fail == 0 ))
