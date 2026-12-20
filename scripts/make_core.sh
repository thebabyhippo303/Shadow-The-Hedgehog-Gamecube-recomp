#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Lift one of this port's games (GUPE8P) with the Nimbus Lifter (pinned commit 70c9e2c) into
# one native core. The disc image and everything generated from it stay
# OUTSIDE this repository (see .gitignore): this script writes only to $WORK
# (default ../work next to this checkout).
#
#   scripts/make_core.sh /path/to/game.iso
#
# One lift, one module: main.dol (these games have no REL modules). The game is
# the disc's; its lift profile and Direct GX descriptor are in lift/<game id>/
# (the descriptor comes from the lifter's dgx_game.py), and the lift goes to
# $WORK/<game id>/ppc. A game with no profile yet is refused with that reason.
#
# The core is compiled at -O2 (SHADOW_OPT=O0..O3 overrides; the lifter's own
# default is O0, a debugging build).
#
# Inputs decided by tools, not by eye: the lifter reads the disc, finds the
# functions and refuses (non-zero exit) if any reached instruction is
# unsupported. Two runs of the same inputs produce byte-identical source
# (result.json records the digests).
set -euo pipefail

KIT_COMMIT=70c9e2c9b58d974e8929e955878f051981de7795
REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WORK="${SHADOW_WORK:-$(dirname "$REPO_ROOT")/work}"
DISC="${1:?usage: make_core.sh /path/to/game.iso}"

LIFTER="${NIMBUS_LIFTER:-$WORK/Nimbus-Lifter}"
if [ ! -x "$LIFTER/nimbus-lift" ]; then
  mkdir -p "$WORK"
  git clone https://github.com/thebabyhippo303/Nimbus-Lifter.git "$LIFTER"
fi
if [ -z "${NIMBUS_LIFTER:-}" ] && [ "$(git -C "$LIFTER" rev-parse HEAD)" != "$KIT_COMMIT" ]; then
  git -C "$LIFTER" fetch -q origin
  git -C "$LIFTER" checkout -q "$KIT_COMMIT"
fi
"$LIFTER/nimbus-lift" --verify >/dev/null
GAME="$(python3 -I "$REPO_ROOT/scripts/shadowdisc.py" info "$DISC" | cut -d" " -f1)"
GW="$WORK/$GAME"
if [ ! -f "$REPO_ROOT/lift/$GAME/lift-profile.json" ]; then
  echo "make_core: $GAME has no lift profile yet (lift/README.md); put a core you have in $GW/core/ instead" >&2
  exit 1
fi
mkdir -p "$GW"
cp "$REPO_ROOT/lift/$GAME"/*.json "$GW/"
OUT="$GW/ppc"
if [ -e "$OUT" ]; then
  echo "make_core: $OUT already exists; remove it (or set SHADOW_WORK) to relift" >&2
  exit 1
fi
echo "make_core: lifting $DISC (Nimbus Lifter $(git -C "$LIFTER" rev-parse --short HEAD 2>/dev/null || echo local)) -> $OUT"
(cd "$GW" && "$LIFTER/nimbus-lift" --profile "$GW/lift-profile.json" --input "$DISC" --out "$OUT" --compile --opt "${SHADOW_OPT:-O2}" --jobs "${JOBS:-$(nproc)}")

python3 - "$OUT/result.json" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
assert r["status"] == "compiled", r
print("make_core: lifted", r["metrics"]["functions"], "guest functions, module",
      r["module"], "sha256", r["module_sha256"][:16] + "...")
for i in r.get("images", []):
    print("make_core: image", i["prefix"], i["id"], i.get("member"), i["metrics"]["functions"], "guest functions")
print("make_core: one core .so at", r["module"], "inside the lift output (keep it outside the repo)")
PY
