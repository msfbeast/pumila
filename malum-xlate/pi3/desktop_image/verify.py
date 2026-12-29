#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""verify.py NEW: read-only. Every file on NEW against base.img: content, size, mode, owner, flags, links, attributes.
Missing files must be in removed.json. Then Apple's check of the container, both GPT copies, and the iSC partition bit for
bit. Ends with status 1 if anything differs."""

import concurrent.futures as F, ctypes as C, hashlib, json, os, stat, sys, collections
import struct, subprocess, zlib
from disklib import LITE as L
from disklib import REPO, WORK, Image, run
from rules import DATA, TREES, under

sys.path.insert(0, str(REPO / "malum-xlate"))
import gpt  # noqa: E402

lib = C.CDLL(None)
lib.listxattr.argtypes = [C.c_char_p, C.c_void_p, C.c_size_t, C.c_int]
lib.getxattr.argtypes = [C.c_char_p, C.c_char_p, C.c_void_p, C.c_size_t, C.c_uint32, C.c_int]
if len(sys.argv) != 2 or os.path.islink(sys.argv[1]) or not os.path.isfile(sys.argv[1]) or os.path.getsize(sys.argv[1]) != 12 << 30:
    raise SystemExit("Expected a regular 12 GiB desktop image")
gone = set(json.load(open(WORK / "removed.json")))
a = Image(L / "base.img", True)
b = Image(sys.argv[1], True)
parents = {d for g in gone for d in (g.rsplit("/", k)[0] for k in range(1, g.count("/") + 1))}
bad = []
cnt = collections.Counter()


def xa(p):
    q = os.fsencode(p)
    n = lib.listxattr(q, None, 0, 1)
    if n <= 0:
        return ()
    s = C.create_string_buffer(n)
    lib.listxattr(q, s, n, 1)
    out = []
    for k in sorted(
        set(s.raw.split(b"\0")[:-1]) - {b"com.apple.provenance", b"com.apple.macl"}
    ):  # the Mac adds those
        z = lib.getxattr(q, k, None, 0, 0, 1)
        v = C.create_string_buffer(max(z, 1))
        lib.getxattr(q, k, v, z, 0, 1)
        out.append((k, v.raw[: max(z, 0)]))
    return tuple(out)


def dig(p):
    with open(p, "rb") as f:
        return hashlib.file_digest(f, "sha256").digest()


def one(t):
    vol, r, x, y = t
    try:
        s = os.lstat(x)
    except PermissionError:
        return "noaccess", r
    try:
        e = os.lstat(y)
    except FileNotFoundError:
        if any(under(r, t) for t in {"System": TREES, "Data": DATA}.get(vol, ())):
            return "removed", r
        if stat.S_ISDIR(s.st_mode):
            return ("emptied", r) if vol + "/" + r in parents else ("MISSING", vol + "/" + r)
        return ("removed", r) if vol + "/" + r in gone else ("MISSING", vol + "/" + r)
    m = (s.st_mode, s.st_uid, s.st_gid, s.st_flags & ~32)
    k = (e.st_mode, e.st_uid, e.st_gid, e.st_flags & ~32)
    if m != k:
        return "MODE", (vol + "/" + r, m, k)
    if stat.S_ISLNK(s.st_mode):
        return ("link", r) if os.readlink(x) == os.readlink(y) else ("LINK", r)
    if xa(x) != xa(y):
        return "XATTR", vol + "/" + r
    if stat.S_ISREG(s.st_mode):
        if s.st_size != e.st_size:
            return "SIZE", vol + "/" + r
        try:
            return ("file", r) if dig(x) == dig(y) else ("DATA", vol + "/" + r)
        except PermissionError:
            return "noaccess", r
    return "other", r


try:
    for vol in ("System", "Data", "Preboot"):
        ms = []
        for i, n in ((a, "va"), (b, "vb")):
            at = WORK / (n + vol)
            at.mkdir(exist_ok=True)
            d = i.vol(vol, i.disk + "s1")
            run("mount", "-t", "apfs", "-o", "ro,nobrowse", d, at)
            ms.append(str(at))
        x, y = ms
        J = [
            (vol, os.path.join(d, n)[len(x) + 1 :], os.path.join(d, n), y + os.path.join(d, n)[len(x) :])
            for d, ds, fs in os.walk(x)
            for n in ds + fs
        ]
        J = [j for j in J if ".fseventsd" not in j[1]]
        with F.ThreadPoolExecutor(10) as ex:
            for k, r in ex.map(one, J, chunksize=64):
                cnt[vol + " " + k] += 1
                if k.isupper():
                    bad.append((k, r))
        new = [
            os.path.join(d, n)[len(y) + 1 :]
            for d, ds, fs in os.walk(y)
            for n in ds + fs
            if not os.path.lexists(x + os.path.join(d, n)[len(y) :])
        ]
        new = [n for n in new if ".fseventsd" not in n]
        print(vol, len(J), "new", new[:5], flush=True)
        for m in ms:
            run("umount", m)
    c = collections.Counter(k for k, _ in bad)
    print(dict(cnt))
    print("PROBLEMS", dict(c))
    [print(" ", q) for k in c for q in [z for z in bad if z[0] == k][:6]]
    p = subprocess.run(["fsck_apfs", "-n", "/dev/r" + b.disk[5:] + "s1"], capture_output=True, text=True)
    print("fsck", p.returncode, p.stdout[-160:], p.stderr[-200:])
finally:
    for v in ("System", "Data", "Preboot"):
        for n in ("va", "vb"):
            run("umount", WORK / (n + v), ok=True)
    a.detach()
    b.detach()


def isc(p):
    with open(p, "rb") as f:
        q = [z for z in gpt.partitions(f) if z["name"] == "iSC"][0]
        f.seek(q["first_lba"] * 512)
        h = hashlib.sha256()
        n = (q["last_lba"] + 1 - q["first_lba"]) * 512
        while n:
            z = f.read(min(n, 4 << 20))
            if not z:
                raise EOFError("short iSC partition")
            h.update(z)
            n -= len(z)
        return h.hexdigest()


same = isc(L / "base.img") == isc(sys.argv[1])
print("iSC same", same)
failed = bool(bad) or p.returncode != 0 or not same
with open(sys.argv[1], "rb") as f:
    N = os.path.getsize(sys.argv[1]) // 512
    for lba in (1, N - 1):
        f.seek(lba * 512)
        h = bytearray(f.read(92))
        crc = struct.unpack_from("<I", h, 16)[0]
        struct.pack_into("<I", h, 16, 0)
        e = struct.unpack_from("<Q", h, 72)[0]
        f.seek(e * 512)
        t = f.read(128 * 128)
        good = h[:8] == b"EFI PART" and zlib.crc32(h) == crc and zlib.crc32(t) == struct.unpack_from("<I", h, 88)[0]
        print("GPT at", lba, "good" if good else "BAD")
        failed |= not good
sys.exit(failed)
