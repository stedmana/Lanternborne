#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Host-JDK test of the in-app benchmark's data code (BenchStore.java: the save backup and restore, the pack, the log lines, records, the
# report and the comparison). Synthetic files only; nothing from the game.
#   tests/android-bench/run.sh
set -euo pipefail
cd -- "$(dirname -- "$0")/../.."
root=$PWD
jdk=$(dirname "$(dirname "$(readlink -f "$(command -v javac)")")")
out=${BB_TEST_OUT:-$root/out/android-bench-test}
rm -rf "$out"; mkdir -p "$out/classes"
src=tools/android/frontend/src/com/ducvd89/bloodborne
"$jdk/bin/javac" --release 8 -Xlint:-options -d "$out/classes" $src/SafeWrite.java $src/MiniJson.java $src/SaveBackup.java $src/BenchStore.java $src/BenchSweep.java $src/BenchStats.java $src/BenchExport.java $src/BenchResume.java
"$jdk/bin/javac" --release 17 -cp "$out/classes" -d "$out/classes" tests/android-bench/BenchStoreTest.java tests/android-bench/BenchSweepTest.java tests/android-bench/BenchResumeTest.java
"$jdk/bin/java" -cp "$out/classes" com.ducvd89.bloodborne.BenchStoreTest
"$jdk/bin/java" -cp "$out/classes" com.ducvd89.bloodborne.BenchSweepTest
"$jdk/bin/java" -cp "$out/classes" com.ducvd89.bloodborne.BenchResumeTest
