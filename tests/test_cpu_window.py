"""Without a GPU, a window is drawn with its border and shadow, and a moving pointer leaves nothing behind."""

import platform
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent
METAL = TESTS.parent / "malum-metal"


@unittest.skipUnless(platform.machine().lower() in ("arm64", "aarch64"), "NEON requires ARM64 (arm64-window CI job)")
class TestCpuWindow(unittest.TestCase):
    def test_window_and_pointer(self):
        cc = shutil.which("clang")
        if not cc:
            raise unittest.SkipTest("no clang")
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "cpu_window"
            subprocess.run([cc, "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                            "-Wno-unused-function", "-Wno-sign-compare", "-fno-sanitize-recover=undefined",
                            "-I", METAL, "-I", METAL / "compositor", "-I", METAL / "plugin", TESTS / "cpu_window.c", "-o", exe, "-lm"], check=True)
            r = subprocess.run([exe], capture_output=True, text=True, timeout=60)
            self.assertEqual(r.returncode, 0, r.stdout[-1500:] + r.stderr[-3000:])


if __name__ == "__main__":
    unittest.main()
