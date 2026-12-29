"""The Raspberry Pi 3 desktop card: its partition table and boot files, and what the 12 GiB image leaves out."""
import io
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

PI3 = Path(__file__).resolve().parents[1] / "malum-xlate/pi3"
sys.path[:0] = [str(PI3), str(PI3.parent), str(PI3 / "desktop_image")]

import build_card_pi3 as card  # noqa: E402
import rules  # noqa: E402
import disklib  # noqa: E402

SECTORS = (12 << 30) // 512


def partitions(table):
    rows = [struct.unpack_from("<B3sB3sII", table, 446 + 16 * i) for i in range(4)]
    return [(kind, first, count) for _, _, kind, _, first, count in rows if kind]


class TestCard(unittest.TestCase):
    def test_short_image_fails_verification(self):
        with self.assertRaises(EOFError):
            card.digest_of(io.BytesIO(b"x"), 0, 2)

    def test_publish_collision_rolls_back_only_new_files(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src, meta, image = [root / name for name in ("new", "meta", "image")]
            src.write_bytes(b"new")
            image.write_bytes(b"original")
            with self.assertRaises(FileExistsError):
                card.publish([(src, meta), (src, image)])
            self.assertFalse(meta.exists())
            self.assertEqual(image.read_bytes(), b"original")
            meta.symlink_to(root / "missing")
            with self.assertRaises(FileExistsError):
                card.publish([(src, meta)])
            self.assertTrue(meta.is_symlink())

    def test_scratch_cleanup_after_failure(self):
        import trim
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            dmg = root / "scratch.dmg"
            with patch.object(trim, "SCRATCH", root), patch.object(trim, "SCRATCH_DMG", dmg), \
                    patch.object(trim, "run") as run, patch("os.path.ismount", side_effect=[False, True]):
                with self.assertRaisesRegex(RuntimeError, "image failed"):
                    with trim.scratch_volume():
                        dmg.touch()
                        raise RuntimeError("image failed")
                run.assert_called_with("hdiutil", "detach", root)
                self.assertFalse(dmg.exists())

    def test_disk_tools_reject_optimized_python(self):
        result = subprocess.run([sys.executable, "-B", "-O", "-c", "import disklib"],
                                cwd=PI3 / "desktop_image", capture_output=True, text=True, timeout=10)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Disk image checks require", result.stderr)

    def test_mount_requires_selected_partition(self):
        image = object.__new__(disklib.Image)
        image.disk = "/dev/disk2"

        def entry(store, volume):
            return {"PhysicalStores": [{"DeviceIdentifier": store}], "Volumes": [{"DeviceIdentifier": volume}]}

        containers = [entry("disk20s1", "disk21s1"), entry("disk2s1", "disk5s1"), entry("disk2s2", "disk6s1")]
        with tempfile.TemporaryDirectory() as td, patch.object(image, "check"), \
                patch.object(disklib, "pl", return_value={"Containers": containers}), patch.object(disklib, "run") as run:
            for dev in ("/dev/disk21s1", "/dev/disk6s1", "xxxxx disk5s1"):
                with self.assertRaises(ValueError):
                    image.mount(dev, td, store="/dev/disk2s1")
            run.assert_not_called()
            self.assertEqual(image.mount("/dev/disk5s1", td, store="/dev/disk2s1"), Path(td))

    def test_partitions(self):
        table = card.mbr(SECTORS, b"abcd")
        self.assertEqual((len(table), table[440:444], table[510:]), (512, b"abcd", b"\x55\xaa"))
        fat, disk = partitions(table)
        self.assertEqual(fat, (0x0C, 8192, 524288))
        self.assertEqual(disk, (0xDA, fat[1] + fat[2], SECTORS))
        self.assertEqual(disk[1], card.DISK_LBA)
        self.assertEqual(len(partitions(card.mbr(0, b"abcd"))), 1)
        self.assertLess((disk[1] + disk[2]) * 512, 15_000_000_000)  # a card sold as 16 GB

    def test_boot_files(self):
        flags = {}

        def build(work, name, extra):
            flags[name] = extra
            (work / name).write_bytes(b"EL2")

        with tempfile.TemporaryDirectory() as td, patch.object(card.base, "build_el2", build), \
                patch.object(card.base, "patch_devicetree", lambda *a, **k: b"tree"), \
                patch.object(card.base, "build_trustcache", lambda work: Path(td, "kc")):
            out = Path(td, "files")
            out.mkdir()
            Path(td, "kc").write_bytes(b"kernel")
            for cpus in (1, 4):
                card.boot_files(Path(td, f"w{cpus}"), out, Path(td, "kc"), cpus, SECTORS * 512, "uuid", False)
            for suffix, kernel, payload, cpus in (("", "kernel8.img", "malum.img", 1), ("4", "kernel84.img", "malum4.img", 4)):
                config = (out / f"config{suffix}.txt").read_text().splitlines()
                self.assertIn(f"kernel={kernel}", config)
                self.assertIn(f"initramfs {payload} 0x02f04000", config)
                self.assertTrue((out / kernel).exists() and (out / payload).exists())
                self.assertIn(f"-DPI3_CPUS={cpus}", flags[kernel])
                self.assertIn(f"-DPI3_DISK_LBA={card.DISK_LBA}ULL", flags[kernel])
                self.assertNotIn("-DPI3_DISK_FAST=1", flags[kernel])
                self.assertIn(b"cpus=%d " % cpus, (out / payload).read_bytes())

    def test_copy(self):
        with tempfile.TemporaryDirectory() as td:
            source = Path(td, "s")
            source.write_bytes(b"x" * 512 + bytes(5 << 20) + b"end")
            out = io.BytesIO(b"\xff" * 512)
            digest = card.copy_into(out, source, 2, 512)
            self.assertEqual(out.getvalue()[:512], b"\xff" * 512)
            self.assertEqual(card.digest_of(out, 2, (5 << 20) + 3), digest)


    def test_library_table(self):
        header = (PI3 / "lib_atomics.h").read_text()
        self.assertIn(f"#define PI3_LIB_ATOMICS_PA {card.LIB_ATOMICS_PA:#010x}ULL", header)
        self.assertGreaterEqual(card.LIB_ATOMICS_PA, card.base.BA_PA + 0x1000)
        self.assertLess(card.LIB_ATOMICS_PA + (1 << 20), card.base.RD_PA)  # below topOfKernelData


class TestRules(unittest.TestCase):
    def test_wallpaper_needs_these(self):
        for path in ("CoreServices/RawCamera.bundle/Contents/MacOS/RawCamera", "Video/Plug-Ins/a.bundle/a",
                     "Wallpapers/.default/DefaultAerial.heic"):
            self.assertIsNone(rules.drop("System", "System/Library/" + path, 10**8), path)

    def test_drops(self):
        self.assertEqual(rules.drop("System", "System/Library/Siri/x", 1), "Siri")
        self.assertIsNone(rules.drop("System", "System/Library/SiriX/x", 1))
        self.assertIsNone(rules.drop("Data", "Users/pi/movie.mov", 10**8))


if __name__ == "__main__":
    unittest.main()
