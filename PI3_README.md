# ProjectMalum-Pi3

Experimental bare-metal **Raspberry Pi 3 (BCM2837 / Cortex-A53, ARMv8.0-A)** port of
[ProjectMalum](https://github.com/Cam396/ProjectMalum), booting Apple `macOS 27.2.1` (`26B131`,
`vma2`) in `qemu-system-aarch64 -M raspi3b` first toward a serial UART + 800x480 framebuffer
Darwin shell. On 27 Dec 2026 it also booted on a real Raspberry Pi 3 Model B (revision `a02082`) from a
microSD card, to the single-user `localhost:/ root#` prompt on an HDMI screen.

## What Makes Pi 3 Different From Pi 5

| Area | Pi 5 (upstream `Cam396/ProjectMalum`) | Pi 3 (`BCM2837` / Cortex-A53) |
| --- | --- | --- |
| CPU ISA | ARMv8.2-A (Cortex-A76) | ARMv8.0-A (no LSE, no LRCPC, no FP16 vector, no PAN/UAO/SSBS) |
| MMU Granule | Hardware 16 KiB (`TGran16=1`) | 4 KiB / 64 KiB only (`TGran16=0`), bridged by EL2 16K-on-4K Shadow MMU |
| Interrupt Controller | GIC-400 (GICv2) | BCM2837 ARM-local + ARMCTRL, bridged by EL2 `vgic_bcm2837.c` |
| RAM | 4 GiB / 8 GiB | 1 GiB (992 MiB usable below VideoCore IV reserve at `0x3E000000`) |

## Key Components Added (`malum-xlate/pi3/`)

- `pi3_layout.h` / `malum_el2_pi3.ld` / `malum_el2_pi3.S` / `malum_el2_pi3.c`:
  BCM2837 EL2 micro-hypervisor loaded at `0x00080000`.
- `shadow_mmu.h` / `shadow_mmu.c`:
  Coherent EL2 1:1 identity MMU + 4 KiB Stage-2 + 16 KiB-to-4 KiB Shadow Stage-1 page tables
  with fast-path `STR` and `STLR` emulation, bounded single-step sync, `TTBR1` sign-extended
  `TLBI VAAE1IS`, and `HVC 0x77770010` atomic LSE fallback for Stage-2 write-protected guest
  page tables.
- `vgic_bcm2837.h` / `vgic_bcm2837.c`:
  Software GICv2 virtualizer (`0x3FF00000` / `0x3FF01000`) with BCM2837 `CNTVIRQ` -> PPI 27
  relay via `HCR_EL2.IMO | VI` (masking physical `CNTVIRQ` until `GICC_EOIR` to prevent storms).
- `lse_common.h` / `lse_el1.S` / `lse_el1.c`:
  Pure ARMv8.0-A LSE (`CAS`, `CASP`, `SWP`, `LDADD`..`LDUMIN`) emulation using `ldaxr`/`stlxr`
  and `ldaxp`/`stlxp`. Each trap overwrites `ESR_EL1` in hardware, so code that takes an atomic
  between an exception and its `mrs ESR_EL1` needs its own fix (see `pi3_el1_shim.py`).
- `crypto_common.h` / `crypto_core.c` / `crypto_vregs.S`:
  Emulation of the ARMv8 Cryptography Extensions (AES, SHA-1, SHA-256, `PMULL` 64x64), which BCM2837
  lacks and corecrypto uses unconditionally. `lse_el1.c` runs it for the kernel and
  `malum_el1_shim.c` for user space. AES uses table lookups, so it is not constant-time.
- `bcm2837_hw.h` / `bcm2837_hw.c`:
  What a physical board needs and QEMU does not: PL011 on GPIO 14/15 at 115200, the firmware's RAM
  size, a CRC check of everything the firmware loaded, and an 800x480 HDMI screen with a small font for
  the hypervisor's own messages.
- `a53_errata.py`:
  Moves the kernel's 13 accesses hit by Cortex-A53 erratum 843419 to veneers in the `lse_el1` slot.
  User-space binaries are not patched.
- `pi3_el1_shim.py`:
  Compiles and injects the Cortex-A53 EL1/EL0 shim (`-mcpu=cortex-a53+nocrypto -DMALUM_PI3`)
  plus `lse_el1` and scans all injected binaries to reject accidental ARMv8.1+ and cryptography opcodes. Also makes
  XNU's `fleh_synchronous` and `fleh_serror` use the saved `ESR`/`FAR`/`ELR`, because recount's
  atomics trap on every entry from EL0 and overwrite `ESR_EL1` first.
- `boot_vma2_pi3_qemu.py`:
  Builds `vma2_el2_pi3.bin`, patches `DeviceTree.vma2macosap.bin` and `boot_args` (800x480x32
  framebuffer in text mode, `rd=disk0s1 -s`), and launches `qemu-system-aarch64 -M raspi3b`.

- `build_sd_pi3.py`:
  Writes the boot partition files for a physical board to `build/sdcard` (see below).

## Files for a Physical Raspberry Pi 3

`make sdcard` writes `config.txt`, `kernel8.img` (EL2), `malum.img` (trust cache, kernel, DeviceTree,
boot args and ramdisk, loaded at `0x02F04000` through `initramfs`) and a wiring guide, `README.txt`, to
`build/sdcard`. It never writes to a card. It also needs `bootcode.bin`, `start_cd.elf` and `fixup_cd.dat`
from [raspberrypi/firmware](https://github.com/raspberrypi/firmware/tree/stable/boot) in
`build/downloads/rpi-firmware`. The output contains Apple software: do not share it.

There are two versions, because XNU draws its console either on serial or on the screen:

- `make sdcard` (`CONSOLE=serial`): needs a 3.3 V serial adapter, takes input, shows nothing on HDMI.
- `make sdcard CONSOLE=screen`: draws the whole boot on HDMI at 800x480 (LCDWiki MPI5008), up to the shell
  prompt. Output only: there is no USB keyboard or touch driver. Failures in EL2 are drawn on red.

`build_sd_pi3.py --test` writes a version without macOS to `build/sdcard-test`. It draws colour bars and reports
on the activity light: one long blink, then 1 (800x480 set, HDMI answers), 2 (800x480 set, no HDMI answer),
3 (other mode, HDMI answers), 4 (other mode, no answer) or 5 (no framebuffer) short ones.

QEMU boots these files at the addresses in `config.txt`, with a 19.2 MHz timer and 16 MB for the GPU:

    -global cortex-a53-arm-cpu.cntfrq=19200000 -global bcm2835-peripherals.vcram-size=16777216

For the screen version use `vcram-size=33554432`: QEMU places the GPU's memory 16 MB higher than a board does.

## Minimal Changes Outside `malum-xlate/pi3/`

All Pi 5 defaults stay unchanged:

- `malum-xlate/malum_xlate.py`: added `--arch armv8` (`LDAPR* -> LDAR*`, `MSR PAN/UAO/SSBS` ->
  `NOP`, `MRS Xt, PAN` -> `MOV Wt, #0x400000`, `MRS Xt, UAO` -> `MOV Xt, XZR`).
- `malum-xlate/el0_translate.h` & `malum-xlate/malum_el1_shim.c`: `#ifdef MALUM_PI3` support for
  EL0 `LDAPR*`, `SSBS/PAN/UAO #imm`, and Tier 3 EL0 LSE (`CASP`/`CAS`/`SWP`/`LDOP`), plus
  `#ifndef __ARM_FEATURE_ATOMICS` fallback in `flagm_site_rewrite()`.
- `malum-xlate/fcma_fp.S`: `#ifdef MALUM_PI3` ARMv8.0 scalar `fcvt` fallback for 16-bit lanes.
- `malum-xlate/lse2_ops.S` & `malum-xlate/lse2_emulate.h`: `#ifdef MALUM_PI3` guards.
- `tests/test_xlate.py`: added unit tests for `--arch armv8` rewrites.

## Memory Layout (`0x00000000 .. 0x3EFFFFFF`)

| Range | Purpose |
| --- | --- |
| `0x0006F000 .. 0x0007F000` | Per-CPU EL2 stacks (4 x 16 KiB) |
| `0x00080000` | `vma2_el2_pi3.bin` EL2 entry |
| `0x00400000 .. 0x02E00000` | EL2 private arena (Stage-2, PT metadata, 39 MiB Shadow PT pool) |
| `0x02F04000` | TrustCache (`PI3_PHYS_BASE`) |
| `0x03004000` | `vma2_arm64_pi3_e.img` kernelcache |
| `0x07E00000` | Patched DeviceTree |
| `0x07E80000` | `boot_args` (800x480x32 framebuffer) |
| `0x08000000` | Optional 356 MiB APFS Restore RAMDisk |
| `0x3DB00000 .. 0x3DC00000` | Panic log (1 MiB) |
| `0x3DC00000 .. 0x3E000000` | Framebuffer (4 MiB) |
| `0x3F000000 .. 0x40FFFFFF` | BCM2837 MMIO + virtual GICv2 window (`0x3FF00000`/`0x3FF01000`) |

## Quick Start

Requires macOS Apple Silicon (or Linux with cross toolchain), `clang`, `python3`, and
`qemu-system-aarch64` with `raspi3b` support. Payloads live under `build/` (gitignored).

```sh
make test          # Run xlate unit tests
make audit         # Run repository hygiene audit
make xlate         # Translate vma2_raw.img -> vma2_arm64_pi3.img
make shim          # Compile & inject Cortex-A53 EL1/EL0 shim + LSE handler
make boot          # Boot kernel only in QEMU raspi3b
make boot-ramdisk  # Boot kernel + 356 MiB APFS Restore RAMDisk in QEMU raspi3b
```

## Verified Status (QEMU `raspi3b`)

- XNU `27.2.0` (`26B131`) boots through `pmap_startup` (~7-9 ms), `vm_page_bootstrap`,
  `vgic_bcm2837` timer IRQ delivery, `AppleImage4`, `AMFI`, `Sandbox`, `Quarantine`,
  `EndpointSecurity`, external TrustCache load, `AppleVPKeyStore`, and `AppleVirtualPlatformARMPE`.
- APFS Restore RAMDisk (`disk0s1` -> `disk1s1`, 91,136 blocks) mounts as root and runs
  `/sbin/launchd` in EL0, which enters single-user mode and starts `bash`. The root shell takes
  input over serial and runs `/bin/ls` and `/usr/bin/uname`. The prompt appears about 25 to 40 s
  into the boot. There is no dyld shared cache on the RAMDisk.
- Full Aqua/WindowServer/Metal desktop is outside the Pi 3 hardware envelope (1 GiB RAM and
  VideoCore IV).
- Cryptography: QEMU's `raspi3b` has the ARMv8 Cryptography Extensions, physical BCM2837 does not. The
  kernel also boots to the shell on a QEMU 11.1.2 copy patched to report and allow none
  (`ID_AA64ISAR0_EL1 = 0x10000`), and SHA-1/SHA-256 digests computed there in user space match stock
  QEMU's. `tests/test_pi3_crypto.py` compares every instruction with the host's real one. Boot and
  file access are slower this way, likely because signature checks then hash in software.
- Freed page tables: the guest does not tell EL2 when it frees one, so `shadow_mmu.c` checks on every write to a
  tracked page that a live root still links it, and otherwise stops tracking it. Shadow pages are reused
  once their table is unlinked. An unlinked page that nobody writes stays tracked, which is harmless.
- Real hardware: one Raspberry Pi 3 Model B boots `make sdcard CONSOLE=screen` to the shell prompt, which bash
  prints about 9 seconds into macOS's own clock. Only that boot is proven: no command has been typed on the
  board, nothing has run for long, and the serial version and the 3B+ are untested. QEMU does not model
  caches, so a cache or TLB maintenance fault could still show up only on a board. This board's `REVIDR_EL1`
  is `0x80`, bit 8 clear, so it does need the erratum 843419 fix.

## Attribution

Based on [Cam396/ProjectMalum](https://github.com/Cam396/ProjectMalum). See `LICENSE` and
`THIRD_PARTY_NOTICES.md`.
