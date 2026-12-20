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
# Environment: ANDROID_NDK (required), SHADOW_WORK, NIMBUS_LIFTER, SHADOW_OPT (default O3),
# JOBS (default nproc).
# Set SHADOW_FASTMEM=1 to test arena memory. Set SHADOW_PSFAST=0 or SHADOW_SPLIT_COLD=0 to disable a pass.
# SHADOW_KEEP_UNSTRIPPED accepts a separate file path for local symbols.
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
OBJCOPY="$TOOLCHAIN/llvm-objcopy"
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
OPT="${SHADOW_OPT:-O3}"
JOBS="${JOBS:-$(nproc)}"
# Android may route frequent MMIO faults through ART. Use checked accesses by default.
FASTMEM="${SHADOW_FASTMEM:-0}"
PSFAST="${SHADOW_PSFAST:-1}"
SPLIT_COLD="${SHADOW_SPLIT_COLD:-1}"
KEEP_UNSTRIPPED="${SHADOW_KEEP_UNSTRIPPED:-}"
echo "android/make_core.sh: cross-compiling $GAME for arm64-v8a (-$OPT, fastmem=$FASTMEM, psfast=$PSFAST, split_cold=$SPLIT_COLD, $JOBS jobs) -> $OUT_DIR/$GAME.so"

python3 -IB - "$REPO_ROOT" "$PPC" "$OUT_DIR" "$GAME" "$CC" "$STRIP" "$NM" "$OBJCOPY" "$OPT" "$JOBS" "$FASTMEM" "$PSFAST" "$SPLIT_COLD" "$KEEP_UNSTRIPPED" <<'PY'
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

repo_root = Path(sys.argv[1])
ppc_dir = Path(sys.argv[2])
out_dir = Path(sys.argv[3])
game = sys.argv[4]
cc, strip, nm, objcopy = sys.argv[5], sys.argv[6], sys.argv[7], sys.argv[8]
opt = sys.argv[9]
jobs = int(sys.argv[10])
use_fastmem = sys.argv[11] != "0"
use_psfast = sys.argv[12] != "0"
use_split_cold = sys.argv[13] != "0"
keep_unstripped = sys.argv[14]

sys.path.insert(0, str(repo_root / "scripts"))
import kami
import psfast as psfast_mod

res = json.loads((ppc_dir / "result.json").read_text())
src_dir = ppc_dir / "source"
plan = json.loads((src_dir / "build.json").read_text())


def compile_tree(tree_src: Path, tree_plan: dict, stage_dir: Path, obj_sub: Path, label: str):
    croot, stats = psfast_mod.stage_tree(
        tree_src, stage_dir, split_cold=use_split_cold, enable_psfast=use_psfast
    )
    build_ids[label] = stamp(tree_src, croot, optimization=opt, psfast=use_psfast, fastmem=use_fastmem)
    print(f"  [{label}] psfast: {stats['functions']} functions, {stats['sites']} paired-single statements", flush=True)
    obj_sub.mkdir(parents=True, exist_ok=True)
    base_flags = [f for f in tree_plan["flags"] if not (use_fastmem and f == "-DNIMBUS_NO_FASTMEM")]
    flags = [*base_flags, "-Ifuncs", "-" + opt, "-fno-semantic-interposition", "-ffunction-sections"]
    if use_fastmem:
        flags += ["-DNIMBUS_FM_NAKED_A64", "-DNIMBUS_FM_PRESERVE_STORE"]

    def compile_one(item):
        idx, rel = item
        obj = obj_sub / f"part{idx:05d}.o"
        subprocess.run([cc, *flags, "-c", rel, "-o", str(obj)], cwd=croot, check=True)
        return obj

    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        return list(pool.map(compile_one, enumerate(tree_plan["units"]))), stats


t0 = time.monotonic()
total_units = len(plan["units"])
ps_summary = {}
build_ids = {}
stamp = kami.image_stamper(out_dir.parents[1])
with tempfile.TemporaryDirectory(dir=out_dir, prefix=".obj-") as tmp:
    tmp_path = Path(tmp)
    objects, st_main = compile_tree(src_dir, plan, tmp_path / "src_main", tmp_path / "obj_main", "main")
    ps_summary["main"] = st_main
    exports = list(plan.get("exports", [])) + ["nimbus_core_build_id_v1"]
    if (src_dir / "nimbus_hand_gx.h").is_file() and "nimbus_gx_stream" not in exports:
        exports.append("nimbus_gx_stream")
    if use_fastmem:
        for fm_sym in ("sagas_fastmem_base", "sagas_fastmem_extable"):
            if fm_sym not in exports:
                exports.append(fm_sym)

    for img in res.get("images", []):
        prefix = img["prefix"]
        img_src = ppc_dir / img["source"]
        img_plan = json.loads((img_src / "build.json").read_text())
        total_units += len(img_plan["units"])
        parts, st_img = compile_tree(img_src, img_plan, tmp_path / f"src_{prefix}", tmp_path / f"obj_{prefix}", prefix)
        ps_summary[prefix] = st_img
        joined = tmp_path / f"{prefix}image.o"
        subprocess.run([cc, "-r", "-nostdlib", "-o", str(joined), *map(str, parts)], check=True)
        listing = subprocess.check_output([nm, "--defined-only", "--extern-only", str(joined)], text=True)
        names = sorted({line.split()[-1] for line in listing.splitlines()
                        if line.split() and not line.split()[-1].startswith("__start_") and not line.split()[-1].startswith("__stop_")})
        renames = tmp_path / f"{prefix}renames.txt"
        renames.write_text("".join(f"{n} {prefix}{n}\n" for n in names))
        subprocess.run([objcopy, f"--redefine-syms={renames}", str(joined)], check=True)
        objects.append(joined)
        exports.append(prefix + "nimbus_core_build_id_v1")
        exports.extend(prefix + e for e in img_plan.get("exports", []))

    raw_so = tmp_path / f"{game}.so"
    link_flags = ["-shared", "-Wl,-z,defs", "-Wl,-Bsymbolic-functions"]
    if use_split_cold:
        link_flags.append("-Wl,-z,keep-text-section-prefix")
    subprocess.run([cc, *link_flags, "-o", str(raw_so), *map(str, objects), "-lm"], check=True)
    if keep_unstripped:
        kp = Path(keep_unstripped)
        if kp.resolve() == (out_dir / f"{game}.so").resolve():
            raise SystemExit("Keep symbols in a separate file from the Android core")
        kp.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(raw_so, kp)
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
    "core_build_ids": build_ids,
    "optimization": opt,
    "fastmem": use_fastmem,
    "psfast": ps_summary if use_psfast else False,
    "split_cold": use_split_cold,
    "compilation_units": total_units,
    "images": [i["prefix"] for i in res.get("images", [])],
    "module": f"{game}.so",
    "module_sha256": digest,
    "size_bytes": dst_so.stat().st_size,
    "compile_seconds": elapsed,
}
(out_dir / "result-android.json").write_text(json.dumps(meta, indent=2) + "\n")
print(f"android/make_core.sh: built {dst_so} ({total_units} units, {len(res.get('images', []))} REL image(s), "
      f"fastmem={use_fastmem}, {dst_so.stat().st_size / (1024*1024):.1f} MiB, {elapsed}s, sha256 {digest[:16]}...)")
PY
