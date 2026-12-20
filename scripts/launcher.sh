#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Open the graphical launcher.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
exec python3 -I "$ROOT/launcher/launcher.py" "$@"
