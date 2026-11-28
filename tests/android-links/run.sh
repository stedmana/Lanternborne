#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Host-JDK test of the app's links to its own GitHub repository (ProjectLinks.java, ProjectRepo.java).
#   tests/android-links/run.sh
set -euo pipefail
cd -- "$(dirname -- "$0")/../.."
root=$PWD
jdk="$root/.local-deps/android/jdk/usr/lib/jvm/java-27-openjdk"
[[ -x $jdk/bin/javac ]] || jdk=$(dirname "$(dirname "$(readlink -f "$(command -v javac)")")")
out=${BB_TEST_OUT:-$root/out/android-links-test}
rm -rf "$out"; mkdir -p "$out/classes"
src=tools/android/frontend/src/com/ducvd89/bloodborne
"$jdk/bin/javac" --release 8 -Xlint:-options -d "$out/classes" $src/ProjectRepo.java $src/ProjectLinks.java
"$jdk/bin/javac" --release 17 -cp "$out/classes" -d "$out/classes" tests/android-links/ProjectLinksTest.java
exec "$jdk/bin/java" -cp "$out/classes" com.ducvd89.bloodborne.ProjectLinksTest
