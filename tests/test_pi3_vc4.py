# SPDX-License-Identifier: MIT
"""VC4 host models and standalone Cortex-A53 boot. No physical I/O."""

from pathlib import Path
import selectors
import subprocess
import tempfile
import time
import unittest

from pi.build_vc4_probe import build, ROOT

CXX = ["clang++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-Imalum-kext"]


class TestPi3VC4(unittest.TestCase):
    def test_packets_and_pixels(self):
        with tempfile.TemporaryDirectory() as directory:
            exe = Path(directory) / "vc4"
            for model in ("transfer", "qpu"):
                for flags in (
                    ["-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"],
                    ["-O2", "-DNDEBUG"],
                ):
                    with self.subTest(model=model, flags=flags):
                        subprocess.run(
                            [*CXX, *flags, f"tests/drivers/vc4_{model}_test.cpp", "-o", exe],
                            cwd=ROOT,
                            check=True,
                            timeout=60,
                        )
                        subprocess.run([exe], check=True, timeout=30)

    def test_firmware_refusal(self):
        with tempfile.TemporaryDirectory() as directory:
            image = build(Path(directory))
            command = [
                "qemu-system-aarch64",
                "-M",
                "raspi3b",
                "-display",
                "none",
                "-serial",
                "stdio",
                "-kernel",
                image,
            ]
            expected = b"VC4: start\nVC4: firmware refused QPU\n"
            with (
                subprocess.Popen(command, stdout=subprocess.PIPE, stdin=subprocess.DEVNULL) as proc,
                selectors.DefaultSelector() as selector,
            ):
                try:
                    selector.register(proc.stdout, selectors.EVENT_READ)
                    deadline = time.monotonic() + 10
                    log = b""
                    while len(log) < len(expected) and selector.select(max(0, deadline - time.monotonic())):
                        chunk = proc.stdout.read1(1024)
                        if not chunk:
                            break
                        log += chunk
                    self.assertEqual(log, expected)
                finally:
                    proc.kill()
                    proc.wait(timeout=5)


if __name__ == "__main__":
    unittest.main()
