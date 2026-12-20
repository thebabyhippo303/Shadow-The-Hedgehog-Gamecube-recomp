#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Resolve one pinned Kami-No-Shinden source tree for every target.

Print just its absolute path. Use --stage DIR to include the exact source in
a distribution. KAMI_HOST_DIR selects a local development tree for builds.
"""
import argparse
import hashlib
import os
from pathlib import Path
import shutil
import tempfile
import urllib.request
import zipfile

KAMI_COMMIT = "dc3b26267b1d175e2739d0ceb4050d1b62c345cf"
KAMI_SHA256 = "f08ebba42ae2cd951b14ceddad5bd0d0cd88eb47c40d232ee69572ef00c31526"
URL = f"https://codeload.github.com/thebabyhippo303/Kami-No-Shinden/zip/{KAMI_COMMIT}"


def tree_hash(root):
    """Bind names and file bytes, independent of ZIP timestamps or compression."""
    h = hashlib.sha256()
    for path in sorted(root.rglob("*"), key=lambda p: p.relative_to(root).as_posix()):
        name = path.relative_to(root).as_posix()
        if name.split("/")[0] == ".git":
            continue
        if path.is_symlink():
            raise ValueError(f"unexpected link in Kami source: {name}")
        if path.is_file():
            h.update(name.encode("utf-8") + b"\0")
            h.update(hashlib.sha256(path.read_bytes()).digest())
    return h.hexdigest()


def verified(root):
    if tree_hash(root) != KAMI_SHA256:
        raise ValueError(f"Kami source mismatch at {root}. Expected {KAMI_COMMIT}. "
                         "Keep any edits and move the old folder aside before retrying.")
    return root


def resolve(work):
    if os.environ.get("KAMI_HOST_DIR"):
        local = Path(os.environ["KAMI_HOST_DIR"]).resolve()
        if not (local / "src/gc_host.cpp").is_file():
            raise ValueError("KAMI_HOST_DIR must contain src/gc_host.cpp")
        return local
    bundled = Path(__file__).resolve().parents[1] / "Kami-No-Shinden"
    if bundled.is_dir():
        return verified(bundled)
    base = work.resolve() / "Kami-No-Shinden"
    target = base / KAMI_COMMIT
    if target.exists():
        return verified(target)
    base.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=base) as tmp:
        archive = Path(tmp) / "source.zip"
        with urllib.request.urlopen(URL, timeout=60) as src, archive.open("wb") as dst:
            shutil.copyfileobj(src, dst)
        prefix = f"Kami-No-Shinden-{KAMI_COMMIT}"
        with zipfile.ZipFile(archive) as z:
            for item in z.infolist():
                parts = item.filename.split("/")
                if parts[0] != prefix or ".." in parts or "\\" in item.filename or ":" in item.filename:
                    raise ValueError("unexpected Kami archive path")
            z.extractall(tmp)
        source = verified(Path(tmp) / prefix)
        for script in (source / "scripts").glob("*.sh"):
            script.chmod(0o755)
        try:
            source.rename(target)
        except OSError:
            if not target.is_dir():  # another concurrent build may have installed the same revision
                raise
            verified(target)
    return target


def image_stamper(work):
    """Use the ID format distributed with this exact host revision."""
    import runpy
    helper = resolve(work) / "scripts/kami_core_id.py"
    if not helper.is_file():
        raise ValueError("This host source is missing scripts/kami_core_id.py")
    return runpy.run_path(str(helper))["stamp"]


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--work", type=Path, required=True)
    ap.add_argument("--stage", type=Path, help="include the pinned host source in a package")
    args = ap.parse_args()
    try:
        source = resolve(args.work)
        if args.stage:
            verified(source)  # a local development override cannot silently change a release
            if not args.stage.exists():
                shutil.copytree(source, args.stage, ignore=shutil.ignore_patterns(".git"))
            verified(args.stage)
        print(source)
    except (OSError, ValueError, zipfile.BadZipFile) as exc:
        ap.error(str(exc))


if __name__ == "__main__":
    main()
