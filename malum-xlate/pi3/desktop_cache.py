"""Build the cache-compressed checkpoint for the Pi 3 desktop size experiment.

macOS host, Python 3.11+. Only the new clone's Preboot volume is writable.
The output retains the source disk geometry. This step does not resize APFS.
"""
import argparse
from contextlib import contextmanager
import ctypes
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import stat
import subprocess
import tempfile

DYLD = Path("System/Library/dyld")
PREBOOT = Path("Cryptexes/OS") / DYLD
CACHE = "dyld_shared_cache_arm64e"
LINKEDIT = CACHE + ".81.dyldlinkedit"


def run(*args):
    return subprocess.run(args, stdout=subprocess.PIPE, check=True, timeout=600).stdout


def plist(*args):
    return plistlib.loads(run(*args))


def check_disk(path, disk):
    if not re.fullmatch(r"/dev/disk\d+", disk):
        raise ValueError(disk)
    info = plist("diskutil", "info", "-plist", disk)
    images = plist("hdiutil", "info", "-plist")["images"]
    matches = [Path(i["image-path"]).resolve() for i in images
               if any(e.get("dev-entry") == disk for e in i["system-entities"])]
    if info["BusProtocol"] != "Disk Image" or info["Internal"] or matches != [path]:
        raise RuntimeError(f"Cannot verify image device {disk} for {path}")


def volume(disk, cryptex):
    containers = plist("diskutil", "apfs", "list", "-plist")["Containers"]
    stores = [c for c in containers if len(c["PhysicalStores"]) == 1 and
              re.fullmatch(disk[5:] + (r"(s\d+)?" if cryptex else "s1"),
                           c["PhysicalStores"][0]["DeviceIdentifier"])]
    if len(stores) != 1:
        raise ValueError(f"Expected one matching APFS container on {disk}")
    volumes = [v["DeviceIdentifier"] for v in stores[0]["Volumes"]
               if cryptex or "Preboot" in v["Roles"]]
    if len(volumes) != 1 or not re.fullmatch(r"disk\d+s\d+", volumes[0]):
        raise ValueError(f"Unexpected volumes on {disk}: {volumes}")
    return "/dev/" + volumes[0]


@contextmanager
def mounted(path, at, *, cryptex=False, writable=False):
    at.mkdir()
    args = [] if writable else ["-readonly"]
    if not cryptex:
        args += ["-imagekey", "diskimage-class=CRawDiskImage"]
    entities = plist("hdiutil", "attach", "-plist", "-nobrowse", "-nomount",
                     "-noautofsck", *args, path)["system-entities"]
    disk = min((e["dev-entry"] for e in entities
                if e.get("content-hint") != "EF57347C-0000-11AA-AA11-00306543ECAC"), key=len)
    check_disk(path, disk)
    try:
        dev = volume(disk, cryptex)
        opts = ("rw" if writable else "ro") + ",nobrowse,noowners"
        run("mount", "-t", "apfs", "-o", opts, dev, at)
        check_disk(path, disk)
        if not at.is_mount() or plist("diskutil", "info", "-plist", dev)["MountPoint"] != str(at):
            raise RuntimeError(f"Mount mismatch at {at}")
        yield cache_dir(at, DYLD if cryptex else PREBOOT)
    finally:
        check_disk(path, disk)
        run("hdiutil", "detach", disk)
        at.rmdir()


def cache_dir(mount, relative):
    path = mount / relative
    if path.resolve(strict=True) != path or path.stat().st_dev != mount.stat().st_dev:
        raise ValueError(f"Unexpected cache path {path}")
    return path


def record(path):
    info = path.lstat()
    if not stat.S_ISREG(info.st_mode) or info.st_nlink != 1:
        raise ValueError(f"Expected an unlinked regular file at {path}")
    with path.open("rb") as stream:
        return info.st_size, stat.S_IMODE(info.st_mode), hashlib.file_digest(stream, "sha256").hexdigest()


def manifest(root):
    paths = sorted(root.iterdir())
    names = {p.name for p in paths}
    if not {CACHE, LINKEDIT} <= names or any(not n.startswith(CACHE) for n in names):
        raise ValueError(f"Unexpected 27.2.1 cache in {root}")
    return {p.name: record(p) for p in paths}


def packed_linkedit(source, output, mode):
    # ditto leaves this 1.6 GiB file uncompressed. Preserve the matching
    # cryptex's compressed fork and decmpfs header together (Darwin sys/xattr.h).
    show_compression = 0x0020
    compressed = 0x20  # UF_COMPRESSED in Darwin sys/stat.h
    if not source.lstat().st_flags & compressed or not stat.S_ISREG(source.lstat().st_mode):
        raise ValueError(f"Expected compressed cryptex file at {source}")
    lib = ctypes.CDLL(None, use_errno=True)
    signature = [ctypes.c_int, ctypes.c_char_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_uint32, ctypes.c_int]
    lib.fgetxattr.argtypes = signature
    lib.fgetxattr.restype = ctypes.c_ssize_t
    lib.fsetxattr.argtypes = signature
    with source.open("rb") as src, output.open("xb") as dst:
        for key in (b"com.apple.ResourceFork", b"com.apple.decmpfs"):
            size = lib.fgetxattr(src.fileno(), key, None, 0, 0, show_compression)
            if not 0 < size <= 500_000_000:
                raise ValueError(f"Unexpected {key} size {size}")
            data = ctypes.create_string_buffer(size)
            if lib.fgetxattr(src.fileno(), key, data, size, 0, show_compression) != size:
                raise OSError(ctypes.get_errno(), f"Reading {key}")
            if lib.fsetxattr(dst.fileno(), key, data, size, 0, 0):
                raise OSError(ctypes.get_errno(), f"Writing {key}")
            del data
        os.fchmod(dst.fileno(), mode)
        if lib.fchflags(dst.fileno(), compressed):
            raise OSError(ctypes.get_errno(), "Setting UF_COMPRESSED")


def compress(source, target, cryptex):
    expected = manifest(source)
    if manifest(target) != expected:
        raise ValueError("Clone differs from source before compression")
    for name, entry in expected.items():
        dest = target / name
        with tempfile.TemporaryDirectory(dir=target) as staging:
            candidate = Path(staging) / name
            if name == LINKEDIT:
                packed_linkedit(cryptex / name, candidate, entry[1])
            else:
                run("ditto", "--hfsCompression", source / name, candidate)
            if record(candidate) != entry:
                raise ValueError(f"Content or mode changed for {name}")
            if candidate.stat().st_blocks < dest.stat().st_blocks:
                candidate.replace(dest)
    if manifest(target) != expected:
        raise ValueError("Cache verification failed")
    return expected


def build(source, cryptex, output):
    if not source.is_file() or not cryptex.is_file() or source.samefile(cryptex):
        raise ValueError("Supply distinct desktop and cryptex image files")
    if os.path.lexists(output):
        raise FileExistsError(output)
    # Never recursively clean a directory which could contain a live mount.
    work = Path(tempfile.mkdtemp(dir=output.parent, prefix=".desktop-cache-")).resolve()
    clone = work / "clone.img"
    try:
        run("cp", "-c", source, clone)
        with mounted(source, work / "source") as original, \
             mounted(cryptex, work / "cryptex", cryptex=True) as packed, \
             mounted(clone, work / "clone", writable=True) as target:
            result = compress(original, target, packed)
        os.link(clone, output)  # atomic no-clobber publication after detach
        clone.unlink()
        work.rmdir()
        return result
    except BaseException as exc:
        exc.add_note(f"Inspect private staging directory and any remaining mounts at {work}")
        raise


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("cryptex", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    print(json.dumps(build(args.source.resolve(), args.cryptex.resolve(), args.output.absolute()), indent=2))
