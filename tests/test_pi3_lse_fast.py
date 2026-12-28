#!/usr/bin/env python3
"""malum-xlate/pi3/lse_fast.S: programs' atomics in the EL0 vector, on an emulated Cortex-A53 against a C model."""
from __future__ import annotations

import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent
XLATE = TESTS.parent / "malum-xlate"
sys.path[:0] = [str(XLATE), str(XLATE / "pi3")]

import clang_tools  # noqa: E402
import elflink  # noqa: E402

BASE = 0x40200000
SCRIPT = """
ENTRY(_start)
SECTIONS {
  . = 0x40200000;
  .text : { *(.text*) }
  .rodata : { *(.rodata*) }
  .data : { *(.data*) }
  .bss : { *(.bss*) *(COMMON) }
  /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
"""


@unittest.skipUnless(shutil.which("qemu-system-aarch64"), "needs qemu-system-aarch64")
class TestLseFast(unittest.TestCase):
    def run_with(self, source: str) -> str:
        with tempfile.TemporaryDirectory() as td:
            fast = Path(td) / "lse_fast.S"
            fast.write_text(source)
            flags = ["-ffreestanding", "-Wall", "-Wextra", "-Werror", "-DMALUM_PI3", "-I", str(XLATE)]
            objects = clang_tools.compile_objects(
                Path(td), [TESTS / "flagm_fast_qemu.S", XLATE / "flagm_fast.S", fast], flags)
            objects += clang_tools.compile_objects(
                Path(td), [TESTS / "pi3_lse_fast_qemu.c"],
                [*flags, "-O2", "-mgeneral-regs-only", "-ffixed-x18", "-mstrict-align", "-fno-pic", "-fno-stack-protector"])
            linked = elflink.link(objects, SCRIPT)
            raw = Path(td) / "image.bin"
            raw.write_bytes(linked.binary())
            return subprocess.run(
                ["qemu-system-aarch64", "-M", "virt", "-cpu", "cortex-a53", "-m", "256", "-nographic", "-no-reboot",
                 "-device", f"loader,file={raw},addr={BASE:#x},force-raw=on",
                 "-device", f"loader,addr={linked.symbols['_start']:#x},cpu-num=0"], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                text=True, timeout=120).stdout

    def test_against_model(self) -> None:
        out = self.run_with((XLATE / "pi3" / "lse_fast.S").read_text())
        self.assertIn("lse_fast: PASS", out, out)
        found = re.search(r"(\d+) cases, (\d+) fast, 0 failures", out)
        self.assertGreater(int(found[2]), 15000)
        self.assertGreater(int(found[1]) - int(found[2]), 5000)

    def test_model_notices_mistakes(self) -> None:
        source = (XLATE / "pi3" / "lse_fast.S").read_text()
        for good, bad in (("cmp     w1, w4, sxth", "cmp     w1, w4, uxth"), ("READ_X  x3, w5, mrs x3, sp_el0", "READ_X  x3, w5, mov x3, sp"),
                          ("cmp     w6, w4, uxtb\n    b.ne", "cmp     w6, w4\n    b.ne")):
            self.assertEqual(source.count(good), 1, good)
            with self.subTest(bad=bad):
                out = self.run_with(source.replace(good, bad))
                self.assertRegex(out, r" cases, \d+ fast, [1-9]\d* failures\s+FAIL", out)


if __name__ == "__main__":
    unittest.main()
