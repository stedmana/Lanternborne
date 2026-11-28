# SPDX-License-Identifier: GPL-3.0-or-later
# Shared settings and helpers of the scripts in tools/dev (source it: `. "$(dirname "$0")/lib.sh"`). Not meant to be run.
#
# Everything machine-specific is an environment variable with a default:
#   BB_OUT          output folder for APKs, staged device tests, bench runs, caches   (default: <repo>/out/dev)
#   BB_PKG          the TEST package id: the release id plus a suffix, never the release app (default: com.stedmana.lanternborne.test)
#   ANDROID_SDK     Android SDK folder (platform-tools, build-tools, platforms)        (default: ANDROID_HOME, ANDROID_SDK_ROOT,
#                   then the usual per-user location of Android Studio)
#   ADB             the adb program                                                    (default: $ANDROID_SDK/platform-tools/adb, else PATH)
#   ANDROID_SERIAL  the device to use; when unset the only device `adb devices` lists is used (an error if there are several)
#   BB_DEVICE_LOCK  optional command that serialises use of the device between people or jobs. It is called as
#                     $BB_DEVICE_LOCK acquire OWNER MINUTES "why"     (exit 0 = you hold it; non-zero = busy)
#                     $BB_DEVICE_LOCK release OWNER
#                   Unset (the default) = no locking at all.
#   BB_LOCK_OWNER   the OWNER name passed to the hook (each script has its own default)
#   BB_WSL_DISTRO   WSL distribution used for the Linux-side work on Windows          (default: Ubuntu)
#   BB_WSL_USER     WSL user (default: the distribution's default user)
#   BB_TOOLS, BB_DEPS, BB_BUILDS, BB_TESTS_HOME   Linux-side folders (default: ~/bbtools ~/bbdeps ~/bbbuild ~/bbtests)
#   BB_GAMEDATA     folder with the files made from YOUR game (eboot.elf ...): see prep_image.py (default: $BB_OUT/gamedata)
#   JAVA_HOME       JDK 17+ for build-apk.sh (javac, keytool) when javac is not on PATH
#   BB_PYTHON       python for build-apk.sh                                            (default: python3 / python on PATH)

BB_DEV_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
BB_REPO=$(cd -- "$BB_DEV_DIR/../.." && pwd)
BB_OUT=${BB_OUT:-$BB_REPO/out/dev}
BB_BASE_PKG=${BB_BASE_PKG:-com.stedmana.lanternborne}
BB_PKG=${BB_PKG:-$BB_BASE_PKG.test}
BB_GAMEDATA=${BB_GAMEDATA:-$BB_OUT/gamedata}
case $(uname -s) in MINGW*|MSYS*|CYGWIN*) BB_HOST=windows ;; *) BB_HOST=linux ;; esac

# Windows-style path of a local file (adb.exe, aapt.exe and friends want one); unchanged on Linux.
bb_w() { if command -v cygpath >/dev/null 2>&1; then cygpath -w "$1"; else printf '%s' "$1"; fi; }

# A refusal to touch the release app is built in: every device script goes through this.
bb_require_test_pkg() {
    case $BB_PKG in
        "$BB_BASE_PKG"|com.ducvd89.bloodborne|"") echo "refusing: BB_PKG=$BB_PKG is a release package id; use a test package ($BB_BASE_PKG.<suffix>)" >&2; return 1 ;;
    esac
}

bb_find_adb() {
    [[ -n ${ADB:-} ]] && return 0
    local sdk=${ANDROID_SDK:-${ANDROID_HOME:-${ANDROID_SDK_ROOT:-}}} c
    if [[ -z $sdk ]]; then
        for c in "${LOCALAPPDATA:-}/Android/Sdk" "$HOME/Android/Sdk" "$HOME/Library/Android/sdk"; do [[ -d $c ]] && { sdk=$c; break; }; done
    fi
    ANDROID_SDK=$sdk
    for c in "$sdk/platform-tools/adb.exe" "$sdk/platform-tools/adb"; do [[ -n $sdk && -x $c ]] && { ADB=$c; return 0; }; done
    ADB=$(command -v adb.exe || command -v adb) || { echo "adb not found: set ADB or ANDROID_SDK" >&2; return 1; }
}

# Sets ADB and SERIAL (ANDROID_SERIAL, or the single device `adb devices` lists as "device").
bb_pick_device() {
    bb_find_adb || return 1
    if [[ -n ${ANDROID_SERIAL:-} ]]; then SERIAL=$ANDROID_SERIAL
    else
        local list n
        list=$("$ADB" devices | tr -d '\r' | awk 'NR>1 && $2=="device"{print $1}')
        n=$(grep -c . <<<"$list")
        (( n == 1 )) || { echo "need exactly one adb device (found $n): connect one or set ANDROID_SERIAL" >&2; return 1; }
        SERIAL=$list
    fi
    "$ADB" devices | tr -d '\r' | grep -q "^$SERIAL[[:space:]]*device" || { echo "device $SERIAL is not on adb" >&2; return 1; }
}

# --- optional device lock (see BB_DEVICE_LOCK above) ---
# bb_lock_wait OWNER MINUTES "why" [MAX_WAIT_MIN]: poll the hook every 4 s until it is granted.
bb_lock_wait() {
    [[ -n ${BB_DEVICE_LOCK:-} ]] || return 0
    local owner=$1 mins=$2 why=$3 max=${4:-120} deadline
    deadline=$(( $(date +%s) + max * 60 ))
    until $BB_DEVICE_LOCK acquire "$owner" "$mins" "$why" >/dev/null 2>&1; do
        [[ $(date +%s) -ge $deadline ]] && { echo "gave up waiting for the device lock after $max min" >&2; return 1; }
        sleep 4
    done
}
bb_lock_release() { [[ -n ${BB_DEVICE_LOCK:-} ]] && $BB_DEVICE_LOCK release "$1" >/dev/null 2>&1; return 0; }
