#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Host-JDK test of the report's "Game ended: ..." line (GameExit.java), written as the last line of android-game.log.
#   tests/android-report/run.sh
set -euo pipefail
cd -- "$(dirname -- "$0")/../.."
root=$PWD
jdk="$root/.local-deps/android/jdk/usr/lib/jvm/java-27-openjdk"
[[ -x $jdk/bin/javac ]] || jdk=$(dirname "$(dirname "$(readlink -f "$(command -v javac)")")")
out=${BB_TEST_OUT:-$root/out/android-report-test}
rm -rf "$out"; mkdir -p "$out/classes"
src=tools/android/frontend/src/com/ducvd89/bloodborne
"$jdk/bin/javac" --release 8 -Xlint:-options -d "$out/classes" $src/GameExit.java
"$jdk/bin/javac" --release 17 -cp "$out/classes" -d "$out/classes" tests/android-report/GameExitTest.java
exec "$jdk/bin/java" -cp "$out/classes" com.ducvd89.bloodborne.GameExitTest
