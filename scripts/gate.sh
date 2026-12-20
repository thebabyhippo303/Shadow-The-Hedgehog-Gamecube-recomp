#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Source gate for this template: the rules that must never regress.
#   * no emulator/interpreter/fallback paths in the host
#   * EoP is required (no optional renderer)
#   * no game data or generated code in the tree
set -euo pipefail
cd "$(dirname "$0")/.."
fail=0
check_absent() { if grep -rInE --exclude=gate.sh "$1" host tests launcher CMakeLists.txt >/dev/null 2>&1; then echo "gate: forbidden pattern found" >&2; grep -rInE --exclude=gate.sh "$1" host tests launcher CMakeLists.txt | head -5 >&2; fail=1; fi; }
check_absent 'dolphin|ppsspp|pcsx2|mgba|melonds'
# The host must refuse to run without EoP.
grep -q -- '--eop is required' host/gc_host.cpp || { echo "gate: EoP-required check missing in host" >&2; fail=1; }
# No game inputs or generated artefacts tracked in the tree.
if git ls-files | grep -qiE '\.(iso|gcm|dol|raw|so|dll|exe|apk|zip|7z)$'; then echo "gate: game data or binary in tree" >&2; fail=1; fi
[ -s LICENSE ] || { echo "gate: LICENSE missing" >&2; fail=1; }
[ -f third_party/hashi/LICENSE ] || { echo "gate: Hashi license missing" >&2; fail=1; }
[ "$fail" -eq 0 ] && echo "gate: PASS"
exit "$fail"
