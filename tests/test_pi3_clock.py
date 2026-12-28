"""The kernel's ticks a microsecond, as patched for a timer that is not a whole number of MHz."""

import platform
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path[:0] = [str(ROOT / "malum-xlate"), str(ROOT / "malum-xlate/pi3")]

import inject_el1_shim as inj  # noqa: E402
import pi3_el1_shim as shim  # noqa: E402

MAIN = """
#include <stdio.h>
#include <stdlib.h>
extern unsigned divisor(unsigned), before(unsigned);
int main(int argc, char **argv) {
    for (int i = 1; i < argc; ++i) printf("%u %u\\n", before((unsigned)atoi(argv[i])), divisor((unsigned)atoi(argv[i])));
}
"""


class TestClock(unittest.TestCase):
    @unittest.skipUnless(sys.platform == "darwin" and platform.machine() == "arm64", "runs the instructions")
    def test_a_second_has_no_more_than_a_million_microseconds(self):
        _, old, new = shim.USEC_DIVISOR
        body = "".join(
            f".globl _{name}\n.p2align 2\n_{name}:\nmov w8, w0\n" + "".join(f".long {w:#x}\n" for w in words) + "mov w0, w9\nret\n"
            for name, words in (("before", old), ("divisor", new)))
        rates = (19200000, 62500000, 24000000, 54000000, 1000000000, 1000000, 1000001)
        with tempfile.TemporaryDirectory() as tmp:
            asm, c, exe = Path(tmp) / "a.s", Path(tmp) / "m.c", Path(tmp) / "m"
            asm.write_text(body)
            c.write_text(MAIN)
            subprocess.run(["clang", asm, c, "-o", exe], check=True)
            lines = subprocess.run([exe, *map(str, rates)], capture_output=True, text=True, check=True).stdout.split("\n")
        for rate, line in zip(rates, lines):
            was, now = map(int, line.split())
            self.assertEqual(was, rate // 1000000)
            self.assertLess((rate - 1) // now, 1000000)
            self.assertEqual(now, was + (rate % 1000000 != 0))  # Apple's own rates keep their value
        self.assertGreater((62500000 - 1) // 62, 999999)  # the fault

    def test_only_the_known_code_is_changed(self):
        va, old, new = shim.USEC_DIVISOR
        kc = bytearray(inj.off(va) + 64)
        with self.assertRaises(RuntimeError):
            shim.ensure_usec_divisor(kc)
        struct.pack_into("<5I", kc, inj.off(va), *old)
        shim.ensure_usec_divisor(kc)
        self.assertEqual(struct.unpack_from("<5I", kc, inj.off(va)), new)
        with self.assertRaises(RuntimeError):
            shim.ensure_usec_divisor(kc)
        shim.ensure_usec_divisor(kc, allow_already_patched=True)


if __name__ == "__main__":
    unittest.main()
