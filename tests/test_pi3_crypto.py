"""The Pi 3 port's cryptography instruction emulation against the host's real instructions (test_pi3_crypto.c)."""
from pathlib import Path
import platform
import shutil
import subprocess
import tempfile
import unittest

XLATE = Path(__file__).resolve().parents[1] / "malum-xlate"
SOURCE = Path(__file__).with_suffix(".c")


@unittest.skipUnless(shutil.which("cc"), "no host C compiler")
class TestPi3Crypto(unittest.TestCase):
    def test_against_real_instructions(self):
        sources = [str(SOURCE), str(XLATE / "pi3/crypto_core.c")]
        if platform.machine() in ("arm64", "aarch64"):
            sources.append(str(XLATE / "pi3/crypto_vregs.S"))
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "test_pi3_crypto"
            subprocess.run(
                ["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O2", "-I", str(XLATE), *sources, "-o", str(exe)],
                check=True,
            )
            out = subprocess.run([str(exe)], capture_output=True, text=True)
        self.assertEqual(out.returncode, 0, out.stderr + out.stdout)
        lines = out.stdout.splitlines()
        self.assertEqual(lines[-1], "PASS")
        self.assertEqual(sum(line.endswith(": ok") for line in lines) >= 18, True, out.stdout)


if __name__ == "__main__":
    unittest.main()
