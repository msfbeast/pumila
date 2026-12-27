"""The Pi 3 port's DotProd, RDM and FP16 instruction emulation against the host's real instructions (test_pi3_simd.c)."""
from pathlib import Path
import platform
import subprocess
import sys
import tempfile
import unittest

XLATE = Path(__file__).resolve().parents[1] / "malum-xlate"
SOURCE = Path(__file__).with_suffix(".c")


@unittest.skipUnless(sys.platform == "darwin" and platform.machine() == "arm64", "needs Apple silicon")
class TestPi3Simd(unittest.TestCase):
    def test_against_real_instructions(self):
        flags = ["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O2", "-I", str(XLATE)]
        with tempfile.TemporaryDirectory() as td:
            obj, exe = Path(td) / "simd_ext.o", Path(td) / "test_pi3_simd"
            subprocess.run([*flags, "-mgeneral-regs-only", "-DMALUM_FP_AT_EL0", "-c",
                            str(XLATE / "pi3/simd_ext.c"), "-o", str(obj)], check=True)
            subprocess.run([*flags, str(SOURCE), str(obj), "-o", str(exe)], check=True)
            out = subprocess.run([str(exe), "4096"], capture_output=True, text=True)
        self.assertEqual(out.returncode, 0, out.stderr + out.stdout)
        lines = out.stdout.splitlines()
        self.assertEqual(lines[-1], "PASS")
        self.assertEqual(sum(": ok (" in line for line in lines), 19, out.stdout)


if __name__ == "__main__":
    unittest.main()
