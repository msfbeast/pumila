"""The Raspberry Pi 3's USB host finds a mouse and reads it, straight or through a hub that translates speeds."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent


class TestDwc2Host(unittest.TestCase):
    def test_simulated_controller(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "dwc2_host"
            subprocess.run([cxx, "-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                            "-Wno-missing-field-initializers", "-fsanitize=address,undefined",
                            "-I", TESTS.parent / "malum-kext", TESTS / "dwc2_host_driver.cpp", "-o", exe], check=True)
            r = subprocess.run([exe], capture_output=True, text=True, timeout=60)
            self.assertEqual(r.returncode, 0, r.stdout[-1500:] + r.stderr[-3000:])


if __name__ == "__main__":
    unittest.main()
