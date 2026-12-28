"""Host checks for the experimental Pi 3 desktop cache builder."""
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "malum-xlate/pi3"))
import desktop_cache as cache  # noqa: E402


class TestDesktopCache(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.source = self.root / "source"
        self.target = self.root / "target"
        for folder in (self.source, self.target):
            folder.mkdir()
            for name in (cache.CACHE, cache.LINKEDIT):
                (folder / name).write_bytes(b"original")

    def test_existing_output(self):
        src = self.source / cache.CACHE
        with self.assertRaises(FileExistsError):
            cache.build(src, self.source / cache.LINKEDIT, src)
        self.assertEqual(src.read_bytes(), b"original")

    def test_incomplete_or_linked_cache(self):
        link = self.target / cache.LINKEDIT
        link.unlink()
        with self.assertRaises(ValueError):
            cache.manifest(self.target)
        link.symlink_to(self.source / cache.LINKEDIT)
        with self.assertRaises(ValueError):
            cache.manifest(self.target)
        (self.root / "redirect").symlink_to(self.source)
        with self.assertRaises(ValueError):
            cache.cache_dir(self.root, Path("redirect"))

    def test_different_clone(self):
        (self.target / cache.CACHE).write_bytes(b"modified")
        with self.assertRaisesRegex(ValueError, "Clone differs"):
            cache.compress(self.source, self.target, self.root)

    def test_reject_changed_candidate(self):
        def corrupt(tool, option, src, dst):
            dst.write_bytes(b"tampered")
            dst.chmod(src.stat().st_mode)

        with patch.object(cache, "run", corrupt), self.assertRaisesRegex(ValueError, "Content or mode"):
            cache.compress(self.source, self.target, self.root)
        self.assertEqual(cache.manifest(self.source), cache.manifest(self.target))
