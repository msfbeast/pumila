#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build one file with everything a Raspberry Pi 3's microSD card needs for the macOS desktop. Never touches a card.

Partition 1 is FAT32: the Pi's firmware, EL2 and macOS's kernel, for one core and, unused until config.txt is replaced,
for four. Partition 2 holds the desktop image, which has a partition table of its own; EL2 shows macOS only that part.

The output contains Apple software: keep it to yourself. macOS host only."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import struct
import sys
import tempfile
import uuid
from pathlib import Path

import boot_vma2_pi3_qemu as base
import build_sd_pi3 as sd

sys.path.insert(0, str(Path(__file__).resolve().parent / "desktop_image"))
from disklib import Image, run  # noqa: E402

SECTOR = 512
FAT_LBA = 8192  # 4 MiB, a card's usual erase block
FAT_SECTORS = (256 << 20) // SECTOR
DISK_LBA = FAT_LBA + FAT_SECTORS
FAT_TYPE, DATA_TYPE = 0x0C, 0xDA  # FAT32 with block addresses; "non-filesystem data", so that nothing mounts it
LABEL = "PI3DESKTOP"
LIB_ATOMICS_PA = 0x07E90000  # lib_atomics.h
# As in desktop_image/qemu.py, but the card is read without DMA, which has not been tried on a board.
BOOT_ARGS = "bs_data_size=128 fips_mode=0x40 malum_pi3=1"

README = """\
Project Malum: the macOS desktop on a Raspberry Pi 3
====================================================
Contains Apple software. Do not share this card or its files.

Needs: Raspberry Pi 3 Model B (3B+ untested) (1 GB), this card, an HDMI screen (800x480) and a USB mouse.

config.txt starts one core. For four cores, which start much sooner: rename config.txt to config1.txt and
config4.txt to config.txt. To go back, undo that.

What you should see: a blinking green light, white capitals (Malum's own checks), then smaller text from macOS. The
text ends in a black screen with a pointer. The menu bar, Dock and wallpaper follow, minutes later. In an emulator the
desktop took about a quarter of an hour on four cores and most of an hour on one; a real Pi may differ a lot.

Text on red means Malum has stopped: take a photo of it. Use Apple menu > Shut Down first.
A clean shutdown on hardware is unverified. Avoid removing power during writes. Keep a backup.
"""


def mbr(disk_sectors: int, signature: bytes) -> bytes:
    """Without a second partition if DISK_SECTORS is 0."""
    table = bytearray(SECTOR)
    table[440:444] = signature
    unused = b"\xfe\xff\xff"  # no cylinder, head and sector numbers
    parts = [(FAT_TYPE, FAT_LBA, FAT_SECTORS), (DATA_TYPE, DISK_LBA, disk_sectors)]
    for i, (kind, first, count) in enumerate(parts if disk_sectors else parts[:1]):
        struct.pack_into("<B3sB3sII", table, 446 + 16 * i, 0, unused, kind, unused, first, count)
    table[510:512] = b"\x55\xaa"
    return bytes(table)


def boot_files(
    work: Path,
    out: Path,
    kc: Path,
    cpus: int,
    disk_bytes: int,
    root_volume: str,
    serial: bool,
    libraries: Path | None = None,
) -> dict:
    """EL2 and what it starts, under names of their own for each number of cores."""
    suffix = "" if cpus == 1 else str(cpus)
    kernel, payload = f"kernel8{suffix}.img", f"malum{suffix}.img"
    work.mkdir(parents=True)
    tc = base.build_trustcache(work)
    dt, ba = work / "devicetree.bin", work / "boot_args.bin"
    dt.write_bytes(base.patch_devicetree(tc.stat().st_size, 0, sd.TIMER_HZ, root_volume, display=True))
    ba.write_bytes(base.build_boot_args(dt.stat().st_size, base.RD_PA, BOOT_ARGS, serial, cpus=cpus))
    manifest = sd.write_payload(
        out / payload,
        [
            ("trust cache", base.TC_PA, tc),
            ("kernel", base.KC_PA, kc),
            ("device tree", base.DT_PA, dt),
            ("boot args", base.BA_PA, ba),
        ]
        + ([("library detours", LIB_ATOMICS_PA, libraries)] if libraries else []),
    )
    (work / "sd_manifest.h").write_text(
        sd.manifest_header(manifest).replace(sd.PAYLOAD, payload) + "#define PI3_SD_SCREEN 1\n"
    )
    flags = ["-DMALUM_PI3_SD", f"-I{work}", f"-DPI3_CPUS={cpus}", "-DPI3_STATS", "-DPI3_DISK_WRITE"]
    flags += ["-DPI3_DISK_CALLS", f"-DPI3_DISK_BYTES={disk_bytes}ULL", f"-DPI3_DISK_LBA={DISK_LBA}ULL"]
    base.build_el2(work, kernel, tuple(flags))
    shutil.copyfile(work / kernel, out / kernel)
    config = (sd.CONFIG + sd.CONFIG_SCREEN).replace(sd.PAYLOAD, payload).replace("=kernel8.img", f"={kernel}")
    (out / f"config{suffix}.txt").write_text(config)
    return dict(kernel=kernel, payload=payload, cpus=cpus)


def fat_volume(path: Path, files: Path) -> None:
    """A small disk with the first partition only: FAT32, with FILES in its top folder."""
    with open(path, "xb") as f:
        f.write(mbr(0, bytes(4)))
        f.truncate(DISK_LBA * SECTOR)
    image = Image(path)  # accepts only a disk that is this file
    device = image.disk + "s1"
    at = Path(tempfile.mkdtemp())  # not under Desktop or Documents, where macOS does not mount FAT
    try:
        # The number of sectors before the volume (-o): some firmware goes by it.
        run("newfs_msdos", "-F", "32", "-v", LABEL, "-o", FAT_LBA, "-h", 255, "-u", 63, "/dev/r" + device[5:])
        run("diskutil", "mount", "nobrowse", "-mountPoint", at, device)
        try:
            for file in sorted(files.iterdir()):
                shutil.copyfile(file, at / file.name)
            for extra in at.glob("._*"):
                extra.unlink()
        finally:
            run("diskutil", "unmount", at)
        run("fsck_msdos", "-n", "/dev/r" + device[5:])
    finally:
        image.detach()
        at.rmdir()


def copy_into(card, source: Path, lba: int, skip: int = 0) -> str:
    """Copies SOURCE, without its first SKIP bytes, to block LBA, leaving runs of zeros as holes. Returns its SHA-256."""
    digest, at = hashlib.sha256(), lba * SECTOR
    with open(source, "rb") as f:
        f.seek(skip)
        while chunk := f.read(4 << 20):
            digest.update(chunk)
            if chunk.count(0) != len(chunk):
                card.seek(at)
                card.write(chunk)
            at += len(chunk)
    return digest.hexdigest()


def digest_of(card, lba: int, size: int) -> str:
    digest = hashlib.sha256()
    card.seek(lba * SECTOR)
    while size:
        chunk = card.read(min(size, 4 << 20))
        if not chunk:
            raise EOFError("short card image during verification")
        digest.update(chunk)
        size -= len(chunk)
    return digest.hexdigest()


def publish(outputs: list[tuple[Path, Path]]) -> None:
    """Link verified files on the same filesystem, image last. Never replace a destination."""
    linked = []
    try:
        for src, dest in outputs:
            os.link(src, dest)
            linked.append((src, dest))
    except BaseException:
        for src, dest in reversed(linked):
            try:
                if os.path.samestat(src.stat(), dest.lstat()):
                    dest.unlink()
            except FileNotFoundError:
                continue
        raise


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("disk", type=Path, help="the desktop image")
    ap.add_argument("out", type=Path, help="the file to make; must not exist")
    ap.add_argument("--kc", type=Path, required=True, help="one-core kernel with the Pi 3 drivers")
    ap.add_argument("--kc4", type=Path, required=True, help="the same for four cores")
    ap.add_argument("--trustcache", type=Path, required=True)
    ap.add_argument("--root-volume", type=Path, required=True, help="file with the System volume's UUID")
    ap.add_argument("--firmware", type=Path, default=sd.FIRMWARE_DIR)
    ap.add_argument(
        "--library-atomics", type=Path, help="table of lib_atomics.py, for kernels built with that option"
    )
    ap.add_argument("--serial", action="store_true", help="macOS's console on serial, not on the screen (for tests)")
    args = ap.parse_args()
    symbols = {n: args.out.with_suffix(f".symbols{n}.json") for n in (1, 4)}
    metadata = args.out.with_suffix(".json")
    targets = [args.out, metadata, *symbols.values()]
    if len(set(targets)) != len(targets):
        ap.error("the output image must have a distinct name from its metadata")
    for target in targets:
        if target.exists() or target.is_symlink():
            ap.error(f"{target} exists")
    for source in (args.disk, args.kc, args.kc4, args.trustcache, args.root_volume):
        if not source.is_file() or not source.stat().st_size:
            ap.error(f"expected a nonempty regular file: {source}")
    disk_bytes = args.disk.stat().st_size
    if disk_bytes % SECTOR or DISK_LBA + disk_bytes // SECTOR > 1 << 32:
        ap.error("the desktop image must fit the partition table in whole sectors")
    base.TC_DEFAULT = args.trustcache
    root_volume = args.root_volume.read_text().strip()
    try:
        if str(uuid.UUID(root_volume)) != root_volume.lower():
            ap.error("expected a hyphenated System volume UUID")
    except ValueError:
        ap.error("invalid System volume UUID")

    with tempfile.TemporaryDirectory(prefix="card-", dir=args.out.resolve().parent) as td:
        work, files = Path(td), Path(td, "files")
        files.mkdir()
        outputs = []
        for cpus, kc in ((1, args.kc), (4, args.kc4)):
            boot_files(
                work / f"cpus{cpus}", files, kc, cpus, disk_bytes, root_volume, args.serial, args.library_atomics
            )
            outputs.append((work / f"cpus{cpus}/el2_symbols.json", symbols[cpus]))
        (files / "README.txt").write_text(README)
        if missing := sd.copy_firmware(args.firmware, files):
            raise SystemExit(f"{', '.join(missing)} not found in {args.firmware}")
        fat_volume(work / "fat.img", files)

        part = work / "card.img"
        with open(part, "x+b") as card:
            card.truncate(DISK_LBA * SECTOR + disk_bytes)
            card.write(mbr(disk_bytes // SECTOR, os.urandom(4)))
            fat = copy_into(card, work / "fat.img", FAT_LBA, FAT_LBA * SECTOR)
            disk = copy_into(card, args.disk, DISK_LBA)
            card.flush()
            if digest_of(card, FAT_LBA, FAT_SECTORS * SECTOR) != fat or digest_of(card, DISK_LBA, disk_bytes) != disk:
                raise SystemExit("the card image does not hold what was copied into it")
        names = {f.name: hashlib.sha256(f.read_bytes()).hexdigest() for f in sorted(files.iterdir())}
        report = dict(
            size=part.stat().st_size, disk_lba=DISK_LBA, disk_bytes=disk_bytes, disk_sha256=disk, files=names
        )
        manifest = work / "manifest.json"
        manifest.write_text(json.dumps(report, indent=2) + "\n")
        publish([*outputs, (manifest, metadata), (part, args.out)])
    print(f"[PI3-CARD] {args.out}: {report['size']} bytes, desktop at block {DISK_LBA}, sha256 {disk}")
    print("[PI3-CARD] " + ", ".join(names))


if __name__ == "__main__":
    main()
