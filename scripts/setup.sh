#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# One-time setup: check the tools, build Eye of Providence and the host, and,
# when you give your disc, stage it and lift the game. Nothing game-derived
# is written into this repository; everything goes to ../work.
#
#   scripts/setup.sh [DISC.iso | ARCHIVE.7z/.zip]
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WORK="${SHADOW_WORK:-$(dirname "$ROOT")/work}"
export SHADOW_WORK="$WORK"

missing=()
for c in git cmake ninja python3 patch nm curl tar sha256sum; do command -v "$c" >/dev/null || missing+=("$c"); done
command -v clang-20 >/dev/null || command -v clang >/dev/null || missing+=("clang-20")
python3 -c 'import gi; gi.require_version("Gtk", "3.0")' 2>/dev/null || echo "setup: note: python3-gi with GTK 3 is needed for the launcher window" >&2
command -v 7z >/dev/null || echo "setup: note: 7z (p7zip-full) is needed to open a disc kept in a .7z/.zip" >&2
if [ ${#missing[@]} -gt 0 ]; then
  echo "setup: missing: ${missing[*]}" >&2
  echo "On Ubuntu: sudo apt-get install build-essential git cmake ninja-build clang-20 python3 python3-gi gir1.2-gtk-3.0 \\" >&2
  echo "  p7zip-full curl libvulkan1 libpng16-16t64 libfreetype6" >&2
  echo "(Building Eye of Providence from source, EOP_FROM_SOURCE=1, needs more: see its BUILD.md.)" >&2
  exit 1
fi
mkdir -p "$WORK"

echo "== Eye of Providence (renderer)"
if [ -n "${EOP_LIB:-}" ] && [ -f "$EOP_LIB" ]; then echo "setup: using EOP_LIB=$EOP_LIB"; else "$ROOT/scripts/build_eop.sh"; fi

echo "== host"
"$ROOT/scripts/build_host.sh"

if [ $# -gt 0 ]; then
  echo "== disc"
  DISC="$(python3 -I "$ROOT/scripts/shadowdisc.py" import "$1")"
  GAME="$(python3 -I "$ROOT/scripts/shadowdisc.py" info "$DISC" | cut -d" " -f1)"
  GW="$WORK/$GAME"
  echo "== core ($GAME)"
  if ls "$GW"/core/*.so >/dev/null 2>&1; then
    echo "setup: using the core you supplied in $GW/core"
  elif ls "$GW"/ppc/native/*.so >/dev/null 2>&1; then
    # Both release levels are playable. An explicitly requested level or a
    # change of memory mode only needs a rebuild from cached portable source.
    read -r OPT FAST STAMP < <(python3 -IB - "$GW/ppc/result.json" <<'PYCORE'
import json,sys
try:
    with open(sys.argv[1]) as f:
        data = json.load(f)
except (OSError, ValueError):
    data = {}
print(data.get("optimization") or "?", int(bool(data.get("fastmem"))), int(bool(data.get("core_build_ids", {}).get("main"))))
PYCORE
)
    if [ "$STAMP" != 1 ] || { [ "$OPT" != O2 ] && [ "$OPT" != O3 ]; } ||
       { [ -n "${SHADOW_OPT:-}" ] && [ "$OPT" != "$SHADOW_OPT" ]; } ||
       [ "$FAST" != "${SHADOW_FASTMEM:-0}" ]; then
      python3 -IB "$ROOT/scripts/make_core.py" "$DISC"
    else
      echo "setup: core already lifted in $GW (-$OPT)"
    fi
  elif [ -f "$ROOT/lift/$GAME/lift-profile.json" ]; then
    echo "== lift (Nimbus Lifter 70c9e2c, pinned)"
    "$ROOT/scripts/make_core.sh" "$DISC"
  else
    echo "setup: $GAME has no lift profile yet (lift/README.md): put its core in $GW/core/ to play it" >&2
  fi
  echo "setup: done. Play with scripts/launcher.sh, or scripts/run.sh"
else
  echo "setup: done. Give your disc to the launcher (scripts/launcher.sh) or run scripts/setup.sh DISC"
fi
