#!/usr/bin/env bash
# Host test of the writetrack lane (tests/test_writetrack.cpp): g++ in WSL, plain -O2 and with ASan/UBSan.
set -eu
cd "$(dirname "$0")/.."
out=${TMPDIR:-/tmp}/bb-writetrack-test
mkdir -p "$out"
inc="-Itests/writetrack_fakes -Igpu/shim -Igpu/shadps4"
for mode in plain asan; do
    flags="-O2"
    [ $mode = asan ] && flags="-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer"
    g++ -std=c++20 $flags -Wall -Wextra -Werror -Wno-unused-parameter -Wno-sign-compare $inc tests/test_writetrack.cpp -o "$out/t-$mode" -lpthread
    echo "== $mode"
    "$out/t-$mode"
done
