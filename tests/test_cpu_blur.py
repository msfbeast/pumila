"""Without a GPU, QuartzCore's blur steps run on the CPU and give what the GPU's shader gives."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent


class TestCpuBlur(unittest.TestCase):
    def test_against_the_shader(self):
        cc = shutil.which("clang")
        if not cc:
            raise unittest.SkipTest("no clang")
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "cpu_blur"
            subprocess.run([cc, "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                            "-I", TESTS.parent / "malum-metal", TESTS / "cpu_blur.c", "-o", exe], check=True)
            r = subprocess.run([exe], capture_output=True, text=True, timeout=60)
            self.assertEqual(r.returncode, 0, r.stdout[-1500:] + r.stderr[-3000:])


if __name__ == "__main__":
    unittest.main()
