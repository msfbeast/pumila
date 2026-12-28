#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the shared libraries' busiest atomic instructions without a trap (--library-atomics).

The Cortex-A53 has no LSE atomics, so each one that a program runs costs an exception and lse_fast.S. This writes a table
of such instructions in the dyld shared cache, each with a detour: an exclusive load and store that does the same. The
table is loaded next to the kernel (PI3_LIB_ATOMICS_PA). When one of them traps, lib_atomics.c puts a branch to its
detour in its place, in memory only. The detours go to a part of the cache's code that Apple left empty, close enough
for a branch, so every process has them at the same place.

  lib_atomics.py CACHE_FOLDER OUT    for macOS 27.2.1 (26B131), dyld_shared_cache_arm64e"""

from __future__ import annotations

import bisect
import struct
import sys
from pathlib import Path

MAGIC = 0x3141_4C4D_554C_414D  # "MALUMLA1"
UNKNOWN = 1
PART = "dyld_shared_cache_arm64e.01"
BASE = 0x180400000  # the first address of that part
HOLE = (0x187FD4000, 0x188000000)  # zeros after its last library, up to a 32 MiB boundary
# Taken whole, in this order, after the instructions that profiles found (lib_atomics.txt)
LIBRARIES = ("libsystem_malloc.dylib", "libsystem_platform.dylib", "libsystem_blocks.dylib", "libsystem_pthread.dylib",
             "libobjc.A.dylib", "CoreFoundation", "libdispatch.dylib", "libswiftCore.dylib")  # fmt: skip
SLOTS = 8192
ANCHORS = 4
HEADER = struct.Struct("<QQQ6I")
ANCHOR = struct.Struct("<9I")
RED_ZONE = 128


def is_cas(w: int) -> bool:
    return w & 0x3FA07C00 == 0x08A07C00


def is_supported(w: int) -> bool:
    if w >> 5 & 31 == 31:  # relative to the stack pointer, which a detour moves
        return False
    return is_cas(w) or (w & 0x3F200C00 == 0x38200000 and w >> 12 & 15 in (0, 1, 2, 3, 8))  # LDADD, CLR, EOR, SET, SWP


def branch(src: int, dst: int) -> int:
    if not -(1 << 27) <= dst - src < 1 << 27:
        raise ValueError(f"{src:#x} is too far from {dst:#x}")
    return 0x14000000 | (dst - src) >> 2 & 0x3FFFFFF


def detour(w: int, va: int, back: int) -> bytes:
    """What stands at VA in place of W. It keeps every register but the result, the flags, and the 128 bytes below the
    stack pointer, which belong to the code around it."""
    size, rs, rn, rt = w >> 30, w >> 16 & 31, w >> 5 & 31, w & 31
    sf = 0x80000000 if size == 3 else 0
    t0, t1, t2 = [r for r in range(9, 16) if r not in (rs, rn, rt)][:3]
    frame = (RED_ZONE + 32) // 8
    save = [0xA98003E0 | (-frame & 0x7F) << 15 | t1 << 10 | t0, 0xF9000BE0 | t2]  # stp t0, t1, [sp, #-160]!; str t2, [sp, #16]
    restore = [0xF9400BE0 | t2, 0xA8C003E0 | frame << 15 | t1 << 10 | t0]
    code, slow, differs = list(save), [], []
    if size:
        code.append(0x92400000 | (size - 1) << 10 | rn << 5 | t0)  # and t0, rn, #(bytes - 1)
        slow.append((len(code), t0))
        code.append(0)
    again = len(code)
    code.append(size << 30 | 0x085FFC00 | rn << 5 | t0)  # ldaxr t0, [rn]
    if is_cas(w):
        code.append(sf | 0x4A000000 | rs << 16 | t0 << 5 | t1)  # eor t1, t0, rs
        if size < 2:
            code.append(0x12000000 | (8 * (size + 1) - 1) << 10 | t1 << 5 | t1)  # and t1, t1, #0xff or #0xffff
        differs.append((len(code), t1))
        code.append(0)
        new, old = rt, rs
    else:
        op = w >> 12 & 15
        new, old = (rs if op == 8 else t1), rt
        if op != 8:
            base = {0: 0x0B000000, 1: 0x0A200000, 2: 0x4A000000, 3: 0x2A000000}[op]
            code.append(sf | base | rs << 16 | t0 << 5 | t1)
    code.append(size << 30 | 0x0800FC00 | t2 << 16 | rn << 5 | new)  # stlxr t2, new, [rn]
    code.append(0x35000000 | (again - len(code) & 0x7FFFF) << 5 | t2)  # cbnz t2, again
    for at, reg in differs:
        code[at] = sf | 0x35000000 | (len(code) - at) << 5 | reg
    if old != 31:
        code.append(sf | 0x2A0003E0 | t0 << 16 | old)  # mov old, t0
    code += restore
    code.append(branch(va + 4 * len(code), back))
    if slow:  # not aligned: the original instruction traps, as it always did
        for at, reg in slow:
            code[at] = sf_x(reg) | (len(code) - at) << 5
        code += [*restore, w]
        code.append(branch(va + 4 * len(code), back))
    return struct.pack(f"<{len(code)}I", *code)


def sf_x(reg: int) -> int:
    return 0xB5000000 | reg  # cbnz xreg


def slot(offset: int) -> int:
    """lib_atomics.c has the same."""
    return (offset >> 2) * 0x9E3779B1 >> 19 & SLOTS - 1


def table(chosen: list[tuple[int, int]], around: dict[int, tuple[int, ...]]) -> bytes:
    """CHOSEN: (address, instruction), the most important first. AROUND: the eight words from 16 bytes before, for the
    first few: lib_atomics.c recognises them, to learn how far this boot has moved the cache."""
    slots, code, at = [(0xFFFFFFFF, 0)] * SLOTS, b"", HOLE[0]
    for va, w in chosen:
        text = detour(w, at, va + 4)
        if at + len(text) > HOLE[1]:
            break
        i = slot(va - BASE)
        while slots[i][0] != 0xFFFFFFFF:
            i = i + 1 & SLOTS - 1
        slots[i] = va - BASE, at - BASE
        code, at = code + text, at + len(text)
    head = HEADER.pack(MAGIC, BASE, UNKNOWN, HOLE[0] - BASE, len(code), SLOTS, ANCHORS,
                       HEADER.size + ANCHORS * ANCHOR.size + 8 * SLOTS, 0)  # fmt: skip
    anchors = b"".join(ANCHOR.pack(va - BASE, *around[va]) for va, _ in chosen[:ANCHORS])
    return head + anchors + b"".join(struct.pack("<II", *s) for s in slots) + code


def build(cache: Path, found: Path) -> tuple[bytes, int, int]:
    main, part = (cache / "dyld_shared_cache_arm64e").read_bytes(), (cache / PART).read_bytes()
    va, size, offset = struct.unpack_from("<QQQ", part, struct.unpack_from("<I", part, 16)[0])
    if va != BASE or any(part[offset + HOLE[0] - va : offset + HOLE[1] - va]) or va + size < HOLE[1]:
        raise SystemExit("this is not the shared cache of macOS 27.2.1 (26B131)")
    text = memoryview(part)[offset : offset + size].cast("I")

    first, count = struct.unpack_from("<II", main, 0x1C0)
    images = []
    for i in range(count):
        address, _, _, name, _ = struct.unpack_from("<QQQII", main, first + 32 * i)
        images.append((address, main[name : main.index(b"\0", name)].decode().split("/")[-1]))
    images.sort()
    starts = [a for a, _ in images]

    wanted = [int(line, 16) for line in found.read_text().split()]
    for library in LIBRARIES:
        i = next(i for i, (_, name) in enumerate(images) if name == library)
        end = images[bisect.bisect(starts, starts[i])][0]
        wanted += range(images[i][0], end, 4)
    chosen = {}
    for address in wanted:
        w = text[(address - va) // 4]
        if address not in chosen and is_supported(w):
            chosen[address] = w
    rows = list(chosen.items())
    around = {a: tuple(text[(a - va) // 4 - 4 : (a - va) // 4 + 4]) for a, _ in rows[:ANCHORS]}
    blob = table(rows, around)
    used = sum(1 for i in range(SLOTS) if struct.unpack_from("<I", blob, HEADER.size + ANCHORS * ANCHOR.size + 8 * i)[0] != 0xFFFFFFFF)
    return blob, used, len(rows)


def main() -> None:
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    blob, used, wanted = build(Path(sys.argv[1]), Path(__file__).with_suffix(".txt"))
    Path(sys.argv[2]).write_bytes(blob)
    print(f"[PI3-LIBS] {used} of {wanted} instructions, {len(blob)} bytes -> {sys.argv[2]}")


if __name__ == "__main__":
    main()
