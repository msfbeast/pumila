"""The limits EL2 puts on macOS's requests for blocks of the SD card (malum-xlate/pi3/sd_disk.c)."""
import platform
from pathlib import Path
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parent


@unittest.skipUnless(platform.machine() == "arm64", "the code has AArch64 instructions")
class TestPi3Disk(unittest.TestCase):
    def test_limits(self):
        for name, flags in (("read-only", ["-DWRITABLE=0u"]), ("writable", ["-DWRITABLE=1u", "-DPI3_DISK_WRITE", "-DPI3_DISK_FAST=1"])):
            with self.subTest(name), tempfile.TemporaryDirectory() as td:
                exe = Path(td) / "t"
                subprocess.run(["clang", "-O1", "-Wall", "-Wextra", "-Wno-unused-function", "-Wno-format", "-DPI3_DISK_BYTES=0x700000000ULL",
                                "-DPI3_DISK_LBA=8192ULL", *flags, "-o", exe, HERE / "test_pi3_disk.c"], check=True)
                done = subprocess.run([exe], capture_output=True, text=True, timeout=30)
                self.assertEqual((done.returncode, done.stdout), (0, "ok\n"))
                for kind in ("good", "start"):
                    self.assertLess(subprocess.run([exe, kind], capture_output=True, timeout=30).returncode, 0, "a good request must reach the card")


if __name__ == "__main__":
    unittest.main()
