#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Build the host (build/shadow-gc) and the Hashi contract test.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
export CC="${CC:-$(command -v clang-20 || command -v clang)}" CXX="${CXX:-$(command -v clang++-20 || command -v clang++)}"
GEN=()
[ -f "$ROOT/build/CMakeCache.txt" ] || GEN=(-G Ninja)   # an existing build keeps its generator
cmake -S "$ROOT" -B "$ROOT/build" "${GEN[@]}" -DCMAKE_BUILD_TYPE="${CMAKE_BUILD_TYPE:-Release}" >/dev/null
cmake --build "$ROOT/build" --parallel "${JOBS:-$(nproc)}"
echo "build_host: $ROOT/build/shadow-gc"
