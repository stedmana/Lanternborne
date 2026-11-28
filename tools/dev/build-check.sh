#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Compile-check a checkout of Bloodborne-Android's native code (Android arm64-v8a, NDK r29) in WSL or on Linux.
#
#   bash tools/dev/build-check.sh [<worktree>] [options]     (Git Bash on Windows, or a Linux shell; default worktree: this repo)
#   bash tools/dev/build-check.sh --setup [<worktree>]       (one-time: NDK, cmake, ninja, glslang, JDK and the third-party deps)
#
# Options:
#   --clean        wipe this worktree's build directories first (sources stay synced)
#   --no-ccache    compile without the shared ccache (for timing a truly clean build)
#   --no-net       skip libbbnet20 (the online module)
#   --no-prepare   skip bb-prepare / bb-texpack (tools/android/prepare)
#   -j N           parallel jobs (default: nproc - 2)
#   -v             print the full error lines instead of the short summary
#
# What it does (on Windows inside the WSL distro BB_WSL_DISTRO; on Linux directly, see tools/dev/lib.sh for the variables):
#   1. syncs the worktree's tracked + untracked (non-ignored) files into ~/bbbuild/<name> (CRLF -> LF for text
#      files; only changed files are rewritten, so ninja stays incremental);
#   2. checks out the submodules at the worktree's gitlink commits (from a cache) and applies gpu/patches/fsr-vulkan;
#   3. builds libbbcpu.so, libbbgpu.so, libbbnet20.so (cmake/ninja, same options as tools/android/build_bionic.sh),
#      LibAtrac9 + bb-probe (src/*.c, -Werror), kgsl-chip-id, bb-prepare/bb-texpack; ccache is shared by worktrees;
#   4. prints a short error/warning summary. Exit code 0 = everything compiled and linked.
# The worktree itself is never written to. Builds are serialised by a lock (one heavy job at a time).
set -uo pipefail
DISTRO=${BB_WSL_DISTRO:-Ubuntu}
WSLUSER=${BB_WSL_USER:-}       # empty: the distribution's default user
wslu=(); [[ -n $WSLUSER ]] && wslu=(-u "$WSLUSER")
# On Windows the Linux side runs in WSL; with no wsl.exe (a Linux host) the "inner" half of this script runs directly.
if command -v wsl.exe >/dev/null 2>&1 || command -v wsl >/dev/null 2>&1; then native=0; else native=1; fi
self=$(cd -- "$(dirname -- "$0")" && pwd)/$(basename -- "$0")

to_wsl_path() { # Git Bash / Windows path -> /mnt/<drive>/... ; unchanged on a Linux host
    (( native )) && { realpath -- "$1"; return; }
    local w
    w=$(cygpath -w "$1") || return 1
    local drive=${w:0:1}
    w=${w:2}
    w=${w//\\//}
    printf '/mnt/%s%s' "$(tr '[:upper:]' '[:lower:]' <<<"$drive")" "$w"
}

# This file runs again inside WSL (copied to a temp file there: stdin must stay free for the build's tools).
run_wsl() {
    if (( native )); then bash "$self" --inner "$@" </dev/null; return; fi
    export WSLENV="${WSLENV:+$WSLENV:}BB_TOOLS:BB_DEPS:BB_BUILDS:BB_JOBS:BB_LOCK_WAIT:BB_SETUP_TREE"
    MSYS_NO_PATHCONV=1 MSYS2_ARG_CONV_EXCL="*" wsl -d "$DISTRO" "${wslu[@]}" -e bash -c 'f=$(mktemp); cat > "$f"; bash "$f" --inner "$@"; rc=$?; rm -f "$f"; exit $rc' bb "$@" < "$self"
}

if [[ ${1:-} != --inner ]]; then
    # ---------------- Windows (Git Bash) side ----------------
    [[ ${1:-} == -h || ${1:-} == --help ]] && { sed -n '2,22p' "$0"; exit 0; }
    setup=0
    [[ ${1:-} == --setup ]] && { setup=1; shift; }
    # The worktree is optional: the checkout this script lives in is the default.
    if [[ $# -ge 1 && $1 != -* ]]; then wt=$1; shift; else wt=$(cd -- "$(dirname -- "$0")/../.." && pwd); fi
    [[ -d $wt ]] || { echo "No such directory: $wt" >&2; exit 2; }
    wt=$(cd -- "$wt" && pwd)
    git -C "$wt" rev-parse --is-inside-work-tree >/dev/null 2>&1 || { echo "Not a git worktree: $wt" >&2; exit 2; }
    name=$(basename -- "$wt")
    # The file list (tracked + untracked, not ignored) and the submodules' gitlink commits come from the Windows git.
    list=$(mktemp)
    git -C "$wt" ls-files -co --exclude-standard -z > "$list" || exit 2
    subs=$(git -C "$wt" ls-tree HEAD gpu/third_party/fsr-vulkan gpu/third_party/imgui third_party/LibAtrac9 \
        | awk '$2=="commit"{printf "%s=%s ", $4, $3}')
    head=$(git -C "$wt" rev-parse --short HEAD 2>/dev/null)
    branch=$(git -C "$wt" symbolic-ref --short -q HEAD || echo "detached@$head")
    echo "== build-check: $name ($branch, $wt)"
    start=$SECONDS
    # A wedged WSL VM (e.g. after memory exhaustion) makes every wsl.exe call hang forever: fail fast instead.
    if (( ! native )) && ! timeout 90 wsl -d "$DISTRO" "${wslu[@]}" -e true </dev/null >/dev/null 2>&1; then
        echo "WSL ($DISTRO) does not respond within 90 s (it may just be busy with another build). Wait a few minutes and run again." >&2
        echo "Do not run wsl --terminate/--shutdown while other jobs may be using the distribution." >&2
        rm -f "$list"; exit 3
    fi
    if (( setup )); then
        run_wsl --setup "$(to_wsl_path "$wt")" "$(to_wsl_path "$list")"
        rc=$?; rm -f "$list"; exit $rc
    fi
    run_wsl --check "$(to_wsl_path "$wt")" "$name" "$(to_wsl_path "$list")" "$subs" "$@"
    rc=$?
    rm -f "$list"
    echo "== build-check: $name: $([[ $rc == 0 ]] && echo OK || echo FAILED) in $((SECONDS - start)) s"
    exit $rc
fi

# ---------------- WSL side (this file is copied to a temp file in WSL and run there) ----------------
shift
mode=$1; shift
exec </dev/null                       # nothing below may wait for input
export GIT_TERMINAL_PROMPT=0 GIT_ASKPASS=/bin/false SSH_ASKPASS=/bin/false
TOOLS=${BB_TOOLS:-$HOME/bbtools} DEPS=${BB_DEPS:-$HOME/bbdeps} BUILDS=${BB_BUILDS:-$HOME/bbbuild}
NDK=$TOOLS/android-ndk-r29
CMAKE_DIR=$TOOLS/cmake-3.31.9-linux-x86_64
export PATH=$CMAKE_DIR/bin:$TOOLS/bin:$TOOLS/glslang/bin:$PATH
export BB_NDK=$NDK BB_ARM64_HEADERS=$DEPS/local-deps/root/usr
export CCACHE_DIR=$HOME/.ccache CCACHE_BASEDIR=$BUILDS CCACHE_NOHASHDIR=1 CCACHE_MAXSIZE=20G
api=30
llvm=$NDK/toolchains/llvm/prebuilt/linux-x86_64
prefix=$DEPS/local-deps/android/bionic-prefix
headers=$DEPS/local-deps/root/usr

sync_tree() { # src-dir dst-dir file-list(NUL separated): copy changed files, CRLF->LF for text, delete vanished ones
    python3 -I - "$@" <<'PY'
import os, sys, json, shutil, time
src, dst, listfile = sys.argv[1:4]
names = [n for n in open(listfile, 'rb').read().decode('utf-8', 'surrogateescape').split('\0') if n]
skip = ('gpu/third_party/fsr-vulkan', 'gpu/third_party/imgui', 'third_party/LibAtrac9', 'tools/recomp')
man_path = os.path.join(dst, '.bbsync.json')
try: man = json.load(open(man_path))
except Exception: man = {}
from concurrent.futures import ThreadPoolExecutor
import stat as S
names = [n for n in names if not (n in skip or n.startswith(tuple(s + '/' for s in skip)))]
def st_of(n):                                   # stat over /mnt/c (9P) is slow: in parallel
    try: return os.stat(os.path.join(src, n))
    except OSError: return None                 # deleted but still in the index
with ThreadPoolExecutor(32) as ex: stats = list(ex.map(st_of, names))
new, changed = {}, 0
for n, st in zip(names, stats):
    if st is None or not S.S_ISREG(st.st_mode): continue
    s = os.path.join(src, n)
    key = [st.st_size, st.st_mtime_ns]
    d = os.path.join(dst, n)
    new[n] = key
    if man.get(n) == key and os.path.exists(d): continue
    data = open(s, 'rb').read()
    if b'\0' not in data[:8000]: data = data.replace(b'\r\n', b'\n')
    if os.path.exists(d) and open(d, 'rb').read() == data:
        continue                                 # same content (e.g. touched): keep the old mtime
    os.makedirs(os.path.dirname(d), exist_ok=True)
    tmp = d + '.bbsync-tmp'
    open(tmp, 'wb').write(data)
    os.chmod(tmp, 0o755 if data.startswith(b'#!') else 0o644)
    os.replace(tmp, d)                          # mtime = now: ninja rebuilds what depends on it
    changed += 1
removed = 0
for n in man:
    if n not in new:
        try: os.remove(os.path.join(dst, n)); removed += 1
        except FileNotFoundError: pass
json.dump(new, open(man_path, 'w'))
print(f"sync: {len(new)} files, {changed} updated, {removed} removed")
PY
}

submodules() { # tree "path=commit ..."
    local tree=$1 spec path commit url bare mark
    mkdir -p "$DEPS/submodules"
    for spec in $2; do
        path=${spec%%=*} commit=${spec#*=}
        url=$(git config -f "$tree/.gitmodules" --get "submodule.$path.url")
        bare=$DEPS/submodules/$(basename "$path").git
        [[ -d $bare ]] || git clone -q --bare "$url" "$bare" || { echo "cannot clone $url" >&2; return 1; }
        git -C "$bare" cat-file -e "$commit^{commit}" 2>/dev/null || git -C "$bare" fetch -q origin '+refs/heads/*:refs/heads/*' \
            || { echo "cannot fetch $url" >&2; return 1; }
        mark=$commit
        [[ $path == gpu/third_party/fsr-vulkan ]] && mark+=-$(cat "$tree"/gpu/patches/fsr-vulkan/*.patch | sha1sum | cut -c1-12)
        if [[ $(cat "$tree/$path/.bbcommit" 2>/dev/null) != "$mark" ]]; then
            rm -rf "${tree:?}/$path"
            git clone -q --shared --no-checkout "$bare" "$tree/$path" && git -C "$tree/$path" checkout -q "$commit" || return 1
            if [[ $path == gpu/third_party/fsr-vulkan ]]; then
                local p
                for p in "$tree"/gpu/patches/fsr-vulkan/*.patch; do
                    git -C "$tree/$path" apply "$p" || { echo "FSR-Vulkan patch failed: $p" >&2; return 1; }
                done
            fi
            echo "$mark" > "$tree/$path/.bbcommit"
            echo "submodule: $path at ${commit:0:10}"
        fi
    done
}

if [[ $mode == --setup ]]; then
    set -euo pipefail
    setup_src=$1 setup_list=$2
    export DEBIAN_FRONTEND=noninteractive
    if ! command -v cc >/dev/null || ! command -v pkg-config >/dev/null || ! command -v ccache >/dev/null || ! command -v unzip >/dev/null; then
        sudo -n true 2>/dev/null || [[ $(id -u) == 0 ]] || { echo "Needs: sudo apt-get install build-essential pkg-config unzip ccache curl git python3 xz-utils" >&2; exit 1; }
        ${SUDO:-$( [[ $(id -u) == 0 ]] || echo sudo)} apt-get update -qq
        ${SUDO:-$( [[ $(id -u) == 0 ]] || echo sudo)} apt-get install -y -qq build-essential pkg-config unzip ccache curl git python3 xz-utils >/dev/null
    fi
    mkdir -p "$TOOLS/dl" "$TOOLS/bin"
    cd "$TOOLS/dl"
    get() { [[ -f $2 ]] || curl -fsSL -o "$2.part" "$1" && mv -f "$2.part" "$2" 2>/dev/null || [[ -f $2 ]]; }
    get https://dl.google.com/android/repository/android-ndk-r29-linux.zip android-ndk-r29-linux.zip
    get https://github.com/Kitware/CMake/releases/download/v3.31.9/cmake-3.31.9-linux-x86_64.tar.gz cmake-3.31.9-linux-x86_64.tar.gz
    get https://github.com/ninja-build/ninja/releases/download/v1.12.1/ninja-linux.zip ninja-linux.zip
    get https://github.com/KhronosGroup/glslang/releases/download/16.6.0/glslang-16.6.0-linux-x86_64-release.zip glslang-16.6.0.zip
    cd "$TOOLS"
    [[ -d $NDK ]] || unzip -q dl/android-ndk-r29-linux.zip
    [[ -d $CMAKE_DIR ]] || tar xzf dl/cmake-3.31.9-linux-x86_64.tar.gz
    [[ -x bin/ninja ]] || unzip -oq dl/ninja-linux.zip -d bin
    [[ -d glslang/bin ]] || { mkdir -p glslang && unzip -oq dl/glslang-16.6.0.zip -d glslang; }
    # A JDK for the Java suites of run-tests.sh (Temurin 21; ~/bbtools/jdk is where tests/run_all.sh looks).
    if [[ ! -x jdk/bin/javac ]]; then
        (cd dl && get https://api.adoptium.net/v3/binary/latest/21/ga/linux/x64/jdk/hotspot/normal/eclipse temurin-21-jdk.tar.gz)             && mkdir -p jdk && tar xzf dl/temurin-21-jdk.tar.gz -C jdk --strip-components=1             || echo "(no JDK installed: the Java suites of run-tests.sh will be skipped)"
    fi
    # .local-deps layout the repo's scripts expect (shared by every worktree through a symlink).
    mkdir -p "$DEPS/local-deps/android/sdk/ndk" "$DEPS/hdr-src" "$headers"
    ln -sfn "$NDK" "$DEPS/local-deps/android/sdk/ndk/29.0.14206865"
    # Header-only packages (the PC build's .local-deps/root/usr): magic_enum, robin-map, VMA, Boost 1.92.
    cd "$DEPS/hdr-src"
    hdr() { # name url [cmake args]
        local n=$1 u=$2; shift 2
        [[ -f $headers/.done-$n ]] && return
        [[ -d $n ]] || { mkdir -p "$n" && curl -fsSL "$u" | tar xz -C "$n" --strip-components=1; }
        cmake -S "$n" -B "$n-build" -G Ninja -DCMAKE_INSTALL_PREFIX="$headers" "$@" >/dev/null
        cmake --build "$n-build" >/dev/null && cmake --install "$n-build" >/dev/null && touch "$headers/.done-$n"
    }
    hdr magic_enum https://github.com/Neargye/magic_enum/archive/refs/tags/v0.9.7.tar.gz -DMAGIC_ENUM_OPT_BUILD_EXAMPLES=OFF -DMAGIC_ENUM_OPT_BUILD_TESTS=OFF
    hdr robin-map https://github.com/Tessil/robin-map/archive/refs/tags/v1.4.0.tar.gz
    hdr vma https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator/archive/refs/tags/v3.3.0.tar.gz
    if [[ ! -f $headers/.done-boost ]]; then
        [[ -d boost-1.92.0 ]] || curl -fsSL https://github.com/boostorg/boost/releases/download/boost-1.92.0/boost-1.92.0-b2-nodocs.tar.xz | tar xJ
        (cd boost-1.92.0 && ./bootstrap.sh >/dev/null && ./b2 -q -d0 --prefix="$headers" --with-system install >/dev/null)
        touch "$headers/.done-boost"
    fi
    # The repo's own dependency script (NDK libraries: fmt, Zydis, xxHash, miniz, SDL3, FFmpeg, OpenSSL, protobuf, ...),
    # run from a synced LF copy of the worktree (BB_SETUP_TREE, default ~/bbbuild/build; the dependency files record that path).
    tree=${BB_SETUP_TREE:-$BUILDS/build}
    mkdir -p "$tree"
    sync_tree "$setup_src" "$tree" "$setup_list"
    [[ -f $tree/tools/android/build_bionic_deps.sh ]] || { echo "tools/android/build_bionic_deps.sh is missing in $setup_src" >&2; exit 1; }
    ln -sfn "$DEPS/local-deps" "$tree/.local-deps"
    BB_JOBS=$(( $(nproc) - 2 )) bash "$tree/tools/android/build_bionic_deps.sh"
    echo "setup done"
    exit 0
fi

# ---- --check <wsl-worktree> <name> <list> <subs> [opts] ----
src=$1 name=$2 list=$3 subs=$4; shift 4
clean=0 net=ON prep=1 verbose=0 J=$(( $(nproc) - 2 ))
while [[ $# -gt 0 ]]; do
    case $1 in
        --clean) clean=1 ;; --no-ccache) export CCACHE_DISABLE=1 ;; --no-net) net=OFF ;; --no-prepare) prep=0 ;; -v) verbose=1 ;;
        -j) J=$2; shift ;; -j*) J=${1#-j} ;;
        *) echo "unknown option $1" >&2; exit 2 ;;
    esac; shift
done
for t in "$NDK/build/cmake/android.toolchain.cmake" "$CMAKE_DIR/bin/cmake" "$TOOLS/bin/ninja"; do
    [[ -e $t ]] || { echo "Missing $t: run 'bash tools/dev/build-check.sh --setup' first" >&2; exit 2; }
done
tree=$BUILDS/$name
# One build at a time (all worktrees share the CPU, 15 GB of RAM, the ccache and the submodule caches: seven
# parallel 30-job builds exhausted the VM's memory and wedged WSL). Concurrent runs wait here, up to BB_LOCK_WAIT s.
mkdir -p "$BUILDS"
exec 9>"$BUILDS/.build-check.lock"
if ! flock -n 9; then
    echo "another build-check is running ($(cat "$BUILDS/.build-check.owner" 2>/dev/null)); waiting for it (max ${BB_LOCK_WAIT:-7200} s)..."
    flock -w "${BB_LOCK_WAIT:-7200}" 9 || { echo "gave up waiting for the build-check lock" >&2; exit 4; }
fi
echo "$name (pid $$, since $(date +%T))" > "$BUILDS/.build-check.owner"
out=$tree/out/bionic
mkdir -p "$tree"
t0=$SECONDS
sync_tree "$src" "$tree" "$list" || exit 2
ln -sfn "$DEPS/local-deps" "$tree/.local-deps"
# The deps' .pc/cmake files were generated through ~/bbbuild/build/.local-deps and hard-code that path; keep it valid.
mkdir -p "$BUILDS/build" && ln -sfn "$DEPS/local-deps" "$BUILDS/build/.local-deps"
submodules "$tree" "$subs" || exit 2
[[ -f $prefix/.done-openssl && -f $headers/.done-boost ]] || { echo "Bionic deps incomplete: run 'bash tools/dev/build-check.sh --setup'" >&2; exit 2; }
(( clean )) && rm -rf "$out"
mkdir -p "$out"
cd "$tree"
failed=() logs=()
launcher=()
command -v ccache >/dev/null && launcher=(-DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache)
ndk_cmake=(-DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" -DANDROID_ABI=arm64-v8a
    -DANDROID_PLATFORM=android-$api -DANDROID_STL=c++_shared "${launcher[@]}")
step() { # name log command...: run, record failure
    local n=$1 log=$2; shift 2
    local _st=$SECONDS
    if "$@" >"$log" 2>&1; then echo "  ok   $n ($((SECONDS - _st)) s)"
    else echo "  FAIL $n ($((SECONDS - _st)) s, log: ~/bbbuild/$name/${log#$tree/})"; failed+=("$n"); fi
    logs+=("$log")
}

# libbbcpu.so
if [[ ! -f $out/cpu/build.ninja ]]; then
    cmake -S cpu -B "$out/cpu" -G Ninja "${ndk_cmake[@]}" -DCMAKE_BUILD_TYPE=RelWithDebInfo > "$out/cpu-configure.log" 2>&1 \
        || { cat "$out/cpu-configure.log" | tail -20; exit 1; }
fi
step libbbcpu "$out/cpu-build.log" timeout 3600 ninja -C "$out/cpu" -j "$J" -k 0 bbcpu

# libbbgpu.so + libbbnet20.so (the configure of build_bionic.sh)
export PKG_CONFIG_PATH=$prefix/lib/pkgconfig:$prefix/share/pkgconfig PKG_CONFIG_LIBDIR=$prefix/lib/pkgconfig:$prefix/share/pkgconfig
gpu_cfg() {
    if [[ ! -f $out/gpu/build.ninja ]]; then
        cmake -S gpu -B "$out/gpu" -G Ninja "${ndk_cmake[@]}" \
            -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBB_PGO=off -DBB_LTO=OFF \
            "-DCMAKE_FIND_ROOT_PATH=$prefix;$headers" -DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=BOTH \
            -DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=BOTH -DCMAKE_PREFIX_PATH="$prefix;$headers" \
            -Dmagic_enum_DIR="$headers/share/cmake/magic_enum" -Dtsl-robin-map_DIR="$headers/share/cmake/tsl-robin-map" \
            -DVulkanMemoryAllocator_DIR="$headers/share/cmake/VulkanMemoryAllocator" \
            -DBoost_DIR="$headers/lib/cmake/Boost-1.92.0" -Dboost_headers_DIR="$headers/lib/cmake/boost_headers-1.92.0" || return 1
    fi
    # The options of build_bionic.sh's second cmake run; skipped when unchanged (ninja re-runs cmake itself when needed).
    [[ $(cat "$out/gpu/.bbcheck-net" 2>/dev/null) == "$net" ]] && return 0
    cmake -S gpu -B "$out/gpu" -DBB_NET=$net -DBB_NET_BBSC=ON "-DBB_HOST_PROTOC=$DEPS/local-deps/android/host-tools/bin/protoc" \
        "-DBB_CPU_LIB=$out/cpu/libbbcpu.so" && echo "$net" > "$out/gpu/.bbcheck-net"
}
if ! gpu_cfg > "$out/gpu-configure.log" 2>&1; then
    echo "  FAIL gpu cmake configure:"; grep -A5 -E "CMake Error" "$out/gpu-configure.log" | head -30; exit 1
fi
gpu_targets=(bbgpu)
[[ $net == ON ]] && grep -q "^build bbnet20:" "$out/gpu/build.ninja" && gpu_targets+=(bbnet20)
[[ $net == ON && ${#gpu_targets[@]} == 1 ]] && { echo "  FAIL libbbnet20: not configured"; grep "Online module" "$out/gpu-configure.log"; failed+=(bbnet20-config); }
step "libbbgpu${gpu_targets[1]:+ + libbbnet20}" "$out/gpu-build.log" timeout 3600 ninja -C "$out/gpu" -j "$J" -k 0 "${gpu_targets[@]}"

# Runtime: LibAtrac9 (once), then src/*.c -> bb-probe (build_bionic.sh's flags: -Werror), and kgsl-chip-id.
cc=("$llvm/bin/aarch64-linux-android$api-clang")
command -v ccache >/dev/null && cc=(ccache "${cc[@]}")
runtime() {
    local s
    local ld=-fuse-ld=lld
    mkdir -p "$out/atrac9" "$out/bin" "$out/lib" "$out/runtime-obj"
    if [[ ! -f $out/libatrac9.a || -n $(find third_party/LibAtrac9/C/src -newer "$out/libatrac9.a" -name '*.c') ]]; then
        rm -f "$out"/atrac9/*.o
        for s in third_party/LibAtrac9/C/src/*.c; do
            "${cc[@]}" -std=c99 -O2 -g -w -fPIC -c "$s" -o "$out/atrac9/$(basename "${s%.c}").o" || return 1
        done
        "$llvm/bin/llvm-ar" rcs "$out/libatrac9.a" "$out"/atrac9/*.o || return 1
    fi
    local objs=() pids=() o rc=0
    for s in src/probe.c src/runtime*.c src/vulkan_smoke.c; do
        o=$out/runtime-obj/$(basename "${s%.c}").o; objs+=("$o")
        "${cc[@]}" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -I"$prefix/include" -I. -Isrc -c "$s" -o "$o" &
        pids+=($!)
    done
    for p in "${pids[@]}"; do wait "$p" || rc=1; done
    (( rc == 0 )) || return 1
    if [[ -f $out/gpu/libbbgpu.so && -f $out/cpu/libbbcpu.so ]]; then
        cp -f "$out/cpu/libbbcpu.so" "$out/gpu/libbbgpu.so" "$out/lib/"
        "${cc[@]}" $ld "${objs[@]}" "$out/libatrac9.a" -lm -pthread -L"$out/lib" -lbbgpu -lbbcpu -Wl,-rpath,'$ORIGIN/../lib' -rdynamic -pie \
            -o "$out/bin/bb-probe" || return 1
    else
        echo "(bb-probe not linked: libbbgpu.so/libbbcpu.so missing)"; return 1
    fi
    "${cc[@]}" $ld -std=c11 -O2 -Wall -Wextra -Werror tools/android/kgsl_chip_id.c -pie -o "$out/bin/kgsl-chip-id"
}
step "runtime (src/*.c, bb-probe, kgsl-chip-id)" "$out/runtime-build.log" runtime

if (( prep )); then
    step "bb-prepare + bb-texpack" "$out/prepare-build.log" env BB_JOBS="$J" PATH="$llvm/bin:$PATH" bash tools/android/build_prepare.sh android
fi
# Symbol check of libbbgpu against bb-probe/libbbcpu (the repo's check_bionic_symbols.sh), when everything linked.
# libbloodframe.so and ps4-pkg-tool (external repositories) are not built here: a copy of the script without them runs.
if [[ ${#failed[@]} == 0 && -f tools/android/check_bionic_symbols.sh ]]; then
    cp -f "$out/gpu/libbbnet20.so" "$llvm/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so" "$out/lib/"
    sed -e 's# "$out/lib/libbloodframe.so"##g' -e 's# "$out/bin/ps4-pkg-tool"##g'         -e '/# The one library libbbgpu dlopens/,/^done$/d' tools/android/check_bionic_symbols.sh > "$out/check_symbols_local.sh"
    step "check_bionic_symbols (without libbloodframe/ps4-pkg-tool)" "$out/symbols-check.log" bash "$out/check_symbols_local.sh"
    grep -qE 'UNDEFINED|UNRESOLVED|NOT ALLOWED|exports more|does not export|names FEX' "$out/symbols-check.log"         && grep -B1 -A8 -E 'UNDEFINED|UNRESOLVED|NOT ALLOWED|exports more|does not export|names FEX' "$out/symbols-check.log" | head -30
fi

# ---- summary ----
nerr=$(cat "${logs[@]}" 2>/dev/null | grep -cE ': (fatal )?error:|^ld\.lld: error')
warnings() { cat "${logs[@]}" 2>/dev/null | grep -E ': warning:' | sed -e "s#$tree/##g" -e 's#^\(\.\./\)*##' | sort -u; }
nwarn=$(warnings | wc -l)
own=$(warnings | grep -v -E '^gpu/third_party/(fsr-vulkan|imgui|sirit)/|^third_party/')
nown=$(grep -c . <<<"$own")
echo "-- $nerr error line(s), $nwarn distinct warning(s) ($nown in this project's code; third-party ones: FSR-Vulkan), $((SECONDS - t0)) s in WSL"
(( nown > 0 )) && { (( verbose )) && echo "$own" || { echo "$own" | head -20; (( nown > 20 )) && echo "(... -v for all)"; }; }
if (( nerr > 0 )); then
    cat "${logs[@]}" 2>/dev/null | grep -E ': (fatal )?error:|^ld\.lld: error' \
        | sed -e "s#$tree/##g" -e 's#^\.\./\.\./\.\./##' -e 's#^\.\./\.\./##' | awk '!seen[$0]++' \
        | { (( verbose )) && cat || head -40; }
    (( verbose )) || echo "(first 40 shown; -v for all; logs under ~/bbbuild/$name/out/bionic/*.log in WSL)"
elif (( ${#failed[@]} > 0 )); then
    for l in "${logs[@]}"; do grep -v '^\[' "$l" | tail -15; done
fi
[[ ${#failed[@]} == 0 ]]
