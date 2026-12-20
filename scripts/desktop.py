#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 The SMS GC TNRP contributors.
"""Create a Linux desktop entry ("Play Shadow the Hedgehog") that opens the launcher.

  scripts/desktop.py [DIRECTORY]   default ~/.local/share/applications

The icon is the banner of your own disc (the launcher's chosen disc), padded
to a square and kept in the work folder; without a disc the entry has a
generic game icon.
"""
import json
import os
import struct
import sys
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
WORK = Path(os.environ.get("SHADOW_WORK") or ROOT.parent / "work")
sys.path.insert(0, str(ROOT / "scripts"))
import shadowdisc  # noqa: E402


def square_icon(disc, out):
    """The 96x32 banner centred on a 96x96 transparent square."""
    png, _ = shadowdisc.banner(disc)
    # Decode our own PNG (one IDAT, filter 0 rows) back to RGBA rows.
    pos, idat = 8, b""
    while pos < len(png):
        n = struct.unpack(">I", png[pos:pos + 4])[0]
        kind = png[pos + 4:pos + 8]
        if kind == b"IDAT":
            idat += png[pos + 8:pos + 8 + n]
        pos += 12 + n
    raw = zlib.decompress(idat)
    rows = [raw[y * (1 + 96 * 4) + 1:(y + 1) * (1 + 96 * 4)] for y in range(32)]
    blank = bytes(96 * 4)
    square = b"".join(rows[y - 32] if 32 <= y < 64 else blank for y in range(96))
    out.write_bytes(shadowdisc._png(96, 96, square))


def main():
    dest = Path(sys.argv[1]) if len(sys.argv) > 1 else Path.home() / ".local/share/applications"
    dest.mkdir(parents=True, exist_ok=True)
    icon = "applications-games"
    try:
        disc = json.loads((WORK / "launcher-settings.json").read_text()).get("disc", "")
    except (OSError, ValueError):
        disc = ""
    if disc and shadowdisc.check(disc)[0]:
        WORK.mkdir(parents=True, exist_ok=True)
        icon_path = WORK / "icon.png"
        square_icon(disc, icon_path)
        icon = str(icon_path)
    entry = dest / "shadow-the-hedgehog-recomp.desktop"
    entry.write_text(
        "[Desktop Entry]\n"
        "Type=Application\n"
        "Name=Play Shadow the Hedgehog\n"
        "Comment=Shadow the Hedgehog (native GameCube port)\n"
        f"Exec=env SHADOW_WORK={WORK} {ROOT / 'scripts/launcher.sh'}\n"
        f"Icon={icon}\n"
        "Terminal=false\n"
        "Categories=Game;\n")
    entry.chmod(0o755)
    print(f"desktop entry: {entry}")
    print(f"icon: {icon}")


if __name__ == "__main__":
    main()
