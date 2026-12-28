# SPDX-License-Identifier: MIT
import os
from pathlib import Path
import select
import subprocess
import sys
import tempfile
import time
import unittest

PI3 = Path(__file__).resolve().parents[1] / "malum-xlate/pi3"
sys.path[:0] = [str(PI3), str(PI3.parent)]
import boot_vma2_pi3_qemu as boot  # noqa: E402


class TestPi3Startup(unittest.TestCase):
    def test_cpu_limit_preserves_boot_layout(self):
        default = boot.build_boot_args(4096, 0x1E400000, "rd=disk0s1 -s")
        self.assertIn(b"cpus=1 rd=disk0s1 -s\0", default)
        for count in (1, 2, 4):
            args = boot.build_boot_args(4096, 0x1E400000, "rd=disk0s1 -s", cpus=count)
            self.assertEqual(args, default.replace(b"cpus=1", f"cpus={count}".encode()))

    def test_invalid_or_conflicting_limits(self):
        for count in (0, -1, 3, 5, True, 2.0):
            with self.assertRaises(ValueError):
                boot.build_boot_args(4096, 0, "", cpus=count)
        with self.assertRaises(ValueError):
            boot.build_boot_args(4096, 0, "-s cpus=4")

    def test_reject_unsafe_boot_before_creating_artifacts(self):
        with tempfile.TemporaryDirectory() as tmp:
            for args in (
                ["--cpus", "2"],
                ["--cpus", "4"],
                ["--cpus", "3"],
                ["--cpus", "2", "--with-ramdisk", "--kc", "custom.img"],
                ["--timeout", "0"],
                ["--workers", "4", "--with-ramdisk"],
                ["--stress-seconds", "-1", "--with-ramdisk"],
                ["--cpus", "2", "--probe-secondary"],
                ["--cpus", "4", "--probe-secondary", "--with-ramdisk"],
            ):
                with self.subTest(args=args):
                    result = subprocess.run(
                        [sys.executable, boot.__file__, *args],
                        env={**os.environ, "MALUM_WORK_DIR": tmp},
                        capture_output=True,
                        timeout=10,
                    )
                    self.assertEqual(result.returncode, 2, result.stderr)
                    self.assertEqual(list(Path(tmp).iterdir()), [])


def run_until(cmd: list, *markers: bytes) -> bytes:
    """QEMU's output up to one of MARKERS, or what there was after 20 seconds."""
    output = b""
    deadline = time.monotonic() + 20
    with subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as qemu:
        try:
            while not any(m in output for m in markers):
                left = deadline - time.monotonic()
                if left <= 0 or not select.select([qemu.stdout], [], [], left)[0]:
                    break
                chunk = os.read(qemu.stdout.fileno(), 8192)
                if not chunk:
                    break
                output += chunk
        finally:
            qemu.kill()
    return output


class TestPi3Guest(unittest.TestCase):
    """PSCI, CPU identity, timers and SGIs, seen from EL1 under the hypervisor that boots XNU."""

    def test_two_cpus(self):
        self.check_cpus(2)

    def test_four_cpus(self):
        self.check_cpus(4)

    def check_cpus(self, cpus):
        entry = boot.KC_PA + 0x09ED0480 - 0x07004000  # PI3_KC_ENTRY_PA
        script = f"""ENTRY(_start)
SECTIONS {{
  . = {entry:#x};
  .text : {{ *(.text.boot) *(.text*) *(.rodata*) }}
  .data : ALIGN(4096) {{ *(.data*) *(.bss*) *(COMMON) }}
}}
"""
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            boot.build_el2(work, extra_flags=(f"-DPI3_CPUS={cpus}",))
            flags = ["-ffreestanding", "-nostdlib", "-Os", "-Wall", "-Wextra", "-Werror", "-mcpu=cortex-a53"]
            flags += ["-mgeneral-regs-only", "-mstrict-align", f"-I{PI3}", f"-DPI3_CPUS={cpus}"]
            source = Path(__file__).with_name("test_pi3_guest.c")
            guest = work / "guest.bin"
            guest.write_bytes(boot.clang_tools.build(work, [source], flags, script).binary())
            cmd = ["qemu-system-aarch64", "-M", "raspi3b", "-display", "none", "-serial", "stdio"]
            cmd += ["-kernel", work / "vma2_el2_pi3.bin", "-device", f"loader,file={guest},addr={entry:#x},force-raw=on"]
            output = run_until(cmd, b"GUEST PASS\n", b"GUEST FAIL line", b"EL2 SYNC", b"UNHANDLED")
        self.assertIn(b"GUEST PASS", output)
        self.assertNotIn(b"FAIL", output)


class TestPi3EL2(unittest.TestCase):
    def test_two_cpus(self):
        self.check_cpus(2)

    def test_four_cpus(self):
        self.check_cpus(4)

    def test_small_shadow_pool(self):
        """Room for little more than one address space on each CPU, so they are evicted all the time."""
        self.check_cpus(4, "-DSHADOW_POOL_END=0x770000ULL")

    def check_cpus(self, cpus, *flags):
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            linked = boot.clang_tools.build(
                work,
                [PI3 / name for name in ("malum_el2_pi3.S", "shadow_mmu.c", "vgic_bcm2837.c", "bcm2837_hw.c")]
                + [Path(__file__).with_suffix(".c")],
                [
                    "-ffreestanding",
                    "-nostdlib",
                    "-Os",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-mcpu=cortex-a53",
                    "-mgeneral-regs-only",
                    "-mstrict-align",
                    f"-I{PI3}",
                    f"-DPI3_CPUS={cpus}",
                    *flags,
                ],
                (PI3 / "malum_el2_pi3.ld").read_text(),
            )
            kernel = work / "smp.bin"
            kernel.write_bytes(linked.binary())
            cmd = [
                "qemu-system-aarch64",
                "-M",
                "raspi3b",
                "-display",
                "none",
                "-serial",
                "stdio",
                "-kernel",
                kernel,
            ]
            output = run_until(cmd, b"SMP PASS\n", b"FAIL line")
            self.assertIn(b"SMP PASS", output)
            self.assertNotIn(b"FAIL", output)
