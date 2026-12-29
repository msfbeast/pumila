#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""shrink.py TRIMMED OUT: resize the macOS container of a trimmed clone (trim*.img), then lay out a new 12 GiB disk with
the same partition ids: the macOS partition block for block, then the iSC partition block for block."""

import os, sys, time, uuid
from pathlib import Path
from disklib import LITE, REPO, Image, pl, run

sys.path.insert(0, str(REPO / "malum-xlate"))
import gpt  # noqa: E402

src, out = [Path(x).resolve() for x in sys.argv[1:3]]
if src.parent != LITE or out.parent != LITE or not src.match("trim-*.img") or out.exists():
    raise SystemExit("Expected a trim-*.img clone and unused output under build/lite")
if not src.is_file() or src.stat().st_nlink != 1 or out.is_symlink():
    raise SystemExit("Invalid image or output path")
SIZE = 12 << 30
t0 = time.time()


def say(*a):
    print(f"[{time.time() - t0:4.0f}s]", *a, flush=True)


def parts():
    with src.open("rb") as f:
        return gpt.partitions(f)


P = parts()
say(P)
mac, isc = sorted(P, key=lambda p: p["first_lba"])
n_isc = isc["last_lba"] + 1 - isc["first_lba"]
first = 2048
il = (SIZE // 512 - 34 - n_isc) // 2048 * 2048
room = (il - first) * 512
assert mac["first_lba"] == first
say("macOS partition gets", room)
i = Image(src)
try:
    p1 = i.disk + "s1"
    before = pl("diskutil", "info", "-plist", i.disk + "s2")["TotalSize"]
    i.container(p1)
    if pl("diskutil", "info", "-plist", p1)["TotalSize"] > room:
        say(run("diskutil", "apfs", "resizeContainer", p1, f"{room}B")[-900:])
    assert pl("diskutil", "info", "-plist", i.disk + "s2")["TotalSize"] == before
    c = i.container(p1)
    say("container", c["CapacityCeiling"], "free", c["CapacityFree"])
finally:
    i.detach()
P = parts()
say(P)
mac2, isc2 = sorted(P, key=lambda p: p["first_lba"])
assert (isc2["first_lba"], isc2["last_lba"], isc2["guid"]) == (isc["first_lba"], isc["last_lba"], isc["guid"])
n = mac2["last_lba"] + 1 - first
assert n <= il - first


def copy(s, d, frm, to, k):
    o = 0
    s.seek(frm)
    while o < k:
        b = s.read(min(4 << 20, k - o))
        assert b
        if b.count(0) != len(b):
            d.seek(to + o)
            d.write(b)
        o += len(b)


with src.open("rb") as s, out.open("x+b") as d:
    d.truncate(SIZE)
    s.seek(512 + 56)
    disk_guid = s.read(16)
    gpt.write_table(
        d,
        SIZE // 512,
        [
            dict(type=mac2["type"], guid=mac2["guid"], first_lba=first, last_lba=first + n - 1, name="macOS"),
            dict(type=isc["type"], guid=isc["guid"], first_lba=il, last_lba=il + n_isc - 1, name="iSC"),
        ],
        uuid.UUID(bytes_le=disk_guid),
    )
    copy(s, d, first * 512, first * 512, n * 512)
    copy(s, d, isc["first_lba"] * 512, il * 512, n_isc * 512)
    d.flush()
    os.fsync(d.fileno())
with out.open("rb") as f:
    say(gpt.partitions(f))
assert out.stat().st_size == SIZE
say("done", out)
