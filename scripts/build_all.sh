#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Build the host (and, if given a disc, the lifted core), then smoke-run.
#
#   scripts/build_all.sh [/path/to/game.iso] [path/to/libsagas_live_graphics.so]
#
# Eye of Providence is required and has no fallback: the EoP library path
# defaults to $EOP_LIB, else a local Eye of Providence checkout build.
set -euo pipefail
cd "$(dirname "$0")/.."

DISC="${1:-${SHADOW_DISC:-}}"
EOP_LIB="${2:-${EOP_LIB:-$HOME/eye-of-providence-public/build/renderer/base/native/sagas/libsagas_live_graphics.so}}"
REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WORK="${SHADOW_WORK:-$(dirname "$REPO_ROOT")/work}"

cmake -S . -B build -DCMAKE_BUILD_TYPE="${CMAKE_BUILD_TYPE:-Release}" >/dev/null
cmake --build build --parallel "${JOBS:-4}"

if [ -n "$DISC" ]; then
  if [ ! -f "$WORK/ppc/native/"*.so ] 2>/dev/null; then
    if [ ! -e "$WORK/ppc" ]; then
      scripts/make_core.sh "$DISC"
    fi
  fi
  CORE="$(ls "$WORK"/ppc/native/*.so | head -1)"
  echo "build_all: core=$CORE"
  echo "build_all: eop=$EOP_LIB"
  echo "build_all: run it with:"
  echo "  ./build/shadow-gc --core $CORE --disc $DISC --eop $EOP_LIB"
fi
echo "build_all: host built at build/shadow-gc"
