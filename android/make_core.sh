#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Lift and cross-compile one of this port's games (GUPE8P) into an
# Android arm64 native core (.so) with the pinned Nimbus Lifter (70c9e2c) and the
# Android NDK (r29). Nothing game-derived is written into this repository; everything
# goes to $WORK (default ../work next to this checkout).
#
#   ANDROID_NDK=/path/to/android-ndk-r29 android/make_core.sh /path/to/game.iso
# Use the same checked import as the desktop for RVZ, WIA, NKit ISO, ISO, GCM, ZIP and 7z.
# Copy the resulting disc image (not a compressed archive) and the arm64 library to Android.
#
# If $WORK/<game id>/ppc/source/build.json already exists from an earlier lift, it is
# reused directly; otherwise Nimbus Lifter emits the portable C tree there first.
# The compiled core goes to $WORK/<game id>/android-core/<game id>.so (copy it onto
# the Android device and select it with "Choose core" in the app's launcher).
#
# Environment: ANDROID_NDK (required), SHADOW_WORK, NIMBUS_LIFTER, SHADOW_OPT (default O2),
# JOBS (default nproc).
set -euo pipefail

KIT_COMMIT=70c9e2c9b58d974e8929e955878f051981de7795
REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WORK="${SHADOW_WORK:-$(dirname "$REPO_ROOT")/work}"
DISC="${1:?usage: ANDROID_NDK=... android/make_core.sh /path/to/game.iso}"
: "${ANDROID_NDK:?set ANDROID_NDK to Android NDK r29}"

TOOLCHAIN="$ANDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64/bin"
CC="$TOOLCHAIN/aarch64-linux-android30-clang"
STRIP="$TOOLCHAIN/llvm-strip"
NM="$TOOLCHAIN/llvm-nm"
[ -x "$CC" ] || { echo "android/make_core.sh: compiler not found: $CC" >&2; exit 1; }

export SHADOW_WORK="$WORK"
DISC="$(python3 -IB "$REPO_ROOT/scripts/shadowdisc.py" import "$DISC")"
GAME="$(python3 -IB "$REPO_ROOT/scripts/shadowdisc.py" info "$DISC" | cut -d" " -f1)"
GW="$WORK/$GAME"
if [ ! -f "$REPO_ROOT/lift/$GAME/lift-profile.json" ]; then
  echo "android/make_core.sh: $GAME has no lift profile yet (lift/README.md)" >&2
  exit 1
fi

PPC="$GW/ppc"
if [ ! -f "$PPC/source/build.json" ]; then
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
  mkdir -p "$GW"
  cp "$REPO_ROOT/lift/$GAME"/*.json "$GW/"
  if [ -e "$PPC" ]; then
    echo "android/make_core.sh: $PPC exists without source/build.json; remove it to relift" >&2
    exit 1
  fi
  echo "android/make_core.sh: lifting $DISC (Nimbus Lifter $(git -C "$LIFTER" rev-parse --short HEAD 2>/dev/null || echo local)) -> $PPC"
  (cd "$GW" && "$LIFTER/nimbus-lift" --profile "$GW/lift-profile.json" --input "$DISC" --out "$PPC" --jobs "${JOBS:-$(nproc)}")
else
  echo "android/make_core.sh: reusing lifted portable source in $PPC/source"
fi

OUT_DIR="$GW/android-core"
mkdir -p "$OUT_DIR"
OPT="${SHADOW_OPT:-O2}"
JOBS="${JOBS:-$(nproc)}"
echo "android/make_core.sh: cross-compiling $GAME for arm64-v8a (-$OPT, $JOBS jobs) -> $OUT_DIR/$GAME.so"

python3 - "$PPC/source" "$OUT_DIR" "$GAME" "$CC" "$STRIP" "$NM" "$OPT" "$JOBS" <<'PY'
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

src_dir = Path(sys.argv[1])
out_dir = Path(sys.argv[2])
game = sys.argv[3]
cc = sys.argv[4]
strip = sys.argv[5]
nm = sys.argv[6]
opt = sys.argv[7]
jobs = int(sys.argv[8])

plan = json.loads((src_dir / "build.json").read_text())
units = plan["units"]
flags = [*plan["flags"], "-" + opt, "-fno-semantic-interposition"]
exports = list(plan.get("exports", []))
if "nimbus_gx_stream" not in exports:
    exports.append("nimbus_gx_stream")

t0 = time.monotonic()
with tempfile.TemporaryDirectory(dir=out_dir, prefix=".obj-") as tmp:
    tmp_path = Path(tmp)
    obj_dir = tmp_path / "obj"
    obj_dir.mkdir()

    # Stage a symlink view of src_dir so the one x86-only "+x" FP barrier constraint
    # in support header funcs/sagas_dc.h uses AArch64's "+w" without modifying ppc/source/.
    compile_root = src_dir
    dc_hdr = src_dir / "funcs" / "sagas_dc.h"
    if dc_hdr.is_file():
        hdr_txt = dc_hdr.read_text()
        if '__asm__("" : "+x"(z))' in hdr_txt:
            compile_root = tmp_path / "src"
            compile_root.mkdir()
            for entry in src_dir.iterdir():
                if entry.name in ("funcs", "unity"):
                    sub = compile_root / entry.name
                    sub.mkdir()
                    for child in entry.iterdir():
                        if entry.name == "funcs" and child.name == "sagas_dc.h":
                            patched = hdr_txt.replace(
                                '__asm__("" : "+x"(z))',
                                '__asm__("" : "+w"(z))',
                            )
                            (sub / child.name).write_text(patched)
                        else:
                            (sub / child.name).symlink_to(child)
                else:
                    (compile_root / entry.name).symlink_to(entry)

    def compile_one(item):
        idx, rel = item
        obj = obj_dir / f"part{idx:05d}.o"
        subprocess.run([cc, *flags, "-c", rel, "-o", str(obj)], cwd=compile_root, check=True)
        return obj

    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        objects = list(pool.map(compile_one, enumerate(units)))

    raw_so = obj_dir / f"{game}.so"
    subprocess.run([cc, "-shared", "-Wl,-z,defs", "-Wl,-Bsymbolic-functions", "-o", str(raw_so), *map(str, objects), "-lm"], check=True)
    subprocess.run([strip, "--strip-unneeded", str(raw_so)], check=True)

    sym_out = subprocess.check_output([nm, "-D", "--defined-only", str(raw_so)], text=True)
    public = {line.split()[-1] for line in sym_out.splitlines() if line.split()}
    missing = [e for e in exports if e not in public]
    if missing:
        raise SystemExit(f"android/make_core.sh: missing expected exports: {missing}")

    dst_so = out_dir / f"{game}.so"
    os.replace(raw_so, dst_so)

h = hashlib.sha256()
with dst_so.open("rb") as f:
    for chunk in iter(lambda: f.read(1 << 20), b""):
        h.update(chunk)
digest = h.hexdigest()
elapsed = round(time.monotonic() - t0, 2)
meta = {
    "id": game,
    "abi": "arm64-v8a",
    "optimization": opt,
    "compilation_units": len(units),
    "module": f"{game}.so",
    "module_sha256": digest,
    "size_bytes": dst_so.stat().st_size,
    "compile_seconds": elapsed,
}
(out_dir / "result-android.json").write_text(json.dumps(meta, indent=2) + "\n")
print(f"android/make_core.sh: built {dst_so} ({len(units)} units, {dst_so.stat().st_size / (1024*1024):.1f} MiB, {elapsed}s, sha256 {digest[:16]}...)")
PY
