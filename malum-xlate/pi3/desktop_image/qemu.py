#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the desktop image in QEMU's raspi3b and drive it. Writes go to a clone in build/lite/work/runs/NAME.

qemu.py run NAME IMAGE --kc KERNEL --trustcache CACHE --root-volume UUID_FILE [--cpus 4] [--seconds N] [--keep]
GUI automation assumes the guest user pi has UID 501. Console output goes to runs/NAME/live.
qemu.py shot NAME FILE                                                   screenshot, to runs/NAME/FILE
qemu.py ask NAME SECONDS COMMAND                                         run a command in the image's root shell
qemu.py point NAME X,Y[,click|double|down|up] ...                        move the mouse (the guest says where it is)
qemu.py move NAME DX DY [click]                                          move it without asking the guest
qemu.py stats NAME                                                       EL2's counters
qemu.py watch SECONDS NAME ...                                           say when menu bar and wallpaper appear
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from disklib import REPO, WORK, Image
from disklib import run as tool

sys.path[:0] = [str(REPO / "malum-xlate/pi3"), str(REPO / "malum-xlate")]
import boot_vma2_pi3_qemu as boot  # noqa: E402
import smp_check  # noqa: E402

RUNS = WORK / "runs"
QEMU_TIMER_HZ = 62500000
DISK_FLAGS = ("-DPI3_DISK_WRITE", "-DPI3_DISK_CALLS")
BOOT_ARGS = "bs_data_size=128 fips_mode=0x40 malum_pi3=1"
STOPPED = (b"PSCI SYSTEM_", b"Stopped.", b"EL2 SYNC", b"SHADOW PT POOL!", b"Debugger message", b"lock timeout")


class Guest:
    """A second connection to the monitor of a running guest."""

    def __init__(self, name: str):
        self.name, self.dir = name, RUNS / name
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.connect(monitor(name))
        time.sleep(0.2)
        self.sock.recv(9999)

    def close(self) -> None:
        self.sock.close()

    def send(self, command: str, pause: float = 0.05) -> None:
        self.sock.sendall((command + "\n").encode())
        time.sleep(pause)

    def shot(self, file: str) -> Path:
        path = self.dir / file
        path.unlink(missing_ok=True)
        self.send(f"screendump {path} -f png", 0.7)
        size = -1
        for _ in range(50):
            now = path.stat().st_size if path.exists() else -1
            if now > 0 and now == size:
                break
            size = now
            time.sleep(0.1)
        return path

    def read(self, address: int, size: int, scratch: Path) -> bytes:  # for smp_check.read_stats
        scratch.unlink(missing_ok=True)
        self.send(f'pmemsave {address:#x} {size} "{scratch}"')
        for _ in range(50):
            time.sleep(0.1)
            if scratch.exists() and scratch.stat().st_size == size:
                break
        data = scratch.read_bytes()
        scratch.unlink()
        return data

    def move(self, dx: int, dy: int) -> None:
        while dx or dy:  # small steps: larger ones are accelerated
            x, y = max(-3, min(3, dx)), max(-3, min(3, dy))
            self.send(f"mouse_move {x} {y}", 0.06)
            dx, dy = dx - x, dy - y

    def button(self, what: str) -> None:
        for _ in range({"click": 1, "double": 2}.get(what, 0)):
            self.send("mouse_button 1", 0.1)
            self.send("mouse_button 0", 0.12)
        if what in ("down", "up"):
            self.send(f"mouse_button {int(what == 'down')}", 0.5)


def monitor(name: str) -> str:
    folder = Path(tempfile.gettempdir()) / "malum-qemu"  # a socket's path has to be short
    folder.mkdir(mode=0o700, exist_ok=True)
    return str(folder / name)


def ask(name: str, seconds: float, command: str) -> str:
    """The shell runs each command on its own, so a stuck one does not block the next."""
    folder, key = RUNS / name, str(time.time_ns() % 10**8)
    at = (folder / "live").stat().st_size
    with open(folder / "in", "ab") as f:
        f.write(f"echo 'B''{key}'; {command}; echo 'E''{key}'\n".encode())
    end, text = time.monotonic() + seconds, ""
    while time.monotonic() < end and f"E{key}\n" not in text:
        time.sleep(0.5)
        text = (folder / "live").read_bytes()[at:].replace(b"\r", b"").replace(b"\0", b"").decode("utf8", "replace")
    _, found, rest = text.partition(f"B{key}\n")
    return rest.split(f"E{key}\n")[0] if found else "(no answer yet)"


def where(name: str) -> tuple[float, float]:
    script = 'ObjC.import("CoreGraphics"); var p=$.CGEventGetLocation($.CGEventCreate($())); "at="+p.x+"="+p.y+"="'
    command = f"launchctl asuser 501 sudo -u pi osascript -l JavaScript -e '{script}'"
    for _ in range(3):
        if found := re.search(r"at=([\d.]+)=([\d.]+)=", ask(name, 40, command)):
            return float(found[1]), float(found[2])
    sys.exit("no answer")


def point(name: str, targets: list[str]) -> None:
    guest, gain, at = Guest(name), 1.0, where(name)
    for target in targets:
        x, y, *what = target.split(",")
        for _ in range(8):
            dx, dy = int(x) - at[0], int(y) - at[1]
            if max(abs(dx), abs(dy)) < 6:
                break
            guest.move(round(dx / gain * 0.9), round(dy / gain * 0.9))
            time.sleep(1)
            was, at = at, where(name)
            moved = max(abs(at[0] - was[0]), abs(at[1] - was[1]))
            gain = max(0.3, min(6, gain * moved / max(1, 0.9 * max(abs(dx), abs(dy)))))
        guest.button(what[0] if what else "")
        print(target, "reached", at, flush=True)
        time.sleep(2)


def print_stats(name: str) -> None:
    address = json.loads((RUNS / name / "el2_symbols.json").read_text())["pi3_stats"]
    cpus = smp_check.read_stats(Guest(name), address, RUNS / name / "stats.tmp")["cpu"]
    retries = [c["refetch"]["access_flag"] + c["refetch"]["translation"] for c in cpus]
    print("faults", [c["faults"] for c in cpus], "mismatches", [c["refetch"]["mismatches"] for c in cpus], end=" ")
    print("retries", retries, "timers", [c["timers"] for c in cpus])


def watch(seconds: float, names: list[str]) -> None:
    """Goes by the size of the screenshot, so a screen full of boot text can pass for a menu bar."""
    end, state = time.monotonic() + seconds, dict.fromkeys(names, "")
    while time.monotonic() < end and set(state.values()) != {"wallpaper"}:
        for n in names:
            guest = Guest(n)
            size = guest.shot("watch.png").stat().st_size
            guest.close()
            now = "wallpaper" if size > 300000 else "menu bar" if size > 24000 else "starting"
            if now != state[n]:
                state[n] = now
                print(time.strftime("%H:%M:%S"), n, now, size, flush=True)
        time.sleep(10)


def clone(source: Path, folder: Path, keep: bool) -> Path:
    """The emulated card: a copy of SOURCE, made up to a power of two, which QEMU insists on."""
    card = folder / "sd.img"
    if not (keep and card.exists()):
        card.unlink(missing_ok=True)
        subprocess.run(["cp", "-c", source, card], check=True)
        size = 4 << 30
        while size < source.stat().st_size:
            size *= 2
        os.truncate(card, size)
    return card


def loader(path: Path, address: int) -> list[str]:
    return ["-device", f"loader,file={path},addr={address:#x},force-raw=on"]


def run(name: str, qemu: list[str], card: Path, seconds: float) -> None:
    folder = RUNS / name
    Path(monitor(name)).unlink(missing_ok=True)
    typed = folder / "in"
    typed.unlink(missing_ok=True)
    command = ["qemu-system-aarch64", "-M", "raspi3b", "-device", "usb-mouse", "-display", "none", "-serial", "stdio"]
    command += ["-monitor", f"unix:{monitor(name)},server,nowait"]
    # QEMU places the GPU's memory 16 MB higher than a board does.
    command += [
        "-global",
        "bcm2835-peripherals.vcram-size=33554432",
        *qemu,
        "-drive",
        f"if=sd,format=raw,file={card}",
    ]
    start, seen, sent = time.monotonic(), b"", 0
    with open(folder / "live", "wb") as live:
        q = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        awake = subprocess.Popen(["caffeinate", "-i", "-w", str(q.pid)])  # sleep can trip EL2's lock timeout
        print("pid", q.pid, flush=True)
        os.set_blocking(q.stdout.fileno(), False)
        try:
            while time.monotonic() - start < seconds and q.poll() is None:
                new = q.stdout.read() or b""
                live.write(new)
                live.flush()
                seen = seen[-200:] + new
                if any(s in seen for s in STOPPED):
                    time.sleep(1)
                    live.write(q.stdout.read() or b"")
                    break
                if typed.exists() and (text := typed.read_bytes()[sent:]):
                    sent += len(text)
                    q.stdin.write(text)
                    q.stdin.flush()
                time.sleep(0.2)
        finally:
            q.kill()
            q.wait()
            awake.wait()
    print(name, "ran", round(time.monotonic() - start), "s")


def run_image(args: argparse.Namespace) -> None:
    folder = RUNS / args.name
    folder.mkdir(parents=True, exist_ok=True)
    flags = [f"-DPI3_DISK_BYTES={args.image.stat().st_size}ULL", "-DPI3_DISK_LBA=0ULL", "-DPI3_SD_SCREEN"]
    flags += ["-DPI3_STATS", *DISK_FLAGS]
    if not args.no_dma:
        flags.append("-DPI3_DISK_FAST=1")
    if args.cpus > 1:
        flags.append(f"-DPI3_CPUS={args.cpus}")
    boot.build_el2(folder, "el2.bin", tuple(flags))
    boot.TC_DEFAULT = args.trustcache
    tc = boot.build_trustcache(folder)
    dt = boot.patch_devicetree(
        tc.stat().st_size, 0, QEMU_TIMER_HZ, args.root_volume.read_text().strip(), display=True
    )
    (folder / "dt").write_bytes(dt)
    boot_args = f"{BOOT_ARGS} {args.boot_args}"
    (folder / "ba").write_bytes(boot.build_boot_args(len(dt), boot.RD_PA, boot_args, cpus=args.cpus))
    qemu = ["-kernel", str(folder / "el2.bin"), *loader(tc, boot.TC_PA), *loader(args.kc, boot.KC_PA)]
    qemu += [*loader(folder / "dt", boot.DT_PA), *loader(folder / "ba", boot.BA_PA)]
    run(args.name, qemu, clone(args.image, folder, args.keep), args.seconds)


def run_card(args: argparse.Namespace) -> None:
    """Does the firmware's part: reads config.txt from the card's first partition and loads the files it names."""
    folder = RUNS / args.name
    folder.mkdir(parents=True, exist_ok=True)
    files = folder / "files"
    at = Path(tempfile.mkdtemp())  # not under Desktop or Documents, where macOS does not mount FAT
    shutil.rmtree(files, ignore_errors=True)
    image = Image(args.card, True)
    try:
        tool("diskutil", "mount", "readOnly", "nobrowse", "-mountPoint", at, image.disk + "s1")
        try:
            shutil.copytree(at, files, ignore=shutil.ignore_patterns(".*"))
        finally:
            tool("diskutil", "unmount", at)
    finally:
        image.detach()
        at.rmdir()
    config = (files / (args.config or ("config4.txt" if args.four else "config.txt"))).read_text()
    kernel = re.search(r"^kernel=(\S+)$", config, re.M)[1]
    payload, address = re.search(r"^initramfs (\S+) (0x[0-9a-f]+)$", config, re.M).groups()
    symbols = args.symbols or args.card.with_suffix(f".symbols{4 if args.four else 1}.json")
    shutil.copyfile(symbols, folder / "el2_symbols.json")
    qemu = ["-global", "cortex-a53-arm-cpu.cntfrq=19200000", "-kernel", str(files / kernel)]
    run(
        args.name, qemu + loader(files / payload, int(address, 16)), clone(args.card, folder, args.keep), args.seconds
    )


def drive(what: str, rest: list[str]) -> None:
    if what == "shot":
        path = Guest(rest[0]).shot(rest[1])
        print(path, path.stat().st_size)
    elif what == "ask":
        print(ask(rest[0], float(rest[1]), rest[2]))
    elif what == "point":
        point(rest[0], rest[1:])
    elif what == "move":
        guest = Guest(rest[0])
        guest.move(int(rest[1]), int(rest[2]))
        guest.button(rest[3] if len(rest) > 3 else "")
    elif what == "stats":
        print_stats(rest[0])
    else:
        watch(float(rest[0]), rest[1:])


def main() -> None:
    needed = {"shot": 2, "ask": 3, "point": 2, "move": 3, "stats": 1, "watch": 2}
    if len(sys.argv) > 1 and sys.argv[1] in needed:
        if len(sys.argv) - 2 < needed[sys.argv[1]]:
            sys.exit(__doc__)
        drive(sys.argv[1], sys.argv[2:])
        return
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="what", required=True)
    image, card = sub.add_parser("run"), sub.add_parser("card")
    image.add_argument("name")
    image.add_argument("image", type=Path)
    image.add_argument("--kc", type=Path, required=True)
    image.add_argument("--cpus", type=int, choices=(1, 2, 4), default=1)
    image.add_argument("--trustcache", type=Path, required=True)
    image.add_argument("--root-volume", type=Path, required=True, help="file with the volume's UUID")
    image.add_argument("--boot-args", default="")
    image.add_argument("--no-dma", action="store_true", help="read the card as a board does, which is slower here")
    card.add_argument("name")
    card.add_argument("card", type=Path)
    card.add_argument("--four", action="store_true", help="config4.txt in place of config.txt")
    card.add_argument("--config", help="another configuration on the card")
    card.add_argument("--symbols", type=Path, help="el2_symbols.json of the EL2 that it names")
    for p in (image, card):
        p.add_argument("--seconds", type=float, default=10800)
        p.add_argument("--keep", action="store_true", help="go on with the copy of an earlier run")
    args = ap.parse_args()
    (run_image if args.what == "run" else run_card)(args)


if __name__ == "__main__":
    main()
