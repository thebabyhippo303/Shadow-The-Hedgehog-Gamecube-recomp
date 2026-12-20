#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Lift and compile one of this port's games (GUPE8P) with the pinned Nimbus Lifter (70c9e2c).

  python -I scripts/make_core.py /path/to/game.iso

Standard library only. Writes only to SHADOW_WORK (default ../work next to this checkout), never into this repository.
On Windows x64, compiles ../work/<game id>/ppc/native/<game id>.dll with the pinned LLVM-MinGW 20261215 toolchain
(using WSL2's multi-core ext4 filesystem for the Python source-emission pass when available, else native Windows
Python + Git for Windows coreutils). On Linux, compiles ../work/<game id>/ppc/native/<game id>.so with clang.
"""
import concurrent.futures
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
import shadowdisc  # noqa: E402

WINDOWS = os.name == "nt"
KIT_COMMIT = "70c9e2c9b58d974e8929e955878f051981de7795"
LLVM_MINGW = "llvm-mingw-20261215-ucrt-x86_64"
LLVM_MINGW_URL = f"https://github.com/mstorsjo/llvm-mingw/releases/download/20261215/{LLVM_MINGW}.zip"
LLVM_MINGW_SHA256 = "3a8a99a53ba23f48e8f9c41214e3170a97aeb1b0b7d9dd2eb4e2c514669a2797"


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def ensure_lifter(work):
    lifter = Path(os.environ["NIMBUS_LIFTER"]) if os.environ.get("NIMBUS_LIFTER") else work / "Nimbus-Lifter"
    if not (lifter / "tools" / "nimbus-lifter" / "lift.py").is_file():
        work.mkdir(parents=True, exist_ok=True)
        print(f"make_core: cloning Nimbus Lifter -> {lifter}", flush=True)
        subprocess.run(["git", "-c", "core.autocrlf=false", "clone",
                        "https://github.com/thebabyhippo303/Nimbus-Lifter.git", str(lifter)], check=True)
    if not os.environ.get("NIMBUS_LIFTER"):
        head = subprocess.check_output(["git", "-C", str(lifter), "rev-parse", "HEAD"], text=True).strip()
        if head != KIT_COMMIT:
            subprocess.run(["git", "-C", str(lifter), "-c", "core.autocrlf=false", "fetch", "-q", "origin"], check=True)
            subprocess.run(["git", "-C", str(lifter), "-c", "core.autocrlf=false", "checkout", "-q", KIT_COMMIT], check=True)
    sums = lifter / "SHA256SUMS"
    for line in sums.read_text(encoding="utf-8").splitlines():
        if not line.strip():
            continue
        want, rel = line.split("  ", 1)
        target = lifter / rel
        if not target.is_file() or sha256_file(target) != want:
            raise RuntimeError(f"Nimbus Lifter integrity check failed on {rel} (ensure core.autocrlf=false)")
    return lifter


def ensure_windows_compiler(work):
    if os.environ.get("CC"):
        cc = Path(shutil.which(os.environ["CC"]) or os.environ["CC"])
        return cc, cc.with_name("llvm-objdump.exe")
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
    return cc, cc.with_name("llvm-objdump.exe")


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


def try_wsl_emit(lifter, gw, dol_tmp, out, game, jobs):
    """Multi-core Linux fork emission in WSL2 /tmp, streaming inputs/outputs over stdin/stdout tar pipes (no /mnt/c needed)."""
    if os.environ.get("SHADOW_NO_WSL") or not shutil.which("wsl.exe"):
        return False
    probe = subprocess.run(["wsl.exe", "-e", "sh", "-c", "command -v python3 tar cp patch >/dev/null"],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    if probe.returncode != 0:
        return False
    wsl_kit = f"/tmp/shadow-lifter-{KIT_COMMIT[:12]}"
    kit_check = subprocess.run(["wsl.exe", "-e", "test", "-f", f"{wsl_kit}/tools/nimbus-lifter/lift.py"])
    if kit_check.returncode != 0:
        kit_tar = gw / ".lifter.tar"
        try:
            with tarfile.open(kit_tar, "w") as tf:
                for item in ("SHA256SUMS", "nimbus-lift", "runtime", "tools"):
                    tf.add(lifter / item, arcname=item)
            with open(kit_tar, "rb") as f:
                r = subprocess.run(["wsl.exe", "-e", "sh", "-c",
                                    f"rm -rf '{wsl_kit}.part' '{wsl_kit}' && mkdir -p '{wsl_kit}.part' && "
                                    f"tar -xf - -C '{wsl_kit}.part' && mv '{wsl_kit}.part' '{wsl_kit}'"],
                                   stdin=f)
            if r.returncode != 0:
                return False
        finally:
            kit_tar.unlink(missing_ok=True)

    in_tar = gw / f".{game}-in.tar"
    out_tar = gw / f".{game}-out.tar"
    tmp_wsl = f"/tmp/shadow-lift-{os.getpid()}-{game}"
    try:
        with tarfile.open(in_tar, "w") as tf:
            for jf in sorted(gw.glob("*.json")):
                tf.add(jf, arcname=jf.name)
            tf.add(dol_tmp, arcname="main.dol")
        cmd = (
            f"set -eu; rm -rf '{tmp_wsl}' && mkdir -p '{tmp_wsl}/gw'; "
            f"tar -xf - -C '{tmp_wsl}/gw'; "
            f"NIMBUS_SOURCE_ROOT='{wsl_kit}' NIMBUS_TOOL_ROOT='{wsl_kit}' "
            f"PYTHONDONTWRITEBYTECODE=1 PYTHONHASHSEED=0 "
            f"python3 -I -B '{wsl_kit}/tools/nimbus-lifter/lift.py' "
            f"--profile '{tmp_wsl}/gw/lift-profile.json' --input '{tmp_wsl}/gw/main.dol' "
            f"--jobs {int(jobs)} --out '{tmp_wsl}/ppc' >&2; "
            f"tar -cf - -C '{tmp_wsl}' ppc; rm -rf '{tmp_wsl}'"
        )
        with open(in_tar, "rb") as fin, open(out_tar, "wb") as fout:
            rc = subprocess.run(["wsl.exe", "-e", "sh", "-c", cmd], stdin=fin, stdout=fout).returncode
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
        subprocess.run(["wsl.exe", "-e", "rm", "-rf", tmp_wsl],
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


def main(argv):
    if len(argv) < 1:
        print("usage: make_core.py /path/to/game.iso", file=sys.stderr)
        return 2
    work = Path(os.environ.get("SHADOW_WORK") or ROOT.parent / "work")
    disc = shadowdisc.import_disc(argv[0])
    ok, msg = shadowdisc.check(disc)
    if not ok:
        print(f"make_core: {msg}", file=sys.stderr)
        return 1
    game = shadowdisc.game_id(disc)
    prof_dir = ROOT / "lift" / game
    if not (prof_dir / "lift-profile.json").is_file():
        print(f"make_core: {game} has no lift profile yet (lift/README.md); put a core in {work / game / 'core'}",
              file=sys.stderr)
        return 1
    gw = work / game
    out = gw / "ppc"
    if out.exists():
        print(f"make_core: {out} already exists; remove it (or set SHADOW_WORK) to relift", file=sys.stderr)
        return 1

    lifter = ensure_lifter(work)
    if WINDOWS:
        cc, objdump = ensure_windows_compiler(work)
    else:
        cc_bin = os.environ.get("CC") or shutil.which("clang-20") or shutil.which("clang")
        if not cc_bin:
            print("make_core: clang is required", file=sys.stderr)
            return 1
        cc, objdump = Path(cc_bin), Path(shutil.which("nm") or "nm")

    gw.mkdir(parents=True, exist_ok=True)
    for jf in prof_dir.glob("*.json"):
        shutil.copy2(jf, gw / jf.name)

    # Extract verified main.dol directly via stdlib shadowdisc layout so Windows needs no Pillow/gxtex ISO unpacker.
    dol_tmp = gw / f".{game}-main.dol"
    extract_main_dol(disc, dol_tmp)
    opt = os.environ.get("SHADOW_OPT") or "O2"
    jobs = int(os.environ.get("JOBS") or (os.cpu_count() or 4))

    print(f"make_core: lifting {game} ({disc}) with Nimbus Lifter {KIT_COMMIT[:7]} -> {out}", flush=True)
    started = time.monotonic()
    try:
        emitted = WINDOWS and try_wsl_emit(lifter, gw, dol_tmp, out, game, jobs)
        if not emitted:
            if out.exists():
                shutil.rmtree(out)
            env = windows_env_with_git_tools(lifter)
            lift_jobs = "1" if WINDOWS else str(jobs)
            subprocess.run([sys.executable, "-I", "-B", str(lifter / "tools" / "nimbus-lifter" / "lift.py"),
                            "--profile", str(gw / "lift-profile.json"),
                            "--input", str(dol_tmp),
                            "--jobs", lift_jobs,
                            "--out", str(out)], cwd=str(gw), env=env, check=True)
    finally:
        dol_tmp.unlink(missing_ok=True)

    src_dir = out / "source"
    plan = json.loads((src_dir / "build.json").read_text(encoding="utf-8"))
    dst = out / "native"
    dst.mkdir(parents=True, exist_ok=True)
    obj_dir = dst / ".obj"
    obj_dir.mkdir(parents=True, exist_ok=True)
    ext = ".dll" if WINDOWS else ".so"
    flags = [f for f in plan["flags"] if not (WINDOWS and f == "-fPIC")] + [f"-{opt}"] + ([] if WINDOWS else ["-fno-semantic-interposition"])
    units = plan["units"]
    print(f"make_core: compiling {len(units)} translation units at -{opt} ({jobs} jobs)...", flush=True)

    def compile_one(item):
        idx, rel_c = item
        obj = obj_dir / f"part{idx:05d}.o"
        subprocess.run([str(cc), *flags, "-c", rel_c, "-o", str(obj)], cwd=str(src_dir), check=True)
        return obj

    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        objs = list(pool.map(compile_one, enumerate(units)))

    if WINDOWS:
        # COFF weak externals do not merge across .o files or auto-export without one strong definition unit,
        # and Windows UCRT lacks ISO C23 roundeven(double) when compiling baseline SSE2 x86-64.
        gx_hdr = src_dir / "nimbus_hand_gx.h"
        inc_strong = ""
        if gx_hdr.is_file():
            strong_text = gx_hdr.read_text(encoding="utf-8").replace("__attribute__((weak, ", "__attribute__((")
            (obj_dir / "nimbus_hand_gx_strong.h").write_text(strong_text, encoding="utf-8")
            inc_strong = '#include "nimbus_hand_gx_strong.h"\n'
        shim_c = obj_dir / "win_pe_shim.c"
        shim_c.write_text(
            '#include "generated.h"\n'
            + inc_strong +
            '#include <stdint.h>\n'
            '#include <string.h>\n'
            '__attribute__((visibility("hidden"))) double roundeven(double x) {\n'
            '    uint64_t u;\n'
            '    memcpy(&u, &x, sizeof(u));\n'
            '    uint64_t sign = u & 0x8000000000000000ULL;\n'
            '    int raw_exp = (int)((u >> 52) & 0x7FF);\n'
            '    if (raw_exp == 0x7FF) {\n'
            '        if ((u & 0x000FFFFFFFFFFFFFULL) != 0) u |= 0x0008000000000000ULL;\n'
            '        memcpy(&x, &u, sizeof(x));\n'
            '        return x;\n'
            '    }\n'
            '    int exp = raw_exp - 1023;\n'
            '    if (exp >= 52) return x;\n'
            '    if (exp < -1) { memcpy(&x, &sign, sizeof(x)); return x; }\n'
            '    if (exp == -1) {\n'
            '        if ((u & 0x000FFFFFFFFFFFFFULL) == 0) { memcpy(&x, &sign, sizeof(x)); return x; }\n'
            '        uint64_t one = sign | 0x3FF0000000000000ULL;\n'
            '        memcpy(&x, &one, sizeof(x));\n'
            '        return x;\n'
            '    }\n'
            '    uint64_t frac_mask = (1ULL << (52 - exp)) - 1ULL;\n'
            '    uint64_t half = 1ULL << (51 - exp);\n'
            '    uint64_t int_lsb = 1ULL << (52 - exp);\n'
            '    uint64_t frac = u & frac_mask;\n'
            '    u &= ~frac_mask;\n'
            '    if (frac > half || (frac == half && (u & int_lsb) != 0)) u += int_lsb;\n'
            '    memcpy(&x, &u, sizeof(x));\n'
            '    return x;\n'
            '}\n',
            encoding="utf-8",
        )
        shim_o = obj_dir / "win_pe_shim.o"
        subprocess.run([str(cc), *flags, "-I", str(obj_dir), "-c", str(shim_c), "-o", str(shim_o)],
                       cwd=str(src_dir), check=True)
        objs.append(shim_o)

    module = dst / f"{game}{ext}"
    link_cmd = [str(cc), "-shared"]
    if WINDOWS:
        link_cmd += ["-Wl,--export-all-symbols", "-o", str(module), *map(str, objs)]
    else:
        link_cmd += ["-Wl,-z,defs", "-Wl,-Bsymbolic-functions", "-o", str(module), *map(str, objs), "-lm"]
    subprocess.run(link_cmd, check=True)
    shutil.rmtree(obj_dir, ignore_errors=True)

    if WINDOWS and objdump.is_file():
        exports = subprocess.check_output([str(objdump), "-p", str(module)], text=True, errors="replace")
    else:
        exports = subprocess.check_output([str(objdump), "-D", "--defined-only", str(module)], text=True, errors="replace")
    for req in ("nimbus_get_module", "nimbus_gx_stream"):
        if req not in exports:
            raise RuntimeError(f"compiled module {module} is missing required export {req}")

    mod_sha = sha256_file(module)
    res_path = out / "result.json"
    res = json.loads(res_path.read_text(encoding="utf-8"))
    res.update(status="compiled",
               module=module.relative_to(out).as_posix(),
               module_sha256=mod_sha,
               optimization=opt,
               elapsed_seconds=round(time.monotonic() - started, 3))
    res_path.write_text(json.dumps(res, indent=2, sort_keys=True) + "\n", encoding="utf-8")

    print(f"make_core: lifted {res['metrics']['functions']} guest functions, module {res['module']} "
          f"sha256 {mod_sha[:16]}... (-{opt}, {res['elapsed_seconds']}s)", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
