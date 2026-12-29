#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""trim.py IMAGE: remove what rules.py names from a clone in build/lite, then store the rest compressed, in place (same
inode, so owner, mode and attributes stay). Writes removed.json and packed.json to build/lite/work."""

import concurrent.futures as F, ctypes as C, hashlib, json, os, shutil, stat, subprocess, sys, tempfile, collections, time
from contextlib import ExitStack, contextmanager
from pathlib import Path
from disklib import LITE, WORK, Image, run
from rules import DATA, TREES, drop

SCRATCH = WORK / "scratch"
SCRATCH_DMG = WORK / "scratch.dmg"
lib = C.CDLL(None, use_errno=True)
SHOW = 0x20
UF = 32
t0 = time.time()


def say(*a):
    print(f"[{time.time() - t0:4.0f}s]", *a, flush=True)


lib.fsetxattr.argtypes = [C.c_int, C.c_char_p, C.c_void_p, C.c_size_t, C.c_uint32, C.c_int]
lib.getxattr.argtypes = [C.c_char_p, C.c_char_p, C.c_void_p, C.c_size_t, C.c_uint32, C.c_int]
lib.getxattr.restype = C.c_ssize_t


def digest(p):
    with open(p, "rb") as f:
        return hashlib.file_digest(f, "sha256").digest()


def xget(p, n):
    k = lib.getxattr(os.fsencode(p), n, None, 0, 0, SHOW | 1)
    if k < 0:
        return None
    b = C.create_string_buffer(k)
    assert lib.getxattr(os.fsencode(p), n, b, k, 0, SHOW | 1) == k
    return b.raw


def pack(p, tmp):
    s = os.lstat(p)
    if s.st_flags & UF or s.st_mode & 0o6000 or s.st_nlink != 1 or xget(p, b"com.apple.ResourceFork") is not None:
        return 0
    t = f"{tmp}/{s.st_ino}"
    raw = f"{SCRATCH}/{s.st_ino}"  # another volume: on the same one ditto makes a plain clone
    try:
        with open(p, "rb") as a, open(raw, "xb") as b:
            shutil.copyfileobj(a, b, 1 << 20)
        subprocess.run(["ditto", "--hfsCompression", raw, t], check=True, capture_output=True)
        n = os.lstat(t)
        if not n.st_flags & UF or n.st_blocks >= s.st_blocks * 0.95:
            return 0
        before = digest(p)
        assert digest(t) == before
        fork, head = xget(t, b"com.apple.ResourceFork"), xget(t, b"com.apple.decmpfs")
        assert head
        if not s.st_mode & 0o200:
            os.chmod(p, s.st_mode | 0o200)
        fd = os.open(p, os.O_RDWR | os.O_NOFOLLOW)
        try:
            if fork:
                for o in range(0, len(fork), 8 << 20):
                    c = fork[o : o + (8 << 20)]
                    if lib.fsetxattr(fd, b"com.apple.ResourceFork", c, len(c), o, 0):
                        raise OSError(C.get_errno(), p, "fork")
            if lib.fsetxattr(fd, b"com.apple.decmpfs", head, len(head), 0, SHOW):
                raise OSError(C.get_errno(), p, "head")
            os.ftruncate(fd, 0)
            if lib.fchflags(fd, s.st_flags | UF):
                raise OSError(C.get_errno(), p, "flags")
        finally:
            os.close(fd)
        if not s.st_mode & 0o200:
            os.chmod(p, s.st_mode)
        os.utime(p, ns=(s.st_atime_ns, s.st_mtime_ns))
        e = os.lstat(p)
        assert digest(p) == before and (e.st_size, e.st_mode, e.st_uid, e.st_gid, e.st_flags) == (
            s.st_size,
            s.st_mode,
            s.st_uid,
            s.st_gid,
            s.st_flags | UF,
        ), p
        return (s.st_blocks - e.st_blocks) * 512
    finally:
        for x in (t, raw):
            if os.path.exists(x):
                os.unlink(x)


@contextmanager
def scratch_volume():
    os.makedirs(SCRATCH, exist_ok=True)
    assert not os.path.ismount(SCRATCH)
    if SCRATCH_DMG.exists() or SCRATCH_DMG.is_symlink():
        raise SystemExit(f"Existing scratch image requires inspection: {SCRATCH_DMG}")
    run("hdiutil", "create", "-size", "1500m", "-fs", "APFS", "-volname", "trim-scratch", SCRATCH_DMG)
    run("hdiutil", "attach", "-nobrowse", "-mountpoint", SCRATCH, SCRATCH_DMG)
    try:
        if not os.path.ismount(SCRATCH):
            raise RuntimeError("scratch volume did not mount")
        yield
    finally:
        run("hdiutil", "detach", SCRATCH)
        SCRATCH_DMG.unlink()


if __name__ == "__main__":
    path = Path(sys.argv[1]).resolve()
    if path.parent != LITE or not path.match("trim-*.img") or not path.is_file() or path.stat().st_nlink != 1:
        raise SystemExit("Expected a dedicated trim-*.img clone in build/lite")
    only = int(os.environ.get("LIMIT", "0"))
    with ExitStack() as stack:
        stack.enter_context(scratch_volume())
        i = Image(path)
        stack.callback(i.detach)
        gone = {}
        packed = {}
        tmp = stack.enter_context(tempfile.TemporaryDirectory(dir=WORK))
        for vol in ("System", "Data", "Preboot"):
            m = i.mount(i.vol(vol, i.disk + "s1"), WORK / ("t" + vol), store=i.disk + "s1")
            if not m.is_mount():
                raise RuntimeError(f"Mount failed: {m}")
            mounts = stack.enter_context(ExitStack())
            mounts.callback(run, "umount", m, ok=True)
            R = len(str(m)) + 1
            why = collections.Counter()
            todo = []
            hit = set()
            for t, w in {"System": TREES, "Data": DATA}.get(vol, {}).items():  # whole folders
                q = m / t
                if not q.exists():
                    continue
                assert not any(x.is_symlink() for x in [q, *q.parents[: len(Path(t).parts) - 1]]), q
                for d, ds, fs in os.walk(q):  # folders only: files can be hard links to ones that stay
                    for n in ds:
                        z = os.path.join(d, n)
                        y = os.lstat(z)
                        if stat.S_ISDIR(y.st_mode) and y.st_mode & 0o700 != 0o700:
                            os.chmod(z, y.st_mode | 0o700)
                for d, ds, fs in os.walk(q):
                    for n in fs:
                        s = os.lstat(os.path.join(d, n))
                        gone[vol + "/" + os.path.join(d, n)[R:]] = [s.st_blocks * 512, w]
                        why[w] += s.st_blocks * 512
                run("rm", "-rf", q)
                assert not q.exists()
            for d, ds, fs in os.walk(m, topdown=False):
                for n in fs:
                    p = os.path.join(d, n)
                    r = p[R:]
                    try:
                        s = os.lstat(p)
                    except PermissionError:
                        continue
                    w = stat.S_ISREG(s.st_mode) and drop(vol, r, s.st_blocks * 512)
                    if w:
                        os.unlink(p)
                        hit.add(d)
                        gone[vol + "/" + r] = [s.st_blocks * 512, w]
                        why[w] += s.st_blocks * 512
                    elif (
                        stat.S_ISREG(s.st_mode)
                        and s.st_size > 8192
                        and not s.st_flags & UF
                        and "/private/var/" not in p
                        and not r.startswith(("private/", "Users/"))
                        and "/dyld_shared_cache" not in r
                    ):
                        todo.append(p)
                if d in hit:  # only folders this run emptied; links stay
                    try:
                        os.rmdir(d)
                        hit.add(os.path.dirname(d))
                    except OSError:
                        pass
            say(vol, "removed", round(sum(why.values()) / 1e6), "MB; to pack", len(todo))
            if only:
                todo = sorted(todo, key=os.path.getsize)[:only]
            with F.ThreadPoolExecutor(8) as ex:
                for p, g in zip(todo, ex.map(lambda p: pack(p, tmp), todo)):
                    if g:
                        packed[vol + "/" + p[R:]] = g
            say(
                vol,
                "packed",
                sum(k.startswith(vol + "/") for k in packed),
                "files, saved",
                round(sum(g for k, g in packed.items() if k.startswith(vol + "/")) / 1e6),
                "MB",
            )
            run("umount", m)
            mounts.pop_all()
        for v in i.container(i.disk + "s1")["Volumes"]:
            say(v["Name"], round(v["CapacityInUse"] / 1e6), "MB")
        say(run("diskutil", "apfs", "resizeContainer", i.disk + "s1", "limits", ok=True))
    json.dump(gone, open(WORK / "removed.json", "w"))
    json.dump(packed, open(WORK / "packed.json", "w"))
