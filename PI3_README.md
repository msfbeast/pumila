# Pumila · Pi 3 engineering guide

> **Source preview.** This document records individual bring-up stages. "Start from nothing" goes from Apple's
> restore file to a root shell, and on to the desktop and a card image. The Pi 5 installer is separate.

macOS 27.2.1 (`26B131`) on a **Raspberry Pi 3 Model B**: four Cortex-A53 cores and 1 GB of RAM. It runs on the board itself,
with no Linux underneath and no remote desktop. A small hypervisor stands in for the processor features the Pi 3 lacks,
and the CPU draws the whole desktop.

This is an experimental port of [Project Malum](https://github.com/Cam396/ProjectMalum), which brought macOS to the
Raspberry Pi 5. Most of what makes it possible is theirs: see [Credits](#credits).

> **There is no Apple software here, and no image to download.** You fetch macOS from Apple yourself. What you build
> contains Apple's software, so don't share it. Apple's licence allows macOS only on Apple hardware; check what applies
> to you before you use this.

## What works

Seen on one board (revision `a02082`), on 28 and 29 Dec 2026:

| | |
| --- | --- |
| Works | Desktop, Dock, Finder, Calculator, Control Center, Safari's start page, a wired USB mouse, HDMI, one or four cores |
| Slow | On four cores the wallpaper takes about 3 min 25 s from the kernel's start, and Calculator 60 to 90 s to open |
| Doesn't work | Network, sound, graphics acceleration |
| Longest run | 67 minutes, no faults |
| Not seen on a board | Keyboard, a clean shutdown, the Pi 3B+, two cores |
| Known faults | No icon on the Utilities folder, thin lines in Calculator, the menu bar can hide until an app opens |

**What you can rebuild from this repository:** all of it, from Apple's restore file: the kernels, the desktop disk and
the card image. So far that has been done on one Mac, and the rebuilt disk has run on
one board for 13 minutes, without faults. The other board results are from an earlier disk, made in many small steps that
the scripts now do in one go.

## Start from nothing

You need an Apple silicon Mac with Xcode's command line tools, Python 3.11 or later, and QEMU with `raspi3b`
(`brew install qemu`; checked with 11.1.2). `make help` lists every target.

1. Download `UniversalMac_27.2.1_26B131_Restore.ipsw` (25.6 GB) from Apple. The address is `IPSW_URL` in
   `malum-xlate/fetch_macos27_rootfs.py`.
2. Unpack the kernel, DeviceTree, trust caches and RAM disk into `build/`:

   ```sh
   python3 malum-xlate/extract_ipsw.py /path/to/UniversalMac_27.2.1_26B131_Restore.ipsw --ramdisk
   ```
3. Build, and boot to a root shell in QEMU:

   ```sh
   make xlate shim
   make boot-ramdisk          # one core
   make boot-ramdisk CPUS=4   # four cores
   ```
4. For a board, put `bootcode.bin`, `start_cd.elf` and `fixup_cd.dat` from
   [raspberrypi/firmware](https://github.com/raspberrypi/firmware/tree/stable/boot) in `build/downloads/rpi-firmware`,
   run `make sdcard CONSOLE=screen`, and copy `build/sdcard` to a FAT32 card. Nothing here ever writes to a card.

### The desktop

This also needs LLVM and `liblzfse` (`brew install llvm lld lzfse`), about 100 GB of free space on an APFS volume (the
images share most of it, so less is really used), and the firmware files of step 4 for the card image.

1. Unpack and decrypt the three system images (about 20 GB, needs the network for Apple's keys):

   ```sh
   python3 malum-xlate/extract_ipsw.py /path/to/UniversalMac_27.2.1_26B131_Restore.ipsw --images --decrypt
   ```
2. Build the disk and the card image. It took 50 minutes on an M3 Max, 42 of them
   for the setup and the first login in QEMU. Keep the Mac awake, with its lid open:

   ```sh
   make xlate desktop
   ```
3. Try it in QEMU before you write a card. Four cores show the wallpaper after about ten minutes:

   ```sh
   python3 malum-xlate/pi3/desktop_image/qemu.py card try build/lite/card.img --four
   python3 malum-xlate/pi3/desktop_image/qemu.py shot try now.png    # in another terminal; the picture is in build/lite/work/runs/try
   ```

`make desktop` runs `desktop_image/all.sh`. Repeat the command after a stop with the same inputs and source.
The build checks the kernel and atomics records, verifies the full desktop before publishing or reusing it,
and checks the card and its inputs on reuse. A failed shrink or verification leaves a separate working image.
Do not rename it to `desktop.img`. If a lock, partial output or missing checksum blocks a retry, first confirm
no builder is running and no images are mounted. Exclude `build/` from IDE or Spotlight indexing so scanners
do not hold mounted volumes under `build/lite/work/` busy during `umount`. Keep the failed build for inspection and use a fresh checkout
for a new build. Do the same after changing source, firmware or Apple inputs. Older builds lack the new records.

The steps:

| Result | Made by |
| --- | --- |
| `build/work/desktop1.img`, `desktop4.img` | `make desktop-kernels`: the kernels for one core and four, with the display, SD card and USB mouse drivers |
| `build/malum-metal-cpu/` | `make metal-cpu`: the Metal plug-in that draws with the CPU |
| `raw.img`, `desktop.tc`, `desktop.uuid` | `create.py disk`: Apple's System volume copied block for block, the volumes around it, Apple's shared libraries (each file compared after copying), and one trust cache for all of it and the plug-in |
| `ready.img` | `create.py setup`: boots a copy in QEMU to a root shell and runs `setup.sh` in it. That sets the owners, adds the user, installs the plug-in, and takes most services, apps and languages out of the way |
| `base.img` | `create.py login`: boots a copy of that until the user has logged in once. The first login fills the app catalogue, which takes long, and sets a flag that would keep the Dock and Finder away for good, because Setup Assistant is off. The step clears the flag and shuts down |
| `work.img` | `desktop_cache.py`: the shared libraries compressed (see "Desktop storage experiment") |
| `desktop.img` | `make.sh` and `verify.py`: the 12 GiB disk, compared with `base.img` |
| `atomics.bin`, `card.img` | `create.py atomics` and `build_card_pi3.py` |

`services.py` says which services stay on, and why. The user is `pi`, logged in by itself; the password is random, in
`build/lite/account.txt`. `start.sh` runs at every start as root and also runs whatever is typed on the serial console, which
is how the tests drive the desktop. Anyone with a cable on the serial pins therefore has a root shell: leave it out for
anything but experiments.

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

## Verified Status (QEMU `raspi3b`)

- XNU `27.2.0` (`26B131`) boots through `pmap_startup` (~7-9 ms), `vm_page_bootstrap`,
  `vgic_bcm2837` timer IRQ delivery, `AppleImage4`, `AMFI`, `Sandbox`, `Quarantine`,
  `EndpointSecurity`, external TrustCache load, `AppleVPKeyStore`, and `AppleVirtualPlatformARMPE`.
- APFS Restore RAMDisk (`disk0s1` -> `disk1s1`, 91,136 blocks) mounts as root and runs
  `/sbin/launchd` in EL0, which enters single-user mode and starts `bash`. The root shell takes
  input over serial and runs `/bin/ls` and `/usr/bin/uname`. The prompt appears about 25 to 40 s
  into the boot. There is no dyld shared cache on the RAMDisk.
- Graphics: WindowServer starts and draws, in QEMU and on a real board. See "Graphics".
- Cryptography: QEMU's `raspi3b` has the ARMv8 Cryptography Extensions, physical BCM2837 does not. The
  kernel also boots to the shell on a QEMU 11.1.2 copy patched to report and allow none
  (`ID_AA64ISAR0_EL1 = 0x10000`), and SHA-1/SHA-256 digests computed there in user space match stock
  QEMU's. `tests/test_pi3_crypto.py` compares every instruction with the host's real one. Boot and
  file access are slower this way, likely because signature checks then hash in software.
- Freed page tables: the guest does not tell EL2 when it frees one, so `shadow_mmu.c` checks on every write to a
  tracked page that a live root still links it, and otherwise stops tracking it. Shadow pages are reused
  once their table is unlinked. An unlinked page that nobody writes stays tracked, which is harmless.
- Real hardware: one Raspberry Pi 3 Model B boots `make sdcard CONSOLE=screen` to the shell prompt, which bash
  prints about 9 seconds into macOS's own clock. The desktop card runs on it too (see "On a real board"). The longest
  run so far is about 22 minutes, and the serial version and the 3B+ are untested. QEMU does not model caches, so a
  cache or TLB maintenance fault could still show up only on a board. This board's `REVIDR_EL1`
  is `0x80`, bit 8 clear, so it does need the erratum 843419 fix.

## Graphics

An experiment. It began in QEMU, with a trimmed copy of the macOS Recovery system on an emulated SD card. On four
cores WindowServer sets up the 800x480 screen, macOS starts its graphical session, and Recovery's startup screen (Boot
Picker: Options, Shut Down, Restart) is complete about nine minutes into the boot. A click on Options and
Continue starts the Language Chooser, which is drawn in full about four minutes later. A click on a language selects it,
though the screen may take several seconds to show it. Recovery has not run on a real board.

**The desktop** uses a prepared 27.2.1 system with most background services off. In historical QEMU runs,
automatic login reached the wallpaper, menu bar and Dock in roughly 8–12 minutes on four cores and 30–40 minutes
on one. These are emulator timings. The physical Model B reached the desktop on one and four cores with the
12 GiB image. The [test record](malum-xlate/pi3/desktop_image/RESULTS.md) separates these runs from later rebuilds.
WindowServer hands the pointer to the display driver as a layer of its own; the Pi 3 has no hardware plane for
it here, so the driver draws it over the finished frame (`cursor::Painter` in `malum-kext/display_scanout.hpp`).
The [image tools](malum-xlate/pi3/desktop_image/) make the disk (see "Start from nothing"). Known faults: the Utilities folder has no icon, thin
diagonal lines and unevenly shaded buttons show in Calculator, and everything is slow.

- `make gui` adds the display driver from `malum-kext/` to the kernel; `malum_pi3=1` starts it. It copies each frame
  WindowServer submits to the firmware's framebuffer, converting from 16-bit floats, and never touches Pi 5 hardware.
- `malum-metal/cpu/build_cpu_plugin.py` builds a Metal plug-in without its GPU half. WindowServer needs a Metal device,
  and this one draws on the CPU. Other programs get none. QuartzCore draws a window with a border in steps: its shape
  into one texture, the shape's outline (`brim_*` shaders), a blurred shadow, then window and border together.
  `malum-metal/cpu/` has these for the CPU; a step it lacks is skipped, and the skipped last one used to leave
  the window black with old pointers in it. `tests/test_cpu_window.py` and `tests/test_cpu_blur.py` check them.
  Images drawn one texel per pixel (wallpaper, windows, pointer) and a window's shadow take short NEON paths
  (`cpu/blend.h`): about 11 and 20 instructions a pixel where the general one takes 700 to 1,400, and without its
  rounding to 8 bits. The outline's three steps (`cpu/brim.h`) pass over eight pixels at a time where no edge is near,
  which makes them about ten times cheaper for an 800x540 window. For one Language Chooser frame this leaves about a
  sixteenth of the drawing, not counting its blur, as counted on a Mac.
- Liquid Glass (Dock, sidebar, toolbar buttons) has its own CPU versions: `cpu/pyramid.h` captures what is behind a panel
  and makes blurred, ever smaller copies, `cpu/glass.h` bends and colours them, and `cpu/supercircle.h` has the shapes.
  `tests/cpu_glass.c` checks them against numbers from Apple's own shaders.
- `malum-kext/pi3_disk.cpp` is a disk driver that asks EL2 for whole transfers, so a system on the SD card need not go
  through an emulated controller.
- `patch_devicetree(display=True)` adds a `display-subsystem` node. Without it WindowServer runs with no screen.
- `malum-kext/usb_dwc2.cpp` is a small polled driver for the Pi 3's USB controller (DWC2), for mice, keyboards and hubs.
  `malum_pi3=1` starts it too. QEMU's mouse moves the pointer, and so does a wired mouse on a real board. The board's own hub is
  high speed, so slower mice behind it need split transactions, which QEMU never uses: `tests/test_dwc2_host.py` checks
  those against a simulated controller only.
- `lse_inline.py` replaces the kernel's busiest atomic instructions with exclusive loads and stores, which saves most of
  its traps. `tests/test_pi3_lse_inline.py` compares each replacement with the real instruction on an Apple CPU.
- `malum_display_trace=N` logs the first N requests to the display driver.

## More Than One Core

`CPUS=1` is the default and the recovery configuration. `CPUS=2` and `CPUS=4` are experimental, and the commands here
need the RAMDisk. Four cores have also run the desktop on a board:

```sh
make boot-ramdisk CPUS=4                     # boot to the shell prompt
make smp-check CPUS=4 [STRESS_SECONDS=1800]  # boot, then run and check workloads
make sdcard CPUS=4 CONSOLE=screen            # card files, in a new folder under build/work/smp/4
```

Everything a multicore build makes goes to `build/work/smp/CPUS/`, so it cannot replace the one-core files. To go back,
leave `CPUS` out; on a board, put the one-core `make sdcard` files back on the card.

How it works:

- **Starting.** CPU 0 builds the shared tables and enters XNU. The others wait in the firmware's boot stub for an address
  at `0xd8 + 8 * cpu`. EL2 answers PSCI `CPU_ON` by writing it, after checking the target and the entry address. A
  secondary sets up its own stack, translation, virtual ID, timer and interrupt state, then enters XNU.
- **Interrupts.** `vgic_bcm2837.c` keeps SGIs, PPIs and the CPU interface per CPU and records who sent each SGI.
  `HCR_EL2.VI` only affects the CPU that sets it, so a sender rings the target's local mailbox 0.
- **Shadow page tables.** One lock covers a guest page-table write, its copy into the shadow and the broadcast TLB
  invalidation. All CPUs share one 39 MiB pool; an address space in use on any CPU is not evicted. Stage-2 is shared, so
  a protected store is never single-stepped: EL2 performs `STR`, `STLR`, `STP`, post-index `STR` and `DC ZVA`, and stops
  with a message on anything else.
- **Atomics.** Aligned ones use exclusives. One that is unaligned or crosses a page cannot be atomic on this CPU: with
  more than one core, EL2 stops and user programs get an illegal instruction.
- **Locks.** `translation_lock` and `gic_lock` are never held together or while returning to the guest. Waiting is
  limited to 2 s, then EL2 stops with a message.

Limits: `make boot-ramdisk` and `make sdcard` accept a custom kernel, the GUI kernel included, on one core only. The
card-backed disk (`sd_disk.c`) takes a lock and has run on four cores in QEMU. An emulated user
atomic finds the physical page, then writes through the kernel's own mapping. Interrupts are masked in between, but
nothing stops another CPU from unmapping the page in that time, as in the Pi 5 version of the shim.

Results in QEMU 11.1.2 on 27–28 Dec 2026:

- Two cores: five cold boots in a row and a 955 s stress run passed, on a build slightly older than the final one.
- Four cores: five runs completed and passed, each with the shell, 4 active CPUs, contended atomics, remapping,
  copy-on-write snapshots, memory fill and process spawning. The card files with `CONSOLE=screen` reach the prompt.
- On 28 Dec, `make smp-check CPUS=4 STRESS_SECONDS=1800` [passed 97 rounds in 1,813.7 s](malum-xlate/pi3/desktop_image/RESULTS.md) with zero
  EL2 faults. One-round checks with `CPUS=1` and `CPUS=2` also passed in earlier testing. The RAMDisk
  runs had no refetch reports. Use the aged-fetch guest test and a GUI boot to exercise that path.
- The four-core desktop card ran on a real board for 22 minutes (see "On a real board"). Two cores have not run on one,
  and speed on 1, 2 and 4 cores has not been compared under equal conditions.

`make smp-check` runs `tests/guest/smp_guest.c` in a copy of the RAMDisk and reads each CPU's counters (`Pi3Stats` in
`smp.h`) through QEMU's monitor. A failed run also saves all registers. `make smp-probe CPUS=2` stops at the first
`CPU_ON`, to check how secondaries start.

### Pi 3 instruction refetch diagnostics

When the EL1 compatibility shim cannot read a trapped instruction, it can return to the same PC so XNU
can resolve a translation or access-flag fault. The diagnostic HVC predates this distinction. EL2 checks
the synthetic marker against the failing stage-1 PAR before counting a retry. Real opcodes, permission
failures and unexpected syndromes still use the regular fault counter and UART failure path.

After a consistent snapshot EL2 invalidates the current CPU's EL1 translations for this VM before
retrying. A page-specific invalidation left a warm fetch usable at offset 0x800 in QEMU raspi3b.
The regression in `tests/test_pi3_guest.c` requires an instruction abort after aging, then a successful
fetch after the guest restores the access flag. The local flush costs extra TLB misses on retries.

`smp_check.py` reads the original 36 words of `Pi3Stats` plus 13 words per CPU. Use a monitor and EL2 image
built from the same revision. Under `stats.cpu[i].refetch`, `translation` and `access_flag` count reports,
not confirmed completions. `no_leaf` counts samples without a valid guest L3 leaf. Each CPU retains its latest
PC, PAR, roots and guest and shadow PTEs. EL2 compares the 16 KiB guest mapping with all four 4 KiB shadow
entries under the translation lock. This snapshot can postdate the original translation attempt. The first
inconsistency freezes the sample, sets `mismatches` and counts a hard fault. No access bits are forced.

### Desktop storage experiment (12 GiB target)

`make desktop` runs all of this. The first stage takes the desktop disk that `create.py` makes and the matching decrypted
SystemOS cryptex.
On an APFS Mac with Python 3.11+, supply trusted local inputs and a new output path on the same
volume. Keep the inputs detached. The script needs permission to attach and mount disk images.

```sh
python3 malum-xlate/pi3/desktop_cache.py build/lite/base.img build/lite/cryptex.dmg build/lite/work.img
```

The tool clones the desktop, mounts only the clone's Preboot volume writable and verifies each
cache file by mode, logical size and SHA-256 before publishing the result. It uses ditto across
volumes and copies the compressed linkedit fork and header from the cryptex. The JSON on stdout
records the verified entries. If a build fails, check the reported staging directory for live
mounts before cleanup. Keep Apple images and their contents local.

A host rebuild reduced Preboot from 7,419 to 3,020 MiB. All 84 cache files matched after remount.
The disk still has its original 32 GiB geometry and about 17.92 GiB of allocated space in the main
APFS container. Do not truncate the file, and do not write it to a card.

`malum-xlate/pi3/desktop_image/` does the rest, with this result as `build/lite/work.img` and the untouched
original as `build/lite/base.img`. Both are only read:

```sh
sh malum-xlate/pi3/desktop_image/make.sh macos12  # verifies against base.img before publishing macos12.img
```

`rules.py` names what is left out (about 9.6 GB: languages, AI models, Siri, firmware and graphics for other Macs, apps
that were already off). `trim.py` removes it from a clone and compresses what stays, and `shrink.py` resizes the
container and writes a new 12 GiB disk around it. `qemu.py` boots an image and drives it; `RESULTS.md` there has the
checks of 28 Dec 2026. The wallpaper needs `RawCamera.bundle` and `Library/Video`, so those stay.

### A card for the desktop

`build_card_pi3.py` puts the boot files and the desktop image into one file of 13.2 GB for a 16 GB card. It refuses an
output that exists, devices included, so it cannot write a card:

```sh
python3 malum-xlate/pi3/build_card_pi3.py build/lite/macos12.img build/lite/card.img --kc ONE_CORE_KERNEL \
    --kc4 FOUR_CORE_KERNEL --trustcache FILE --root-volume FILE_WITH_UUID
python3 malum-xlate/pi3/desktop_image/qemu.py card test build/lite/card.img
# Use a distinct run directory for four cores
python3 malum-xlate/pi3/desktop_image/qemu.py card test4 build/lite/card.img --four
```

Block 8192 starts a FAT32 partition of 256 MiB with the firmware, `config.txt` for one core and `config4.txt` for
four. Block 532480 starts the desktop image, in a partition of a type that nothing mounts. The console is on the
screen, and the card is read without DMA. The boot text stops at WindowServer's first frame, a black screen with a
pointer; EL2 draws its own messages on red after that, a normal shutdown's too. QEMU does what the firmware would do
with `config.txt`, so the firmware's own part is checked only on a board. It has started this card on one core and on four.

### On a real board

A Raspberry Pi 3 Model B (`a02082`, 1 GB) with an 800x480 HDMI screen and a wired USB mouse ran the desktop from this
card on 28 Dec 2026. `desktop_image/RESULTS.md` has the details, read from videos. With four cores the Dock showed about
2 min 35 s after the kernel started and the wallpaper after 3 min 25 s. Calculator, Finder, Control Center, Safari's
start page and Activity Monitor open. It is slow: Calculator took about 90 seconds, and Activity Monitor shows no idle
time, two thirds of it spent in the system. There is no network. A clean shutdown has not been done on a board.

The Pi's firmware draws a yellow lightning bolt over the picture when its supply voltage is too low, and slows the
processor meanwhile. Use a 5 V, 2.5 A supply.

### Finding and removing the slow parts

Cortex-A53 has none of the atomic instructions (LSE) that macOS uses everywhere, so each one traps and is emulated. In QEMU
on four cores that took about a third of the processor's time. Everything here is off by default.

- **Profiler and log.** `desktop_image/profile.py make` prepares boot files whose EL2 samples every core into `PROFILE.BIN` and
  keeps a readable `LOG.TXT` on the card: messages, panics, temperature, power, memory and swap. `read` and `log` show them.
- **Apple's libraries.** `lib_atomics.py` writes a table of replacements for 2,766 places in the shared cache. With
  `pi3_el1_shim.py --library-atomics` and `build_card_pi3.py --library-atomics TABLE`, the kernel puts a branch to an
  exclusive load and store in place of each one it meets. Only memory changes, never the disk.
- **Card reads.** `-DPI3_DISK_FAST=1` (`profile.py make --fast-disk`) reads the card by DMA and at up to 50 MHz, after comparing
  1 MiB with the plain way at every start.

On the board the card now gives 13.8 MB/s instead of 8.8, reads no longer hold up a core, and the Dock starts 113 s after
the kernel instead of 127 (one run each). The library change has no before-and-after on a board yet; in QEMU it brought
the wallpaper forward by about a fifth. The kernel's own atomics and the drawing are the largest costs left. The runs are in
[the test record](malum-xlate/pi3/desktop_image/RESULTS.md).

### The Pi 3's graphics chip

`malum-kext/vc4_*.hpp` and `tests/pi/` hold a standalone test for VideoCore IV. It passes on a simulated chip and has never
run on a real one. The desktop does not use it. See [tests/pi/VC4.md](tests/pi/VC4.md).

## Credits

- **[Project Malum](https://github.com/Cam396/ProjectMalum)**, by [Cam396](https://github.com/Cam396) and its contributors: the
  kernel translation, boot code, drivers and Metal software renderer this port is built on.
- **[Pectin](https://github.com/Cosmo/pectin)**, by [Cosmo](https://github.com/Cosmo), and
  [Jeff Geerling](https://github.com/geerlingguy), who help build Malum.
- **The Pi 3 port:** Sajid Khan ([msfbeast](https://github.com/msfbeast) on GitHub, [@msfbeast007](https://x.com/msfbeast007) on X), who directed the work and tested it on the board. Most of the
  code was written with AI coding agents: Google Antigravity (the first version), Claude Code and OpenAI Codex.

The licence is Malum's, MIT. See `LICENSE` and `THIRD_PARTY_NOTICES.md`.
