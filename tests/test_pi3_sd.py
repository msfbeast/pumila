"""The Raspberry Pi 3 SD card files and the Cortex-A53 erratum 843419 workaround."""
from pathlib import Path
import re
import struct
import sys
import tempfile
import unittest
import zlib

PI3 = Path(__file__).resolve().parents[1] / "malum-xlate/pi3"
sys.path[:0] = [str(PI3), str(PI3.parent)]

import a53_errata as errata  # noqa: E402
import build_sd_pi3 as sd  # noqa: E402

ADRP_X8 = 0x90000008
LDR_W9_X10 = 0xB9400149   # ldr w9, [x10]
LDR_X8_X10 = 0xF9400148   # ldr x8, [x10]: replaces the ADRP result
ADD_W9 = 0x11000529
STR_W9_X8 = 0xB9000109    # str w9, [x8]
B_NEXT = 0x14000001
NOP = 0xD503201F


def text(offset, *words):
    buf = bytearray(struct.pack("<I", NOP) * 0x800)
    struct.pack_into(f"<{len(words)}I", buf, offset, *words)
    return buf


class TestErratum843419(unittest.TestCase):
    def test_finds_only_real_sequences(self):
        def find(*a):
            return errata.find_843419(text(*a), 0, 0x2000)

        self.assertEqual(find(0xFF8, ADRP_X8, LDR_W9_X10, ADD_W9, STR_W9_X8), [0x1004])
        self.assertEqual(find(0xFFC, ADRP_X8, LDR_W9_X10, STR_W9_X8), [0x1004])
        self.assertEqual(find(0xFF4, ADRP_X8, LDR_W9_X10, ADD_W9, STR_W9_X8), [])
        self.assertEqual(find(0xFF8, ADRP_X8, LDR_X8_X10, ADD_W9, STR_W9_X8), [])
        self.assertEqual(find(0xFF8, ADRP_X8, ADD_W9, ADD_W9, STR_W9_X8), [])
        self.assertEqual(find(0xFF8, ADRP_X8, LDR_W9_X10, B_NEXT, STR_W9_X8), [])

    def test_fix_and_unfix(self):
        before = text(0xFF8, ADRP_X8, LDR_W9_X10, ADD_W9, STR_W9_X8)
        buf = bytearray(before)
        self.assertEqual(errata.fix_843419(buf, 0, 0x2000, 0x1F00, 0x2000), 1)
        veneer = errata._branch_target(0x1004, errata._word(buf, 0x1004))
        self.assertEqual(veneer, 0x1FF8)
        self.assertEqual(errata._word(buf, veneer), STR_W9_X8)
        self.assertEqual(errata._branch_target(veneer + 4, errata._word(buf, veneer + 4)), 0x1008)
        errata.unfix_843419(buf, 0x1F00, 0x2000)
        self.assertEqual(buf[:0x1F00], before[:0x1F00])

    def test_no_room(self):
        with self.assertRaises(RuntimeError):
            errata.fix_843419(text(0xFF8, ADRP_X8, LDR_W9_X10, ADD_W9, STR_W9_X8), 0, 0x2000, 0x2000, 0x2000)


class TestSdFiles(unittest.TestCase):
    def test_layout_matches_header(self):
        header = (PI3 / "pi3_layout.h").read_text()
        for name, value in (("PHYS_BASE", sd.base.PHYS_BASE), ("TC_PA", sd.base.TC_PA), ("KC_PA", sd.base.KC_PA),
                            ("DT_PA", sd.base.DT_PA), ("BA_PA", sd.base.BA_PA), ("RD_PA", sd.base.RD_PA),
                            ("MEM_TOP", sd.base.MEM_TOP)):
            self.assertEqual(int(re.search(rf"#define PI3_{name}\s+(0x[0-9A-Fa-f]+)", header)[1], 16), value, name)

    def test_config(self):
        lines = (sd.CONFIG + sd.CONFIG_SCREEN).splitlines()
        self.assertIn("hdmi_cvt=800 480 60 6 0 0 0", lines)
        self.assertIn(f"initramfs {sd.PAYLOAD} {sd.base.PHYS_BASE:#010x}", lines)
        self.assertIn("gpu_mem=16", lines)
        self.assertLessEqual(max(map(len, lines)), 98)  # the firmware ignores the rest of a longer line

    def test_console(self):
        for serial, option in ((True, b"serial=3"), (False, b"serial=0")):
            args = sd.base.build_boot_args(0x1000, 0, "", serial)
            self.assertIn(option, args)
            self.assertEqual(struct.unpack_from("<Q", args, 48)[0], 0)  # text mode, or XNU draws nothing

    def test_payload(self):
        with tempfile.TemporaryDirectory() as td:
            a, b, out = Path(td, "a"), Path(td, "b"), Path(td, "out")
            a.write_bytes(b"first")
            b.write_bytes(b"second")
            start = sd.base.PHYS_BASE
            manifest = sd.write_payload(out, [("a", start, a), ("b", start + 0x100, b)])
            self.assertEqual(manifest[1], ("b", start + 0x100, 6, zlib.crc32(b"second")))
            self.assertEqual(out.read_bytes(), b"first" + bytes(0xFB) + b"second")
            with self.assertRaises(SystemExit):
                sd.write_payload(out, [("a", start, a), ("b", start + 4, b)])


if __name__ == "__main__":
    unittest.main()
