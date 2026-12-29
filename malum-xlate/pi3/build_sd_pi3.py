#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build the files for a physical Raspberry Pi 3's boot partition. Writes a folder; never touches a card.

The output contains Apple's kernel and ramdisk: keep it to yourself."""
from __future__ import annotations

import argparse
import shutil
import tempfile
import zlib
from pathlib import Path

import boot_vma2_pi3_qemu as base

TIMER_HZ = 19200000  # the crystal, as set by the firmware's armstub8
PAYLOAD = "malum.img"
# With gpu_mem=16, bootcode.bin loads the cut-down (_cd) firmware.
FIRMWARE = ("bootcode.bin", "start_cd.elf", "fixup_cd.dat")
FIRMWARE_DIR = base.REPO_ROOT / "build/downloads/rpi-firmware"

CONFIG = f"""\
# Project Malum on a Raspberry Pi 3 Model B (3B+ untested) (1 GB). Written by build_sd_pi3.py.
arm_64bit=1
kernel=kernel8.img
kernel_address=0x80000
# "initramfs" has no equals sign. The address is fixed by pi3_layout.h.
initramfs {PAYLOAD} {base.PHYS_BASE:#010x}
# macOS is told it has everything below 0x3E000000, so the GPU must stay in the last 16 MB.
gpu_mem=16
# No Linux device tree: it is not used, and could be placed on top of the kernel.
device_tree=
# Serial console: 115200 8N1 on GPIO 14 (TX, pin 8) and 15 (RX, pin 10).
enable_uart=1
init_uart_clock=48000000
# Nothing here asks the firmware for a higher clock later, so start at full speed.
force_turbo=1
"""

# The LCDWiki MPI5008 (5 inch, 800x480). Other HDMI screens usually scale this mode.
CONFIG_SCREEN = """\
# HDMI at 800x480. hdmi_cvt needs its equals sign, though the maker's script leaves it out.
hdmi_force_hotplug=1
hdmi_group=2
hdmi_mode=87
hdmi_cvt=800 480 60 6 0 0 0
hdmi_drive=1
config_hdmi_boost=7
framebuffer_ignore_alpha=1
disable_overscan=1
"""

README_SCREEN = """\
Project Malum: Raspberry Pi 3 boot files, HDMI screen version
=============================================================
Contains Apple software. Do not share these files.

Needs: Raspberry Pi 3 Model B (3B+ untested), a microSD card of 1 GB or more, and an HDMI screen (made for the 5 inch
800x480 LCDWiki MPI5008). The MPI5008's GPIO socket carries only power and touch, so connect HDMI too.

1. Format the card as MS-DOS (FAT32) with a Master Boot Record. This erases it.
2. Copy every file in this folder to the top level of the card, then eject it.
3. Connect the screen, put the card in the Pi and power it.
4. Wait: the screen stays black until the firmware has read about 460 MB from the card.

White capitals are Malum's own checks. Smaller text after that is macOS, ending at "root#". Text on red
means Malum had to stop: take a photo of it. macOS has no driver here for a keyboard or for touch.
"""

README = """\
Project Malum: Raspberry Pi 3 boot files
========================================
Contains Apple software. Do not share these files.

Needs: Raspberry Pi 3 Model B (3B+ untested), a microSD card of 1 GB or more, and a 3.3 V USB serial adapter (never 5 V).

1. Format the card as MS-DOS (FAT32) with a Master Boot Record. This erases it.
2. Copy every file in this folder to the top level of the card, then eject it.
3. With the Pi unplugged: adapter GND to pin 6, adapter RX to pin 8, adapter TX to pin 10.
   Do not connect the adapter's power wire.
4. Open the serial port at 115200, for example: screen /dev/cu.usbserial-XXXX 115200
5. Power the Pi. Nothing appears until the firmware has read about 460 MB from the card.

The first lines come from Malum and say whether each part was loaded intact. There is no HDMI picture.
Changes made in the shell are lost at power-off: the system runs from RAM.
"""


def write_payload(out: Path, parts: list[tuple[str, int, Path]]) -> list[tuple[str, int, int, int]]:
    """Place each part at its physical address, relative to PHYS_BASE. Returns (name, address, length, crc32)."""
    manifest = []
    with open(out, "wb") as f:
        end = base.PHYS_BASE
        for name, pa, path in parts:
            if pa < end:
                raise SystemExit(f"{name} at {pa:#x} overlaps the part before it, which ends at {end:#x}")
            f.seek(pa - base.PHYS_BASE)
            crc = length = 0
            with open(path, "rb") as src:
                while chunk := src.read(1 << 22):
                    f.write(chunk)
                    crc = zlib.crc32(chunk, crc)
                    length += len(chunk)
            end = pa + length
            manifest.append((name, pa, length, crc))
    if end > base.PANIC_PA:
        raise SystemExit(f"the payload ends at {end:#x}, past the RAM macOS is given")
    return manifest


def manifest_header(manifest: list[tuple[str, int, int, int]]) -> str:
    rows = ", ".join(f'{{"{n}", {pa:#x}ULL, {length:#x}ULL, {crc:#010x}u}}' for n, pa, length, crc in manifest)
    return (f"#define PI3_SD_PARTS {rows}\n#define PI3_SD_TIMER_HZ {TIMER_HZ}ULL\n"
            f'#define PI3_SD_PAYLOAD_NAME "{PAYLOAD}"\n')


def copy_firmware(src: Path, out: Path) -> list[str]:
    """Returns the names that were not found."""
    missing = [n for n in FIRMWARE if not (src / n).is_file()]
    for n in FIRMWARE:
        if n not in missing:
            shutil.copyfile(src / n, out / n)
    return missing


def build_test(out: Path, firmware: Path) -> None:
    """The same configuration without the payload. Contains nothing from Apple."""
    work = base.WORK / "sd_test"
    work.mkdir(parents=True, exist_ok=True)
    out.mkdir(parents=True, exist_ok=True)
    manifest = '#define PI3_SD_SCREEN 1\n#define PI3_SD_TEST 1\n' + manifest_header([("none", base.PHYS_BASE, 0, 0)])
    (work / "sd_manifest.h").write_text(manifest)
    base.build_el2(work, "kernel8.img", ("-DMALUM_PI3_SD", f"-I{work}"))
    shutil.copyfile(work / "kernel8.img", out / "kernel8.img")
    config = "".join(line for line in (CONFIG + CONFIG_SCREEN).splitlines(True) if not line.startswith("initramfs "))
    (out / "config.txt").write_text(config)
    missing = copy_firmware(firmware, out)
    print(f"[PI3-SD] hardware test -> {out}" + (f", MISSING {', '.join(missing)}" if missing else ""))


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--out", type=Path, help="default: build/sdcard")
    ap.add_argument("--kc", type=Path, default=base.KC_DEFAULT)
    ap.add_argument("--ramdisk", type=Path, default=base.RD_DEFAULT)
    ap.add_argument("--firmware", type=Path, default=FIRMWARE_DIR,
                    help="folder with " + ", ".join(FIRMWARE) + " (default: %(default)s)")
    ap.add_argument("--console", choices=("serial", "screen"), default="serial",
                    help="serial takes input and shows nothing on HDMI; screen is output only (default: %(default)s)")
    ap.add_argument("--test", action="store_true",
                    help="only a small kernel8.img that tests the board and screen; default folder build/sdcard-test")
    ap.add_argument("--cpus", type=int, default=1, choices=(1, 2, 4))
    args = ap.parse_args()
    if args.cpus > 1 and (args.test or args.kc != base.KC_DEFAULT):
        ap.error("SMP needs the RAMDisk and a freshly built SMP kernel")
    if args.test:
        build_test(args.out or base.REPO_ROOT / "build/sdcard-test", args.firmware)
        return
    screen = args.console == "screen"
    if args.cpus > 1:
        # Do not replace a recovery payload or mix artifacts from two builds.
        parent = base.WORK / "smp" / str(args.cpus)
        parent.mkdir(parents=True, exist_ok=True)
        work = Path(tempfile.mkdtemp(prefix="sd-", dir=parent))
        args.out = args.out or work / "sdcard"
        if args.out.exists():
            ap.error("use a new output directory for an experimental SD build")
        args.kc = base.build_smp_kernel(work)
    else:
        work = base.WORK / "sd"
        args.out = args.out or base.REPO_ROOT / "build/sdcard"
    work.mkdir(parents=True, exist_ok=True)
    args.out.mkdir(parents=True, exist_ok=True)

    tc = base.build_trustcache(work)
    dt_blob, ba_blob = base.build_tables(tc.stat().st_size, args.ramdisk.stat().st_size, TIMER_HZ,
                                         serial=not screen, cpus=args.cpus)
    dt, ba = work / "devicetree.bin", work / "boot_args.bin"
    dt.write_bytes(dt_blob)
    ba.write_bytes(ba_blob)

    manifest = write_payload(args.out / PAYLOAD, [
        ("trust cache", base.TC_PA, tc),
        ("kernel", base.KC_PA, args.kc),
        ("device tree", base.DT_PA, dt),
        ("boot args", base.BA_PA, ba),
        ("ramdisk", base.RD_PA, args.ramdisk),
    ])
    (work / "sd_manifest.h").write_text(manifest_header(manifest) + ("#define PI3_SD_SCREEN 1\n" if screen else ""))
    el2 = base.build_el2(work, "kernel8.img", ("-DMALUM_PI3_SD", f"-I{work}", f"-DPI3_CPUS={args.cpus}"))
    shutil.copyfile(work / "kernel8.img", args.out / "kernel8.img")
    (args.out / "config.txt").write_text(CONFIG + (CONFIG_SCREEN if screen else ""))
    note = f"Experimental {args.cpus}-core RAMDisk boot. Untested on hardware.\n" if args.cpus > 1 else ""
    (args.out / "README.txt").write_text(note + (README_SCREEN if screen else README))

    missing = copy_firmware(args.firmware, args.out)

    print(f"[PI3-SD] kernel8.img {len(el2)} bytes, {PAYLOAD} {(args.out / PAYLOAD).stat().st_size} bytes -> {args.out}")
    for name, pa, length, crc in manifest:
        print(f"[PI3-SD]   {name:<12} {pa:#010x} {length:>10} bytes crc32 {crc:08x}")
    if missing:
        print(f"[PI3-SD] NOT BOOTABLE YET: {', '.join(missing)} not found in {args.firmware}")


if __name__ == "__main__":
    main()
