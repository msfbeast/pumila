# SPDX-License-Identifier: MIT
"""Put tests/guest/smp_guest.c into a copy of the Restore RAMDisk, and its hash into a copy of the trust cache."""

import hashlib
import json
from pathlib import Path
import plistlib
import re
import struct
import subprocess

SOURCE = Path(__file__).resolve().parents[2] / "tests/guest/smp_guest.c"


def add_to_trustcache(module: bytes, cdhash: bytes) -> bytes:
    """MODULE is a raw version 1 or 2 trust cache: version, UUID, count, then entries sorted by hash."""
    version, count = struct.unpack_from("<I16xI", module)
    size = {1: 22, 2: 24}[version]
    if len(module) != 24 + count * size or len(cdhash) != 20:
        raise ValueError("unexpected trust cache layout")
    entries = [module[i : i + size] for i in range(24, len(module), size)]
    entries = [e for e in entries if e[:20] != cdhash] + [cdhash + bytes([2]) + bytes(size - 21)]
    return module[:20] + struct.pack("<I", len(entries)) + b"".join(sorted(entries))


def build(cache: Path, ramdisk: Path) -> tuple[Path, bytes]:
    """The RAMDisk copy and the program's code hash. Built again only if the program or the RAMDisk changed."""
    cache.mkdir(parents=True, exist_ok=True)
    image, record = cache / "ramdisk_test.raw", cache / "ramdisk_test.json"
    stat = ramdisk.stat()
    key = [hashlib.sha256(SOURCE.read_bytes()).hexdigest(), stat.st_size, stat.st_mtime_ns]
    if image.exists() and record.exists():
        saved = json.loads(record.read_text())
        if saved["key"] == key:
            return image, bytes.fromhex(saved["cdhash"])
    record.unlink(missing_ok=True)
    program = cache / "smp_guest"
    subprocess.run(
        ["xcrun", "clang", "-arch", "arm64", "-mmacosx-version-min=14.0", "-O2", "-Wall", "-Wextra", "-Werror"]
        + ["-o", program, SOURCE],
        check=True,
    )
    signature = subprocess.run(["codesign", "-dvvv", program], check=True, capture_output=True, text=True).stderr
    cdhash = re.search(r"^CDHash=([0-9a-f]{40})$", signature, re.M).group(1)
    subprocess.run(["cp", "-c", ramdisk, image], check=True)
    mount = cache / "mnt"
    mount.mkdir(exist_ok=True)
    attached = subprocess.run(
        ["hdiutil", "attach", "-plist", "-nobrowse", "-owners", "off", "-mountpoint", mount]
        + ["-imagekey", "diskimage-class=CRawDiskImage", image],
        check=True,
        capture_output=True,
    ).stdout
    device = plistlib.loads(attached)["system-entities"][0]["dev-entry"]
    try:
        target = mount / "usr/bin/smp_guest"
        target.write_bytes(program.read_bytes())
        target.chmod(0o755)
    finally:
        subprocess.run(["hdiutil", "detach", device], check=True, capture_output=True)
    record.write_text(json.dumps({"key": key, "cdhash": cdhash}) + "\n")
    return image, bytes.fromhex(cdhash)
