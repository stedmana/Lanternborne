#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Run the device-free test suites of a checkout of Bloodborne-Android on an x86-64 Linux host (WSL on Windows): g++/clang, python3, a JDK.
#
#   bash tools/dev/run-tests.sh [<path-to-worktree>] [--only <regex>] [--list] [--fail-fast] [--verbose] [--full] [--no-sync]
#
# What it does (on Windows in the WSL distro BB_WSL_DISTRO, on Linux directly; variables: tools/dev/lib.sh):
#   1. syncs the worktree's tracked + untracked (non-ignored) files, minus the big submodules, into ~/bbtests/<name>
#      (CRLF -> LF for text files; only changed files are rewritten);
#   2. runs tests/run_all.sh there: it compiles every host test (C, C++, Python, the Java suites when a JDK exists),
#      runs it and prints one PASS/FAIL/SKIP/XFAIL line per test and a summary. Exit code 0 = no test failed.
# Nothing is written into the worktree. Tests that need a GPU (Vulkan), the game files or the device are not part of this.
# It takes the same lock as build-check.sh (one heavy job at a time). Run `build-check.sh --setup` once first (tools, JDK, deps).
set -uo pipefail
DISTRO=${BB_WSL_DISTRO:-Ubuntu}
WSLUSER=${BB_WSL_USER:-}       # empty: the distribution's default user
wslu=(); [[ -n $WSLUSER ]] && wslu=(-u "$WSLUSER")
if command -v wsl.exe >/dev/null 2>&1 || command -v wsl >/dev/null 2>&1; then native=0; else native=1; fi
self=$(cd -- "$(dirname -- "$0")" && pwd)/$(basename -- "$0")

to_wsl_path() { # Git Bash path -> /mnt/<drive>/... ; unchanged on a Linux host
    (( native )) && { realpath -- "$1"; return; }
    local m; m=$(cygpath -m "$1") || return 1   # C:/Users/...
    printf '/mnt/%s%s' "$(tr '[:upper:]' '[:lower:]' <<<"${m:0:1}")" "${m:2}"
}
run_wsl() {
    if (( native )); then bash "$self" --inner "$@" </dev/null; return; fi
    export WSLENV="${WSLENV:+$WSLENV:}BB_TOOLS:BB_DEPS:BB_BUILDS:BB_TESTS_HOME:BB_LOCK_WAIT:BB_TESTS_OUT"
    MSYS_NO_PATHCONV=1 MSYS2_ARG_CONV_EXCL="*" wsl -d "$DISTRO" "${wslu[@]}" -e bash -c 'f=$(mktemp); cat > "$f"; bash "$f" --inner "$@"; rc=$?; rm -f "$f"; exit $rc' bb "$@" < "$self"
}

if [[ ${1:-} != --inner ]]; then
    # ---------------- Windows (Git Bash) side ----------------
    [[ ${1:-} == -h || ${1:-} == --help ]] && { sed -n '2,16p' "$0"; exit 0; }
    if [[ $# -ge 1 && $1 != -* ]]; then wt=$1; shift; else wt=$(cd -- "$(dirname -- "$0")/../.." && pwd); fi
    [[ -d $wt ]] || { echo "No such directory: $wt" >&2; exit 2; }
    wt=$(cd -- "$wt" && pwd)
    git -C "$wt" rev-parse --is-inside-work-tree >/dev/null 2>&1 || { echo "Not a git worktree: $wt" >&2; exit 2; }
    name=$(basename -- "$wt")
    list=$(mktemp)
    git -C "$wt" ls-files -co --exclude-standard -z > "$list" || exit 2
    branch=$(git -C "$wt" symbolic-ref --short -q HEAD || echo "detached@$(git -C "$wt" rev-parse --short HEAD)")
    echo "== run-tests: $name ($branch, $wt)"
    start=$SECONDS
    if (( ! native )) && ! timeout 90 wsl -d "$DISTRO" "${wslu[@]}" -e true </dev/null >/dev/null 2>&1; then
        echo "WSL ($DISTRO) does not respond within 90 s (it may be busy with a build). Wait and run again." >&2
        rm -f "$list"; exit 3
    fi
    run_wsl --check "$(to_wsl_path "$wt")" "$name" "$(to_wsl_path "$list")" "$@"
    rc=$?
    rm -f "$list"
    echo "== run-tests: $name: $([[ $rc == 0 ]] && echo OK || echo FAILED) in $((SECONDS - start)) s"
    exit $rc
fi

# ---------------- WSL side ----------------
shift
mode=$1; shift
exec </dev/null
src=$1 name=$2 list=$3; shift 3
nosync=0; args=()
for a in "$@"; do [[ $a == --no-sync ]] && nosync=1 || args+=("$a"); done
BUILDS=${BB_BUILDS:-$HOME/bbbuild} TESTS=${BB_TESTS_HOME:-$HOME/bbtests}
mkdir -p "$BUILDS" "$TESTS"
exec 9>"$BUILDS/.build-check.lock"
if ! flock -n 9; then
    echo "another build-check/run-tests is running ($(cat "$BUILDS/.build-check.owner" 2>/dev/null)); waiting (max ${BB_LOCK_WAIT:-7200} s)..."
    flock -w "${BB_LOCK_WAIT:-7200}" 9 || { echo "gave up waiting for the lock" >&2; exit 4; }
fi
echo "run-tests $name (pid $$, since $(date +%T))" > "$BUILDS/.build-check.owner"
tree=$TESTS/$name
mkdir -p "$tree"
if (( ! nosync )); then
python3 -I - "$src" "$tree" "$list" <<'PY'
import os, sys, json, stat as S
from concurrent.futures import ThreadPoolExecutor
src, dst, listfile = sys.argv[1:4]
names = [n for n in open(listfile, 'rb').read().decode('utf-8', 'surrogateescape').split('\0') if n]
skip = ('gpu/third_party', 'tools/recomp')   # the big submodules; third_party/LibAtrac9 is plain files
keep_third = ()
man_path = os.path.join(dst, '.bbsync.json')
try: man = json.load(open(man_path))
except Exception: man = {}
names = [n for n in names if not (n.startswith(tuple(s + '/' for s in skip)) and not n.startswith(keep_third))]
def st_of(n):
    try: return os.stat(os.path.join(src, n))
    except OSError: return None
with ThreadPoolExecutor(32) as ex: stats = list(ex.map(st_of, names))
new, changed = {}, 0
for n, st in zip(names, stats):
    if st is None or not S.S_ISREG(st.st_mode): continue
    key = [st.st_size, st.st_mtime_ns]; d = os.path.join(dst, n); new[n] = key
    if man.get(n) == key and os.path.exists(d): continue
    data = open(os.path.join(src, n), 'rb').read()
    if b'\0' not in data[:8000]: data = data.replace(b'\r\n', b'\n')
    if os.path.exists(d) and open(d, 'rb').read() == data: continue
    os.makedirs(os.path.dirname(d), exist_ok=True)
    tmp = d + '.bbsync-tmp'; open(tmp, 'wb').write(data)
    os.chmod(tmp, 0o755 if data.startswith(b'#!') else 0o644); os.replace(tmp, d); changed += 1
removed = 0
for n in man:
    if n not in new:
        try: os.remove(os.path.join(dst, n)); removed += 1
        except FileNotFoundError: pass
json.dump(new, open(man_path, 'w'))
print(f"sync: {len(new)} files, {changed} updated, {removed} removed")
PY
fi
cd "$tree" || exit 2
[[ -f tests/run_all.sh ]] || { echo "tests/run_all.sh does not exist in this worktree" >&2; exit 2; }
BB_TESTS_OUT=${BB_TESTS_OUT:-$tree/out/tests} bash tests/run_all.sh "${args[@]}"
