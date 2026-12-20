#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Build the shared Kami-No-Shinden GameCube host (build/kami-gc) and its contract tests.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WORK="${SHADOW_WORK:-$(dirname "$ROOT")/work}"
KAMI="$(python3 -IB "$ROOT/scripts/kami.py" --work "$WORK")"
export CC="${CC:-$(command -v clang-20 || command -v clang || command -v cc)}"
export CXX="${CXX:-$(command -v clang++-20 || command -v clang++ || command -v c++)}"
GEN=()
if [ -f "$ROOT/build/CMakeCache.txt" ]; then
  if ! grep -Fq "CMAKE_HOME_DIRECTORY:INTERNAL=$KAMI" "$ROOT/build/CMakeCache.txt"; then
    rm -rf "$ROOT/build"
  fi
fi
[ -f "$ROOT/build/CMakeCache.txt" ] || GEN=(-G Ninja)
cmake -S "$KAMI" -B "$ROOT/build" "${GEN[@]}" -DCMAKE_BUILD_TYPE="${CMAKE_BUILD_TYPE:-Release}" -DBUILD_TESTING=ON >/dev/null
cmake --build "$ROOT/build" --parallel "${JOBS:-$(nproc)}"
echo "build_host: $ROOT/build/kami-gc"
