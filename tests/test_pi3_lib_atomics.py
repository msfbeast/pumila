#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""lib_atomics: a detour must do what the instruction it stands for does, and the kernel must only replace that one."""
from __future__ import annotations

import platform
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
PI3 = HERE.parent / "malum-xlate" / "pi3"
sys.path.insert(0, str(PI3))
import lib_atomics as lib  # noqa: E402

REGS = [r for r in range(31) if r not in (18, 29, 30)]
APPLE = platform.machine() == "arm64" and sys.platform == "darwin"

HARNESS = r"""
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef void fn(uint64_t *);
extern fn *const table[][2];
extern const unsigned info[][5];
extern const int count;
static uint64_t seed = 88172645463325252ull;
static uint64_t rnd(void) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed; }

/* One word, four threads, each with its own way of changing it; nothing may get lost. */
static _Alignas(64) uint64_t shared[8];
static int job;
static void *fight(void *me) {
    const unsigned rn = info[job][0], rs = info[job][1], rt = info[job][4], size = info[job][3];
    const uint64_t one = 1ull << (16 * (uintptr_t)me % (8u << size));
    uint64_t reg[32];
    for (int n = 0; n < 20000; ++n) {
        if (info[job][2]) { /* CAS: a counter */
            const uint64_t mask = size == 3 ? ~0ull : (1ull << (8u << size)) - 1;
            uint64_t was;
            do {
                uint64_t now = 0;
                memcpy(&now, shared, 1u << size);
                reg[rs] = was = now & mask;
                reg[rt] = now + 1;
                reg[rn] = (uint64_t)shared;
                table[job][1](reg);
            } while ((reg[rs] & mask) != was);
        } else {
            reg[rs] = one;
            reg[rn] = (uint64_t)shared;
            table[job][1](reg);
        }
    }
    return 0;
}

int main(void) {
    for (int i = 0; i < count; ++i) {
        const unsigned rn = info[i][0], rs = info[i][1], cas = info[i][2], size = info[i][3];
        for (int n = 0; n < 2000; ++n) {
            static _Alignas(64) uint64_t mem[8], start[8], after[2][8]; /* one place for both: an address can be data */
            uint64_t reg[2][64];
            for (int k = 0; k < 8; ++k) start[k] = rnd();
            for (int k = 0; k < 64; ++k) reg[0][k] = reg[1][k] = rnd();
            /* every fourth address is not aligned, but stays inside 16 bytes as the hardware wants */
            const unsigned off = 16 + (n % 4 == 3 && size ? 1 + rnd() % (16 - (1u << size)) : (rnd() % 2) * 8);
            if (cas && (n & 1) && rs != 31 && rs != rn) {
                uint64_t v = rnd(); /* what is above the size must not matter */
                memcpy(&v, (char *)start + off, 1u << size);
                if (n % 8 == 5) v ^= 1ull << rnd() % (8u << size); /* one bit differs */
                reg[0][rs] = reg[1][rs] = v;
            }
            for (int s = 0; s < 2; ++s) {
                memcpy(mem, start, sizeof mem);
                reg[s][rn] = (uint64_t)mem + off;
                table[i][s](reg[s]);
                memcpy(after[s], mem, sizeof mem);
            }
            if (memcmp(after[0], after[1], sizeof mem) || memcmp(reg[0], reg[1], sizeof reg[0])) {
                printf("instruction %d differs, try %d offset %u\n", i, n, off);
                return 1;
            }
        }
    }
    for (job = 0; job < count; ++job) {
        const unsigned rn = info[job][0], rs = info[job][1], rt = info[job][4], size = info[job][3];
        extern const unsigned char is_add[];
        if (size < 2 || rs == 31 || rs == rn || rt == rn || rs == rt || !(info[job][2] ? rt != 31 : is_add[job])) continue;
        pthread_t t[4];
        shared[0] = 0;
        for (uintptr_t k = 0; k < 4; ++k) pthread_create(&t[k], 0, fight, (void *)k);
        for (int k = 0; k < 4; ++k) pthread_join(t[k], 0);
        uint64_t want = 0;
        for (unsigned k = 0; k < 4; ++k) want += 20000ull * (info[job][2] ? 1 : 1ull << (16 * k % (8u << size)));
        if (size == 2) want = (uint32_t)want;
        if (shared[0] != want) { printf("instruction %d loses updates: %llx, not %llx\n", job, shared[0], want); return 2; }
    }
    return 0;
}
"""


def function(name: str, words: tuple[int, ...]) -> str:
    """Loads X0-X28 from the array at X0, runs WORDS, and stores them back, with NZCV and the 128 bytes below SP."""
    others = [r for r in REGS if r != 0]
    out = [f".globl _{name}", ".p2align 4", f"_{name}:", "sub sp, sp, #128"]
    out += [f"stp x{r}, x{r + 1}, [sp, #{(r - 19) * 8}]" for r in range(19, 29, 2)]
    out += ["stp x29, x30, [sp, #80]", "str x0, [sp, #96]"]
    for k in range(0, 16, 2):  # the red zone
        out += [f"ldp x1, x2, [x0, #{256 + 8 * k}]", f"stp x1, x2, [sp, #{8 * k - 128}]"]
    out += [f"ldr x{r}, [x0, #{r * 8}]" for r in others] + ["ldr x0, [x0]", "cmp sp, #0"]
    out += [f".long {w:#x}" for w in words]
    out += ["str x0, [sp, #104]", "ldr x0, [sp, #96]"]
    out += [f"str x{r}, [x0, #{r * 8}]" for r in others]
    out += ["mrs x1, nzcv", "str x1, [x0, #248]", "ldr x1, [sp, #104]", "str x1, [x0]"]
    for k in range(0, 16, 2):
        out += [f"ldp x1, x2, [sp, #{8 * k - 128}]", f"stp x1, x2, [x0, #{256 + 8 * k}]"]
    out += [f"ldp x{r}, x{r + 1}, [sp, #{(r - 19) * 8}]" for r in range(19, 29, 2)]
    out += ["ldp x29, x30, [sp, #80]", "add sp, sp, #128", "ret"]
    return "\n".join(out)


def cases() -> list[int]:
    """Every supported operation, size and ordering, with registers that meet the scratch ones or each other."""
    found = []
    sets = [(8, 0, 9), (9, 10, 11), (31, 1, 2), (3, 31, 4), (13, 13, 14), (5, 6, 5), (12, 15, 12), (0, 9, 10), (20, 21, 22)]
    for size in range(4):
        for order in range(4):
            for rs, rt, rn in sets:
                for op in (0, 1, 2, 3, 8):
                    found.append(size << 30 | 0x38200000 | order << 22 | rs << 16 | op << 12 | rn << 5 | rt)
                found.append(size << 30 | 0x08A07C00 | (order & 1) << 22 | (order >> 1) << 15 | rs << 16 | rn << 5 | rt)
    return sorted(set(found))


def words_of(w: int) -> tuple[int, ...]:
    length = len(lib.detour(w, 0, 0))
    return struct.unpack(f"<{length // 4}I", lib.detour(w, 0, length))


class Detours(unittest.TestCase):
    def test_kinds(self) -> None:
        self.assertTrue(all(map(lib.is_supported, cases())))
        for w in (0xF82003E0, 0xF8204020, 0x08207C00, 0xC85F7C20, 0xD503201F, 0):  # [sp], LDSMAX, CASP, LDXR, NOP
            self.assertFalse(lib.is_supported(w), hex(w))

    def test_alignment_check(self) -> None:
        """An Apple CPU allows what faults on a Cortex-A53, so look: and t0, rn, #mask; cbnz t0; ...; the original."""
        for w in cases():
            words = words_of(w)
            if w >> 30:
                self.assertEqual(words[2] & ~31, 0x92400000 | (w >> 30) - 1 << 10 | w & 31 << 5)
                self.assertEqual(words[3] & 0xFF00001F, 0xB5000000 | words[2] & 31)
                self.assertEqual(3 + (words[3] >> 5 & 0x7FFFF) + 2, words.index(w))

    @unittest.skipUnless(APPLE, "needs an Apple CPU")
    def test_same_result(self) -> None:
        words = cases()
        asm, rows, info = [".text"], [], []
        for i, w in enumerate(words):
            asm += [function(f"o{i}", (w,)), function(f"v{i}", words_of(w))]
            rows.append(f"{{o{i}, v{i}}}")
            info.append(f"{{{w >> 5 & 31}, {w >> 16 & 31}, {int(lib.is_cas(w))}, {w >> 30}, {w & 31}}}")
        adds = ", ".join(str(int(not lib.is_cas(w) and w >> 12 & 15 == 0)) for w in words)
        decl = "".join(f"extern fn o{i}, v{i};\n" for i in range(len(words)))
        tail = (f"fn *const table[][2] = {{{', '.join(rows)}}};\nconst unsigned info[][5] = {{{', '.join(info)}}};\n"
                f"const int count = {len(words)};\nconst unsigned char is_add[] = {{{adds}}};\n")
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            (d / "a.s").write_text("\n".join(asm) + "\n")
            (d / "t.c").write_text(HARNESS + decl + tail)
            subprocess.run(["cc", "-O1", "-Wall", "-Werror", "-o", d / "t", d / "t.c", d / "a.s"], check=True)
            r = subprocess.run([d / "t"], capture_output=True, text=True, timeout=120)
            self.assertEqual(r.returncode, 0, f"{r.stdout}{r.stderr}")


KERNEL = r"""
#define LIB_ATOMICS_TEST
#include "../malum-xlate/pi3/lib_atomics.c"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(int argc, char **argv) {
    FILE *f = fopen(argv[1], "rb");
    static _Alignas(16384) uint8_t page[16384], hole[16384], before[16384];
    LibAtomics *t = calloc(1, 1 << 20);
    const uint64_t slide = 0x1a9e8000;
    memset(t, 0xee, 1 << 20); /* what follows the table is not part of it */
    if (argc != 2 || !f || !fread(t, 1, 1 << 20, f)) return 2;
    const uint32_t site = t->anchor[0].site, in = site & 0x3fff, *w = t->anchor[0].words;
    const uint64_t pc = t->base + slide + site, kva = (uint64_t)page + in;
    memcpy(page + in - 16, w, 32);
    memcpy(before, page, sizeof page);

    CHECK(!pi3_lib_atomics(t, pc + 4, kva + 4, w[5]) && t->slide == 1);   /* not a place we know */
    CHECK(!pi3_lib_atomics(t, pc + 0x1000, kva, w[4]) && t->slide == 1);  /* cannot be a move by whole pages */
    page[in - 8] ^= 1;
    CHECK(!pi3_lib_atomics(t, pc, kva, w[4]) && t->slide == 1);           /* the same place in other code */
    page[in - 8] ^= 1;
    CHECK(!pi3_lib_atomics(t, pc, kva, 0) || t->slide == slide);

    t->slide = 1;
    CHECK(pi3_lib_atomics(t, pc, kva, w[4]) && t->slide == slide);
    const uint32_t now = *(uint32_t *)kva;
    CHECK(now >> 26 == 5);
    const uint64_t to = pc + (((int64_t)(int32_t)(now << 6)) >> 4);
    CHECK(to >= t->base + slide + t->hole && to < t->base + slide + t->hole + t->hole_bytes);
    *(uint32_t *)kva = w[4];
    CHECK(!memcmp(page, before, sizeof page));                            /* and nothing else changed */

    *(uint32_t *)kva = 0x12345678; /* another CPU was faster, or the page is a different one now */
    CHECK(pi3_lib_atomics(t, pc, kva, w[4]) && *(uint32_t *)kva == 0x12345678);
    CHECK(!pi3_lib_atomics(t, pc + 8, kva + 8, w[6]) && !pi3_lib_atomics(t, pc - (1ull << 32), kva, w[4]));

    /* the branch leads to an empty page: it gets that page's detours, and no more. The last page is not full. */
    CHECK(t->hole_bytes % 16384 && t->hole_bytes > 16384);
    for (int last = 0; last < 2; ++last) {
        const uint64_t at = last ? t->base + slide + t->hole + t->hole_bytes - 4 : to;
        const uint64_t o = (at & ~0x3fffull) - t->base - slide - t->hole;
        memset(hole, 0, sizeof hole);
        CHECK(pi3_lib_atomics(t, at, (uint64_t)hole + (at & 0x3fff), 0));
        const uint32_t some = t->hole_bytes - o < 16384 ? (uint32_t)(t->hole_bytes - o) : 16384;
        CHECK(!memcmp(hole, (uint8_t *)t + t->code + o, some));
        for (uint32_t i = some; i < 16384; ++i) CHECK(!hole[i]);
    }
    CHECK(!pi3_lib_atomics(t, t->base + slide + t->hole + t->hole_bytes, (uint64_t)hole, 0));
    CHECK(!pi3_lib_atomics(t, t->base + slide + t->hole - 4, (uint64_t)hole, 0));
    t->magic = 0;
    CHECK(!pi3_lib_atomics(t, pc, kva, w[4]));
    return 0;
}
"""


class Kernel(unittest.TestCase):
    def test_table(self) -> None:
        words = cases()
        rows = [(lib.BASE + 0x1000 + 0x144C * i, w) for i, w in enumerate(words)]
        blob = lib.table(rows, {va: tuple(range(7, 15)) for va, _ in rows[:lib.ANCHORS]})
        magic, base, slide, hole, used, slots, _, code, _ = lib.HEADER.unpack_from(blob)
        self.assertEqual((magic, base, slide, hole + base, code + used), (lib.MAGIC, lib.BASE, 1, lib.HOLE[0], len(blob)))
        first = lib.HEADER.size + lib.ANCHORS * lib.ANCHOR.size
        entries = dict(struct.unpack_from("<II", blob, first + 8 * i) for i in range(slots))
        del entries[0xFFFFFFFF]
        self.assertEqual(sorted(entries), [va - base for va, _ in rows])
        for va, w in rows:  # each detour comes back to the instruction after its own
            at = entries[va - base] + base
            text = lib.detour(w, at, va + 4)
            self.assertEqual(blob[code + at - lib.HOLE[0]:][:len(text)], text)
            last = struct.unpack_from("<I", text, len(text) - 4)[0]
            self.assertEqual(last >> 26, 5)
            self.assertEqual(at + len(text) - 4 + ((last & 0x3FFFFFF ^ 0x2000000) - 0x2000000) * 4, va + 4)
        with self.assertRaises(ValueError):
            lib.branch(lib.BASE - 0x4000000, lib.HOLE[0])

    @unittest.skipUnless(APPLE, "the code has AArch64 instructions")
    def test_replace(self) -> None:
        rows = [(lib.BASE + 0x1A3FE4 + 0x144C * i, w) for i, w in enumerate(cases())]
        around = {va: (1, 2, 3, 4, w, 6, 7, 8) for va, w in rows[:lib.ANCHORS]}
        with tempfile.TemporaryDirectory(dir=HERE) as tmp:
            d = Path(tmp)
            (d / "table").write_bytes(lib.table(rows, around))
            (d / "t.c").write_text(KERNEL.replace('"../malum', '"../../malum'))
            subprocess.run(["cc", "-O1", "-Wall", "-Wextra", "-Werror", "-o", d / "t", d / "t.c"], check=True)
            r = subprocess.run([d / "t", d / "table"], capture_output=True, text=True, timeout=30)
            self.assertEqual(r.returncode, 0, f"{r.stdout}{r.stderr}")


if __name__ == "__main__":
    unittest.main()
