# SPDX-License-Identifier: MIT
"""APFS steps on a disk image file on a Mac, without sudo. Every command takes only devices of the image attached here."""

import plistlib, re, subprocess, sys, time
from pathlib import Path

# The image tools still use assertions to protect disk operations. Never run with them stripped.
if not __debug__:
    raise RuntimeError("Disk image checks require Python without -O or PYTHONOPTIMIZE")

REPO = Path(__file__).resolve().parents[3]
LITE = REPO / "build/lite"  # the images
WORK = LITE / "work"  # mount points, lists, test runs


def run(*c, ok=False):
    p = subprocess.run([str(x) for x in c], capture_output=True, text=True)
    if p.returncode and not ok:
        raise RuntimeError(f"{c}: {p.stdout}{p.stderr}")
    return p.stdout


def unmount(at, *, ok=False, retries=5, delay=0.5):
    """Unmount a disk image volume, retrying transient Resource busy locks and falling back to diskutil unmount force."""
    target = str(at)
    for attempt in range(max(1, retries)):
        p = subprocess.run(["umount", target], capture_output=True, text=True)
        if p.returncode == 0:
            return p.stdout
        msg = f"{p.stdout}{p.stderr}"
        if "resource busy" not in msg.lower():
            if ok:
                return p.stdout
            raise RuntimeError(f"('umount', {target!r}): {msg}")
        if attempt + 1 < retries:
            time.sleep(delay)

    print(
        f"note: {target} is busy (IDE or Spotlight indexing build/?), retrying with diskutil unmount force",
        file=sys.stderr,
        flush=True,
    )
    force = subprocess.run(["diskutil", "unmount", "force", target], capture_output=True, text=True)
    if force.returncode == 0 or ok:
        return force.stdout
    raise RuntimeError(
        f"('diskutil', 'unmount', 'force', {target!r}): {force.stdout}{force.stderr}"
        " (exclude build/ from IDE or Spotlight indexing)"
    )


def pl(*c):
    return plistlib.loads(subprocess.run([str(x) for x in c], capture_output=True, check=True).stdout)


class Image:
    def __init__(s, path, readonly=False):
        s.path = Path(path).resolve()
        assert s.path.is_file()
        e = pl(
            "hdiutil",
            "attach",
            "-plist",
            "-nobrowse",
            "-nomount",
            "-noautofsck",
            *(["-readonly"] if readonly else []),
            *(["-imagekey", "diskimage-class=CRawDiskImage"] if s.path.suffix != ".dmg" else []),
            s.path,
        )["system-entities"]
        s.disk = min(
            (x["dev-entry"] for x in e if x.get("content-hint") != "EF57347C-0000-11AA-AA11-00306543ECAC"), key=len
        )
        assert re.fullmatch(r"/dev/disk\d+", s.disk)
        s.check()

    def check(s):
        i = pl("diskutil", "info", "-plist", s.disk)
        assert i["BusProtocol"] == "Disk Image" and not i["Internal"], i
        imgs = [
            x
            for x in pl("hdiutil", "info", "-plist")["images"]
            if any(y.get("dev-entry") == s.disk for y in x["system-entities"])
        ]
        assert len(imgs) == 1 and Path(imgs[0]["image-path"]).resolve() == s.path, (s.disk, imgs)

    def container(s, store=None):
        "the APFS container on this image's partition store (or its only one)"
        s.check()
        c = [
            c
            for c in pl("diskutil", "apfs", "list", "-plist")["Containers"]
            if any(
                re.fullmatch(re.escape(s.disk[5:]) + r"(s\d+)?", p["DeviceIdentifier"])
                and store in (None, "/dev/" + p["DeviceIdentifier"])
                for p in c.get("PhysicalStores", [])
            )
        ]
        if len(c) != 1 or len(c[0]["PhysicalStores"]) != 1:
            raise ValueError(f"Expected a single-store container on {store or s.disk}")
        return c[0]

    def vol(s, role, store=None):
        v = [v["DeviceIdentifier"] for v in s.container(store)["Volumes"] if role in v.get("Roles", [])]
        assert len(v) == 1, (role, v)
        return "/dev/" + v[0]

    def add(s, name, role, store=None):
        run(
            "newfs_apfs",
            "-A",
            "-v",
            name,
            *(["-R", role] if role else []),
            "/dev/" + s.container(store)["ContainerReference"],
        )

    def mount(s, dev, at, rw=True, *, store=None):
        volumes = s.container(store)["Volumes"]
        if dev not in {"/dev/" + v["DeviceIdentifier"] for v in volumes}:
            raise ValueError(f"{dev} does not belong to the attached container")
        at = Path(at)
        if at.is_symlink() or at.is_mount():
            raise ValueError(f"Unsafe mount point: {at}")
        at.mkdir(parents=True, exist_ok=True)
        run("mount", "-t", "apfs", "-o", ("rw" if rw else "ro") + ",nobrowse,noowners", dev, at)
        return at

    def detach(s):
        s.check()
        print(run("hdiutil", "detach", s.disk).strip())
