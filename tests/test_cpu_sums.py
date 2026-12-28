"""Without a GPU, integral images (Metal Performance Shaders) and copies are made on the CPU; no frame counts as failed."""

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


class TestCpuSums(unittest.TestCase):
    def run_c(self, name):
        cc = shutil.which("clang")
        if not cc:
            raise unittest.SkipTest("no clang")
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / name
            subprocess.run([cc, "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                            "-I", ROOT / "malum-metal", ROOT / f"tests/{name}.c", "-o", exe], check=True)
            r = subprocess.run([exe], capture_output=True, text=True, timeout=60)
            self.assertEqual(r.returncode, 0, r.stdout[-1500:] + r.stderr[-3000:])

    def test_against_the_kernels(self):
        self.run_c("cpu_sums")

    def test_copies_of_rows(self):
        self.run_c("cpu_rows")

    def test_glass_and_shapes(self):
        self.run_c("cpu_glass")

    def test_waiting_for_no_jobs_succeeds(self):
        """0 from these means a job failed; WindowServer then draws the frame again, for ever."""
        source = (ROOT / "malum-metal/cpu/build_cpu_plugin.py").read_text()
        names = re.search(r"NOTHING_FAILED = \((.*?)\)", source).group(1)
        self.assertEqual({n.strip(' "') for n in names.split(",")}, {"_mfrp_finish", "_mfws_fold_finish"})


if __name__ == "__main__":
    unittest.main()
