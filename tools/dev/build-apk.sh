#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build a side-by-side TEST APK of a checkout of Bloodborne-Android (Git Bash on Windows with the Android SDK, a JDK and WSL).
#
#   bash tools/dev/build-apk.sh [<worktree>] [options]       (default worktree: this repo)
#
# PLATFORM NOTE: this script drives Windows binaries (aapt.exe, d8.bat, apksigner.bat via cmd) and the WSL NDK, so it only runs from
# Git Bash on Windows. On Linux/macOS build the app with tools/android/build_frontend.sh instead (that is the release path); a
# Linux port of this script (test package, runtime archive from build-check's output) is not done yet. Machine settings: tools/dev/lib.sh.
#
# Options:
#   --suffix S        applicationId suffix (default: test -> <app id>.test, e.g. com.stedmana.lanternborne.test; keep BB_PKG equal to
#                     it for the device scripts). The release app is never replaced: the test package installs beside it.
#   --label L         launcher label (default: "Lanternborne")
#   --icon PNG        launcher icon, a local PNG (default: $BB_OUT/cache/lanternborne-icon.png when present). Game art stays
#                     local: it is copied into the APK only, never into the repository.
#   --runtime         also embed a TEST runtime archive (assets/runtime.payload) staged from build-check's WSL build
#                     (~/bbbuild/<worktree-name>/out/bionic). Needs build-check to have passed for this worktree. See NOTES below.
#   --patch-eboot E   with --runtime: compile the settings' game patches (patch-parts, tools/android/build_patch_parts.py) from E, an
#                     eboot.elf made from YOUR OWN 1.09 game (tools/dev/prep_image.py). Like the release runtime. Keep the APK private.
#   --drivers         also bundle the release's GPU drivers (assets/drivers/: Turnip Gen8 V39 + PanVK, the repo's pinned
#                     fetch_bundled_drivers.sh, run from a copy in the cache) and their notices, as build_frontend.sh does;
#                     the app's Automatic driver choice then installs Turnip on Adreno like a release (default: left out)
#   --mako            also bundle the MAKO-FG model like a release (assets/mako-fg/ + licence, the repo's pinned
#                     fetch_mako_model.sh, every file sha256-checked) AND, with --runtime, libbloodframe.so + its licences in the
#                     test runtime (Bloodframe's frame generation engine, which build-check does not build). libbloodframe.so
#                     is built once by the pinned Bloodframe commit (tools/android/build_bloodframe.sh's BLOODFRAME_COMMIT) into
#                     WSL ~/bbblood/out/bionic (script: see MAKO NOTES); override with --bloodframe DIR (a dir holding lib/ and licenses/)
#   --tag T           file name tag: Bloodborne-<suffix>-<T>[-mako]-<commit>.apk (--mako appends "mako")
#   --recomp          also bundle the Rebuild Tool's Android package (the release pinned in tools/android/fetch_recomp_android.sh, downloaded into the cache)
#   --no-debuggable   do not mark the test package debuggable (default: debuggable, so `adb shell run-as <pkg>` can read its logs)
#   --out DIR         output directory (default: $BB_OUT/<worktree-name>/)
#
# Mirrors tools/android/build_frontend.sh (javac --release 8 -> d8 -> aapt package -> zipalign -> apksigner) with the Windows
# tools: the Android SDK (ANDROID_SDK; build-tools 36.0.0 and platforms/android-36 by default, BB_BUILD_TOOLS / BB_PLATFORM), a JDK 17+
# on PATH or in JAVA_HOME, and the WSL NDK r29 (~/bbtools, the one build-check.sh uses) for libbbpresent.so. Differences from the repo's dev build:
#   * the manifest is rewritten: package (= applicationId) gets the suffix, the report provider's authority and the Atlas
#     task affinity follow it, label and versionName ("<ver>-<suffix>.<commit>") change, android:debuggable="true".
#     The Java classes keep their package (com.ducvd89.bloodborne, the JNI names of libbbpresent.so); the app derives its
#     data dir (/data/data/<pkg>/files), provider authority and resource lookups from getPackageName(), so this is safe.
#   * no bundled GPU drivers (unless --drivers), no MAKO-FG model (BB_SKIP_DRIVERS/BB_SKIP_MAKO equivalents), no game icon.
#   * signed with a test key kept in the cache (NOT the release key; never install this over the official app).
# Cache (downloads, Maven, test keystore): $BB_OUT/cache/. Nothing is written into the worktree.
#
# NOTES on --runtime: the runtime archive of a release also holds ps4-pkg-tool, libbloodframe.so and the compiled game
# patches (patch-parts, from your own 1.09 eboot). build-check builds none of those. The test runtime holds what
# build-check built (bb-probe, bb-prepare, bb-texpack, kgsl-chip-id, libbbgpu, libbbcpu, libbbnet20, libc++_shared,
# run-bionic.sh, bbport.default.ini) plus an EMPTY patch-parts dir and a ps4-pkg-tool stub that exits 1, so the app's
# RuntimeInstaller accepts it. PKG install and the settings' game patches do not work with it. Test use only.
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")" && pwd)
. "$here/lib.sh"
[[ ${1:-} == -h || ${1:-} == --help ]] && { sed -n '2,50p' "$0"; exit 0; }
if [[ $# -ge 1 && $1 != -* ]]; then wt=$(cd -- "$1" && pwd); shift; else wt=$BB_REPO; fi
suffix=test label="Lanternborne" icon= patch_eboot= apk_tag= runtime=0 mako=0 bloodframe= recomp=0 drivers=0 debuggable=1 out=
while [[ $# -gt 0 ]]; do
    case $1 in
        --suffix) suffix=$2; shift ;; --label) label=$2; shift ;; --icon) icon=$2; shift ;; --runtime) runtime=1 ;; --patch-eboot) patch_eboot=$(cd -- "$(dirname -- "$2")" && pwd)/$(basename -- "$2"); shift ;; --recomp) recomp=1 ;; --drivers) drivers=1 ;; --mako) mako=1 ;; --tag) apk_tag=$2; shift ;; --bloodframe) bloodframe=$2; shift ;;
        --no-debuggable) debuggable=0 ;; --out) out=$2; shift ;;
        *) echo "unknown option $1" >&2; exit 2 ;;
    esac; shift
done
# Without game patches (patch-parts) the game stops at launch ("scene size patch is missing"), so --runtime uses your
# local eboot ($BB_GAMEDATA/eboot.elf) by default. BB_NO_PATCHES=1 opts out on purpose.
if (( runtime )) && [[ -z $patch_eboot && ${BB_NO_PATCHES:-0} != 1 ]]; then
    if [[ -f $BB_GAMEDATA/eboot.elf ]]; then patch_eboot=$BB_GAMEDATA/eboot.elf; echo "-- game patches from $patch_eboot (default)"
    else echo "--runtime without game patches: the game will stop at launch. Pass --patch-eboot E (or BB_NO_PATCHES=1)." >&2; exit 2; fi
fi
[[ $suffix =~ ^[a-z][a-z0-9_]*$ ]] || { echo "--suffix must be a lower-case Java identifier" >&2; exit 2; }
name=$(basename -- "$wt")
out=${out:-$BB_OUT/$name}
cache=$BB_OUT/cache
DISTRO=${BB_WSL_DISTRO:-Ubuntu}
WSLUSER=${BB_WSL_USER:-}       # empty: the distribution's default user
wslu=(); [[ -n $WSLUSER ]] && wslu=(-u "$WSLUSER")
export WSLENV="${WSLENV:+$WSLENV:}BB_TOOLS:BB_DEPS:BB_BUILDS:BB_BLOOD"
[[ -n ${JAVA_HOME:-} ]] && PATH=$JAVA_HOME/bin:$PATH
bb_find_adb >/dev/null 2>&1 || true
sdk=${ANDROID_SDK:-}
[[ -n $sdk && -d $sdk ]] || { echo "Android SDK not found: set ANDROID_SDK" >&2; exit 1; }
bt=$sdk/build-tools/${BB_BUILD_TOOLS:-36.0.0}
android_jar=$sdk/platforms/${BB_PLATFORM:-android-36}/android.jar
py=${BB_PYTHON:-}
if [[ -z $py ]]; then   # the first python that really runs (Windows' WindowsApps python3 is a Store stub that only prints a hint)
    for c in python3 python py; do
        c=$(command -v $c) || continue
        "$c" -c 'import sys' >/dev/null 2>&1 && { py=$c; break; }
    done
fi
for f in "$bt/aapt.exe" "$bt/zipalign.exe" "$bt/d8.bat" "$bt/apksigner.bat" "$android_jar"; do
    [[ -f $f ]] || { echo "missing $f (ANDROID_SDK / BB_BUILD_TOOLS / BB_PLATFORM)" >&2; exit 1; }
done
command -v javac >/dev/null || { echo "no javac on PATH" >&2; exit 1; }
[[ -n $py ]] || { echo "no python (BB_PYTHON)" >&2; exit 1; }
w() { cygpath -w "$1"; }
to_wsl() { local p; p=$(cygpath -w "$1"); printf '/mnt/%s%s' "$(tr '[:upper:]' '[:lower:]' <<<"${p:0:1}")" "$(tr '\\' / <<<"${p:2}")"; }
src=$wt/tools/android/frontend
pkg_base=$(sed -n 's/.*package="\([^"]*\)".*/\1/p' "$src/AndroidManifest.xml" | head -1)
[[ -n $pkg_base ]] || { echo "no package in the manifest" >&2; exit 1; }
pkg=$pkg_base.$suffix
commit=$(git -C "$wt" rev-parse --short=7 HEAD)
dirty=$(git -C "$wt" status --porcelain --untracked-files=no -- tools/android/frontend | head -1)
version=$(sed -n 's/.*android:versionName="\([^"]*\)".*/\1/p' "$src/AndroidManifest.xml")-$suffix.$commit${dirty:+.dirty}
(( mako )) && version=${version}.mako
(( mako )) && apk_tag=${apk_tag:+$apk_tag-}mako
echo "== build-apk: $name ($(git -C "$wt" symbolic-ref --short -q HEAD || echo detached) $commit) -> $pkg $version"

rm -rf "$out/stage"; mkdir -p "$out/stage"/{classes,dex,res,assets,lib/arm64-v8a} "$cache"
st=$out/stage
cp -r "$src/res/." "$st/res/"
icon=${icon:-$cache/lanternborne-icon.png}
if [[ -f $icon ]]; then
    [[ $(head -c 8 "$icon" | od -An -tx1 | tr -d ' \n') == 89504e470d0a1a0a ]] || { echo "--icon must be a PNG" >&2; exit 2; }
    rm -f "$st/res/drawable/icon.xml"; cp "$icon" "$st/res/drawable/icon.png"; echo "-- launcher icon: $icon"
fi
cp "$src/THIRD_PARTY_LICENSES.txt" "$st/assets/"

# ---- Steam sign-in / Mods libraries: the repo's own pinned fetch_steam_libs.sh, run from a copy inside the cache ----
fake=$cache/root
if [[ ! -f $fake/.local-deps/android/steam-libs/jars.txt ]] || ! cmp -s "$wt/tools/android/fetch_steam_libs.sh" "$fake/tools/android/fetch_steam_libs.sh"; then
    mkdir -p "$fake/tools/android" "$fake/.local-deps/android"
    cp "$wt/tools/android/fetch_steam_libs.sh" "$fake/tools/android/"
    echo "-- fetching Steam/Mods libraries (Maven, pinned versions)"
    bash "$fake/tools/android/fetch_steam_libs.sh"
fi
steam=$fake/.local-deps/android/steam-libs
mapfile -t jars < <(sed "s|^|$steam/jars/|" "$steam/jars.txt" | tr -d '\r')
cp "$steam"/jni/*.so "$st/lib/arm64-v8a/"

# ---- bundled GPU drivers (optional, as build_frontend.sh without BB_SKIP_DRIVERS) ----
if (( drivers )); then
    mkdir -p "$fake/tools/android"
    cp "$wt/tools/android/fetch_bundled_drivers.sh" "$fake/tools/android/"
    echo "-- bundled GPU drivers (pinned, sha256-checked)"
    bash "$fake/tools/android/fetch_bundled_drivers.sh" >/dev/null
    d=$fake/.local-deps/android/drivers
    mkdir -p "$st/assets/drivers"
    zips=$(grep -o '"[A-Za-z0-9_.-]*\.zip"' "$src/src/com/ducvd89/bloodborne/BundledDrivers.java" | tr -d '"' | sort -u)
    for z in $zips; do cp "$d/$z" "$st/assets/drivers/"; done
    { cat "$src/THIRD_PARTY_LICENSES.txt" "$src/DRIVERS_NOTICE.txt"
      unzip -p "$d/Turnip-android-main-26.3.0-35b085c.zip" LICENSE-mesa.txt
      printf '
--------------------------------------------------------------------------------
GNU General Public License, version 3 (StevenMXZ/Adreno-Tools-Drivers)
--------------------------------------------------------------------------------

'
      cat "$d/GPL-3.0.txt"
    } > "$st/assets/THIRD_PARTY_LICENSES.txt"
    ls "$st/assets/drivers"
fi

# ---- MAKO-FG model (optional, as build_frontend.sh without BB_SKIP_MAKO) ----
if (( mako )); then
    mkdir -p "$fake/tools/android"
    cp "$wt/tools/android/fetch_mako_model.sh" "$fake/tools/android/"
    echo "-- MAKO-FG model (pinned revision, sha256-checked by the repo's fetch_mako_model.sh)"
    bash "$fake/tools/android/fetch_mako_model.sh"         || { echo "MAKO-FG model missing or sha256 mismatch" >&2; exit 1; }
    mk=$fake/.local-deps/android/mako-fg
    mkdir -p "$st/assets/mako-fg/model"
    cp "$mk/LICENSE" "$st/assets/mako-fg/"
    cp "$mk"/model/{weights.bin,transport.spv,ops.spv,mixture.spv} "$st/assets/mako-fg/model/"
    { printf '
--------------------------------------------------------------------------------
MAKO FG by Eugenio Segala: the MAKO-FG V1.24 model files in assets/mako-fg (unchanged)
CC BY-NC 4.0, https://creativecommons.org/licenses/by-nc/4.0/ (non-commercial use only)
Source: https://huggingface.co/eugeniosegala/MAKO-FG
--------------------------------------------------------------------------------

'
      cat "$mk/LICENSE"
    } >> "$st/assets/THIRD_PARTY_LICENSES.txt"
    # independent re-check of what goes into the APK, against the pins in the app's own MakoModel.java
    while read -r f h; do
        want=$(grep -o "\"$f\",\"[0-9a-f]*\"" "$src/src/com/ducvd89/bloodborne/MakoModel.java" | cut -d'"' -f4)
        got=$(sha256sum "$st/assets/mako-fg/$f" | cut -d' ' -f1)
        [[ -n $want && $want == "$got" ]] || { echo "MAKO-FG $f: sha256 $got does not match MakoModel.java ($want)" >&2; exit 1; }
        echo "   sha256 ok  $f  $got"
    done < <(printf '%s
' "LICENSE x" "model/weights.bin x" "model/transport.spv x" "model/ops.spv x" "model/mixture.spv x")
fi

# ---- Rebuild Tool package (optional) ----
if (( recomp )); then
    cp "$wt/tools/android/fetch_recomp_android.sh" "$fake/tools/android/"
    bash "$fake/tools/android/fetch_recomp_android.sh"
    r=$fake/.local-deps/android/recomp/android
    cp "$r/libbbrecomp.so" "$st/lib/arm64-v8a/"
    mkdir -p "$st/assets/recomp" && cp -r "$r/bundle" "$r/variants" "$r/VERSION" "$st/assets/recomp/"
    m=$wt/tools/android/recomp-manifest/CUSA03173-01.09.json
    [[ -f $m ]] && mkdir -p "$st/assets/recomp/manifest" && cp "$m" "$st/assets/recomp/manifest/"
    cat "$r/licenses/NOTICES.txt" >> "$st/assets/THIRD_PARTY_LICENSES.txt"
fi

# ---- libbbpresent.so (WSL NDK r29, same flags as build_frontend.sh) ----
echo "-- libbbpresent.so (WSL NDK)"
MSYS_NO_PATHCONV=1 wsl -d "$DISTRO" "${wslu[@]}" -e bash -c '
    set -e; cc=${BB_TOOLS:-$HOME/bbtools}/android-ndk-r29/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android28-clang
    cd "$1"; "$cc" -fuse-ld=lld -std=c11 -O2 -g -Wall -Wextra -Werror -fPIC -shared -Wl,-soname,libbbpresent.so \
      -Wl,-z,max-page-size=16384 -Itools/android/present tools/android/frontend/jni/bbpresent/bbpresent.c \
      -landroid -llog -lnativewindow -o "$2"' bb "$(to_wsl "$wt")" "$(to_wsl "$st/lib/arm64-v8a/libbbpresent.so")" </dev/null

# ---- test runtime archive (optional) ----
if (( runtime )); then
    echo "-- test runtime archive from WSL ~/bbbuild/$name/out/bionic"
    rt=$(to_wsl "$st/assets")
    MSYS_NO_PATHCONV=1 wsl -d "$DISTRO" "${wslu[@]}" -e bash -c '
        set -euo pipefail; b=${BB_BUILDS:-$HOME/bbbuild}/$1/out/bionic; dst=$2
        strip=${BB_TOOLS:-$HOME/bbtools}/android-ndk-r29/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip
        libcxx=${BB_TOOLS:-$HOME/bbtools}/android-ndk-r29/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so
        for f in bin/bb-probe bin/kgsl-chip-id cpu/libbbcpu.so gpu/libbbgpu.so gpu/libbbnet20.so; do
            [[ -f $b/$f ]] || { echo "missing $b/$f: run build-check.sh on this worktree first" >&2; exit 1; }; done
        if [[ $4 == 1 ]]; then   # --mako: libbloodframe.so and its licences (Bloodframe, built outside build-check)
            bf=${5:-${BB_BLOOD:-$HOME/bbblood}/out/bionic}; [[ -f $bf/lib/libbloodframe.so ]] || { echo "missing $bf/lib/libbloodframe.so (see build-apk.sh MAKO NOTES)" >&2; exit 1; }
        fi
        s=$(mktemp -d); trap "rm -rf $s" EXIT
        mkdir -p $s/bbport/bionic/{bin,lib,share} $s/bbport/patch-parts $s/bbport/{data,logs,user,licenses}
        cp $b/bin/bb-probe $b/bin/kgsl-chip-id $s/bbport/bionic/bin/
        pb=$(find $b -maxdepth 4 -type f \( -name bb-prepare -o -name bb-texpack \) 2>/dev/null)
        for p in $pb; do cp "$p" $s/bbport/bionic/bin/; done
        cp $b/cpu/libbbcpu.so $b/gpu/libbbgpu.so $b/gpu/libbbnet20.so $libcxx $s/bbport/bionic/lib/
        printf "#!/system/bin/sh\necho \"ps4-pkg-tool is not in this TEST runtime (build-apk.sh --runtime)\" >&2\nexit 1\n" > $s/bbport/bionic/bin/ps4-pkg-tool
        ca=$(ls ${BB_DEPS:-$HOME/bbdeps}/local-deps/android/bionic-prefix/share/cacert.pem ${BB_DEPS:-$HOME/bbdeps}/local-deps/android/bionic-prefix/*/cacert.pem 2>/dev/null | head -1 || true)
        [[ -n $ca ]] && cp "$ca" $s/bbport/bionic/share/cacert.pem
        if [[ $4 == 1 ]]; then
            cp $bf/lib/libbloodframe.so $s/bbport/bionic/lib/
            cp $bf/licenses/bloodframe-* $s/bbport/licenses/
        fi
        for f in $s/bbport/bionic/bin/* $s/bbport/bionic/lib/*; do file -b "$f" | grep -q ELF && $strip --strip-debug "$f"; chmod 755 "$f"; done
        tree=${BB_BUILDS:-$HOME/bbbuild}/$1
        cp $tree/tools/android/run-bionic.sh $s/bbport/run-bionic.sh; chmod 755 $s/bbport/run-bionic.sh
        cp $tree/tools/android/thor.ini $s/bbport/bbport.default.ini
        echo "TEST runtime built by build-apk.sh from $1 on $(date -u +%FT%TZ); no ps4-pkg-tool, libbloodframe: $([[ $4 == 1 ]] && echo built-from-pinned-commit || echo none); patch-parts: $([[ -n $3 ]] && echo "compiled from the user eboot.elf" || echo none)" > $s/bbport/licenses/TEST-RUNTIME.txt
        if [[ -n $3 ]]; then python3 -I $tree/tools/android/build_patch_parts.py --out $s/bbport/patch-parts --eboot "$3" >/dev/null; ls $s/bbport/patch-parts | wc -l | sed "s/$/ patch-parts/"; fi
        tar -C $s --owner=0 --group=0 -czf $dst/runtime.payload bbport
        sha256sum $dst/runtime.payload | cut -d" " -f1 > $dst/runtime.sha256
        tar -tzf $dst/runtime.payload | grep -E "eboot|boot-linked|game/|save/" && { echo "refusing: game-derived name in archive" >&2; exit 1; } || true
        ls -la $s/bbport/bionic/bin $s/bbport/bionic/lib' bb "$name" "$rt" "${patch_eboot:+$(to_wsl "$patch_eboot")}" "$mako" "${bloodframe:+$(to_wsl "$bloodframe")}" </dev/null
fi

# ---- Java ----
echo "-- javac"
cp_sep=";" cp_list=$(w "$android_jar")
for j in "${jars[@]}"; do cp_list+="$cp_sep$(w "$j")"; done
find "$src/src" -name '*.java' > "$st/sources.txt"
sed -i 's#^/\([a-z]\)/#\1:/#' "$st/sources.txt"
javac -nowarn -Xlint:-options --release 8 -encoding UTF-8 -classpath "$cp_list" -d "$(w "$st/classes")" @"$(w "$st/sources.txt")" 2>&1 \
    | tee "$out/javac.log"
[[ ${PIPESTATUS[0]} == 0 ]] || { echo "javac FAILED (log: $out/javac.log)" >&2; exit 1; }
echo "-- d8"
find "$st/classes" -name '*.class' | sed 's#^/\([a-z]\)/#\1:/#' > "$st/classes.txt"
jw=(); for j in "${jars[@]}"; do jw+=("$(w "$j")"); done
cmd //c "$(w "$bt/d8.bat")" --release --min-api 28 --lib "$(w "$android_jar")" --output "$(w "$st/dex")" @"$(w "$st/classes.txt")" "${jw[@]}" \
    > "$out/d8.log" 2>&1 || { cat "$out/d8.log"; echo "d8 FAILED" >&2; exit 1; }
ls "$st"/dex/*.dex >/dev/null

# ---- Manifest (test package) ----
m=$st/AndroidManifest.xml
sed -e "s/package=\"$pkg_base\"/package=\"$pkg\"/" \
    -e "s/android:authorities=\"$pkg_base\.reports\"/android:authorities=\"$pkg.reports\"/" \
    -e "s/android:taskAffinity=\"$pkg_base\.atlas\"/android:taskAffinity=\"$pkg.atlas\"/" \
    -e "s/android:versionName=\"[^\"]*\"/android:versionName=\"$version\"/" \
    -e "s/<application android:label=\"Bloodborne\"/<application android:label=\"$label\"/" \
    "$src/AndroidManifest.xml" > "$m"
(( debuggable )) && sed -i 's/<application /<application android:debuggable="true" /' "$m"
grep -q "package=\"$pkg\"" "$m" && grep -q "authorities=\"$pkg.reports\"" "$m" && grep -q "versionName=\"$version\"" "$m" \
    || { echo "manifest rewrite failed" >&2; exit 1; }
(( $(grep -c "\"$pkg_base\.\(reports\|atlas\)\"" "$m") == 0 )) || { echo "manifest still names the official provider/affinity" >&2; exit 1; }

# ---- Package, align, sign ----
echo "-- aapt / zipalign / apksigner"
"$bt/aapt.exe" package -f -M "$(w "$m")" -S "$(w "$st/res")" -A "$(w "$st/assets")" -I "$(w "$android_jar")" \
    -0 payload -0 zip -F "$(w "$st/unsigned.apk")" >"$out/aapt.log" 2>&1 || { cat "$out/aapt.log"; exit 1; }
"$py" - "$(w "$st")" <<'PY'
import sys, zipfile
from pathlib import Path
st = Path(sys.argv[1])
with zipfile.ZipFile(st/'unsigned.apk', 'a', compression=zipfile.ZIP_DEFLATED) as z:
    for p in sorted((st/'dex').glob('*.dex')): z.write(p, p.name)
    for p in sorted((st/'lib').rglob('*.so')): z.write(p, p.relative_to(st).as_posix())
PY
"$bt/zipalign.exe" -f 4 "$(w "$st/unsigned.apk")" "$(w "$st/aligned.apk")"
key=$cache/lanternborne-test.keystore
[[ -f $key ]] || keytool -genkeypair -keystore "$(w "$key")" -storepass android -keypass android -alias test \
    -dname 'CN=Bloodborne-Android LOCAL TEST build (not for release)' -keyalg RSA -keysize 2048 -validity 10000 >/dev/null 2>&1
apk=$out/Bloodborne-$suffix-${apk_tag:+$apk_tag-}$commit.apk
cmd //c "$(w "$bt/apksigner.bat")" sign --ks "$(w "$key")" --ks-pass pass:android --key-pass pass:android \
    --out "$(w "$apk")" "$(w "$st/aligned.apk")"
cmd //c "$(w "$bt/apksigner.bat")" verify "$(w "$apk")"
cp -f "$apk" "$out/latest.apk"
"$bt/aapt.exe" dump badging "$(w "$apk")" | head -3
echo "== build-apk: OK  $apk  (package $pkg)"
echo "   install (emulator/phone, side by side, never -r over the official app):"
echo "   adb -s <serial> install -r -t \"$(w "$apk")\"   # -r only ever replaces an earlier $pkg build"
