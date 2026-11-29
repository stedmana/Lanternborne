#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# run-bionic.sh's shared_cache: the GPU caches move to <game folder>/lanternborne-cache and user/cache links there.
set -u
here=$(cd "$(dirname "$0")" && pwd); root=$(cd "$here/../.." && pwd)
eval "$(sed -n '/^shared_cache() {/,/^}/p' "$root/tools/android/run-bionic.sh")"
t=$(mktemp -d); trap 'rm -rf "$t"' EXIT
failed=0; check() { if eval "$2"; then :; else echo "FAIL $1"; failed=$((failed+1)); fi; }
fresh() { rm -rf "$t/app" "$t/game"; base="$t/app"; mkdir -p "$base/user" "$t/game"; BB_GAME_DIR="$t/game"; unset BB_SHARED_CACHE; }

fresh; shared_cache >/dev/null
check "new install links" '[ -L "$base/user/cache" ] && [ "$(readlink "$base/user/cache")" = "$t/game/lanternborne-cache" ]'
check "nomedia" '[ -f "$t/game/lanternborne-cache/.nomedia" ]'
echo x > "$base/user/cache/a"; check "writes land in the game folder" '[ -f "$t/game/lanternborne-cache/a" ]'
check "again: still linked" 'shared_cache >/dev/null && [ -L "$base/user/cache" ]'

fresh; mkdir -p "$base/user/cache/mesa" "$t/game/lanternborne-cache"
echo old > "$base/user/cache/CUSA03173-drv18.vkcache"; echo m > "$base/user/cache/mesa/m1"
echo kept > "$t/game/lanternborne-cache/CUSA03173-drv18.vkcache"
shared_cache >/dev/null
check "old cache moved" '[ -f "$t/game/lanternborne-cache/mesa/m1" ]'
check "shared file not overwritten" '[ "$(cat "$t/game/lanternborne-cache/CUSA03173-drv18.vkcache")" = kept ]'
check "app copy replaced by the link" '[ -L "$base/user/cache" ]'

fresh; BB_SHARED_CACHE=0; check "off: no link" '! shared_cache && [ ! -e "$base/user/cache" ]'
fresh; BB_GAME_DIR=""; check "no game folder" '! shared_cache'
fresh; BB_GAME_DIR="$t/missing"; check "missing game folder" '! shared_cache'
if [ "$(id -u)" != 0 ]; then
  fresh; chmod a-w "$t/game"; check "read-only game folder" '! shared_cache'; chmod u+w "$t/game"
fi
[ "$failed" = 0 ] && echo "android-cache: all passed" || { echo "$failed failed"; exit 1; }
