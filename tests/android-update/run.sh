#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Host-JDK test of the in-app update check's release choice (UpdateCatalog.java) against canned GitHub answers.
# Needs org.json (on Android it is part of the platform): the pinned Maven jar, downloaded once into .local-deps.
#   tests/android-update/run.sh        (exit 77 = skipped: no JDK or no jar and no network)
set -euo pipefail
cd -- "$(dirname -- "$0")/../.."
root=$PWD
jdk="$root/.local-deps/android/jdk/usr/lib/jvm/java-27-openjdk"
[[ -x $jdk/bin/javac ]] || jdk=$(dirname "$(dirname "$(readlink -f "$(command -v javac)")")")
jar=$root/.local-deps/java/json-20240303.jar
sha=3cf6cd6892e32e2b4c1c39e0f52f5248a2f5b37646fdfbb79a66b46b618414ed
if [[ ! -f $jar ]] || ! echo "$sha  $jar" | sha256sum -c --quiet - 2>/dev/null; then
    mkdir -p "$(dirname "$jar")"
    curl -sfL --retry 2 -o "$jar.part" https://repo1.maven.org/maven2/org/json/json/20240303/json-20240303.jar || { echo "no org.json jar (offline?)"; exit 77; }
    echo "$sha  $jar.part" | sha256sum -c --quiet - || { echo "org.json jar: sha256 mismatch"; rm -f "$jar.part"; exit 1; }
    mv "$jar.part" "$jar"
fi
out=${BB_TEST_OUT:-$root/out/android-update-test}
rm -rf "$out"; mkdir -p "$out/classes"
src=tools/android/frontend/src/com/ducvd89/bloodborne
"$jdk/bin/javac" --release 8 -Xlint:-options -cp "$jar" -d "$out/classes" $src/ProjectRepo.java $src/ProjectLinks.java $src/UpdateCatalog.java
"$jdk/bin/javac" --release 17 -cp "$out/classes:$jar" -d "$out/classes" tests/android-update/UpdateCatalogTest.java
exec "$jdk/bin/java" -cp "$out/classes:$jar" com.ducvd89.bloodborne.UpdateCatalogTest
