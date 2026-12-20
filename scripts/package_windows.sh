#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Cross-build the downloadable Windows x64 package (../work/windows/shadow-windows-x86_64.zip) on Linux:
#   - prebuilt shared host (app/bin/kami-gc.exe, cross-built with pinned LLVM-MinGW 20261215) plus verified GPL-3.0 Kami-No-Shinden source
#   - pinned Eye of Providence 0.1.7 Windows x64 release (app/eye-of-providence-0.1.7-windows-x86_64/, SHA-256 checked)
#   - launcher, lift profile (70c9e2c), setup/lift scripts, PLAY.cmd, and empty work/ folder
#   - zero game data, discs, cores or saves
#
#   scripts/package_windows.sh   -> ../work/windows/shadow-windows-x86_64.zip
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WORK="${SHADOW_WORK:-$(dirname "$ROOT")/work}"
OUT="$WORK/windows"
TOOLS="$WORK/tools"
mkdir -p "$OUT" "$TOOLS"

LLVM_MINGW=llvm-mingw-20261215-ucrt-ubuntu-22.04-x86_64
LLVM_TAR="$TOOLS/$LLVM_MINGW.tar.xz"
CC="${MINGW_CC:-}"
CXX="${MINGW_CXX:-}"
STRIP="${MINGW_STRIP:-}"
if [ -z "$CC" ] || [ -z "$CXX" ]; then
  if command -v x86_64-w64-mingw32-clang >/dev/null 2>&1 && command -v x86_64-w64-mingw32-clang++ >/dev/null 2>&1; then
    CC="$(command -v x86_64-w64-mingw32-clang)"
    CXX="$(command -v x86_64-w64-mingw32-clang++)"
    STRIP="$(command -v x86_64-w64-mingw32-strip || command -v llvm-strip || true)"
  else
    if [ ! -x "$TOOLS/$LLVM_MINGW/bin/x86_64-w64-mingw32-clang++" ]; then
      echo "== compiler ($LLVM_MINGW)"
      curl -fL --retry 3 -o "$LLVM_TAR" \
        "https://github.com/mstorsjo/llvm-mingw/releases/download/20261215/$LLVM_MINGW.tar.xz"
      tar -xf "$LLVM_TAR" -C "$TOOLS"
      rm -f "$LLVM_TAR"
    fi
    CC="$TOOLS/$LLVM_MINGW/bin/x86_64-w64-mingw32-clang"
    CXX="$TOOLS/$LLVM_MINGW/bin/x86_64-w64-mingw32-clang++"
    STRIP="$TOOLS/$LLVM_MINGW/bin/x86_64-w64-mingw32-strip"
  fi
fi

EOP_VERSION=0.1.7
EOP_NAME="eye-of-providence-$EOP_VERSION-windows-x86_64"
EOP_ZIP="$WORK/$EOP_NAME.zip"
EOP_SHA256=81a0f6bbeaec8e59b46475b4b3897d7bcba9974f2e07256de2ec904d61273c22
if [ ! -f "$WORK/$EOP_NAME/bin/libsagas_live_graphics.dll" ]; then
  echo "== Eye of Providence $EOP_VERSION for Windows x64"
  [ -f "$EOP_ZIP" ] || curl -fL --retry 3 -o "$EOP_ZIP" \
    "https://github.com/thebabyhippo303/eye-of-providence/releases/download/v$EOP_VERSION/$EOP_NAME.zip"
  echo "$EOP_SHA256  $EOP_ZIP" | sha256sum -c --quiet || { echo "package_windows.sh: $EOP_ZIP SHA-256 mismatch" >&2; exit 1; }
  rm -rf "$WORK/$EOP_NAME" && unzip -q "$EOP_ZIP" -d "$WORK"
fi

STAGE="$OUT/stage/shadow-windows-x86_64"
APP="$STAGE/app"
rm -rf "$OUT/stage" "$OUT/shadow-windows-x86_64.zip"
mkdir -p "$APP/bin" "$STAGE/work"

echo "== Kami-No-Shinden host source"
KAMI="$(python3 -IB "$ROOT/scripts/kami.py" --work "$WORK" --stage "$APP/Kami-No-Shinden")"

echo "== host (kami-gc.exe)"
OBJ="$OUT/obj"
rm -rf "$OBJ" && mkdir -p "$OBJ"
HASHI="$KAMI/third_party/hashi/components"
INC=(-I "$KAMI/src" -I "$HASHI/gc-dev/include" -I "$HASHI/gc-cheats/include")
"$CC" -std=c11 -O2 -DNDEBUG "${INC[@]}" -c "$HASHI/gc-dev/src/gc_dev.c" -o "$OBJ/gc_dev.o"
"$CC" -std=c11 -O2 -DNDEBUG "${INC[@]}" -c "$HASHI/gc-cheats/src/gc_cheats.c" -o "$OBJ/gc_cheats.o"
for s in gc_ax gc_host gc_disc gc_lan; do
  "$CXX" -std=c++17 -O3 -DNDEBUG "${INC[@]}" -c "$KAMI/src/$s.cpp" -o "$OBJ/$s.o"
done

"$CXX" -static -o "$APP/bin/kami-gc.exe" "$OBJ"/*.o -lws2_32
[ -n "$STRIP" ] && [ -x "$STRIP" ] && "$STRIP" --strip-unneeded "$APP/bin/kami-gc.exe"

for f in LICENSE PROVENANCE.md README.md; do [ -f "$ROOT/$f" ] && cp "$ROOT/$f" "$APP/$f"; done
for f in LICENSE PROVENANCE.md README.md; do [ -f "$ROOT/$f" ] && cp "$ROOT/$f" "$STAGE/$f"; done
for d in docs launcher lift scripts; do cp -R "$ROOT/$d" "$APP/$d"; done
find "$APP" -name '__pycache__' -o -name '*.pyc' | xargs -r rm -rf
cp -R "$WORK/$EOP_NAME" "$APP/$EOP_NAME"

printf '@echo off\r\nrem SPDX-License-Identifier: GPL-3.0-only\r\nrem Start the Shadow the Hedgehog launcher.\r\ncall "%%~dp0app\\scripts\\launcher.cmd"\r\n' > "$STAGE/PLAY.cmd"

# Gate: zero game data, discs, cores or saves in the staged package.
if find "$STAGE" -type f \( -iname '*.iso' -o -iname '*.gcm' -o -iname '*.dol' -o -iname '*.raw' -o -iname '*.so' -o -iname '*.7z' \) | grep -q .; then
  echo "package_windows.sh: refusing to package game data" >&2
  exit 1
fi
if find "$STAGE" -type f -iname '*.dll' ! -path "*/$EOP_NAME/*" | grep -q .; then
  echo "package_windows.sh: refusing to package unexpected DLL outside Eye of Providence" >&2
  exit 1
fi

(cd "$OUT/stage" && zip -qr "$OUT/shadow-windows-x86_64.zip" shadow-windows-x86_64)
rm -rf "$OUT/stage" "$OBJ"
sha256sum "$OUT/shadow-windows-x86_64.zip"
ls -la "$OUT/shadow-windows-x86_64.zip"
