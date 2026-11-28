#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Device tests of a checkout of Bloodborne-Android: the tests that need the real libbbgpu/libbbcpu and a Vulkan device (Adreno),
# built with the NDK like build-check.sh and run through adb. The test files stay in /data/local/tmp/bbdevtests (adb shell user);
# the game packages and their data are never touched, no game is started.
#
#   bash tools/dev/run-device-tests.sh [<path-to-worktree>] [--build-only] [--run-only] [--skip-check] [--only REGEX] [--min N]
#
#   1. unless --skip-check: build-check.sh <worktree> (libbbgpu, libbbcpu, ... of this exact commit);
#   2. in WSL/Linux (under build-check's lock): ninja builds the CMake test targets (scene-resolution, taa-shader, camera-motion,
#      translation-memory, motion-shader) and the C tests that link the runtime (sema, online) with the NDK into
#      ~/bbbuild/<name>/out/bionic/devtests, copied to $BB_OUT/devtests/<name>/ (game-free);
#   3. unless --build-only: takes the optional device lock (BB_DEVICE_LOCK, owner "tests", default 20 min), pushes, runs each test,
#      prints PASS/FAIL per test and a summary, releases the lock. Results: $BB_OUT/devtests/<name>/results/<test>.log.
#   ANDROID_SERIAL picks the device when several are connected; BB_PKG names the TEST package the Turnip driver is copied from.
#   DEVTEST_DRIVER=system uses the phone's stock Vulkan driver instead of the test package's bundled Turnip.
# Exit code 0 = no test failed.
set -uo pipefail
HERE=$(cd -- "$(dirname -- "$0")" && pwd)
DISTRO=${BB_WSL_DISTRO:-Ubuntu}
WSLUSER=${BB_WSL_USER:-}       # empty: the distribution's default user
wslu=(); [[ -n $WSLUSER ]] && wslu=(-u "$WSLUSER")
if command -v wsl.exe >/dev/null 2>&1 || command -v wsl >/dev/null 2>&1; then native=0; else native=1; fi
self=$HERE/$(basename -- "$0")

to_wsl_path() { (( native )) && { realpath -- "$1"; return; }; local m; m=$(cygpath -m "$1") || return 1; printf '/mnt/%s%s' "$(tr '[:upper:]' '[:lower:]' <<<"${m:0:1}")" "${m:2}"; }
run_wsl() {
    if (( native )); then bash "$self" --inner "$@" </dev/null; return; fi
    export WSLENV="${WSLENV:+$WSLENV:}BB_TOOLS:BB_DEPS:BB_BUILDS"
    MSYS_NO_PATHCONV=1 MSYS2_ARG_CONV_EXCL="*" wsl -d "$DISTRO" "${wslu[@]}" -e bash -c 'f=$(mktemp); cat > "$f"; bash "$f" --inner "$@"; rc=$?; rm -f "$f"; exit $rc' bb "$@" < "$self"
}

if [[ ${1:-} != --inner ]]; then
    # ---------------- Windows (Git Bash) side ----------------
    [[ ${1:-} == -h || ${1:-} == --help ]] && { sed -n '2,18p' "$0"; exit 0; }
    . "$HERE/lib.sh"
    if [[ $# -ge 1 && $1 != -* ]]; then wt=$1; shift; else wt=$(cd -- "$HERE/../.." && pwd); fi
    [[ -d $wt ]] || { echo "No such directory: $wt" >&2; exit 2; }
    wt=$(cd -- "$wt" && pwd)
    name=$(basename -- "$wt")
    build=1 run=1 check=1 only='' minutes=20
    while [[ $# -gt 0 ]]; do
        case $1 in
            --build-only) run=0 ;; --run-only) build=0; check=0 ;; --skip-check) check=0 ;;
            --only) only=$2; shift ;; --min) minutes=$2; shift ;;
            *) echo "unknown option $1" >&2; exit 2 ;;
        esac; shift
    done
    export MSYS_NO_PATHCONV=1
    STAGE=$BB_OUT/devtests/$name
    mkdir -p "$STAGE/results"
    if (( check )); then env -u MSYS_NO_PATHCONV bash "$HERE/build-check.sh" "$wt" || { echo "build-check failed; stop"; exit 1; }; fi
    if (( build )); then
        echo "== device tests: building with the NDK"
        run_wsl --build "$name" "$(to_wsl_path "$STAGE")" || { echo "device test build FAILED"; exit 1; }
    fi
    (( run )) || exit 0
    [[ -d $STAGE/bin ]] || { echo "nothing built in $STAGE (run without --run-only)"; exit 1; }

    bb_require_test_pkg || exit 2
    bb_pick_device || exit 2
    A=$ADB S=$SERIAL
    OWNER=${BB_LOCK_OWNER:-tests}
    # polls every 4 s (a lock that others release only for a moment between their runs is still won)
    bb_lock_wait "$OWNER" "$minutes" "device tests of the port (own files in /data/local/tmp/bbdevtests, no game started)" 120 || exit 1
    [[ -n ${BB_DEVICE_LOCK:-} ]] && echo "device lock acquired by $OWNER for $minutes min"
    trap 'bb_lock_release "$OWNER"' EXIT
    D=/data/local/tmp/bbdevtests
    "$A" -s $S shell "rm -rf $D; mkdir -p $D" >/dev/null
    "$A" -s $S push "$(cygpath -w "$STAGE/bin")" $D/bin >/dev/null 2>&1 && "$A" -s $S push "$(cygpath -w "$STAGE/lib")" $D/lib >/dev/null 2>&1 || { echo "adb push failed"; exit 1; }
    "$A" -s $S shell "chmod -R 755 $D" >/dev/null
    # The GPU driver: the bundled Turnip of the test package (what the app uses; the phone's stock Adreno driver lacks OpConvertUToPtr, which
    # the paged-buffer shaders need) copied out of the package once into $BB_OUT/cache; DEVTEST_DRIVER=system uses the stock one.
    driver=""
    if [[ ${DEVTEST_DRIVER:-turnip} != system ]]; then
        drv=$BB_OUT/cache/libvulkan_freedreno.so
        if [[ ! -s $drv ]]; then
            mkdir -p "$(dirname "$drv")"
            pkgdir=$("$A" -s $S shell "run-as $BB_PKG ls files/drivers" | tr -d '' | head -n1)
            [[ -n $pkgdir ]] && "$A" -s $S exec-out "run-as $BB_PKG cat files/drivers/$pkgdir/libvulkan_freedreno.so" > "$drv"
        fi
        if [[ -s $drv ]]; then
            "$A" -s $S push "$(cygpath -w "$drv")" $D/libvulkan_freedreno.so >/dev/null 2>&1 && driver=$D/libvulkan_freedreno.so
        fi
        [[ -n $driver ]] || echo "(no Turnip found in the test package: using the stock driver)"
    fi
    pass=0 fail=0 skip=0 failed=()
    printf '== device tests on %s (%s)\n' "$("$A" -s $S shell getprop ro.product.model | tr -d '\r')" "$name"
    for t in $(ls "$STAGE/bin"); do
        [[ -n $only && ! $t =~ $only ]] && continue
        log=$STAGE/results/$t.log
        t0=$SECONDS
        # libbbgpu takes guest_cpu_* from libbbcpu, which bb-probe links and these tests do not: preloaded. BB_VULKAN_DRIVER unset: the system's Vulkan loader. Tests that read a data dir get a private one in $D.
        "$A" -s $S shell "cd $D && mkdir -p out/gpu && cp -f lib/libbbnet20.so out/gpu/ 2>/dev/null; export LD_LIBRARY_PATH=$D/lib LD_PRELOAD=$D/lib/libbbcpu.so BB_VULKAN_DRIVER=$driver BB_GPU_USER_DIR=$D/user HOME=$D/home TMPDIR=$D/tmp; mkdir -p user home tmp; timeout ${DEVTEST_TIMEOUT:-300} ./bin/$t; echo __RC=\$?" 2>&1 | tr -d '\r' > "$log"
        rc=$(sed -n 's/^__RC=//p' "$log" | tail -1)
        if [[ ${rc:-x} == 0 ]]; then st=PASS; ((pass++)); elif grep -q '^SKIP' "$log"; then st=SKIP; ((skip++)); else st=FAIL; ((fail++)); failed+=("$t"); fi
        printf '%-5s %-26s %4ss rc=%s  %s\n' "$st" "$t" "$((SECONDS - t0))" "${rc:-?}" "$(grep -v '^__RC' "$log" | tail -1 | cut -c1-110)"
        [[ $st == FAIL ]] && grep -v '^__RC' "$log" | tail -12 | sed 's/^/        | /'
    done
    "$A" -s $S shell "rm -rf $D" >/dev/null
    echo "== device summary: $pass passed, $fail failed, $skip skipped$([[ $fail -gt 0 ]] && echo " (failed: ${failed[*]})")"
    (( fail == 0 ))
    exit $?
fi

# ---------------- WSL side: --build <name> <stage-wsl-path> ----------------
shift
mode=$1; shift
exec </dev/null
name=$1 stage=$2
TOOLS=${BB_TOOLS:-$HOME/bbtools} DEPS=${BB_DEPS:-$HOME/bbdeps} BUILDS=${BB_BUILDS:-$HOME/bbbuild}
NDK=$TOOLS/android-ndk-r29
export PATH=$TOOLS/cmake-3.31.9-linux-x86_64/bin:$TOOLS/bin:$TOOLS/glslang/bin:$PATH
api=30
llvm=$NDK/toolchains/llvm/prebuilt/linux-x86_64
prefix=$DEPS/local-deps/android/bionic-prefix
tree=$BUILDS/$name
out=$tree/out/bionic
[[ -f $out/gpu/build.ninja && -f $out/lib/libbbgpu.so ]] || { echo "no build of $name: run build-check.sh on it first" >&2; exit 2; }
mkdir -p "$BUILDS"
exec 9>"$BUILDS/.build-check.lock"
if ! flock -n 9; then echo "another build is running; waiting"; flock -w 7200 9 || exit 4; fi
echo "device-tests $name (pid $$)" > "$BUILDS/.build-check.owner"
cd "$tree"
dt=$out/devtests; rm -rf "$dt"; mkdir -p "$dt/bin" "$dt/lib" "$dt/obj"
J=$(( $(nproc) - 2 ))
targets=(scene-resolution-test taa-shader-test camera-motion-test translation-memory-test motion-shader-test)
echo "-- ninja: ${targets[*]}"
if ! ninja -C "$out/gpu" -j "$J" -k 0 "${targets[@]}" > "$dt/ninja.log" 2>&1; then
    grep -E 'error:|FAILED' "$dt/ninja.log" | head -20; echo "(log: $dt/ninja.log)"
fi
for t in "${targets[@]}"; do [[ -x $out/gpu/$t ]] && cp -f "$out/gpu/$t" "$dt/bin/" || echo "  (not built: $t)"; done
cc=("$llvm/bin/aarch64-linux-android$api-clang")
command -v ccache >/dev/null && cc=(ccache "${cc[@]}")
# The runtime tests (build.sh --test): src/runtime*.c + the tests, linked against libbbgpu/libbbcpu like bb-probe.
robjs=()
for s in src/runtime*.c; do
    o=$dt/obj/$(basename "${s%.c}").o; robjs+=("$o")
    "${cc[@]}" -std=c11 -O2 -g -Wall -Wextra -pthread -I"$prefix/include" -I. -Isrc -c "$s" -o "$o" 2> "$dt/obj/$(basename "$s").log" || { echo "  FAIL compile $s"; head -5 "$dt/obj/$(basename "$s").log"; }
done
ldlibs=(-lm -pthread -L"$out/lib" -lbbgpu -lbbcpu -Wl,-rpath,'$ORIGIN/../lib' -rdynamic -pie -fuse-ld=lld)
# (test_runtime.c and test_guest_cpu.c are x86-host tests: on arm64 the guest code is native units from a libbbaot.so and a registered image,
# which a device test has not got, so they are not built here.)
for t in sema online; do
    "${cc[@]}" -std=c11 -O2 -g -Wall -Wextra -pthread -I"$prefix/include" -I. -Isrc tests/test_$t.c "${robjs[@]}" "$out/libatrac9.a" "${ldlibs[@]}" -o "$dt/bin/$t-test" \
        > "$dt/$t-test.log" 2>&1 || { echo "  FAIL build $t-test:"; grep -m5 -E 'error|undefined' "$dt/$t-test.log"; }
done
# Stub drift: libbbgpu's runtime_* imports that tests/test_gpu_runtime_stubs.cpp and libbbcpu do not define fail the renderer tests at start.
nm=$llvm/bin/llvm-nm
"$nm" -D --undefined-only "$out/gpu/libbbgpu.so" | awk '{print $2}' | grep -E '^runtime_' | sort -u > "$dt/undef.txt"
{ "$nm" -D --defined-only "$out/cpu/libbbcpu.so" | awk '{print $3}'; grep -oE 'runtime_[a-z0-9_]+' tests/test_gpu_runtime_stubs.cpp; } | sort -u > "$dt/defined.txt"
missing=$(comm -23 "$dt/undef.txt" "$dt/defined.txt" | tr '
' ' ')
[[ -z $missing ]] || echo "  WARNING: libbbgpu imports runtime symbols the test stubs lack (add them to tests/test_gpu_runtime_stubs.cpp): $missing"
cp -f "$out/lib/"*.so "$dt/lib/"
cp -f "$llvm/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so" "$dt/lib/"
ls "$dt/bin" | tr '\n' ' '; echo
rm -rf "$stage/bin" "$stage/lib"
cp -r "$dt/bin" "$dt/lib" "$stage/"
echo "staged in $stage"
