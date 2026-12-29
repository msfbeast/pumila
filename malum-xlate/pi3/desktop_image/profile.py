#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The sampling profiler of profile.h: its files for a desktop card, and what it found.

  profile.py make FOLDER OUT [--cpus 4] [--hz 200] [--megabytes 64]   from the card's boot files in FOLDER
  profile.py read PROFILE.BIN [--kernel KC] [--from S] [--to S]       where the time went
  profile.py log LOG.TXT                                              the readable log, without its empty end

"make" writes kernelp.img, configp.txt, PROFILE.BIN and LOG.TXT. The kernel and everything else stay the card's own. Copy
the last two first, to a card with room for it, and start with configp.txt in place of config.txt."""

from __future__ import annotations

import argparse
import bisect
import collections
import shutil
import struct
import sys
import tempfile
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE.parent), str(HERE.parents[1])]

MAGIC = b"MALUM PI3 PROFILE 2\n"
LOG_MAGIC = b"MALUM PI3 LOG\n"  # card_log.h
MSGBUF = struct.pack("<4I", 0x063061, 0x20000, 0, 0)  # the kernel's message buffer, before it starts
KERNEL = 0xFFFFFE0007004000  # where the start of the kernelcache is in memory
WFI = bytes.fromhex("7f2003d5")
CAUSES = {0x00: "missing instruction", 0x07: "vector unit", 0x15: "system call", 0x18: "system register", 0x20: "code page fault",
          0x21: "code page fault", 0x24: "data page fault", 0x25: "data page fault", 0x3C: "break"}  # fmt: skip
# Our own code in the kernel: see the *_VA in inject_el1_shim.py and pi3_el1_shim.py
OURS = (
    (0xFFFFFE0008D80000, 0xFFFFFE0008D88000, "emulation: programs' missing instructions"),
    (0xFFFFFE0008D88000, 0xFFFFFE0008D8C000, "emulation: the kernel's atomics"),
    (0xFFFFFE0008D8C000, 0xFFFFFE0008D90000, "emulation: vector instructions and fast atomics"),
    (0xFFFFFE0009EC8000, 0xFFFFFE0009EC8400, "exception entry, from the kernel"),
    (0xFFFFFE0009EC8400, 0xFFFFFE0009EC8800, "exception entry, from programs"),
)
HEADER = struct.Struct("<32s4Q")
KINDS = {0x01: "WFI/WFE", 0x16: "HVC, other", 0x17: "SMC", 0x18: "page table base and other registers", 0x20: "code fault",
         0x24: "page table write", 0x32: "single step", 64: "interrupt controller", 65: "card read", 66: "card write",
         67: "atomic on a page table", 68: "TLB maintenance", 69: "interrupt",
         70: "card read, started", 71: "card read, looked after"}  # fmt: skip


def make(args: argparse.Namespace) -> None:
    import boot_vma2_pi3_qemu as boot
    import build_card_pi3 as card
    import build_sd_pi3 as sd

    suffix = "" if args.cpus == 1 else str(args.cpus)
    payload = args.folder / f"malum{suffix}.img"
    config = (args.folder / f"config{suffix}.txt").read_text()
    args.out.mkdir()
    data = payload.read_bytes()
    with tempfile.TemporaryDirectory() as td:
        work = Path(td)
        parts = sd.manifest_header([("kernel files", boot.PHYS_BASE, len(data), zlib.crc32(data))])
        (work / "sd_manifest.h").write_text(parts.replace(sd.PAYLOAD, payload.name) + "#define PI3_SD_SCREEN 1\n")
        flags = ["-DMALUM_PI3_SD", f"-I{work}", f"-DPI3_CPUS={args.cpus}", "-DPI3_STATS", "-DPI3_DISK_WRITE"]
        flags += [f"-DPI3_MSGBUF={message_buffer(data, boot):#x}ULL"]
        flags += ["-DPI3_DISK_CALLS", f"-DPI3_DISK_BYTES={args.disk_bytes}ULL", f"-DPI3_DISK_LBA={card.DISK_LBA}ULL"]
        flags += ["-DPI3_DISK_FAST=1"] if args.fast_disk else []
        flags += [f"-DPI3_DISK_TEST_US={args.test_disk}u"] if args.test_disk else []
        flags += [f"-DPI3_DISK_TEST_REFUSE={args.test_refuse}u"] if args.test_refuse else []
        boot.build_el2(work, "kernelp.img", (*flags, f"-DPI3_PROFILE={args.hz}u"))
        shutil.copyfile(work / "kernelp.img", args.out / "kernelp.img")
        shutil.copyfile(work / "el2_symbols.json", args.out / "el2_symbols.json")
    (args.out / "configp.txt").write_text(config.replace(f"kernel=kernel8{suffix}.img", "kernel=kernelp.img"))
    with open(args.out / "PROFILE.BIN", "wb") as f:
        f.write(MAGIC)
        f.truncate(args.megabytes << 20)
    (args.out / "LOG.TXT").write_bytes(LOG_MAGIC.ljust(args.log_megabytes << 20, b"\n"))


def message_buffer(payload: bytes, boot) -> int:
    """The address of the kernel's message buffer, in the boot files' payload."""
    start = boot.KC_PA - boot.PHYS_BASE
    at = payload.find(MSGBUF, start)
    if at < 0 or payload.find(MSGBUF, at + 1) >= 0:
        sys.exit("cannot tell where this kernel keeps its messages")
    return KERNEL + at - start


def kernel_symbols(path: Path) -> dict[int, str]:
    """All names in a kernelcache, which is a set of Mach-O files in one."""
    d, found = path.read_bytes(), {}

    def macho(at: int) -> None:
        commands, p = struct.unpack_from("<I", d, at + 16)[0], at + 32
        for _ in range(commands):
            kind, size = struct.unpack_from("<II", d, p)
            if kind & 0x7FFFFFFF == 0x35:  # LC_FILESET_ENTRY
                macho(struct.unpack_from("<Q", d, p + 16)[0])
            if kind == 2:  # LC_SYMTAB
                table, count, strings, _ = struct.unpack_from("<4I", d, p + 8)
                for i in range(count):
                    name, what, _, _, value = struct.unpack_from("<IBBHQ", d, table + 16 * i)
                    if value and what & 0xE == 0xE and name:
                        found.setdefault(
                            value, d[strings + name : d.index(b"\0", strings + name)].decode("utf8", "replace")
                        )
            p += size

    macho(0)
    return found


def samples(data: bytes) -> list[tuple]:
    """(time in ticks / 1024, CPU, exception level, late, address, last kind, process, ESR_EL1, ELR_EL1)"""
    _, _, written, _, _ = HEADER.unpack_from(data)
    at, out = (HEADER.size + 4 * 128 * 16 + 511) // 512 * 512, []
    for i in range(written):
        pc, ticks, last, name, cause, back = struct.unpack_from("<QIB3x16sQQ", data, at + 48 * i)
        el, address = pc >> 56 & 3, pc & 0x00FFFFFFFFFFFFFF
        if el:
            address |= 0xFF << 56
        out.append(
            (
                ticks,
                pc >> 59 & 3,
                el,
                pc >> 58 & 1,
                address,
                last,
                name.split(b"\0")[0].decode("ascii", "replace"),
                cause,
                back,
            )
        )
    return sorted(out)


def read(args: argparse.Namespace) -> None:
    data = args.file.read_bytes()
    magic, hz, written, dropped, _ = HEADER.unpack_from(data)
    if not magic.startswith(MAGIC) or not hz:
        sys.exit("nothing was recorded")
    rows = samples(data)
    start = rows[0][0]
    rows = [(s, *r[1:]) for r in rows if args.start <= (s := (r[0] - start) * 1024 / hz) <= args.end]
    names = kernel_symbols(args.kernel) if args.kernel else {}
    order = sorted(names)

    code = args.kernel.read_bytes() if args.kernel else b""

    def where(address: int) -> str:
        for low, high, name in OURS:
            if low <= address < high:
                return name
        i = bisect.bisect(order, address) - 1
        if i < 0 or address - order[i] > 0x2000:  # what is this far from a name has none itself
            return f"{address & ~0xFF:#x}"
        return names[order[i]] + (f" +{address - order[i] & ~0xFF:#x}" if address - order[i] >= 0x400 else "")

    def asleep(address: int) -> bool:
        """At a WFI, or just past one."""
        at = address - KERNEL
        return at >= 4 and any(code[a : a + 4] == WFI for a in (at, at - 4))

    print(f"{written} samples, {dropped} dropped; {len(rows)} from {rows[0][0]:.0f} to {rows[-1][0]:.0f} s")
    total, group, by_process, kernel, user, hidden = len(rows), *(collections.Counter() for _ in range(5))
    causes, traps = collections.Counter(), collections.Counter()
    for _, _, el, late, address, last, process, cause, back in rows:
        place = where(address) if el else ""
        idle = el and not late and asleep(address)
        kind = "idle" if idle else "EL2" if late else "kernel" if el else "programs"
        group[kind] += 1
        if not idle:
            by_process[process or "kernel"] += 1
        if late:
            hidden[KINDS.get(last, f"class {last:#x}")] += 1
        elif el:
            kernel[place] += not idle
            if any(low <= address < high for low, high, _ in OURS):  # elsewhere the cause may be an old one
                why = CAUSES.get(cause >> 26 & 63, f"class {cause >> 26 & 63:#x}")
                causes[f"{why}, from {'the kernel' if back >> 60 else 'programs'}"] += 1
                if cause >> 26 & 63 == 0:
                    traps["kernel" if back >> 60 else process, where(back) if back >> 60 else hex(back)] += 1
        else:
            user[(process, hex(address & ~0x3FFF))] += 1
    for title, counter, most in (("Time", group, 9), ("Busy, by program", by_process, 16), ("EL2, by its last job", hidden, 12),
                                 ("Exception entry and emulation, by cause", causes, 12),
        ("Missing instructions, by place", traps, 30),
        ("Kernel", kernel, 45), ("Programs, by 16 KiB page", user, 25)):  # fmt: skip
        print(f"\n{title}")
        for key, n in counter.most_common(most):
            print(f"  {100 * n / total:5.1f} %  {key if isinstance(key, str) else ' '.join(key)}")
    print("\nEL2, counted: times, milliseconds, microseconds each")
    for k in range(128):
        rowsk = [struct.unpack_from("<QQ", data, HEADER.size + (c * 128 + k) * 16) for c in range(4)]
        count, ticks = sum(r[0] for r in rowsk), sum(r[1] for r in rowsk)
        if count:
            print(
                f"  {count:>10} {ticks * 1000 / hz:>10.0f} {ticks * 1e6 / hz / count:>8.1f}  {KINDS.get(k, f'class {k:#x}')}"
            )


def show_log(args: argparse.Namespace) -> None:
    data = args.file.read_bytes()
    if not data.startswith(LOG_MAGIC):
        sys.exit("not a log of this kind")
    print(data[512:].rstrip(b"\n").decode("ascii", "replace"))  # the first block holds only the magic


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="what", required=True)
    m, r, t = sub.add_parser("make"), sub.add_parser("read"), sub.add_parser("log")
    t.add_argument("file", type=Path)
    m.add_argument("folder", type=Path)
    m.add_argument("out", type=Path)
    m.add_argument("--cpus", type=int, default=4, choices=(1, 4))
    m.add_argument("--hz", type=int, default=200)
    m.add_argument("--megabytes", type=int, default=64)
    m.add_argument("--log-megabytes", type=int, default=8)
    m.add_argument("--fast-disk", action="store_true", help="try DMA and 50 MHz for the card, see sd_disk.c")
    m.add_argument("--test-refuse", type=int, help="in QEMU: this many of the faster ways give wrong data")
    m.add_argument("--test-disk", type=int, help="in QEMU: every read takes this many microseconds, some fail")
    m.add_argument("--disk-bytes", type=int, default=12 << 30)
    r.add_argument("file", type=Path)
    r.add_argument("--kernel", type=Path)
    r.add_argument("--from", dest="start", type=float, default=0)
    r.add_argument("--to", dest="end", type=float, default=1e9)
    args = ap.parse_args()
    {"make": make, "read": read, "log": show_log}[args.what](args)


if __name__ == "__main__":
    main()
