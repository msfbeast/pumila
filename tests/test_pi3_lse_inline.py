#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""lse_inline.py: every replacement must do what the original instruction does. Runs both on this Mac's CPU."""
from __future__ import annotations

import platform
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "malum-xlate" / "pi3"))
import lse_inline  # noqa: E402

REGS = [r for r in range(31) if r not in (18, 29, 30)]

HARNESS = r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef void fn(uint64_t *);
extern fn *const table[][2];
extern const unsigned info[][4];
extern const int count;
static uint64_t seed = 88172645463325252ull;
static uint64_t rnd(void) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed; }
int main(void) {
    for (int i = 0; i < count; ++i) for (int n = 0; n < 4000; ++n) {
        const unsigned rn = info[i][0], rs = info[i][1], cas = info[i][2], size = info[i][3];
        static _Alignas(64) uint64_t mem[2][8];
        uint64_t reg[2][32];
        for (int k = 0; k < 8; ++k) mem[0][k] = mem[1][k] = rnd();
        for (int k = 0; k < 32; ++k) reg[0][k] = reg[1][k] = rnd();
        /* every fourth address is not aligned, but stays inside 16 bytes as the hardware wants */
        const unsigned off = 16 + (n % 4 == 3 && size ? 1 + rnd() % (16 - (1u << size)) : (rnd() % 2) * 8);
        if (cas && (n & 1) && rs != 31 && rs != rn) {
            uint64_t v = 0;
            memcpy(&v, (char *)mem[0] + off, 1u << size);
            if (size == 2) v |= rnd() << 32; /* the upper half must not matter */
            reg[0][rs] = reg[1][rs] = v;
        }
        for (int s = 0; s < 2; ++s) { reg[s][rn] = (uint64_t)mem[s] + off; table[i][s](reg[s]); }
        for (int s = 0; s < 2; ++s) if (reg[s][rn] == (uint64_t)mem[s] + off) reg[s][rn] = 0;
        if (memcmp(mem[0], mem[1], sizeof mem[0]) || memcmp(reg[0], reg[1], sizeof reg[0])) {
            printf("site %d differs, try %d offset %u\n", i, n, off);
            return 1;
        }
    }
    return 0;
}
"""


def function(name: str, body: list[str]) -> str:
    pairs = [REGS[i:i + 2] for i in range(0, len(REGS), 2)]
    others = [r for p in pairs for r in p if r != 0]
    out = [f".globl _{name}", ".p2align 4", f"_{name}:", "sub sp, sp, #128"]
    out += [f"stp x{r}, x{r + 1}, [sp, #{(r - 19) * 8}]" for r in range(19, 29, 2)]
    out += ["stp x29, x30, [sp, #80]", "str x0, [sp, #96]"]
    out += [f"ldr x{r}, [x0, #{r * 8}]" for r in others] + ["ldr x0, [x0]", "cmp sp, #0"]
    out += body
    out += ["str x0, [sp, #104]", "ldr x0, [sp, #96]"]
    out += [f"str x{r}, [x0, #{r * 8}]" for r in others]
    out += ["mrs x1, nzcv", "str x1, [x0, #248]", "ldr x1, [sp, #104]", "str x1, [x0]"]
    out += [f"ldp x{r}, x{r + 1}, [sp, #{(r - 19) * 8}]" for r in range(19, 29, 2)]
    out += ["ldp x29, x30, [sp, #80]", "add sp, sp, #128", "ret"]
    return "\n".join(out)


class LseInline(unittest.TestCase):
    def test_sites(self) -> None:
        vas = [va for va, _ in lse_inline.SITES]
        self.assertEqual(vas, sorted(set(vas)))
        for va, w in lse_inline.SITES:
            self.assertTrue(lse_inline.is_supported(w), f"{va:#x}: {w:#010x}")

    def test_alignment_check(self) -> None:
        """An Apple CPU allows what faults on a Cortex-A53, so look for the check: and t0, rn, #mask; cbnz t0."""
        for _, w in lse_inline.SITES:
            size, rn = w >> 30, (w >> 5) & 31
            code = lse_inline.veneer(w, 0, 4 * lse_inline.VENEER_WORDS)
            check, skip = (int.from_bytes(code[k:k + 4], "little") for k in (8, 12))
            if size:
                self.assertEqual(check & ~31, 0x92400000 | (size - 1) << 10 | rn << 5)
                self.assertEqual(skip & 0xFF00001F, 0x35000000 | (check & 31))
                self.assertEqual((skip >> 5) & 0x7FFFF, lse_inline.ORIGINAL_WORD - 2 - 3)

    @unittest.skipUnless(platform.machine() == "arm64" and sys.platform == "darwin", "needs an Apple CPU")
    def test_same_result(self) -> None:
        words = sorted({w for _, w in lse_inline.SITES})
        asm, rows, info = [".text"], [], []
        for i, w in enumerate(words):
            code = lse_inline.veneer(w, 0, 4 * lse_inline.VENEER_WORDS)
            body = [f".long {int.from_bytes(code[k:k + 4], 'little'):#x}" for k in range(0, len(code), 4)]
            asm += [function(f"o{i}", [f".long {w:#x}"]), function(f"v{i}", body)]
            rows.append(f"{{o{i}, v{i}}}")
            info.append(f"{{{(w >> 5) & 31}, {(w >> 16) & 31}, {int((w & 0x3FA07C00) == 0x08A07C00)}, {w >> 30}}}")
        decl = "".join(f"extern fn o{i}, v{i};\n" for i in range(len(words)))
        tail = (f"fn *const table[][2] = {{{', '.join(rows)}}};\nconst unsigned info[][4] = {{{', '.join(info)}}};\n"
                f"const int count = {len(words)};\n")
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            (d / "a.s").write_text("\n".join(asm) + "\n")
            (d / "t.c").write_text(HARNESS + decl + tail)
            subprocess.run(["cc", "-O1", "-Wall", "-Werror", "-o", d / "t", d / "t.c", d / "a.s"], check=True)
            r = subprocess.run([d / "t"], capture_output=True, text=True, timeout=60)
            self.assertEqual(r.returncode, 0, f"{r.stdout}{r.stderr}")


if __name__ == "__main__":
    unittest.main()
