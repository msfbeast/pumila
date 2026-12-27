# SPDX-License-Identifier: MIT
"""Build a standalone Pi 3 offscreen test. Never mounts or writes an SD card."""

import argparse
import hashlib
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def build(output):
    output.mkdir(parents=True, exist_ok=True)
    image = output / "vc4.img"
    common = [
        "--target=aarch64-none-elf",
        "-mcpu=cortex-a53+nocrypto",
        "-ffreestanding",
        "-ffixed-x18",
        "-mgeneral-regs-only",
        "-mstrict-align",
        "-fno-stack-protector",
        "-ffunction-sections",
        "-fdata-sections",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Imalum-kext",
        "-Imalum-xlate/pi3",
    ]
    with tempfile.TemporaryDirectory(dir=output) as tmp:
        objects = []
        for source in ["tests/pi/vc4_start.S", "tests/pi/vc4_probe.cpp", "malum-xlate/pi3/bcm2837_hw.c"]:
            compiler = (
                ["clang++", "-std=c++20", "-nostdinc++", "-fno-exceptions", "-fno-rtti"]
                if source.endswith(".cpp")
                else ["clang"]
            )
            obj = Path(tmp) / (Path(source).stem + ".o")
            subprocess.run([*compiler, *common, "-c", source, "-o", obj], check=True, cwd=ROOT, timeout=30)
            objects.append(obj)
        target = Path(tmp) / image.name
        subprocess.run(
            [
                "ld.lld",
                "-T",
                "malum-xlate/pi3/malum_el2_pi3.ld",
                "--gc-sections",
                "--oformat=binary",
                f"-Map={target}.map",
                *objects,
                "-o",
                target,
            ],
            check=True,
            cwd=ROOT,
            timeout=30,
        )
        target.replace(image)
        Path(f"{target}.map").replace(f"{image}.map")
    print(hashlib.sha256(image.read_bytes()).hexdigest(), image)
    return image


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, default=ROOT / "build/vc4")
    build(parser.parse_args().out.resolve())
