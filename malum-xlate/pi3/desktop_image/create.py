#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Make the desktop disk from the images in Apple's restore file. No sudo, and Apple's images are only read.

create.py disk [--rootfs FOLDER] [--bundle METAL_PLUG_IN]
    build/lite/raw.img: Apple's System volume copied block for block, with Data, Preboot (shared libraries), VM and the
    small second container that macOS wants, plus a setup package. Also desktop.tc (what may run) and desktop.uuid.
create.py setup --kc KERNEL
    boots a copy of raw.img in QEMU to a root shell, runs setup.sh there, and keeps the result as build/lite/ready.img.
create.py login --kc KERNEL [--cpus 4]
    boots a copy of ready.img until the user has logged in for the first time, and keeps the result as build/lite/base.img.
create.py atomics OUT [--rootfs FOLDER]
    the table for kernels built with --library-atomics, made from Apple's shared libraries by lib_atomics.py.

The user is "pi" and is logged in by itself. Its password is random, in build/lite/account.txt."""

from __future__ import annotations

import argparse
import hashlib
import os
import plistlib
import re
import secrets
import stat
import struct
import subprocess
import sys
import tempfile
import time
import uuid
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
from pathlib import Path
from urllib.parse import quote

import qemu
import services
from disklib import LITE, REPO, WORK, Image, pl, run, unmount

sys.path[:0] = [str(REPO / "malum-xlate/pi3"), str(REPO / "malum-xlate")]
import apfs_isc  # noqa: E402
import boot_vma2_pi3_qemu as boot  # noqa: E402
import build_nvme_image as nvme  # noqa: E402
import gpt  # noqa: E402
import macos_account as account  # noqa: E402
from guest_test import add_to_trustcache  # noqa: E402

HERE = Path(__file__).resolve().parent
NAME = "pi"
SIZE = 32 << 30  # QEMU wants a power of two
ISC_SIZE = 1536 << 20  # APFS allows one volume for every 512 MB, and this container has three
FIRST = 2048
RAW, READY, BASE = LITE / "raw.img", LITE / "ready.img", LITE / "base.img"
TRUST, ROOT, PASSWORD = LITE / "desktop.tc", LITE / "desktop.uuid", LITE / "account.txt"
TEMPLATE = "System/Library/Templates/Data"
PICTURE = "System/Library/Wallpapers/.default/DefaultAerial.jpg"
SCREEN = (480, 853)  # height and width: the picture covers 800x480
NOT_FILES = (".fseventsd", ".Spotlight-V100", ".Trashes")
APPS = ("TextEdit", "Preview", "Calculator", "Stickies", "Chess", "Utilities/Terminal", "Utilities/Activity Monitor")
DOCK = ("/Applications/Safari", *(f"/System/Applications/{a}" for a in (*APPS, "System Settings")))
START = time.monotonic()


def say(*words) -> None:
    print(f"[{time.monotonic() - START:5.0f}s]", *words, flush=True)


@contextmanager
def attached(path: Path, readonly: bool = False):
    image = Image(path, readonly)
    try:
        yield image
    finally:
        image.detach()


@contextmanager
def mounted(image: Image, role: str | None, name: str, rw: bool = False, store: str | None = None):
    """The volume with ROLE, or the only one."""
    volumes = image.container(store)["Volumes"]
    if role is None and len(volumes) != 1:
        raise SystemExit(f"expected one volume in {image.path}, got {len(volumes)}")
    dev = image.vol(role, store) if role else "/dev/" + volumes[0]["DeviceIdentifier"]
    at = image.mount(dev, WORK / "create" / name, rw=rw, store=store)
    try:
        yield at
    finally:
        unmount(at)


def copy_blocks(src, dst, size: int, at: int) -> None:
    """Zeros stay holes."""
    done = 0
    while done < size:
        block = src.read(min(4 << 20, size - done))
        if not block:
            raise SystemExit(f"the source ended after {done} of {size} bytes")
        if block.count(0) != len(block):
            dst.seek(at + done)
            dst.write(block)
        done += len(block)


def copy_tree(src: Path, dst: Path) -> None:
    """With cp: ditto leaves out a folder when it may not set Apple's 'restricted' flag, which only root can."""
    dst.mkdir(parents=True)
    for item in sorted(src.iterdir()):
        if item.name not in NOT_FILES:
            run("cp", "-R", item, dst / item.name)


def digest(path: Path) -> bytes:
    with open(path, "rb") as f:
        return hashlib.file_digest(f, "sha256").digest()


def difference(src: Path, dst: Path) -> str | None:
    if not os.path.lexists(dst):
        return f"missing {dst}"
    a, b = src.lstat(), dst.lstat()
    if a.st_mode != b.st_mode:
        return f"mode of {dst}"
    if stat.S_ISLNK(a.st_mode):
        return None if os.readlink(src) == os.readlink(dst) else f"link {dst}"
    if stat.S_ISREG(a.st_mode) and (a.st_size != b.st_size or digest(src) != digest(dst)):
        return f"contents of {dst}"
    return None


def compare(src: Path, dst: Path) -> int:
    paths = [Path(d, n).relative_to(src) for d, ds, fs in os.walk(src) for n in ds + fs]
    paths = [p for p in paths if p.parts[0] not in NOT_FILES]
    with ThreadPoolExecutor(6) as pool:
        bad = [r for r in pool.map(lambda p: difference(src / p, dst / p), paths) if r]
    if bad:
        raise SystemExit(f"{len(bad)} items were not copied correctly: {bad[:5]}")
    return len(paths)


def merge_trustcaches(modules: list[bytes], hashes: list[bytes]) -> bytes:
    """One trust cache with every entry of MODULES, the first one's winning, and the code hashes in HASHES."""
    plain = [
        m[8:] if struct.unpack_from("<II", m) == (1, 8) else m for m in modules
    ]  # some have a wrapper of 8 bytes
    versions = {struct.unpack_from("<I", m)[0] for m in plain}
    if len(versions) != 1:
        raise ValueError(f"trust caches of different versions: {versions}")
    size = {1: 22, 2: 24}[versions.pop()]
    entries: dict[bytes, bytes] = {}
    for m in plain:
        if len(m) != 24 + struct.unpack_from("<I", m, 20)[0] * size:
            raise ValueError("unexpected trust cache layout")
        for i in range(24, len(m), size):
            entries.setdefault(m[i : i + 20], m[i : i + size])
    merged = plain[0][:20] + struct.pack("<I", len(entries)) + b"".join(entries[k] for k in sorted(entries))
    for h in hashes:
        merged = add_to_trustcache(merged, h)
    return merged


def dock() -> dict:
    tiles = []
    for app in DOCK:
        file = {"_CFURLString": f"file://{quote(app)}.app/", "_CFURLStringType": 15}
        data = {"file-data": file, "file-label": Path(app).name, "file-type": 41}
        tiles.append({"tile-data": data, "tile-type": "file-tile"})
    usual = {"version": 1, "loc": "en_US:001", "region": "001", "mod-count": 2}  # as the Dock writes them itself
    return {"persistent-apps": tiles, "show-recents": False, **usual}


def second_container(folder: Path) -> Path:
    """apfs_boot_util stops the start of macOS without a container of iSCPreboot, xART and Hardware."""
    path = folder / "isc.img"
    with path.open("wb") as f:
        f.truncate(ISC_SIZE)
    with attached(path) as image:
        run("newfs_apfs", "-v", "iSCPreboot", "-R", "b", image.disk)
        image.add("xART", None)
        image.add("Hardware", "h")
    apfs_isc.set_apfs_volume_role(path, "xART", apfs_isc.APFS_VOL_ROLE_XART)  # newfs_apfs does not know this role
    return path


def copy_system(source: Path, isc: Path, out: Path) -> None:
    with attached(source, True) as image, out.open("x+b") as f:
        store = "/dev/" + image.container()["PhysicalStores"][0]["DeviceIdentifier"]
        size = pl("diskutil", "info", "-plist", store)["TotalSize"]
        f.truncate(SIZE)
        sectors = SIZE // 512
        second = (sectors - 34 - ISC_SIZE // 512) // FIRST * FIRST
        if FIRST + size // 512 > second:
            raise SystemExit("Apple's System image does not fit")
        # As large as its container: diskutil grows the two together, and refuses if the partition is larger already
        parts = [
            dict(type=nvme.APFS_TYPE, first_lba=FIRST, last_lba=FIRST + size // 512 - 1, name="macOS"),
            dict(type=nvme.ISC_TYPE, first_lba=second, last_lba=second + ISC_SIZE // 512 - 1, name="iSC"),
        ]
        gpt.write_table(f, sectors, [p | {"guid": str(uuid.uuid4())} for p in parts], uuid.uuid4())
        with open(store.replace("/dev/disk", "/dev/rdisk"), "rb", buffering=0) as s:
            copy_blocks(s, f, size, FIRST * 512)
        with isc.open("rb") as s:
            copy_blocks(s, f, ISC_SIZE, second * 512)


def add_volumes(out: Path, rootfs: Path, tools: Path) -> str:
    """Data, Preboot with the shared libraries, and VM. Returns the System volume's UUID."""
    grow = tools / "apfs_grow"
    nvme.build_apfs_grow(grow, tools / "apfs_grow_xart")
    with attached(out) as image:
        store = image.disk + "s1"
        run("diskutil", "apfs", "resizeContainer", store, "0")
        for name, role in (("Data", "d"), ("Preboot", "b"), ("VM", "v")):
            image.add(name, role, store)
        with mounted(image, "Preboot", "Preboot", True, store) as preboot:
            for dmg, to in ((nvme.SYSTEMOS_DMG, "OS"), (nvme.APPOS_DMG, "App")):
                with attached(rootfs / dmg, True) as cryptex, mounted(cryptex, None, "cryptex") as src:
                    copy_tree(src, preboot / "Cryptexes" / to)
                    say(f"cryptex {to}:", compare(src, preboot / "Cryptexes" / to), "items, all equal to Apple's")
        system = image.vol("System", store)
        if not nvme.group_system_data(grow, system[5:]):
            raise SystemExit("System and Data could not be put into one volume group")
        return next(v["APFSVolumeUUID"] for v in image.container(store)["Volumes"] if "System" in v["Roles"])


def password() -> str:
    if not PASSWORD.exists():
        account.write_private(PASSWORD, secrets.token_urlsafe(9).encode())
    return PASSWORD.read_text().strip()


def package(folder: Path, system: Path, bundle: Path) -> None:
    """What setup.sh installs: files for Data with their owners, the plug-in, the picture."""
    owners = []

    def put(path: str, data: bytes, mode: int = 0o644, owner: str = "0:0") -> None:
        file = folder / "overlay" / path
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_bytes(data)
        owners.append(f"{owner} {mode:o} {path}\n")

    def binary(value) -> bytes:
        return plistlib.dumps(value, fmt=plistlib.FMT_BINARY)

    word = password()
    user, home, mine = account.record(NAME, word), f"Users/{NAME}/", f"{account.UID}:{account.GID}"
    daemons, agents = services.switched_off(system)
    say(f"services switched off: {len(daemons)} daemons, {len(agents)} agents")
    db = "private/var/db/com.apple.xpc.launchd/"
    put(db + "disabled.plist", plistlib.dumps(dict.fromkeys(daemons, True)))
    for uid in (account.UID, 88):  # 88 is WindowServer's own user, for the login window
        put(f"{db}disabled.{uid}.plist", plistlib.dumps(dict.fromkeys(agents, True)))
    put("Library/Preferences/com.apple.SoftwareUpdate.plist", plistlib.dumps(nvme.SOFTWARE_UPDATE))
    login = {"SHOWFULLNAME": True, "autoLoginUser": NAME, "autoLoginUserUID": account.UID}
    put("Library/Preferences/com.apple.loginwindow.plist", binary(login))
    power = {"Display Sleep Timer": 0, "System Sleep Timer": 0, "Disk Sleep Timer": 10}
    put("Library/Preferences/com.apple.PowerManagement.plist", binary({"AC Power": power}))
    put("private/etc/kcpassword", account.kcpassword(word), 0o600)
    put("private/var/db/.AppleSetupDone", b"")
    put(f"private/var/db/dslocal/nodes/Default/users/{NAME}.plist", binary(user), 0o600)
    # A picture of the screen's size: Apple's own takes a good part of the memory once it is unpacked
    wallpaper = binary(account.wallpaper_index("file:///System/Library/Wallpapers/.default/MalumSmall.jpg"))
    put(account.WALLPAPER_INDEX, wallpaper)
    put(home + account.WALLPAPER_INDEX, wallpaper, 0o644, mine)
    preferences = home + "Library/Preferences/com.apple."
    put(preferences + "SetupAssistant.plist", binary(account.setup_assistant_prefs(system)), 0o600, mine)
    put(preferences + "dock.plist", binary(dock()), 0o600, mine)
    (folder / "owners").write_text("".join(owners))

    height, width = SCREEN
    run("sips", "-z", height, width, system / PICTURE, "--out", folder / "MalumSmall.jpg")
    run("cp", "-R", bundle, folder / "MalumV3DMetal.bundle")
    start = (HERE / "start.sh").read_text().replace("@NOW@", str(int(time.time())))
    (folder / "start.sh").write_text(start)
    script = (HERE / "setup.sh").read_text()
    (folder / "setup.sh").write_text(script.replace("@NAME@", NAME).replace("@GUID@", user["generateduid"][0]))


def fill_data(template: Path, data: Path) -> list[str]:
    """Copies Apple's template of the Data volume. Returns what only root can read, for setup.sh to copy."""
    unreadable = []
    for item in sorted(template.iterdir()):
        copied = subprocess.run(["cp", "-R", item, data / item.name], capture_output=True, text=True)
        for line in copied.stderr.splitlines():
            m = re.fullmatch(r"cp: (.*?)(: unable to copy extended attributes to .*)?: Permission denied", line)
            if not m or not m[1].startswith(f"{template}/"):
                raise SystemExit(f"copying {item}: {line}")
            unreadable.append(os.path.relpath(m[1], template))
    unique = dict.fromkeys(unreadable)
    return [p for p in unique if not any(p.startswith(q + "/") for q in unique)]


def make_disk(args: argparse.Namespace) -> None:
    images = [args.rootfs / n for n in (nvme.OS_DMG, nvme.SYSTEMOS_DMG, nvme.APPOS_DMG)]
    caches = [sorted(args.rootfs.glob(i.name + "*.trustcache")) for i in images]
    hashes = args.bundle.parent / "CDHASHES.txt"
    missing = [str(p) for p in (*images, args.bundle, hashes) if not p.exists()]
    missing += [f"one {i}*.trustcache" for i, c in zip(images, caches, strict=True) if len(c) != 1]
    if missing:
        raise SystemExit("missing: " + ", ".join(missing) + "\nPI3_README.md says how to make these")
    if RAW.exists():
        raise SystemExit(f"{RAW} exists")
    run("codesign", "--verify", "--strict", "--all-architectures", args.bundle)
    WORK.mkdir(parents=True, exist_ok=True)
    part = LITE / "raw.partial.img"
    part.unlink(missing_ok=True)
    with tempfile.TemporaryDirectory(dir=WORK) as td:
        tools = Path(td)
        copy_system(images[0], second_container(tools), part)
        say("System copied")
        root = add_volumes(part, args.rootfs, tools)
        setup = tools / "setup"
        setup.mkdir()
        with attached(images[0], True) as source, attached(part) as image:
            store = image.disk + "s1"
            with mounted(source, None, "source") as system:
                package(setup, system, args.bundle)
                with mounted(image, "Data", "Data", True, store) as data:
                    unreadable = fill_data(system / TEMPLATE, data)
            (setup / "unreadable").write_text("".join(p + "\n" for p in unreadable))
            with mounted(image, "Preboot", "Preboot", True, store) as preboot:
                run("cp", "-R", setup, preboot / "setup")
    modules = [boot.unwrap_tc(c[0].read_bytes()) for c in caches]
    ours = [bytes.fromhex(line.split()[-1]) for line in hashes.read_text().splitlines()]
    TRUST.write_bytes(merge_trustcaches(modules, ours))
    ROOT.write_text(root + "\n")
    part.rename(RAW)
    say(f"{RAW}. Next: create.py setup")


def start(name: str, image: Path, kc: Path, seconds: int, *options: str) -> tuple[subprocess.Popen, Path]:
    """Boots a copy of IMAGE in QEMU. Returns the running qemu.py and the file with the console."""
    folder = WORK / "runs" / name
    folder.mkdir(parents=True, exist_ok=True)
    live = folder / "live"
    live.unlink(missing_ok=True)
    command = [sys.executable, HERE / "qemu.py", "run", name, image, "--kc", kc, "--trustcache", TRUST]
    return subprocess.Popen([*command, "--root-volume", ROOT, "--seconds", str(seconds), *options]), live


def console(live: Path) -> bytes:
    return live.read_bytes().replace(b"\r", b"").replace(b"\0", b"") if live.exists() else b""


def keep(live: Path, out: Path, after: bytes) -> None:
    """Takes over the disk of a guest that wrote AFTER on its console and then shut down by itself."""
    if b"PSCI SYSTEM_OFF" not in console(live).partition(after)[2]:
        raise SystemExit(f"the guest did not finish; its console is {live}")
    part = out.with_suffix(".partial.img")
    part.unlink(missing_ok=True)
    run("cp", "-c", live.parent / "sd.img", part)
    with attached(part, True) as image:
        store = image.disk + "s1"
        for role in ("System", "Data", "Preboot"):
            run("fsck_apfs", "-n", "-q", image.vol(role, store))
        with mounted(image, "Preboot", "Preboot", store=store) as preboot:
            if (preboot / "setup").exists():
                raise SystemExit("the setup package is still on the disk")
    part.rename(out)
    (live.parent / "sd.img").unlink()
    say(f"{out} is ready")


def set_up(args: argparse.Namespace) -> None:
    if READY.exists():
        raise SystemExit(f"{READY} exists")
    # "=": argparse would take a separate -s for an option
    guest, live = start("setup", RAW, args.kc, args.seconds, "--boot-args=-s")
    said, shown = False, 0
    while guest.poll() is None:
        time.sleep(1)
        text = console(live)
        if not said and re.search(rb"(-sh-[\d.]+|root)# ", text):
            (live.parent / "in").write_bytes(b"sh /System/Volumes/Preboot/setup/setup.sh; sync; halt\n")
            said = True
        steps = re.findall(rb"^@@ .*$", text, re.M)
        for step in steps[shown:]:
            say(step[3:].decode("utf8", "replace"))
        shown = len(steps)
    keep(live, READY, b"\nSETUP-OK\n")


def seconds_of(times: str) -> float:
    """The largest of ps's MM:SS.ss in TIMES."""
    return max((int(m) * 60 + float(s) for m, s in re.findall(r"\b(\d+):(\d\d\.\d\d)\b", times)), default=0.0)


def wait_for_icons(guest: subprocess.Popen) -> None:
    """Until the program that draws them has worked, and then done next to nothing for three minutes."""
    before, quiet = 0.0, 0
    while guest.poll() is None and quiet < 3:
        time.sleep(60)
        now = seconds_of(qemu.ask("login", 60, "ps -Aceo time,comm | grep iconservicesagent"))
        quiet = quiet + 1 if now > 20 and now - before < 3 else 0
        before = now
    say(f"icons drawn, {before:.0f} s of work")


def first_login(args: argparse.Namespace) -> None:
    """At a user's first login, loginwindow sets MiniBuddyLaunch and leaves the Dock and Finder to Setup Assistant, which
    is switched off here. Without the flag the next login starts them. The first login also fills the app catalogue and
    draws every icon, long jobs that a Pi would otherwise have to do."""
    if BASE.exists():
        raise SystemExit(f"{BASE} exists")
    guest, live = start("login", READY, args.kc, args.seconds, "--cpus", str(args.cpus))
    preferences = f"/Users/{NAME}/Library/Preferences/com.apple.loginwindow.plist"
    while guest.poll() is None and b"@@ procs" not in console(live):
        time.sleep(2)
    say("macOS is up, waiting for the login")
    flag = f"plutil -extract MiniBuddyLaunch raw {preferences} 2>/dev/null"
    while guest.poll() is None and "true" not in qemu.ask("login", 60, flag).split():
        time.sleep(15)
    if guest.poll() is None:
        say("logged in")
        as_user = f"launchctl asuser {account.UID} sudo -u {NAME}"
        clear = f"{as_user} defaults delete com.apple.loginwindow MiniBuddyLaunch"
        starts = "; ".join(f"launchctl kickstart gui/{account.UID}/com.apple.{a}" for a in ("Dock.agent", "Finder"))
        qemu.ask("login", 120, f"{clear}; {starts}")
        wait_for_icons(guest)
        count = f"{as_user} defaults read com.apple.dock persistent-apps | grep -c tile-type"
        good = f'[ -z "$({flag} | grep true)" ] && [ "$({count})" = {len(DOCK)} ]'
        # Quoted so that the console's echo of this line does not look like the answer
        qemu.ask("login", 1, f"{good} && echo LOGIN-''OK; sync; halt")
        guest.wait()
    keep(live, BASE, b"LOGIN-OK")


def make_atomics(args: argparse.Namespace) -> None:
    if args.out.exists():
        raise SystemExit(f"{args.out} exists")
    with attached(args.rootfs / nvme.SYSTEMOS_DMG, True) as cryptex, mounted(cryptex, None, "cryptex") as src:
        print(run(sys.executable, HERE.parent / "lib_atomics.py", src / "System/Library/dyld", args.out).strip())


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="what", required=True)
    disk, setup = sub.add_parser("disk"), sub.add_parser("setup")
    atomics = sub.add_parser("atomics")
    atomics.add_argument("out", type=Path)
    for p in (disk, atomics):
        p.add_argument("--rootfs", type=Path, default=REPO / nvme.ROOTFS)
    disk.add_argument("--bundle", type=Path, default=REPO / "build/malum-metal-cpu/MalumV3DMetal.bundle")
    login = sub.add_parser("login")
    for p in (setup, login):
        p.add_argument("--kc", type=Path, required=True, help="desktop kernel (make desktop-kernels)")
        p.add_argument("--seconds", type=int, default=7200, help="give up after this long")
    login.add_argument("--cpus", type=int, choices=(1, 4), default=1, help="must fit the kernel")
    args = ap.parse_args()
    {"disk": make_disk, "setup": set_up, "login": first_login, "atomics": make_atomics}[args.what](args)


if __name__ == "__main__":
    main()
