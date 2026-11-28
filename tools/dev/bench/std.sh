#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# std.sh: the standard benchmark: one launch = camera route lap (warm-up, also measured) then the controller replay of the same
# walk (the main number). No cool-down. Everything benchrun.sh accepts (APK, BB_PKG, SAVE, ...) works here too.
#   APK=<apk> AOT=official|test bash std.sh NAME ["ENV ..."] [NAME "ENV" ...]
# AOT=official: the app-built libbbaot (files/bbport/aot/ of the test package, the default);
# AOT=test: files/bbport/aot-test/libbbaot.so (a libbbaot you pushed there, e.g. built with newer hook catalogs).
HERE=$(cd -- "$(dirname -- "$0")" && pwd)
. "$HERE/../lib.sh"
[ $# -ge 1 ] || { sed -n '2,8p' "$0"; exit 1; }
case "${AOT:-official}" in
  official) aot=/data/data/$BB_PKG/files/bbport/aot/libbbaot.so ;;
  test) aot=/data/data/$BB_PKG/files/bbport/aot-test/libbbaot.so ;;
  *) echo "AOT=official|test"; exit 1 ;;
esac
args=()
while [ $# -gt 0 ]; do args+=("$1" "BB_AOT=$aot ${2:-}"); shift 2 || shift $#; done
CAM=$HERE/routes/walk.bbcam INPUT=$HERE/routes/walk.bbinput LAPS=1 bash "$HERE/benchrun.sh" "${args[@]}"
