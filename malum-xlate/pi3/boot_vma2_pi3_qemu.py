#!/usr/bin/env python3
"""Build malum_el2_pi3.bin, patch DeviceTree.vma2macosap + boot_args for BCM2837 (QEMU raspi3b),
and boot macOS 27.2.1 (26B131) kernelcache.release.vma2 under QEMU raspi3b."""
from __future__ import annotations

import argparse
import json
import os
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

SRC = Path(__file__).resolve().parent
XLATE_DIR = SRC.parent
REPO_ROOT = XLATE_DIR.parent
sys.path.insert(0, str(XLATE_DIR))

from appledt import DeviceTree, Property  # noqa: E402
import guest_test  # noqa: E402
import clang_tools  # noqa: E402
from nvram import NVRAMBootSpec, empty_bank  # noqa: E402

WORK = Path(os.environ.get("MALUM_WORK_DIR", REPO_ROOT / "build/work"))
DOWNLOADS = Path(os.environ.get("MALUM_DOWNLOADS_DIR", REPO_ROOT / "build/downloads/macos27-27.2.1-26B131"))
DT_IN = DOWNLOADS / "DeviceTree.vma2macosap.bin"
KC_DEFAULT = WORK / "vma2_arm64_pi3_e.img"
TC_DEFAULT = REPO_ROOT / "build/macos27-rootfs/141-12288-179.dmg.trustcache"
RD_DEFAULT = WORK / "ramdisk_gpt.raw"

# Must match pi3_layout.h
PHYS_BASE = 0x02F04000
VIRT_BASE = 0xFFFFFE0006F04000
TC_PA = 0x02F04000
KC_PA = 0x03004000
DT_PA = 0x07E00000
BA_PA = 0x07E80000
RD_PA = 0x08000000

MEM_TOP = 0x3E000000
FB_SIZE = 0x00400000
PANIC_SIZE = 0x00100000
FB_PA = MEM_TOP - FB_SIZE
PANIC_PA = FB_PA - PANIC_SIZE
MANAGED_MEM = PANIC_PA - PHYS_BASE
DRAM_SIZE = MANAGED_MEM + PANIC_SIZE

ARM_IO_BASE = 0x3F000000
UART0_OFF = 0x00201000
SYS_TIMER_OFF = 0x00003000
VGICD_OFF = 0x00F00000
VGICC_OFF = 0x00F01000


def unwrap_tc(raw_tc: bytes) -> bytes:
    if len(raw_tc) >= 4 and struct.unpack_from("<I", raw_tc, 0)[0] in (1, 2):
        return raw_tc
    if raw_tc[:1] == b"\x30":
        from extract_ipsw import unwrap_im4p
        return unwrap_im4p(raw_tc)
    return raw_tc


def build_el2(work: Path, out_name: str = "vma2_el2_pi3.bin", extra_flags: tuple[str, ...] = ()) -> bytes:
    el2_work = work / ("el2_pi3_sd" if "-DMALUM_PI3_SD" in extra_flags else "el2_pi3")
    el2_work.mkdir(parents=True, exist_ok=True)
    sources = [SRC / "malum_el2_pi3.S", SRC / "malum_el2_pi3.c", SRC / "shadow_mmu.c", SRC / "vgic_bcm2837.c",
               SRC / "bcm2837_hw.c", SRC / "sd_disk.c", SRC / "profile.c", SRC / "card_file.c",
               SRC / "card_log.c"]
    flags = [
        "-ffreestanding", "-nostdlib", "-Os", "-Wall", "-Wextra", "-Werror",
        "-mcpu=cortex-a53", "-mgeneral-regs-only", "-mstrict-align",
        f"-I{SRC}", *extra_flags,
    ]
    script = (SRC / "malum_el2_pi3.ld").read_text()
    if clang_tools.enabled():
        linked = clang_tools.build(el2_work, sources, flags, script)
        blob = linked.binary()
        (work / "el2_symbols.json").write_text(json.dumps(linked.symbols, indent=1, sort_keys=True) + "\n")
    else:
        elf = el2_work / "malum_el2_pi3.elf"
        binf = el2_work / "malum_el2_pi3.bin"
        subprocess.run([
            "aarch64-linux-gnu-gcc", *flags, "-Wl,-T," + str(SRC / "malum_el2_pi3.ld"),
            *map(str, sources), "-o", str(elf),
        ], check=True)
        subprocess.run(["aarch64-linux-gnu-objcopy", "-O", "binary", str(elf), str(binf)], check=True)
        blob = binf.read_bytes()
    out = work / out_name
    out.write_bytes(blob)
    return blob


ROOT_MATCH_SYSTEM = (b"<dict><key>IOProviderClass</key><string>AppleAPFSVolume</string><key>IOPropertyMatch</key>"
                     b"<dict><key>Role</key><array><string>System</string></array></dict></dict>\x00")


def patch_devicetree(tc_len: int, rd_sz: int, freq_hz: int, root_volume: str | None = None, *, display: bool = False) -> bytes:
    dt = DeviceTree(DT_IN.read_bytes())
    dt.resolve_placeholders()

    dt.set_u32("/device-tree", "clock-frequency", freq_hz)
    dt.set("/device-tree", "platform-name", b"vma2macos\x00")
    dt.put_u64("/device-tree/chosen", "dram-base", PHYS_BASE)
    dt.put_u64("/device-tree/chosen", "dram-size", DRAM_SIZE)
    dt.put("/device-tree/chosen", "dram-type", b"LPDDR2\x00")
    dt.put("/device-tree/chosen", "random-seed", os.urandom(256))
    dt.put("/device-tree/chosen", "protected-data-access", bytes(4))
    dt.put("/device-tree/chosen", "sepfw-load-at-boot", bytes(4))
    dt.nodes.get("/device-tree/defaults", {}).pop("has-xart", None)
    dt.nodes.get("/device-tree/defaults", {}).pop("force-sep-nonce", None)
    dt.nodes.get("/device-tree/filesystems-props", {}).pop("isc_size", None)

    nv_spec = NVRAMBootSpec(format="chrp-v2", bank_size=0x4000, bank_count=1, common_end=0x2000)
    bank = empty_bank(nv_spec)
    dt.put("/device-tree/chosen", "nvram-proxy-data", bank)
    dt.put("/device-tree/chosen", "nvram-bank-size", struct.pack("<I", 0x4000))
    dt.put("/device-tree/chosen", "nvram-bank-count", struct.pack("<I", 1))
    dt.put("/device-tree/chosen", "nvram-current-bank", struct.pack("<I", 0))
    dt.put("/device-tree/chosen", "nvram-total-size", struct.pack("<I", 0x4000))

    dt.set("/device-tree/memory", "reg", struct.pack("<QQ", PHYS_BASE, MANAGED_MEM))
    dt.set("/device-tree/pram", "reg", struct.pack("<QQ", PANIC_PA, PANIC_SIZE))
    dt.set("/device-tree/chosen", "embedded-panic-log-size", struct.pack("<I", PANIC_SIZE))
    dt.put("/device-tree/chosen/memory-map", "TrustCache", struct.pack("<QQ", TC_PA, tc_len))
    dt.put("/device-tree/chosen/memory-map", "Framebuffer", struct.pack("<QQ", FB_PA, FB_SIZE))

    if rd_sz:
        dt.put("/device-tree/chosen", "boot-ramdmg-size", struct.pack("<Q", rd_sz))
        dt.put("/device-tree/chosen", "boot-ramdmg-extents", struct.pack("<QQ", RD_PA, rd_sz))
        dt.put("/device-tree/chosen", "apfs-preboot-uuid", b"D10C5F4D-49C2-499F-96A2-16C7463AC473\x00")

    dt.set("/device-tree/product", "product-name", b"Raspberry Pi 3\x00")
    dt.set("/device-tree/product", "product-description", b"Raspberry Pi 3 running Project Malum\x00")
    dt.put("/device-tree/product", "product-soc-name", b"Broadcom BCM2837\x00")

    if "/device-tree/product/util" in dt.nodes:
        dt.children["/device-tree/product"].remove("/device-tree/product/util")
        del dt.nodes["/device-tree/product/util"]

    for i in range(4, 32):
        p_cpu = f"/device-tree/cpus/cpu{i}"
        if p_cpu in dt.nodes:
            del dt.nodes[p_cpu]
            if p_cpu in dt.children.get("/device-tree/cpus", []):
                dt.children["/device-tree/cpus"].remove(p_cpu)
    for i in range(4):
        p_cpu = f"/device-tree/cpus/cpu{i}"
        dt.set(p_cpu, "timebase-frequency", struct.pack("<Q", freq_hz))
        dt.set(p_cpu, "clock-frequency", struct.pack("<Q", 1200000000))
        dt.set(p_cpu, "fixed-frequency", struct.pack("<Q", freq_hz))
        dt.set(p_cpu, "state", b"running\x00" if i == 0 else b"waiting\x00")

    dt.set("/device-tree/arm-io", "ranges", struct.pack("<QQQ", 0, ARM_IO_BASE, 0x02000000))
    dt.set("/device-tree/arm-io/uart0", "reg", struct.pack("<QQ", UART0_OFF, 0x1000))
    dt.set("/device-tree/arm-io/gic", "compatible", b"ARM,gicv2\x00")
    dt.set("/device-tree/arm-io/gic", "reg", struct.pack("<QQQQ", VGICD_OFF, 0x1000, VGICC_OFF, 0x2000))
    dt.set("/device-tree/arm-io/pl031-rtc", "reg", struct.pack("<QQ", SYS_TIMER_OFF, 0x1000))

    for drop in ("pcie", "aes", "avp-ctrr", "avp-rtc", "avp-sealed-registers", "gfx",
                 "pl061-buttons", "pvpanic", "iosurface-mapper"):
        dp = f"/device-tree/arm-io/{drop}"
        if dp in dt.children.get("/device-tree/arm-io", []):
            dt.children["/device-tree/arm-io"].remove(dp)
            del dt.nodes[dp]
    if "/device-tree/port-virtual-1" in dt.children.get("/device-tree", []):
        dt.children["/device-tree"].remove("/device-tree/port-virtual-1")
        del dt.nodes["/device-tree/port-virtual-1"]

    if root_volume:
        # macOS starts from boot-uuid if it is there, before rd=, and Recovery's prebootensurer needs it.
        # It must be the volume's own UUID.
        dt.put("/device-tree/chosen", "boot-uuid", root_volume.encode() + b"\x00")
        dt.put("/device-tree/chosen", "root-matching", ROOT_MATCH_SYSTEM)
    if display:
        # For the kernel with the display driver. IOMobileFramebuffer.framework counts the screens here; without
        # this node WindowServer runs with none and never opens the driver.
        disp = "/device-tree/arm-io/disp0"
        dt.nodes[disp] = {"name": Property("name", b"disp0\x00"),
                          "device_type": Property("device_type", b"display-subsystem\x00"),
                          "compatible": Property("compatible", b"malum,pi3-display\x00")}
        dt.children.setdefault("/device-tree/arm-io", []).append(disp)
        dt.children[disp] = []
    return dt.serialize()


def build_boot_args(dt_len: int, top_kd: int, extra_args: str, serial: bool = True, *, cpus: int = 1) -> bytes:
    if type(cpus) is not int or cpus not in (1, 2, 4) or any(a.startswith("cpus=") for a in extra_args.split()):
        raise ValueError("expected one CPU count (1, 2 or 4)")
    ba = bytearray(0x1000)
    struct.pack_into("<HH", ba, 0, 2, 2)
    struct.pack_into("<QQQQ", ba, 8, VIRT_BASE, PHYS_BASE, MANAGED_MEM, top_kd)
    # 800x480x32 matching Perch LCDWiki MPI5008 HDMI panel
    # The second field is the display mode: 0 makes XNU draw its boot text.
    struct.pack_into("<6Q", ba, 40, FB_PA, 0, 800 * 4, 800, 480, 32)
    dt_va = VIRT_BASE + (DT_PA - PHYS_BASE)
    struct.pack_into("<Q", ba, 0x60, dt_va)
    struct.pack_into("<I", ba, 0x68, dt_len)
    cmdline = f"debug=0x14e serial={3 if serial else 0} -v -noprogressonce keepsyms=1 -vm_compressor_wk_sw cpus={cpus} {extra_args}".strip().encode()
    if len(cmdline) > 1023:
        raise SystemExit("cmdline too long")
    ba[0x6C : 0x6C + len(cmdline)] = cmdline
    struct.pack_into("<Q", ba, 0x470, 0)
    struct.pack_into("<Q", ba, 0x478, DRAM_SIZE)
    return bytes(ba)


def build_trustcache(work: Path, extra_cdhash: bytes = b"") -> Path:
    raw_tc = unwrap_tc(TC_DEFAULT.read_bytes())
    if extra_cdhash:
        raw_tc = guest_test.add_to_trustcache(raw_tc, extra_cdhash)
    path = work / "pi3_trustcache.ext"
    path.write_bytes(struct.pack("<II", 1, 8) + raw_tc if struct.unpack_from("<I", raw_tc, 0)[0] in (1, 2) else raw_tc)
    return path


def build_tables(tc_len: int, rd_sz: int, freq_hz: int, serial: bool = True, *, cpus: int = 1) -> tuple[bytes, bytes]:
    """The DeviceTree and boot_args blobs."""
    top_kd = (((RD_PA + rd_sz) if rd_sz else (BA_PA + 0x10000)) + 0x3FFFFF) & ~0x3FFFFF
    dt_blob = patch_devicetree(tc_len, rd_sz, freq_hz)
    return dt_blob, build_boot_args(len(dt_blob), top_kd, "rd=disk0s1 -s" if rd_sz else "", serial, cpus=cpus)


def build_smp_kernel(work: Path) -> Path:
    # The ordinary kernel contains a uniprocessor fallback for split atomics.
    kc = work / "smp.img"
    subprocess.run([sys.executable, str(SRC / "pi3_el1_shim.py"), "--smp", "--work-dir", work,
                    "--kc-in", WORK / "vma2_arm64_pi3.img", "--kc-out", kc], check=True)
    return kc


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--kc", type=Path, default=KC_DEFAULT)
    ap.add_argument("--with-ramdisk", action="store_true")
    ap.add_argument("--timeout", type=int, help="boot deadline in seconds")
    ap.add_argument("--freq-hz", type=int, default=62500000)
    ap.add_argument("--cpus", type=int, choices=(1, 2, 4), default=1)
    ap.add_argument("--probe-secondary", action="store_true", help="stop at secondary EL2 initialization")
    ap.add_argument("--stress-seconds", type=int, help="verify the shell with repeated fork, allocation and arithmetic checks")
    ap.add_argument("--workers", type=int, choices=(1, 2, 4), help="fixed worker count for comparisons (default: CPUs)")
    args = ap.parse_args()
    if args.workers and args.stress_seconds is None:
        ap.error("--workers requires --stress-seconds")
    if args.stress_seconds is not None and (args.stress_seconds < 0 or not args.with_ramdisk or args.probe_secondary):
        ap.error("stress requires a normal RAMDisk boot and nonnegative duration")
    if args.timeout is None:
        args.timeout = 60 if args.stress_seconds is not None else 10
    if args.timeout < 1:
        ap.error("--timeout must be positive")
    if args.probe_secondary and (args.cpus != 2 or not args.with_ramdisk):
        ap.error("secondary probe requires --cpus 2 --with-ramdisk")
    if args.cpus > 1 and not args.with_ramdisk:
        ap.error("secondary CPUs currently require a RAMDisk boot")
    if args.cpus > 1 and not args.probe_secondary and args.kc != KC_DEFAULT:
        ap.error("SMP requires the aligned-atomics shim built from the translated kernel")

    work = WORK
    if args.cpus > 1 or args.stress_seconds is not None:
        parent = WORK / "smp" / str(args.cpus)
        parent.mkdir(parents=True, exist_ok=True)
        work = Path(tempfile.mkdtemp(prefix="probe-" if args.probe_secondary else "boot-", dir=parent))
    work.mkdir(parents=True, exist_ok=True)
    flags = ()
    if args.probe_secondary:
        flags = ("-DPI3_SECONDARY_PROBE",)
    elif args.cpus > 1:
        flags = (f"-DPI3_CPUS={args.cpus}",)
        args.kc = build_smp_kernel(work)
    el2_blob = build_el2(work, extra_flags=flags)
    print(f"[PI3-BUILD] vma2_el2_pi3.bin: {len(el2_blob)} bytes")

    ramdisk, cdhash = RD_DEFAULT, b""
    if args.stress_seconds is not None:
        ramdisk, cdhash = guest_test.build(WORK / "smp/guest", RD_DEFAULT)
    tc_path = build_trustcache(work, cdhash)
    rd_sz = ramdisk.stat().st_size if args.with_ramdisk else 0
    dt_blob, ba_blob = build_tables(tc_path.stat().st_size, rd_sz, args.freq_hz, cpus=args.cpus)
    dt_path = work / "vma2_pi3.dt"
    dt_path.write_bytes(dt_blob)
    ba_path = work / "vma2_pi3_boot_args.bin"
    ba_path.write_bytes(ba_blob)

    cmd = [
        "qemu-system-aarch64",
        "-M", "raspi3b",
        "-display", "none",
        "-serial", "stdio",
        "-kernel", str(work / "vma2_el2_pi3.bin"),
        "-device", f"loader,file={tc_path},addr={TC_PA:#x},force-raw=on",
        "-device", f"loader,file={args.kc},addr={KC_PA:#x},force-raw=on",
        "-device", f"loader,file={dt_path},addr={DT_PA:#x},force-raw=on",
        "-device", f"loader,file={ba_path},addr={BA_PA:#x},force-raw=on",
    ]
    if rd_sz:
        cmd += ["-device", f"loader,file={ramdisk},addr={RD_PA:#x},force-raw=on"]

    log_path = work / "qemu_pi3.log"
    print(f"[QEMU-PI3] Booting {args.kc.name} on raspi3b (timeout {args.timeout}s, log={log_path})...", flush=True)
    if args.stress_seconds is not None:
        import smp_check
        smp_check.run(cmd, log_path, args.cpus, args.stress_seconds, args.timeout, args.kc, ramdisk,
                      args.workers or args.cpus)
        return
    with open(log_path, "wb") as lf:
        try:
            subprocess.run(cmd, timeout=args.timeout, stdin=subprocess.DEVNULL, stdout=lf, stderr=subprocess.STDOUT, check=True)
        except subprocess.TimeoutExpired:
            pass
    try:
        os.set_blocking(sys.stdout.fileno(), True)
    except OSError:
        pass
    raw_log = log_path.read_bytes().decode("utf-8", errors="replace").replace("\0", "").replace("\r", "")
    lines = raw_log.splitlines()
    if len(lines) > 160:
        sys.stdout.write("\n".join(lines[:50]) + "\n")
        sys.stdout.write(f"... ({len(lines) - 110} middle lines omitted; see {log_path}) ...\n")
        sys.stdout.write("\n".join(lines[-60:]) + "\n")
    else:
        sys.stdout.write(raw_log + "\n")
    sys.stdout.flush()
    if args.probe_secondary:
        if "[PI3-SMP] CPU1 reached EL2 with translation enabled" not in raw_log or "panic(" in raw_log:
            raise SystemExit(f"secondary CPU checkpoint failed; see {log_path}")
    elif args.with_ramdisk and ("localhost:/ root#" not in raw_log or "panic(" in raw_log or
                                "[PI3-EL2 SYNC]" in raw_log or "[PI3-EL2 UNHANDLED]" in raw_log):
        raise SystemExit(f"RAMDisk failed to reach a healthy root prompt; see {log_path}")


if __name__ == "__main__":
    main()
