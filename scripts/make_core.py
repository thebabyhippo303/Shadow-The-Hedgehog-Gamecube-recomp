#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Lift and compile this port's GameCube disc (including any REL images in lift-profile.json)
with the pinned Nimbus Lifter (70c9e2c) into one native core (.dll on Windows x64, .so on Linux).

  python -I scripts/make_core.py /path/to/game.iso

Standard library only. Writes only to SHADOW_WORK (default ../work next to this checkout), never into this repository.
Supports both single-DOL profiles and multi-image REL profiles (ppc/result.json["images"], renaming per-image
symbols via llvm-objcopy --redefine-syms so multiple RELs linked at the same address coexist in one .dll/.so).
"""
import concurrent.futures
import copy
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import tarfile
import time
import urllib.request
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import shadowdisc as discmod  # noqa: E402
import kami
import psfast as psfast_mod  # noqa: E402

WINDOWS = os.name == "nt"
WORK_ENV = "SHADOW_WORK"
OPT_ENV = "SHADOW_OPT"
FASTMEM_ENV = "SHADOW_FASTMEM"
PSFAST_ENV = "SHADOW_PSFAST"
SPLIT_COLD_ENV = "SHADOW_SPLIT_COLD"
NO_WSL_ENV = "SHADOW_NO_WSL"
KIT_COMMIT = "70c9e2c9b58d974e8929e955878f051981de7795"
KIT_ZIP_URL = f"https://github.com/thebabyhippo303/Nimbus-Lifter/archive/{KIT_COMMIT}.zip"
LLVM_MINGW = "llvm-mingw-20261215-ucrt-x86_64"
LLVM_MINGW_URL = f"https://github.com/mstorsjo/llvm-mingw/releases/download/20261215/{LLVM_MINGW}.zip"
LLVM_MINGW_SHA256 = "3a8a99a53ba23f48e8f9c41214e3170a97aeb1b0b7d9dd2eb4e2c514669a2797"


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def verify_lifter_tree(lifter):
    sums = lifter / "SHA256SUMS"
    for line in sums.read_text(encoding="utf-8").splitlines():
        if not line.strip():
            continue
        want, rel = line.split("  ", 1)
        target = lifter / rel
        if not target.is_file() or sha256_file(target) != want:
            raise RuntimeError(f"Nimbus Lifter integrity check failed on {rel} (ensure core.autocrlf=false)")


def ensure_lifter(work):
    lifter = Path(os.environ["NIMBUS_LIFTER"]) if os.environ.get("NIMBUS_LIFTER") else work / "Nimbus-Lifter"
    if not (lifter / "tools" / "nimbus-lifter" / "lift.py").is_file():
        work.mkdir(parents=True, exist_ok=True)
        if shutil.which("git"):
            print(f"make_core: cloning Nimbus Lifter -> {lifter}", flush=True)
            subprocess.run(["git", "-c", "core.autocrlf=false", "clone",
                            "https://github.com/thebabyhippo303/Nimbus-Lifter.git", str(lifter)], check=True)
        else:
            print(f"make_core: downloading Nimbus Lifter {KIT_COMMIT[:7]} archive -> {lifter}", flush=True)
            zpath = work / f".nimbus-lifter-{KIT_COMMIT[:12]}.zip"
            stage = work / f".nimbus-lifter-stage-{os.getpid()}"
            try:
                urllib.request.urlretrieve(KIT_ZIP_URL, zpath)
                shutil.rmtree(stage, ignore_errors=True)
                with zipfile.ZipFile(zpath) as zf:
                    zf.extractall(stage)
                extracted = next(stage.iterdir())
                if lifter.exists():
                    shutil.rmtree(lifter)
                extracted.replace(lifter)
            finally:
                zpath.unlink(missing_ok=True)
                shutil.rmtree(stage, ignore_errors=True)
    if not os.environ.get("NIMBUS_LIFTER") and (lifter / ".git").is_dir() and shutil.which("git"):
        head = subprocess.check_output(["git", "-C", str(lifter), "rev-parse", "HEAD"], text=True).strip()
        if head != KIT_COMMIT:
            subprocess.run(["git", "-C", str(lifter), "-c", "core.autocrlf=false", "fetch", "-q", "origin"], check=True)
            subprocess.run(["git", "-C", str(lifter), "-c", "core.autocrlf=false", "checkout", "-q", KIT_COMMIT], check=True)
    verify_lifter_tree(lifter)
    return lifter


def find_tool(cc_path, tool_base):
    """Locate llvm-nm / llvm-objcopy / llvm-objdump sibling to clang (with or without target prefix / .exe)."""
    ext = ".exe" if WINDOWS else ""
    cands = [cc_path.with_name(f"llvm-{tool_base}{ext}"), cc_path.with_name(tool_base + ext)]
    name = cc_path.name
    if "-clang" in name:
        prefix = name.split("-clang")[0]
        cands.insert(0, cc_path.with_name(f"{prefix}-{tool_base}{ext}"))
    for c in cands:
        if c.is_file():
            return c
    for w in (f"llvm-{tool_base}-20", f"llvm-{tool_base}", tool_base):
        found = shutil.which(w)
        if found:
            return Path(found)
    raise RuntimeError(f"make_core: missing {tool_base} alongside {cc_path}")


def ensure_windows_compiler(work):
    if os.environ.get("CC"):
        cc = Path(shutil.which(os.environ["CC"]) or os.environ["CC"]).absolute()
    else:
        tools = work / "tools"
        cc = tools / LLVM_MINGW / "bin" / "clang.exe"
        if not cc.is_file():
            tools.mkdir(parents=True, exist_ok=True)
            archive = tools / f"{LLVM_MINGW}.zip"
            if not archive.is_file():
                print(f"make_core: downloading {LLVM_MINGW_URL}", flush=True)
                part = tools / f"{LLVM_MINGW}.zip.part"
                urllib.request.urlretrieve(LLVM_MINGW_URL, part)
                part.replace(archive)
            got = sha256_file(archive)
            if got != LLVM_MINGW_SHA256:
                archive.unlink(missing_ok=True)
                raise RuntimeError(f"{archive} SHA-256 mismatch ({got} != {LLVM_MINGW_SHA256})")
            with zipfile.ZipFile(archive) as zf:
                zf.extractall(tools)
            archive.unlink(missing_ok=True)
    return cc, find_tool(cc, "objdump"), find_tool(cc, "nm"), find_tool(cc, "objcopy")


def extract_main_dol(disc, dest):
    with open(disc, "rb") as f:
        header = f.read(0x440)
        dol_off = struct.unpack(">I", header[0x420:0x424])[0]
        f.seek(dol_off)
        h = f.read(0x100)
        offs = struct.unpack(">18I", h[0:72])
        sizes = struct.unpack(">18I", h[0x90:0x90 + 72])
        length = max([0x100] + [o + s for o, s in zip(offs, sizes) if s])
        f.seek(dol_off)
        dest.write_bytes(f.read(length))


def stage_lift_inputs(disc, prof_dir, gw, game):
    """Copy lift JSON profiles and extract main.dol + any REL members via stdlib FST (no Pillow/ISO mount needed)."""
    gw.mkdir(parents=True, exist_ok=True)
    for jf in prof_dir.glob("*.json"):
        shutil.copy2(jf, gw / jf.name)
    for tf in ("rel-images.txt", "idle.txt"):
        if (prof_dir / tf).is_file():
            shutil.copy2(prof_dir / tf, gw / tf)
    temps = []
    dol_tmp = gw / f"_{game}_main.dol"
    extract_main_dol(disc, dol_tmp)
    temps.append(dol_tmp)
    prof_path = gw / "lift-profile.json"
    prof = json.loads(prof_path.read_text(encoding="utf-8"))
    images = (prof.get("options") or {}).get("images") or []
    if images:
        # Imported RELs are resolved relative to the profile, also inside the WSL staging archive.
        for spec in images:
            child = json.loads((prof_dir / spec["profile"]).read_text(encoding="utf-8"))
            for ref in child.get("options", {}).get("rel_imports", []):
                name = ref["file"]
                if not name or Path(name).name != name or not name.endswith(".rel"):
                    raise ValueError("REL import must name a disc member beside its profile")
                path = gw / name
                if path not in temps:
                    contents = discmod.read_file(disc, name)
                    if path.exists() and path.read_bytes() != contents:
                        raise ValueError(f"{name} in the work folder belongs to a different disc")
                    if not path.exists():
                        path.write_bytes(contents)
                    temps.append(path)
        resolved = copy.deepcopy(prof)
        new_imgs = []
        for idx, spec in enumerate(images):
            s = dict(spec)
            if "member" in s:
                member = s.pop("member")
                rel_name = f"_{game}_rel{idx}_{Path(member).name}"
                rel_path = gw / rel_name
                rel_path.write_bytes(discmod.read_file(disc, member))
                temps.append(rel_path)
                s["file"] = rel_name
            new_imgs.append(s)
        resolved["options"]["images"] = new_imgs
        res_prof = gw / "_lift_profile_resolved.json"
        res_prof.write_text(json.dumps(resolved, indent=2) + "\n", encoding="utf-8")
        temps.append(res_prof)
        return res_prof, dol_tmp, temps
    return prof_path, dol_tmp, temps


def try_wsl_emit(lifter, gw, prof_file, dol_tmp, extra_files, out, game, jobs):
    """Multi-core Linux fork emission in WSL2 /tmp, streaming inputs/outputs over stdin/stdout tar pipes."""
    if os.environ.get(NO_WSL_ENV) or not shutil.which("wsl.exe"):
        return False
    probe = subprocess.run(["wsl.exe", "--cd", "/tmp", "-e", "sh", "-c", "command -v python3 tar cp patch >/dev/null"],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    if probe.returncode != 0:
        return False
    wsl_kit = f"/tmp/nimbus-lifter-{KIT_COMMIT[:12]}"
    kit_check = subprocess.run(["wsl.exe", "--cd", "/tmp", "-e", "test", "-f", f"{wsl_kit}/tools/nimbus-lifter/lift.py"],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    if kit_check.returncode != 0:
        kit_tar = gw / ".lifter.tar"
        try:
            with tarfile.open(kit_tar, "w") as tf:
                for item in ("SHA256SUMS", "nimbus-lift", "runtime", "tools"):
                    tf.add(lifter / item, arcname=item)
            with open(kit_tar, "rb") as f:
                r = subprocess.run(["wsl.exe", "--cd", "/tmp", "-e", "sh", "-c",
                                    f"rm -rf '{wsl_kit}.part' '{wsl_kit}' && mkdir -p '{wsl_kit}.part' && "
                                    f"tar -xf - -C '{wsl_kit}.part' && mv '{wsl_kit}.part' '{wsl_kit}'"],
                                   stdin=f)
            if r.returncode != 0:
                return False
        finally:
            kit_tar.unlink(missing_ok=True)

    in_tar = gw / f".{game}-in.tar"
    out_tar = gw / f".{game}-out.tar"
    tmp_wsl = f"/tmp/nimbus-lift-{os.getpid()}-{game}"
    try:
        with tarfile.open(in_tar, "w") as tf:
            for jf in sorted(gw.glob("*.json")):
                tf.add(jf, arcname=jf.name)
            for ef in extra_files:
                if ef.is_file() and ef.suffix != ".json":
                    tf.add(ef, arcname=ef.name)
        cmd = (
            f"set -eu; rm -rf '{tmp_wsl}' && mkdir -p '{tmp_wsl}/gw'; "
            f"tar -xf - -C '{tmp_wsl}/gw'; "
            f"NIMBUS_SOURCE_ROOT='{wsl_kit}' NIMBUS_TOOL_ROOT='{wsl_kit}' "
            f"PYTHONDONTWRITEBYTECODE=1 PYTHONHASHSEED=0 "
            f"python3 -I -B '{wsl_kit}/tools/nimbus-lifter/lift.py' "
            f"--profile '{tmp_wsl}/gw/{prof_file.name}' --input '{tmp_wsl}/gw/{dol_tmp.name}' "
            f"--jobs {int(jobs)} --out '{tmp_wsl}/ppc' >&2; "
            f"tar -cf - -C '{tmp_wsl}' ppc; rm -rf '{tmp_wsl}'"
        )
        with open(in_tar, "rb") as fin, open(out_tar, "wb") as fout:
            rc = subprocess.run(["wsl.exe", "--cd", "/tmp", "-e", "sh", "-c", cmd], stdin=fin, stdout=fout).returncode
        if rc != 0 or not out_tar.is_file() or out_tar.stat().st_size == 0:
            return False
        with tarfile.open(out_tar, "r") as tf:
            members = tf.getmembers()
            for m in members:
                m.mode = 0o777 if m.isdir() else 0o666
            tf.extractall(gw, members=members, filter="data")
        return (out / "source" / "build.json").is_file()
    finally:
        in_tar.unlink(missing_ok=True)
        out_tar.unlink(missing_ok=True)
        subprocess.run(["wsl.exe", "--cd", "/tmp", "-e", "rm", "-rf", tmp_wsl],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def windows_env_with_git_tools(lifter):
    env = dict(os.environ, NIMBUS_SOURCE_ROOT=str(lifter), NIMBUS_TOOL_ROOT=str(lifter),
               PYTHONDONTWRITEBYTECODE="1", PYTHONHASHSEED="0")
    env.pop("PYTHONPATH", None)
    env.pop("PYTHONHOME", None)
    if WINDOWS:
        extra_dirs = []
        git_exe = shutil.which("git")
        if git_exe:
            cand = Path(git_exe).resolve().parents[1] / "usr" / "bin"
            if cand.is_dir():
                extra_dirs.append(str(cand))
        for p in (r"C:\Program Files\Git\usr\bin", r"C:\Program Files (x86)\Git\usr\bin"):
            if Path(p).is_dir() and p not in extra_dirs:
                extra_dirs.append(p)
        if extra_dirs:
            env["PATH"] = os.pathsep.join([*extra_dirs, env.get("PATH", "")])
    return env


ROUNDEVEN_C = """
#include <stdint.h>
#include <string.h>
__attribute__((visibility("hidden"))) double roundeven(double x) {
    uint64_t u;
    memcpy(&u, &x, sizeof(u));
    uint64_t sign = u & 0x8000000000000000ULL;
    int raw_exp = (int)((u >> 52) & 0x7FF);
    if (raw_exp == 0x7FF) {
        if ((u & 0x000FFFFFFFFFFFFFULL) != 0) u |= 0x0008000000000000ULL;
        memcpy(&x, &u, sizeof(x));
        return x;
    }
    int exp = raw_exp - 1023;
    if (exp >= 52) return x;
    if (exp < -1) { memcpy(&x, &sign, sizeof(x)); return x; }
    if (exp == -1) {
        if ((u & 0x000FFFFFFFFFFFFFULL) == 0) { memcpy(&x, &sign, sizeof(x)); return x; }
        uint64_t one = sign | 0x3FF0000000000000ULL;
        memcpy(&x, &one, sizeof(x));
        return x;
    }
    uint64_t frac_mask = (1ULL << (52 - exp)) - 1ULL;
    uint64_t half = 1ULL << (51 - exp);
    uint64_t int_lsb = 1ULL << (52 - exp);
    uint64_t frac = u & frac_mask;
    u &= ~frac_mask;
    if (frac > half || (frac == half && (u & int_lsb) != 0)) u += int_lsb;
    memcpy(&x, &u, sizeof(x));
    return x;
}
"""


def src_uses_direct_gx(src_dir):
    dgx = src_dir / "DGX_SITES.tsv"
    if dgx.is_file():
        lines = [l for l in dgx.read_text(encoding="utf-8", errors="ignore").splitlines() if l.strip()]
        return len(lines) > 1
    return (src_dir / "nimbus_hand_gx.h").is_file()


def compile_units(cc, src_dir, units, flags, obj_sub, jobs, coff_pe, include_roundeven):
    obj_sub.mkdir(parents=True, exist_ok=True)

    def compile_one(item):
        idx, rel_c = item
        obj = obj_sub / f"part{idx:05d}.o"
        subprocess.run([str(cc), *flags, "-c", rel_c, "-o", str(obj)], cwd=str(src_dir), check=True)
        return obj

    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        objs = list(pool.map(compile_one, enumerate(units)))

    if coff_pe:
        gx_hdr = src_dir / "nimbus_hand_gx.h"
        inc_strong = ""
        if gx_hdr.is_file() and src_uses_direct_gx(src_dir):
            strong_text = gx_hdr.read_text(encoding="utf-8").replace("__attribute__((weak, ", "__attribute__((")
            (obj_sub / "nimbus_hand_gx_strong.h").write_text(strong_text, encoding="utf-8")
            inc_strong = '#include "nimbus_hand_gx_strong.h"\n'
        if inc_strong or include_roundeven:
            shim_c = obj_sub / "win_pe_shim.c"
            shim_c.write_text('#include "generated.h"\n' + inc_strong + (ROUNDEVEN_C if include_roundeven else ""),
                              encoding="utf-8")
            shim_o = obj_sub / "win_pe_shim.o"
            subprocess.run([str(cc), *flags, "-I", str(obj_sub), "-c", str(shim_c), "-o", str(shim_o)],
                           cwd=str(src_dir), check=True)
            objs.append(shim_o)
    return objs


def prefix_image_objects(nm_bin, objcopy_bin, objs, prefix, tmp_dir):
    """Rename every defined global symbol across a REL image's objects to prefix + name."""
    defined = set()
    for o in objs:
        listing = subprocess.check_output([str(nm_bin), "--defined-only", "--extern-only", str(o)], text=True)
        for line in listing.splitlines():
            parts = line.split()
            if parts and not parts[-1].startswith(("__start_", "__stop_")):
                defined.add(parts[-1])
    defined -= {"roundeven", "memcpy", "memset", "memmove", "fabs", "sqrt", "floor", "ceil"}
    renames = tmp_dir / f"{prefix}renames.txt"
    renames.write_text("".join(f"{n} {prefix}{n}\n" for n in sorted(defined)), encoding="utf-8")
    for o in objs:
        subprocess.run([str(objcopy_bin), f"--redefine-syms={renames}", str(o)], check=True)


def locate_profile_dir(game):
    for cand in (ROOT / "lift" / game, ROOT / "lift"):
        if (cand / "lift-profile.json").is_file():
            data = json.loads((cand / "lift-profile.json").read_text(encoding="utf-8"))
            if data.get("id", game) == game:
                return cand
    return None


def main(argv):
    if len(argv) < 1:
        print("usage: make_core.py /path/to/game.iso", file=sys.stderr)
        return 2
    work = Path(os.environ.get(WORK_ENV) or ROOT.parent / "work")
    disc = discmod.import_disc(argv[0])
    ok, msg = discmod.check(disc)
    if not ok:
        print(f"make_core: {msg}", file=sys.stderr)
        return 1
    game = discmod.game_id(disc)
    prof_dir = locate_profile_dir(game)
    if prof_dir is None:
        print(f"make_core: {game} has no lift profile yet (lift/README.md); put a core in {work / game / 'core'}",
              file=sys.stderr)
        return 1
    gw = work / game
    out = gw / "ppc"
    coff_pe = WINDOWS or ("mingw" in (os.environ.get("CC") or "").lower())
    ext = ".dll" if coff_pe else ".so"

    if WINDOWS and not os.environ.get("CC"):
        cc, objdump, nm_bin, objcopy_bin = ensure_windows_compiler(work)
    else:
        cc_bin = os.environ.get("CC") or shutil.which("clang-20") or shutil.which("clang")
        if not cc_bin:
            print("make_core: clang is required", file=sys.stderr)
            return 1
        cc = Path(shutil.which(cc_bin) or cc_bin).absolute()
        objdump = find_tool(cc, "objdump") if coff_pe else find_tool(cc, "nm")
        nm_bin = find_tool(cc, "nm")
        objcopy_bin = find_tool(cc, "objcopy")

    opt = os.environ.get(OPT_ENV) or "O3"
    # The x86-64 arena spans the Windows shared user page. Keep the portable
    # memory helpers on Windows, including cross-builds. Linux can opt in.
    use_fastmem = not coff_pe and os.environ.get(FASTMEM_ENV, "0") == "1"
    use_psfast = os.environ.get(PSFAST_ENV, "1") != "0"
    use_split_cold = not coff_pe and os.environ.get(SPLIT_COLD_ENV, "1") != "0"
    jobs = int(os.environ.get("JOBS") or (os.cpu_count() or 4))
    started = time.monotonic()

    if not (out / "source" / "build.json").is_file():
        if out.exists():
            print(f"make_core: {out} exists without source/build.json; remove it to relift", file=sys.stderr)
            return 1
        lifter = ensure_lifter(work)
        prof_file, dol_tmp, temps = stage_lift_inputs(disc, prof_dir, gw, game)
        print(f"make_core: lifting {game} ({disc}) with Nimbus Lifter {KIT_COMMIT[:7]} -> {out}", flush=True)
        try:
            emitted = WINDOWS and try_wsl_emit(lifter, gw, prof_file, dol_tmp, temps, out, game, jobs)
            if not emitted:
                if out.exists():
                    shutil.rmtree(out)
                env = windows_env_with_git_tools(lifter)
                lift_jobs = "1" if WINDOWS else str(jobs)
                subprocess.run([sys.executable, "-I", "-B", str(lifter / "tools" / "nimbus-lifter" / "lift.py"),
                                "--profile", str(prof_file),
                                "--input", str(dol_tmp),
                                "--jobs", lift_jobs,
                                "--out", str(out)], cwd=str(gw), env=env, check=True)
        finally:
            for t in temps:
                if t.name.startswith("_"):
                    t.unlink(missing_ok=True)
    else:
        for tf in ("rel-images.txt", "idle.txt"):
            if (prof_dir / tf).is_file():
                shutil.copy2(prof_dir / tf, gw / tf)
        print(f"make_core: reusing lifted portable C in {out / 'source'}", flush=True)

    res_path = out / "result.json"
    res = json.loads(res_path.read_text(encoding="utf-8"))
    src_dir = out / "source"
    plan = json.loads((src_dir / "build.json").read_text(encoding="utf-8"))
    dst = out / "native"
    dst.mkdir(parents=True, exist_ok=True)
    obj_dir = dst / f".obj-{os.getpid()}"
    shutil.rmtree(obj_dir, ignore_errors=True)
    obj_dir.mkdir(parents=True, exist_ok=True)

    try:
        def build_flags(raw_flags):
            flt = [f for f in raw_flags if not (coff_pe and f == "-fPIC") and not (use_fastmem and f == "-DNIMBUS_NO_FASTMEM")]
            flt += ["-Ifuncs", f"-{opt}"]
            if not coff_pe:
                flt += ["-fno-semantic-interposition", "-ffunction-sections"]
            if use_fastmem:
                flt += ["-DNIMBUS_FM_NAKED", "-DNIMBUS_FM_NAKED_PLAIN"]
            return flt

        staged_main, st_main = psfast_mod.stage_tree(
            src_dir, obj_dir / "src_main", split_cold=use_split_cold, enable_psfast=use_psfast
        )
        stamp = kami.image_stamper(work)
        build_ids = {"main": stamp(src_dir, staged_main, optimization=opt,
                                   psfast=use_psfast, fastmem=use_fastmem)}
        main_flags = build_flags(plan["flags"])
        print(f"make_core: compiling main ({len(plan['units'])} units, psfast={st_main['sites']} sites, fastmem={use_fastmem}) at -{opt} ({jobs} jobs)...", flush=True)
        objs = compile_units(cc, staged_main, plan["units"], main_flags, obj_dir / "main", jobs,
                             coff_pe=coff_pe, include_roundeven=True)
        req_exports = list(plan.get("exports", [])) + ["nimbus_core_build_id_v1"]
        if src_uses_direct_gx(src_dir) and "nimbus_gx_stream" not in req_exports:
            req_exports.append("nimbus_gx_stream")
        if use_fastmem:
            for fm_sym in ("sagas_fastmem_base", "sagas_fastmem_extable"):
                if fm_sym not in req_exports:
                    req_exports.append(fm_sym)

        ps_summary = {"main": st_main}
        for img in res.get("images", []):
            prefix = img["prefix"]
            img_src = out / img["source"]
            img_plan = json.loads((img_src / "build.json").read_text(encoding="utf-8"))
            staged_img, st_img = psfast_mod.stage_tree(
                img_src, obj_dir / f"src_{prefix}", split_cold=use_split_cold, enable_psfast=use_psfast
            )
            ps_summary[prefix] = st_img
            build_ids[prefix] = stamp(img_src, staged_img, optimization=opt,
                                      psfast=use_psfast, fastmem=use_fastmem)
            img_flags = build_flags(img_plan["flags"])
            print(f"make_core: compiling image {prefix} ({img['id']}, {len(img_plan['units'])} units, psfast={st_img['sites']} sites)...", flush=True)
            img_objs = compile_units(cc, staged_img, img_plan["units"], img_flags, obj_dir / prefix, jobs,
                                     coff_pe=coff_pe, include_roundeven=False)
            prefix_image_objects(nm_bin, objcopy_bin, img_objs, prefix, obj_dir)
            objs.extend(img_objs)
            req_exports.append(prefix + "nimbus_core_build_id_v1")
            req_exports.extend(prefix + e for e in img_plan.get("exports", []))
            if src_uses_direct_gx(img_src) and (prefix + "nimbus_gx_stream") not in req_exports:
                req_exports.append(prefix + "nimbus_gx_stream")

        module = dst / f"{game}{ext}"
        candidate = obj_dir / module.name
        link_cmd = [str(cc), "-shared"]
        if coff_pe:
            link_cmd += ["-Wl,--export-all-symbols", "-o", str(candidate), *map(str, objs)]
        else:
            link_cmd += ["-Wl,-z,defs", "-Wl,-Bsymbolic-functions"]
            if use_split_cold:
                # Prefer lld when available. GNU ld joins the cold section to
                # .text by default, without needing the lld-specific option.
                lld = cc.with_name("ld.lld")
                if not lld.is_file():
                    found = shutil.which("ld.lld-20") or shutil.which("ld.lld")
                    lld = Path(found) if found else None
                if lld:
                    link_cmd.extend([f"--ld-path={lld}", "-Wl,-z,keep-text-section-prefix"])
            link_cmd += ["-o", str(candidate), *map(str, objs), "-lm"]
        subprocess.run(link_cmd, check=True)
        if coff_pe:
            exports = subprocess.check_output([str(objdump), "-p", str(candidate)], text=True, errors="replace")
        else:
            exports = subprocess.check_output([str(nm_bin), "-D", "--defined-only", str(candidate)], text=True, errors="replace")
        for req in req_exports:
            if req not in exports:
                raise RuntimeError(f"compiled module {module} is missing required export {req}")

        mod_sha = sha256_file(candidate)
        # Only replace a working core once linking and export checks succeed.
        os.replace(candidate, module)
    finally:
        shutil.rmtree(obj_dir, ignore_errors=True)

    res.update(status="compiled", core_build_ids=build_ids,
               module=module.relative_to(out).as_posix(),
               module_sha256=mod_sha,
               optimization=opt, fastmem=use_fastmem, split_cold=use_split_cold,
               psfast=ps_summary if use_psfast else False,
               elapsed_seconds=round(time.monotonic() - started, 3))
    res_path.write_text(json.dumps(res, indent=2, sort_keys=True) + "\n", encoding="utf-8")

    print(f"make_core: built {module} ({res['metrics']['functions']} main funcs + {len(res.get('images', []))} REL image(s), "
          f"sha256 {mod_sha[:16]}..., -{opt}, {res['elapsed_seconds']}s)", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
