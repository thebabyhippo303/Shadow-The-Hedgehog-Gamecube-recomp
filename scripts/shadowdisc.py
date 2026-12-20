#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 The Shadow GC Recomp contributors.
"""The user's GameCube disc: identify it, check it, import it from an archive
or compressed RVZ/WIA disc image, and read its banner. Standard library only;
everything it writes goes to the private work folder, never into this repository.

  shadowdisc.py check DISC            game ID, main.dol SHA-256, verdict (exit 1 if wrong)
  shadowdisc.py import ARCHIVE|DISC   stage the disc as WORK/disc/<name>.iso (iso/gcm/rvz/wia/7z/zip)
  shadowdisc.py banner DISC OUT.png   the disc's 96x32 banner as a PNG (launcher cover, icon)
  shadowdisc.py info DISC             game ID and the banner's title text
"""
import bz2
import ctypes
import ctypes.util
import hashlib
import lzma
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

# Shadow the Hedgehog (USA, GameCube), verified by disc game ID and main.dol SHA-256 (PROVENANCE.md).
GAMES = {
    "GUPE8P": ("Shadow the Hedgehog", "c4ab471c654fea354658477a11601274b9de259fa4820eb56bd677a53cdd5d0f"),
}

REPO = Path(__file__).resolve().parents[1]
WORK = Path(os.environ.get("SHADOW_WORK") or REPO.parent / "work")


def game_id(disc):
    with open(disc, "rb") as f:
        return f.read(6).decode("ascii", "replace")


def files(disc):
    """{lower-case path: (offset, length)} from the disc's FST."""
    out = {}
    with open(disc, "rb") as f:
        header = f.read(0x440)
        fst_offset, fst_size = struct.unpack(">II", header[0x424:0x42C])
        f.seek(fst_offset)
        fst = f.read(fst_size)
    count = struct.unpack(">I", fst[8:12])[0]
    strings = fst[count * 12:]

    def name(i):
        start = struct.unpack(">I", fst[i * 12:i * 12 + 4])[0] & 0xFFFFFF
        return strings[start:strings.find(b"\0", start)].decode("latin1")

    def walk(first, end, prefix):
        i = first
        while i < end:
            word, a, b = struct.unpack(">III", fst[i * 12:i * 12 + 12])
            if word >> 24:
                walk(i + 1, b, prefix + name(i) + "/")
                i = b
            else:
                out[(prefix + name(i)).lower()] = (a, b)
                i += 1
    walk(1, count, "")
    return out


def read_file(disc, path):
    offset, length = files(disc)[path.lower()]
    with open(disc, "rb") as f:
        f.seek(offset)
        return f.read(length)


def dol_sha256(disc):
    with open(disc, "rb") as f:
        header = f.read(0x440)
        dol = struct.unpack(">I", header[0x420:0x424])[0]
        f.seek(dol)
        h = f.read(0x100)
        offs = struct.unpack(">18I", h[0:72])
        sizes = struct.unpack(">18I", h[0x90:0x90 + 72])
        length = max([0x100] + [o + s for o, s in zip(offs, sizes) if s])
        f.seek(dol)
        return hashlib.sha256(f.read(length)).hexdigest()


def check(disc):
    """(ok, message) for the disc the port was built from."""
    try:
        gid = game_id(disc)
    except OSError as e:
        return False, f"cannot read {disc}: {e}"
    if gid not in GAMES:
        return False, f"game ID {gid!r} is not {next(iter(GAMES))} (Shadow the Hedgehog, USA)"
    title, want = GAMES[gid]
    try:
        digest = dol_sha256(disc)
    except (OSError, struct.error) as e:
        return False, f"cannot read main.dol: {e}"
    if digest != want:
        return False, f"{gid}, but main.dol differs (SHA-256 {digest[:16]}...): another revision is not supported"
    return True, f"{gid} ({title}), main.dol verified"


def is_disc(path):
    try:
        with open(path, "rb") as f:
            head = f.read(0x20)
        return len(head) == 0x20 and struct.unpack(">I", head[0x1C:0x20])[0] == 0xC2339F3D
    except OSError:
        return False


def is_rvz(path):
    try:
        with open(path, "rb") as f:
            head = f.read(4)
        return head in (b"RVZ\x01", b"WIA\x01")
    except OSError:
        return False


_zstd_fn = None


def _load_zstd():
    global _zstd_fn
    if _zstd_fn is not None:
        return _zstd_fn
    for cand in ("libzstd.so.1", "libzstd.so", "libzstd.dll", "zstd.dll", ctypes.util.find_library("zstd") or ""):
        if not cand:
            continue
        try:
            lib = ctypes.CDLL(cand)
            lib.ZSTD_decompress.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t]
            lib.ZSTD_decompress.restype = ctypes.c_size_t
            lib.ZSTD_isError.argtypes = [ctypes.c_size_t]
            lib.ZSTD_isError.restype = ctypes.c_uint

            def _call(data, cap, _lib=lib):
                buf = ctypes.create_string_buffer(cap)
                n = _lib.ZSTD_decompress(buf, cap, data, len(data))
                if _lib.ZSTD_isError(n) or n != cap:
                    raise ValueError("corrupt zstd block in RVZ image")
                return buf.raw

            _zstd_fn = _call
            return _zstd_fn
        except OSError:
            continue
    exe = shutil.which("zstd")
    if exe:
        def _cli(data, cap, _exe=exe):
            out = subprocess.run([_exe, "-d", "-q", "-c"], input=data, capture_output=True, check=True).stdout
            if len(out) != cap:
                raise ValueError("corrupt zstd block in RVZ image")
            return out

        _zstd_fn = _cli
        return _zstd_fn
    raise ValueError("libzstd or zstd is required to unpack an .rvz disc image")


def _lfg_forward(buf):
    for i in range(32):
        buf[i] ^= buf[i + 521 - 32]
    for i in range(32, 521):
        buf[i] ^= buf[i - 32]


def _lfg_seed(seed68):
    buf = [0] * 521
    for i in range(17):
        buf[i] = struct.unpack_from(">I", seed68, i * 4)[0]
    for i in range(17, 521):
        buf[i] = ((buf[i - 17] << 23) & 0xFFFFFFFF) ^ (buf[i - 16] >> 9) ^ buf[i - 1]
    for i in range(521):
        x = (buf[i] & 0xFF00FFFF) | ((buf[i] >> 2) & 0x00FF0000)
        buf[i] = ((x & 255) << 24) | (((x >> 8) & 255) << 16) | (((x >> 16) & 255) << 8) | (x >> 24)
    for _ in range(4):
        _lfg_forward(buf)
    return [buf, 0]


def _lfg_skip(state, n):
    buf, pos = state
    while n:
        take = min(n, 521 * 4 - pos)
        pos += take
        n -= take
        if pos == 521 * 4:
            _lfg_forward(buf)
            pos = 0
    state[1] = pos


def _lfg_bytes(state, n):
    buf, pos = state
    out = bytearray(n)
    op = 0
    while n:
        w = pos >> 2
        k = pos & 3
        if k == 0 and n >= 4:
            words = min(n >> 2, 521 - w)
            struct.pack_into(f"<{words}I", out, op, *buf[w:w + words])
            step = words * 4
            op += step
            pos += step
            n -= step
        else:
            take = min(4 - k, n)
            v = buf[w]
            for j in range(take):
                out[op + j] = (v >> (8 * (k + j))) & 0xFF
            op += take
            pos += take
            n -= take
        if pos == 521 * 4:
            _lfg_forward(buf)
            pos = 0
    state[1] = pos
    return bytes(out)


def _rvz_inflate(ctype, props, data, cap):
    if ctype == 0:
        if len(data) < cap:
            raise ValueError("truncated uncompressed RVZ chunk")
        return data[:cap]
    if ctype == 2:
        out = bz2.decompress(data)
    elif ctype == 3:
        lc = props[0] % 9
        rem = props[0] // 9
        lp, pb = rem % 5, rem // 5
        dict_sz = struct.unpack_from("<I", props, 1)[0]
        out = lzma.decompress(data, format=lzma.FORMAT_RAW,
                              filters=[{"id": lzma.FILTER_LZMA1, "lc": lc, "lp": lp, "pb": pb, "dict_size": dict_sz}])
    elif ctype == 4:
        p = props[0]
        dict_sz = 0xFFFFFFFF if p == 40 else ((2 | (p & 1)) << (p // 2 + 11))
        out = lzma.decompress(data, format=lzma.FORMAT_RAW,
                              filters=[{"id": lzma.FILTER_LZMA2, "dict_size": dict_sz}])
    elif ctype == 5:
        return _load_zstd()(data, cap)
    else:
        raise ValueError(f"unsupported RVZ/WIA compression method {ctype}")
    if len(out) != cap:
        raise ValueError("corrupt compressed RVZ chunk")
    return out


def _rvz_unpack(pk, data_off, outlen):
    ip, op, pos = 0, 0, data_off
    out = bytearray(outlen)
    while op < outlen:
        sz = struct.unpack_from(">I", pk, ip)[0]
        ip += 4
        junk = (sz >> 31) != 0
        sz &= 0x7FFFFFFF
        if op + sz > outlen:
            raise ValueError("corrupt packed RVZ chunk")
        if junk:
            st = _lfg_seed(pk[ip:ip + 68])
            ip += 68
            _lfg_skip(st, pos % 0x8000)
            out[op:op + sz] = _lfg_bytes(st, sz)
        else:
            out[op:op + sz] = pk[ip:ip + sz]
            ip += sz
        op += sz
        pos += sz
    return bytes(out)


def decompress_rvz(src, dst):
    """Decode a compressed GameCube RVZ/WIA disc image into a plain ISO."""
    with open(src, "rb") as f:
        h1 = f.read(0x48)
        if len(h1) != 0x48 or h1[:4] not in (b"RVZ\x01", b"WIA\x01"):
            raise ValueError("not a valid RVZ/WIA disc image")
        rvz = h1[0] == ord("R")
        h2size = struct.unpack_from(">I", h1, 12)[0]
        iso_size = struct.unpack_from(">Q", h1, 36)[0]
        if h2size < 0xDC - 7 or h2size > 0xDC:
            raise ValueError("unsupported RVZ/WIA header version")
        h2 = f.read(h2size).ljust(0xDC, b"\0")
        dtype, ctype, _, chunk = struct.unpack_from(">4I", h2, 0)
        hdr80 = h2[16:16 + 0x80]
        npart = struct.unpack_from(">I", h2, 0x90)[0]
        nraw, raw_off, raw_sz = struct.unpack_from(">IQI", h2, 0xB4)
        ngrp, grp_off, grp_sz = struct.unpack_from(">IQI", h2, 0xC4)
        nprops = min(h2[0xD4], 7)
        props = h2[0xD5:0xD5 + nprops]
        if dtype != 1 or npart != 0:
            raise ValueError("only GameCube RVZ/WIA discs are supported")
        gsz = 12 if rvz else 8
        f.seek(raw_off)
        rawb = _rvz_inflate(ctype, props, f.read(raw_sz), nraw * 24)
        f.seek(grp_off)
        grpb = _rvz_inflate(ctype, props, f.read(grp_sz), ngrp * gsz)
        raws = [struct.unpack_from(">QQII", rawb, i * 24) for i in range(nraw)]
        grps = [struct.unpack_from(">III" if rvz else ">II", grpb, i * gsz) for i in range(ngrp)]
        zeros = b"\0" * 65536
        with open(dst, "wb") as out:
            out.write(hdr80)
            pos = 0x80
            for roff, rsize, gidx, ng in raws:
                if rsize == 0:
                    continue
                skipped = roff % 0x8000
                dstart = roff - skipped
                dsize = rsize + skipped
                while pos < roff:
                    n = min(roff - pos, len(zeros))
                    out.write(zeros[:n])
                    pos += n
                for gi in range(ng):
                    goff = gi * chunk
                    if goff >= dsize:
                        break
                    ln = min(chunk, dsize - goff)
                    g = grps[gidx + gi]
                    off4, gsize = g[0], g[1]
                    packed = g[2] if rvz else 0
                    ct = ctype
                    if rvz:
                        if not (gsize & 0x80000000):
                            ct = 0
                        gsize &= 0x7FFFFFFF
                    if gsize == 0:
                        dbuf = b"\0" * ln
                    else:
                        f.seek(off4 << 2)
                        cbuf = f.read(gsize)
                        if packed:
                            pbuf = _rvz_inflate(ct, props, cbuf, packed)
                            dbuf = _rvz_unpack(pbuf, goff, ln)
                        else:
                            dbuf = _rvz_inflate(ct, props, cbuf, ln)
                    gs = dstart + goff
                    ge = min(gs + ln, iso_size)
                    frm = max(pos, gs)
                    if ge > frm:
                        out.write(dbuf[frm - gs:ge - gs])
                        pos = ge
            if pos != iso_size:
                raise ValueError("incomplete RVZ disc image")


def import_disc(src):
    """Stage a disc (ISO/GCM, compressed RVZ/WIA, or one inside a 7z/zip archive) under WORK/disc."""
    src = Path(src)
    dest_dir = WORK / "disc"
    dest_dir.mkdir(parents=True, exist_ok=True)
    if is_disc(src):
        return src
    if is_rvz(src):
        out = dest_dir / (src.stem + ".iso")
        if out.exists() and check(out)[0]:
            return out
        with tempfile.TemporaryDirectory(dir=dest_dir) as tmp:
            part = Path(tmp) / "disc.iso"
            decompress_rvz(src, part)
            part.replace(out)
        return out
    with open(src, "rb") as f:
        magic = f.read(6)
    if not (magic.startswith(b"7z\xbc\xaf\x27\x1c") or magic.startswith(b"PK\x03\x04")):
        raise ValueError(f"{src.name} is neither a GameCube disc (.iso/.gcm/.rvz) nor a 7z/zip archive")
    if not shutil.which("7z"):
        raise ValueError("7z is needed to unpack the archive (install p7zip-full / 7-Zip)")
    listing = subprocess.run(["7z", "l", "-slt", "-ba", str(src)], capture_output=True, text=True, check=True).stdout
    names = [l[7:] for l in listing.splitlines() if l.startswith("Path = ")]
    discs = [n for n in names if n.lower().endswith((".iso", ".gcm", ".rvz", ".wia"))]
    if len(discs) != 1:
        raise ValueError(f"expected one .iso/.gcm/.rvz in {src.name}, found {len(discs)}")
    member_name = Path(discs[0]).name
    is_comp = member_name.lower().endswith((".rvz", ".wia"))
    out = dest_dir / ((Path(member_name).stem + ".iso") if is_comp else member_name)
    if out.exists() and check(out)[0]:
        return out
    with tempfile.TemporaryDirectory(dir=dest_dir) as tmp:
        subprocess.run(["7z", "e", "-y", f"-o{tmp}", str(src), discs[0]], check=True, capture_output=True)
        extracted = Path(tmp) / member_name
        if is_comp:
            part = Path(tmp) / "decoded.iso"
            decompress_rvz(extracted, part)
            extracted.unlink(missing_ok=True)
            part.replace(out)
        else:
            extracted.replace(out)
    return out


def _png(width, height, rgba):
    raw = b"".join(b"\0" + rgba[y * width * 4:(y + 1) * width * 4] for y in range(height))

    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))


def banner(disc):
    """(PNG bytes of the 96x32 banner, title text) from opening.bnr."""
    bnr = read_file(disc, "opening.bnr")
    if bnr[:3] != b"BNR":
        raise ValueError("opening.bnr has no banner")
    w, h = 96, 32
    px = bytearray(w * h * 4)
    i = 0x20
    for ty in range(0, h, 4):
        for tx in range(0, w, 4):
            for y in range(4):
                for x in range(4):
                    v = struct.unpack(">H", bnr[i:i + 2])[0]
                    i += 2
                    if v & 0x8000:
                        r, g, b, a = (v >> 10) & 31, (v >> 5) & 31, v & 31, 255
                        r, g, b = (r << 3) | (r >> 2), (g << 3) | (g >> 2), (b << 3) | (b >> 2)
                    else:
                        a = ((v >> 12) & 7) * 255 // 7
                        r, g, b = ((v >> 8) & 15) * 17, ((v >> 4) & 15) * 17, (v & 15) * 17
                    o = ((ty + y) * w + tx + x) * 4
                    px[o:o + 4] = bytes((r, g, b, a))
    title = bnr[0x1860:0x18A0].split(b"\0")[0].decode("latin1").strip() or bnr[0x1820:0x1840].split(b"\0")[0].decode("latin1")
    return _png(w, h, bytes(px)), title


def main(argv):
    if len(argv) < 3:
        print(__doc__.strip())
        return 2
    cmd, disc = argv[1], argv[2]
    if cmd == "check":
        ok, msg = check(disc)
        print(("ok: " if ok else "wrong disc: ") + msg)
        return 0 if ok else 1
    if cmd == "import":
        try:
            path = import_disc(disc)
        except (ValueError, OSError, subprocess.CalledProcessError) as e:
            print(f"import failed: {e}", file=sys.stderr)
            return 1
        ok, msg = check(path)
        print(path)
        print(("ok: " if ok else "wrong disc: ") + msg, file=sys.stderr)
        return 0 if ok else 1
    if cmd == "banner":
        png, _ = banner(disc)
        Path(argv[3]).write_bytes(png)
        return 0
    if cmd == "info":
        print(game_id(disc), banner(disc)[1])
        return 0
    print(__doc__.strip())
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
