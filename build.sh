#!/bin/sh
# Configure (first run) and build MusicBox.
set -e
cd "$(dirname "$0")"
[ -f build/CMakeCache.txt ] || cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc 2>/dev/null || echo 4)"
