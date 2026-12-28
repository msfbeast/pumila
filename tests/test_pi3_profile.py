"""Where the Pi 3 profiler may write: only a PROFILE.BIN with its magic, on a card's FAT32 volume."""
from pathlib import Path
import platform
import struct
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
PI3 = HERE.parent / "malum-xlate/pi3"
sys.path[:0] = [str(PI3), str(PI3 / "desktop_image")]
import profile as reader  # noqa: E402

VOLUME, RESERVED, FAT_SIZE, PER_CLUSTER, BLOCKS = 8, 4, 8, 2, 256


def card(chain=None, magic=reader.MAGIC, name=b"PROFILE BIN", kind=0x0C, root=2, before=0, attributes=0x20):
    """A small FAT32 card. The file has BLOCKS blocks and starts at cluster 10 unless CHAIN says otherwise."""
    count = BLOCKS // PER_CLUSTER
    chain = chain or list(range(10, 10 + count))
    fat = [0] * (FAT_SIZE * 128)
    data = VOLUME + RESERVED + 2 * FAT_SIZE
    out = bytearray((data + 400 * PER_CLUSTER) * 512)
    struct.pack_into("<B3sB3sII", out, 446, 0, b"", kind, b"", VOLUME, 5000)
    out[510:512] = b"\x55\xaa"
    b = VOLUME * 512
    struct.pack_into("<HBHB", out, b + 11, 512, PER_CLUSTER, RESERVED, 2)
    struct.pack_into("<I", out, b + 32, len(out) // 512 - VOLUME)
    struct.pack_into("<I", out, b + 36, FAT_SIZE)
    struct.pack_into("<I", out, b + 44, root)
    out[b + 82:b + 90] = b"FAT32   "
    fat[root] = 0x0FFFFFFF
    for a, c in zip(chain, chain[1:] + [0x0FFFFFFF]):
        fat[a] = c
    entries = before
    where = (data + (root - 2) * PER_CLUSTER) * 512
    if entries * 32 >= PER_CLUSTER * 512:  # the folder goes on in another cluster
        fat[root], fat[5] = 5, 0x0FFFFFFF
    for i in range(entries + 1):
        cluster, at = divmod(i * 32, PER_CLUSTER * 512)
        e = (where if not cluster else (data + 3 * PER_CLUSTER) * 512) + at
        last = i == entries
        out[e:e + 11] = name if last else b"OTHER   TXT"
        out[e + 11] = attributes if last else 0x20
        struct.pack_into("<HxxxxHI", out, e + 20, chain[0] >> 16, chain[0] & 0xFFFF, BLOCKS * 512)
    struct.pack_into(f"<{len(fat)}I", out, (VOLUME + RESERVED) * 512, *fat)
    first = data + (chain[0] - 2) * PER_CLUSTER
    out[first * 512:first * 512 + len(magic)] = magic
    return bytes(out), first


@unittest.skipUnless(platform.machine() == "arm64" and sys.platform == "darwin", "the code has AArch64 instructions")
class TestProfileFile(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.dir = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.dir.cleanup)
        cls.exe = Path(cls.dir.name, "t")
        subprocess.run(["clang", "-O1", "-Wall", "-Wextra", "-Wno-unused-function",
                        "-o", cls.exe, HERE / "test_pi3_profile.c"], check=True)

    def write(self, image):
        """The blocks that changed, in order of the numbers written there."""
        path = Path(self.dir.name, "card")
        path.write_bytes(image)
        found = int(subprocess.check_output([self.exe, path], text=True))
        after, changed = path.read_bytes(), {}
        for b in range(0, len(image), 512):
            if after[b:b + 512] != image[b:b + 512]:
                changed[struct.unpack_from("<I", after, b)[0] - 0xAB000000] = b // 512
        self.assertEqual(sorted(changed), list(range(found)))
        return [changed[i] for i in range(found)]

    def test_only_the_file_is_written(self):
        whole = list(range(10, 10 + BLOCKS // PER_CLUSTER))
        pieces = [*range(100, 170), 50, *range(200, 200 + BLOCKS // PER_CLUSTER - 71)]
        for chain in (whole, pieces):
            for before in (0, 3, 20, 40):
                image, first = card(chain, before=before)
                base = first - (chain[0] - 2) * PER_CLUSTER
                expected = [base + (c - 2) * PER_CLUSTER + s for c in chain for s in range(PER_CLUSTER)]
                self.assertEqual(self.write(image), expected, before)

    def test_refused(self):
        many = [10 + 2 * i for i in range(BLOCKS // PER_CLUSTER)]
        outside = [*range(10, 9 + BLOCKS // PER_CLUSTER), 900]
        for why, image in (("many pieces", card(many)), ("no magic", card(magic=b"")), ("other name", card(name=b"PROFILE TXT")),
                           ("other partition", card(kind=0xDA)), ("a folder", card(attributes=0x10)), ("outside", card(outside))):
            self.assertEqual(self.write(image[0]), [], why)
        image = bytearray(card()[0])
        image[VOLUME * 512 + 82] = 0
        self.assertEqual(self.write(bytes(image)), [], "not FAT32")
        self.assertEqual(self.write(bytes(4096)), [], "empty card")


if __name__ == "__main__":
    unittest.main()
