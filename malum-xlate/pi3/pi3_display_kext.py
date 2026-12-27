#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Add the display driver to the Pi 3 kernel: malum-kext built for the Cortex-A53, started with malum_pi3=1.

It gives macOS a framebuffer device on the screen the EL2 code set up, with WindowServer's frames copied by the CPU
(register_framebuffer_display() in malum-kext/display_bcm2712.cpp). None of the Pi 5 drivers in the kext start."""
from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
from pathlib import Path

PI3_DIR = Path(__file__).resolve().parent
REPO = PI3_DIR.parents[1]
sys.path[:0] = [str(PI3_DIR), str(PI3_DIR.parent)]

import a53_errata  # noqa: E402
import inject_el1_shim as inj  # noqa: E402
import pi3_el1_shim  # noqa: E402

VENEERS = 0x800  # at the end of the kext's code region


def main() -> None:
    work = REPO / "build" / "work"
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--kc-ref", type=Path, default=work / "vma2_arm64_pi3.img")
    ap.add_argument("--kc-in", type=Path, default=work / "vma2_arm64_pi3_e.img")
    ap.add_argument("--kc-out", type=Path, default=work / "vma2_arm64_pi3_gui.img")
    ap.add_argument("--build-dir", type=Path, default=REPO / "build" / "malum-kext-pi3")
    args = ap.parse_args()

    tmp = args.kc_out.with_name(args.kc_out.name + ".tmp")
    out = subprocess.run(
        [sys.executable, str(REPO / "malum-kext/build_malum_kext.py"), "--kc-ref", str(args.kc_ref), "--kc-in",
         str(args.kc_in), "--kc-out", str(tmp), "--build-dir", str(args.build_dir)],
        env={**os.environ, "MALUM_PI3": "1", "MALUM_TOOLS": "clang"}, stdout=subprocess.PIPE, text=True, check=True).stdout
    kc = bytearray(tmp.read_bytes())
    regions = {name: (int(va, 16), int(used)) for name, used, va in
               re.findall(r"\b(RX2?)=(\d+)B/\d+B [^|]*@ (0x[0-9a-f]+)", out)}
    size, free = map(int, re.search(r"\bRX=(\d+)B/\d+B \(\+(\d+)B free\)", out).groups())
    if free < VENEERS:
        raise SystemExit(f"the kext leaves {free} B, {VENEERS} B are needed for erratum 843419 veneers")
    for name, (va, used) in regions.items():
        pi3_el1_shim.scan_armv8_0_only(bytes(kc[inj.off(va):inj.off(va) + used]), va, f"malum-kext {name}")
    end = inj.off(regions["RX"][0]) + size + free
    fixed = a53_errata.fix_843419(kc, *a53_errata.macho_segment(kc, "__TEXT_EXEC"), end - VENEERS, end)
    tmp.write_bytes(kc)
    os.replace(tmp, args.kc_out)
    print(f"[PI3-KEXT] code={size}B free={free}B erratum_843419={fixed} -> {args.kc_out}")


if __name__ == "__main__":
    main()
