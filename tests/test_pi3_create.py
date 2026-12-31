"""Checks of the desktop disk's maker with made-up inputs; none of Apple's files are needed."""

import os
from pathlib import Path
import plistlib
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

HERE = Path(__file__).resolve().parents[1] / "malum-xlate/pi3/desktop_image"
sys.path.insert(0, str(HERE))
import create  # noqa: E402
import disklib  # noqa: E402
import services  # noqa: E402


def module(version: int, *entries: bytes) -> bytes:
    return struct.pack("<I16xI", version, len(entries)) + b"".join(entries)


def entry(first: int, tail: int, size: int = 24) -> bytes:
    return bytes([first]) * 20 + bytes([tail]) * (size - 20)


class TestTrustCache(unittest.TestCase):
    def test_merge(self):
        one = module(2, entry(1, 7), entry(9, 7))
        two = struct.pack("<II", 1, 8) + module(2, entry(1, 8), entry(5, 8))
        merged = create.merge_trustcaches([one, two], [bytes([3]) * 20])
        self.assertEqual(struct.unpack_from("<I", merged, 20)[0], 4)
        entries = [merged[i : i + 24] for i in range(24, len(merged), 24)]
        self.assertEqual([e[0] for e in entries], [1, 3, 5, 9])
        self.assertEqual(entries[0], entry(1, 7))  # the first one's wins
        self.assertEqual(entries[1][20], 2)  # SHA-256, cut to 20 bytes

    def test_refuses_what_it_does_not_know(self):
        with self.assertRaises(ValueError):
            create.merge_trustcaches([module(2, entry(1, 7)), module(1, entry(1, 7, 22))], [])
        with self.assertRaises(ValueError):
            create.merge_trustcaches([module(2, entry(1, 7))[:-1]], [])


class TestCopies(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.src, self.dst = self.root / "src", self.root / "dst"
        (self.src / "a").mkdir(parents=True)
        (self.src / "a/file").write_bytes(b"contents")
        (self.src / "link").symlink_to("a/file")
        (self.src / ".fseventsd").mkdir()
        create.copy_tree(self.src, self.dst)

    def test_equal(self):
        self.assertEqual(create.compare(self.src, self.dst), 3)
        self.assertFalse((self.dst / ".fseventsd").exists())

    def test_differences_stop_it(self):
        (self.dst / "a/file").write_bytes(b"CONTENTS")
        with self.assertRaises(SystemExit):
            create.compare(self.src, self.dst)
        (self.dst / "a/file").write_bytes(b"contents")
        (self.dst / "a/file").chmod(0o600)
        with self.assertRaises(SystemExit):
            create.compare(self.src, self.dst)
        (self.dst / "a/file").unlink()
        with self.assertRaises(SystemExit):
            create.compare(self.src, self.dst)

    def test_blocks(self):
        data = b"\1" * (4 << 20) + bytes(4 << 20) + b"\2" * 512
        path = self.root / "disk"
        (self.root / "blocks").write_bytes(data)
        with open(self.root / "blocks", "rb") as s, open(path, "w+b") as d:
            create.copy_blocks(s, d, len(data), 1 << 20)
        self.assertEqual(path.read_bytes(), bytes(1 << 20) + data)
        with open(self.root / "blocks", "rb") as s, open(path, "w+b") as d, self.assertRaises(SystemExit):
            create.copy_blocks(s, d, len(data) + 1, 0)

    @unittest.skipUnless(sys.platform == "darwin" and os.geteuid(), "needs the Mac's cp, and not root, who can read everything")
    def test_unreadable_files_are_listed_once(self):
        locked = self.src / "a/locked"
        locked.mkdir()
        (locked / "x").write_bytes(b"x")
        locked.chmod(0)
        self.addCleanup(locked.chmod, 0o755)
        data = self.root / "data"
        data.mkdir()
        self.assertEqual(create.fill_data(self.src, data), ["a/locked"])


class TestServices(unittest.TestCase):
    def test_rules(self):
        self.assertTrue(services.daemon_stays("WindowServer", True))
        self.assertTrue(services.daemon_stays("configd", True))
        self.assertTrue(services.daemon_stays("something.new", False))
        self.assertFalse(services.daemon_stays("something.new", True))
        self.assertFalse(services.daemon_stays("photoanalysisd", False))
        self.assertFalse(services.daemon_stays("revisiond", True))

    def test_lists(self):
        with tempfile.TemporaryDirectory() as tmp:
            library = Path(tmp) / "System/Library"
            for folder, jobs in (
                ("LaunchDaemons", {"com.apple.WindowServer": True, "com.apple.cloudd": False}),
                ("LaunchAgents", {"com.apple.Finder": True, "com.apple.helper": False}),
            ):
                (library / folder).mkdir(parents=True)
                for label, start in jobs.items():
                    job = plistlib.dumps({"Label": label, "RunAtLoad": start})
                    (library / folder / f"{label}.plist").write_bytes(job)
            (library / "LaunchAgents/com.apple.gone.plist").symlink_to("nowhere")
            daemons, agents = services.switched_off(Path(tmp))
        self.assertIn("com.apple.cloudd", daemons)
        self.assertNotIn("com.apple.WindowServer", daemons)
        self.assertIn("com.apple.helper", agents)
        # On the general idle list, but this desktop's picture comes from it
        self.assertFalse({"com.apple.Finder", "com.apple.wallpaper.agent", "com.apple.gone"} & set(agents))


class TestLogin(unittest.TestCase):
    def test_times(self):
        self.assertEqual(create.seconds_of("  6:32.78 iconservicesagent\n  0:05.25 iconservicesagent\n"), 392.78)
        self.assertEqual(create.seconds_of("(no answer yet)"), 0)


class TestGuestScripts(unittest.TestCase):
    def test_syntax(self):
        for name in ("setup.sh", "start.sh", "all.sh"):
            subprocess.run(["sh", "-n", HERE / name], check=True)

    def test_setup_refuses_a_normal_system(self):
        """Its first check, on its own: the rest must never run on a Mac, so the script itself is not started here."""
        lines = (HERE / "setup.sh").read_text().splitlines()
        guard = next(i for i, line in enumerate(lines) if "kern.singleuser" in line)
        self.assertLess(guard, next(i for i, line in enumerate(lines) if line.startswith("mount ")))
        before = "\n".join(line for line in lines[: guard + 1] if not line.startswith("#"))
        done = subprocess.run(["sh", "-c", before], capture_output=True, text=True)
        self.assertEqual(done.returncode, 1)
        self.assertIn("SETUP-FAILED", done.stdout)

    def test_dock(self):
        urls = [t["tile-data"]["file-data"]["_CFURLString"] for t in create.dock()["persistent-apps"]]
        self.assertEqual(len(urls), 9)
        self.assertIn("file:///System/Applications/System%20Settings.app/", urls)


class TestResume(unittest.TestCase):
    """Exercise the real build scripts without mounting disks or needing Apple's inputs."""

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.lite = self.root / "build/lite"
        self.lite.mkdir(parents=True)
        self.here = self.root / "malum-xlate/pi3/desktop_image"
        self.here.mkdir(parents=True)
        for name in ("all.sh", "make.sh"):
            (self.here / name).write_bytes((HERE / name).read_bytes())
        for name in ("raw.img", "ready.img", "base.img", "work.img", "desktop.tc", "desktop.uuid"):
            (self.lite / name).write_bytes(b"fixture")
        # Stand in for the APFS clone and the toolchain, with the same file names as the real stages.
        for name, script in {
            "cp": 'test "$1" = -cn && cat "$2" > "$3"',
            "make": """mkdir -p build/work build/malum-metal-cpu
case "$1" in
 desktop-kernels) for file in vma2_arm64_pi3 desktop1 desktop4; do echo kernel > "build/work/$file.img"; done ;;
 metal-cpu) echo plugin > build/malum-metal-cpu/CDHASHES.txt ;;
 *) exit 1 ;;
esac""",
        }.items():
            path = self.root / name
            path.write_text("#!/bin/sh\nset -eu\n" + script + "\n")
            path.chmod(0o755)
        for name, code in {
            "trim.py": "",
            "shrink.py": "out.write_bytes(b'desktop')",
            "verify.py": "sys.exit(1 if os.getenv('FAIL_VERIFY') or out.read_bytes() != b'desktop' else 0)",
            "create.py": "out.write_bytes(b'atomics')",
            "../build_card_pi3.py": "Path(sys.argv[2]).write_bytes(b'card'); Path('build/lite/card.json').write_text('{}')",
        }.items():
            (self.here / name).write_text("import sys, os\nfrom pathlib import Path\nout = Path(sys.argv[-1])\n" + code)

    def build(self, success, **options):
        env = dict(os.environ, PATH=f"{self.root}:{os.environ['PATH']}", PYTHON=sys.executable, WORK="build/work")
        result = subprocess.run(["sh", self.here / "all.sh"], cwd=self.root, env={**env, **options},
                                capture_output=True, text=True, timeout=30)
        self.assertEqual(result.returncode == 0, success, result.stdout + result.stderr)
        return result.stderr

    def test_verification_before_publication_and_on_resume(self):
        self.build(False, FAIL_VERIFY="1")
        self.assertFalse((self.lite / "desktop.img").exists())
        self.assertFalse((self.lite / "card.img").exists())
        self.build(True)
        self.build(True)
        self.build(False, FAIL_VERIFY="1")
        (self.lite / "desktop.img").write_bytes(b"partial")
        self.build(False)

    def test_damaged_card_and_missing_record(self):
        self.build(True)
        (self.lite / "card.img").write_bytes(b"bad!")
        self.assertIn("Changed inputs or outputs", self.build(False))
        (self.lite / "card.sha256").unlink()
        self.assertIn("Missing completion record", self.build(False))

    def test_partial_or_linked_checkpoint(self):
        (self.lite / "desktop.img").symlink_to(self.lite / "base.img")
        self.assertIn("Invalid checkpoint", self.build(False))
        self.assertFalse((self.lite / "card.img").exists())


class TestUnmount(unittest.TestCase):
    def test_transient_resource_busy_retries_before_forcing(self):
        busy = subprocess.CompletedProcess(["umount"], 1, "", "umount: /tmp/tSystem: Resource busy\n")
        clean = subprocess.CompletedProcess(["umount"], 0, "", "")
        with (
            mock.patch.object(disklib.subprocess, "run", side_effect=[busy, clean]) as run_mock,
            mock.patch.object(disklib.time, "sleep") as sleep_mock,
        ):
            disklib.unmount(Path("/tmp/tSystem"), retries=3, delay=0.1)
        self.assertEqual(run_mock.call_count, 2)
        self.assertEqual(run_mock.call_args_list[0].args[0], ["umount", "/tmp/tSystem"])
        sleep_mock.assert_called_once_with(0.1)

    def test_persistent_resource_busy_falls_back_to_force(self):
        busy = subprocess.CompletedProcess(["umount"], 1, "", "umount: /tmp/tSystem: Resource busy\n")
        forced = subprocess.CompletedProcess(["diskutil", "unmount", "force"], 0, "", "")
        with (
            mock.patch.object(disklib.subprocess, "run", side_effect=[busy, busy, forced]) as run_mock,
            mock.patch.object(disklib.time, "sleep"),
        ):
            disklib.unmount("/tmp/tSystem", retries=2, delay=0.1)
        self.assertEqual(run_mock.call_args_list[-1].args[0], ["diskutil", "unmount", "force", "/tmp/tSystem"])

    def test_non_busy_error_fails_without_forcing(self):
        err = subprocess.CompletedProcess(["umount"], 1, "", "umount: /tmp/tSystem: not currently mounted\n")
        with mock.patch.object(disklib.subprocess, "run", return_value=err) as run_mock:
            with self.assertRaises(RuntimeError):
                disklib.unmount("/tmp/tSystem", retries=3, delay=0.1)
        self.assertEqual(run_mock.call_count, 1)
        with mock.patch.object(disklib.subprocess, "run", return_value=err):
            disklib.unmount("/tmp/tSystem", ok=True, retries=3, delay=0.1)


if __name__ == "__main__":
    unittest.main()
