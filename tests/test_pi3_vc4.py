# SPDX-License-Identifier: MIT
"""VC4 host models and standalone Cortex-A53 boot. No physical I/O."""

from pathlib import Path
import selectors
import re
import shutil
import socket
import subprocess
import tempfile
import time
import unittest

from pi.build_vc4_probe import build, ROOT

CXX = ["clang++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-Imalum-kext"]


class Debugger:
    """The few parts of the GDB protocol that stop QEMU at device accesses."""

    def __init__(self, path, deadline):
        self.sock = socket.socket(socket.AF_UNIX)
        while self.sock.connect_ex(str(path)):
            if time.monotonic() > deadline:
                raise TimeoutError("QEMU's debugger did not answer")
            time.sleep(0.05)
        self.sock.settimeout(60)
        self.buffer = b""

    def send(self, text):
        self.sock.sendall(b"$%s#%02x" % (text.encode(), sum(text.encode()) & 255))

    def reply(self):
        while not (m := re.search(rb"\$([^#]*)#..", self.buffer, re.S)):
            chunk = self.sock.recv(65536)
            if not chunk:
                raise EOFError("QEMU ended")
            self.buffer += chunk
        self.buffer = self.buffer[m.end() :]
        self.sock.sendall(b"+")
        return m[1].decode()

    def ask(self, text):
        self.send(text)
        return self.reply()

    def register(self, n):
        return int.from_bytes(bytes.fromhex(self.ask(f"p{n:x}")), "little")

    def memory(self, address):
        return int.from_bytes(bytes.fromhex(self.ask(f"m{address:x},4")), "little")

    def set_register(self, n, value):
        assert self.ask(f"P{n:x}={value.to_bytes(8, 'little').hex()}") == "OK"

    def set_memory(self, address, value):
        assert self.ask(f"M{address:x},4:{value.to_bytes(4, 'little').hex()}") == "OK"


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

    @unittest.skipUnless(shutil.which("qemu-system-aarch64"), "needs QEMU's raspi3b")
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

    @unittest.skipUnless(shutil.which("qemu-system-aarch64"), "needs QEMU's raspi3b")
    def test_image_on_a_model_gpu(self):
        """The real test image from its first instruction to its last message. QEMU has no V3D, so it stops where
        the image would touch one and vc4_board.cpp answers. Shows that the ARM side is right, nothing about a real V3D."""
        with tempfile.TemporaryDirectory() as directory:
            tmp = Path(directory)
            image = build(tmp)
            board = tmp / "board"
            subprocess.run(
                [*CXX, "-O2", "tests/drivers/vc4_board.cpp", "-o", board], cwd=ROOT, check=True, timeout=60
            )
            symbols = {
                name: int(address, 16)
                for address, name in re.findall(
                    r"^ *([0-9a-f]+) .* (vc4_\w+)$", Path(f"{image}.map").read_text(), re.M
                )
            }
            ram, gdb, log = tmp / "ram", tmp / "gdb", tmp / "uart"
            command = ["qemu-system-aarch64", "-M", "raspi3b,memory-backend=ram", "-display", "none", "-S"]
            command += ["-object", f"memory-backend-file,id=ram,size=1G,mem-path={ram},share=on"]
            command += ["-serial", f"file:{log}", "-gdb", f"unix:{gdb},server=on,wait=off", "-kernel", image]
            with subprocess.Popen(command, stdin=subprocess.DEVNULL) as qemu:
                try:
                    debugger = Debugger(gdb, time.monotonic() + 10)
                    with (
                        debugger.sock,
                        subprocess.Popen(
                            [board, ram], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True
                        ) as v3d,
                    ):
                        self.drive(debugger, v3d, symbols, log, time.monotonic() + 90)
                        v3d.stdin.close()
                finally:
                    qemu.kill()
                    qemu.wait(timeout=5)
            text = log.read_text()
            self.assertTrue(
                text.endswith("VC4: clear and copy\ncomplete\nVC4: offscreen pixels passed\n"), text[-600:]
            )
            self.assertEqual(text.count("\ncomplete\nus\n"), 40)

    def drive(self, debugger, v3d, symbols, log, deadline):
        read, write, mailbox = (symbols[n] for n in ("vc4_read", "vc4_write", "vc4_mailbox"))

        def breakpoint_at(address, on=True):
            self.assertEqual(debugger.ask(f"{'Z' if on else 'z'}1,{address:x},4"), "OK")

        debugger.ask("?")
        for address in (read, write, mailbox):
            breakpoint_at(address)
        while time.monotonic() < deadline:
            debugger.send("c")
            debugger.sock.settimeout(1)
            try:
                debugger.reply()
            except TimeoutError:  # computing, or parked after its last line
                if b"passed\n" in log.read_bytes():
                    return
                debugger.sock.settimeout(60)
                debugger.sock.sendall(b"\x03")
                debugger.reply()
            debugger.sock.settimeout(60)
            pc = debugger.register(32)
            if pc not in (read, write, mailbox):
                continue
            first, second, back = (debugger.register(n) for n in (0, 1, 30))
            first, second = first & 0xFFFFFFFF, second & 0xFFFFFFFF
            if pc == mailbox:  # let QEMU's firmware answer, and correct it: it has no QPUs to enable
                breakpoint_at(mailbox, False)
                breakpoint_at(back)
                debugger.ask("c")
                self.assertEqual(debugger.register(32), back)
                breakpoint_at(back, False)
                breakpoint_at(mailbox)
                request = first & 0x3FFFFFF0
                if debugger.memory(request + 8) == 0x30012:
                    for offset, answer in ((4, 0x80000000), (16, 0x80000004), (20, 0)):
                        debugger.set_memory(request + offset, answer)
                continue
            v3d.stdin.write(f"r {first:x}\n" if pc == read else f"w {first:x} {second:x}\n")
            v3d.stdin.flush()
            answer = v3d.stdout.readline()
            self.assertTrue(answer, "the model refused the access")
            if pc == read:
                debugger.set_register(0, int(answer, 16))
            debugger.set_register(32, back)
        self.fail("no final message in time: " + log.read_text()[-300:])


if __name__ == "__main__":
    unittest.main()
