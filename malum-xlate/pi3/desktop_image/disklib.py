# SPDX-License-Identifier: MIT
"""APFS steps on a disk image file on a Mac, without sudo. Every command takes only devices of the image attached here."""

import plistlib, re, subprocess
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
LITE = REPO / "build/lite"  # the images
WORK = LITE / "work"  # mount points, lists, test runs
SOURCES = ("base.img", "work.img")  # never changed


def run(*c, ok=False):
    p = subprocess.run([str(x) for x in c], capture_output=True, text=True)
    if p.returncode and not ok:
        raise RuntimeError(f"{c}: {p.stdout}{p.stderr}")
    return p.stdout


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
        assert len(c) == 1, (s.disk, store, len(c))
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

    def mount(s, dev, at, rw=True):
        assert dev[5:] in [
            v["DeviceIdentifier"]
            for c in pl("diskutil", "apfs", "list", "-plist")["Containers"]
            if any(p["DeviceIdentifier"].startswith(s.disk[5:]) for p in c.get("PhysicalStores", []))
            for v in c["Volumes"]
        ], dev
        at = Path(at)
        at.mkdir(parents=True, exist_ok=True)
        run("mount", "-t", "apfs", "-o", ("rw" if rw else "ro") + ",nobrowse,noowners", dev, at)
        return at

    def detach(s):
        s.check()
        print(run("hdiutil", "detach", s.disk, ok=True).strip())
