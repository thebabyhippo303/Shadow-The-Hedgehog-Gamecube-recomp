#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Source gate for Shadow the Hedgehog (GUPE8P) port:
#   * no emulator/interpreter/fallback references in launcher, scripts, or tests
#   * shared host comes from pinned Kami-No-Shinden (scripts/kami.py), never duplicated in host/
#   * no game data or generated binaries tracked in git
set -euo pipefail
cd "$(dirname "$0")/.."
fail=0
check_absent() {
  if grep -rInE --exclude=gate.sh "$1" launcher scripts tests >/dev/null 2>&1; then
    echo "gate: forbidden pattern found" >&2
    grep -rInE --exclude=gate.sh "$1" launcher scripts tests | head -5 >&2
    fail=1
  fi
}
check_absent 'dolphin|ppsspp|pcsx2|mgba|melonds'
[ -f scripts/kami.py ] || { echo "gate: scripts/kami.py missing" >&2; fail=1; }
[ ! -d host ] || { echo "gate: duplicated host/ directory must not exist (use Kami-No-Shinden via scripts/kami.py)" >&2; fail=1; }
[ ! -d third_party/hashi ] || { echo "gate: duplicated third_party/hashi must not exist (provided by Kami-No-Shinden)" >&2; fail=1; }
if git ls-files | grep -qiE '\.(iso|gcm|rvz|dol|raw|so|dll|exe|apk|zip|7z)$'; then
  echo "gate: game data or binary in tree" >&2
  fail=1
fi
[ -s LICENSE ] || { echo "gate: LICENSE missing" >&2; fail=1; }
[ "$fail" -eq 0 ] && echo "gate: PASS"
exit "$fail"
