#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build MalumV3DMetal.bundle without its V3D back end, for a machine without that GPU (the Raspberry Pi 3).

WindowServer aborts 30 s after it starts if there is no Metal device. This plug-in gives it one that draws its
frames with the plug-in's CPU rasteriser (plugin/raster_*.inc). Every function of the GPU back end answers "not
available" here, so neither Mesa nor LLVM's libraries are needed. Applications get no Metal device."""
from __future__ import annotations

import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))

import build_malum_metal as full  # noqa: E402

GRAPHICS = HERE.parent
WORK = full.PROJECT / "build/graphics/cpu"
BUNDLE = full.PROJECT / "build/malum-metal-cpu" / (full.NAME + ".bundle")
VARIABLES = ("mf_iokit_seq_cache", "mf_iokit_wait_room")
BACKEND = ("_mf_", "_mfcs_", "_mfrp_", "_mfws_")
# These two wait for jobs and return 0 if one failed. There are none here, so nothing failed: with 0,
# WindowServer took each frame for a GPU failure and drew it again from scratch, without end.
NOTHING_FAILED = ("_mfrp_finish", "_mfws_fold_finish")
STRING_H = """#pragma once
#include <stddef.h>
void *memcpy(void *dst, const void *src, size_t n);
void *memset(void *dst, int c, size_t n);
int strcmp(const char *a, const char *b);
size_t strlen(const char *s);
"""


def output(*cmd) -> str:
    return subprocess.run([str(c) for c in cmd], stdout=subprocess.PIPE, text=True, check=True).stdout


def back_end(device: Path) -> Path:
    """The GPU functions the plug-in calls, each returning 0 (false, NULL, no job) but for NOTHING_FAILED."""
    names = [w for w in output("nm", "-u", device).split() if w.startswith(BACKEND)]
    source = WORK / "no_gpu.c"
    source.write_text("".join(
        f"_Bool {n[1:]};\n" if n[1:] in VARIABLES else f"unsigned long {n[1:]}(void) {{ return {int(n in NOTHING_FAILED)}; }}\n"
        for n in sorted(names)))
    obj = WORK / "no_gpu.o"
    subprocess.run([full.CLANG, "-target", "arm64-apple-macos15.0", "-mcpu=cortex-a53", "-O2", "-fno-builtin",
                    "-c", source, "-o", obj], check=True)
    print(f"[METAL-CPU] {len(names)} GPU functions answer \"not available\"")
    return obj


def main() -> None:
    inc, tbd = WORK / "inc", WORK / "tbd"
    for d in (inc, tbd, BUNDLE / "Contents/MacOS"):
        d.mkdir(parents=True, exist_ok=True)
    for name, body in {"math.h": full.MATH_H, "string.h": STRING_H, "stdio.h": "#pragma once\n"}.items():
        (inc / name).write_text(body)
    for name, body in full.TBDS.items():
        (tbd / name).write_text(body)

    device, thin = WORK / "device.arm64.o", WORK / "device.arm64"
    subprocess.run([
        full.CLANG, "-target", "arm64-apple-macos15.0", "-mcpu=cortex-a53+nocrypto", "-x", "objective-c",
        "-nostdinc", "-I", inc, "-I", GRAPHICS, "-isystem", output(full.CLANG, "-print-resource-dir").strip() + "/include",
        "-I", GRAPHICS / "freestanding", "-I", HERE / "include", "-I", GRAPHICS / "compositor",
        "-I", full.PROJECT / "malum-air2v3d/runtime", "-O2", "-fno-stack-protector", "-fno-builtin",
        "-DMALUM_CPU_ONLY=1", "-DMALUM_GRAPHICS_DIAGNOSTICS=0", "-fobjc-runtime=macosx-15.0", "-fno-objc-arc",
        "-fobjc-weak", "-fno-objc-msgsend-selector-stubs", "-fno-objc-msgsend-class-selector-stubs",
        "-c", full.SRC_M, "-o", device], check=True)
    sdk = output("xcrun", "--sdk", "macosx", "--show-sdk-path").strip()
    runtime = Path(output("xcrun", "clang", "-print-resource-dir").strip()) / "lib/darwin/libclang_rt.osx.a"
    subprocess.run([
        full.LD64_LLD, "-arch", "arm64", "-platform_version", "macos", "15.0", "15.0", "-fixup_chains", "-bundle",
        "-adhoc_codesign", "-S", "-exported_symbol", "_OBJC_CLASS_$_" + full.PRINCIPAL, device, back_end(device),
        *[tbd / name for name in full.TBDS], "-syslibroot", sdk, "-framework", "IOKit", "-framework",
        "CoreFoundation", "-lSystem", runtime, "-o", thin], check=True)

    (BUNDLE / "Contents/Info.plist").write_text(full.INFO_PLIST)
    exe = BUNDLE / "Contents/MacOS" / full.NAME
    full.WORK = WORK  # build_slices() keeps its intermediates there
    full.build_slices(thin, exe)
    exe.chmod(0o755)
    subprocess.run(["/usr/bin/codesign", "--force", "--sign", "-", "--timestamp=none", BUNDLE], check=True)
    subprocess.run(["/usr/bin/codesign", "--verify", "--strict", "--all-architectures", BUNDLE], check=True)
    full.BUNDLE = BUNDLE
    hashes = [full.bundle_cdhash(arch) for arch in ("arm64", "arm64e")]
    (BUNDLE.parent / "CDHASHES.txt").write_text("".join(h + "\n" for h in hashes))
    print(f"[METAL-CPU] {exe.stat().st_size} B, CDHashes {' '.join(hashes)} -> {BUNDLE}")


if __name__ == "__main__":
    main()
