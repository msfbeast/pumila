# Pumila · macOS on a Raspberry Pi 3

**New life for old silicon.** Malum is Latin for apple. *Pumila*, from *Malus pumila*, is the dwarf one.

<p align="center"><img src="site/board.svg" alt="Illustration of a Raspberry Pi 3 and its HDMI display" width="420"></p>

**Experimental Pi 3 Model B port of [Project Malum](https://github.com/Cam396/ProjectMalum) by Sajid Khan.**
I got macOS 27.2.1 (26B131) to the desktop on my 2016 board with 1 GB of RAM and a 16 GB microSD card.
The desktop runs on the Pi. QEMU is the test environment. The board uses a small EL2 hypervisor and CPU rendering.

[Watch the hardware reveal](https://x.com/msfbeast007/status/2137542412872663388) ·
[45-second silent video](site/demo.mp4) · [Engineering guide](PI3_README.md) ·
[Test records](malum-xlate/pi3/desktop_image/RESULTS.md) · [Project website](https://msfbeast.github.io/pumila/)

> **Source preview.** There is no installer and no macOS download here. You bring Apple's restore file, and
> the scripts build a card image from it on your Mac. Use a spare board and disposable storage.
> The desktop logs in automatically and the serial console accepts root commands without a password.
> Read [security limitations](SECURITY.md) before experimenting. Do not use personal accounts or data.

## What ran on the Pi

The test board was a Raspberry Pi 3 Model B, revision `a02082`, with a wired USB mouse and a 5-inch 800 × 480 HDMI display.
Both single-core and four-core boots reached Finder, the Dock and wallpaper. Four-core footage showed
Calculator returning 28 for 7 × 4, Finder opening Applications and Safari showing its offline start page.

| Observation | Approximate time in one filmed four-core boot |
| --- | --- |
| Dock visible | 2 min 35 s from kernel start |
| Wallpaper visible | 3 min 25 s from kernel start |
| Calculator visible | 90 s after clicking |

Firmware loading time is excluded. The board displayed intermittent low-voltage warnings.
The timings describe that run only. Later logged runs reached 67 minutes with no faults, and faster card reads brought
the Dock forward by 14 seconds: see the [test record](malum-xlate/pi3/desktop_image/RESULTS.md). The desktop is slow.
Networking and GPU acceleration are absent.
Audio, Bluetooth, clean hardware shutdown, other display modes and the 3B+ remain unverified.

## Bringing older boards back to life

I’ve had my Pi 3 for nearly a decade. Pumila explores how much of its port can carry over to
other boards people already own. Only the **Pi 3 Model B** has been demonstrated here.

| Board | What remains |
| --- | --- |
| Pi 3 B+ | Closest candidate. Verify clocks, firmware, USB and four-core boot. |
| Pi 2 B, [revisions 1.2 and 1.3](https://www.raspberrypi.com/products/raspberry-pi-2-model-b/) | Try the Cortex-A53 bring-up on the later 64-bit boards. |
| Compute Module 3 and 3+ | Validate storage and carrier-specific input and display connections. |
| Zero 2 W and Pi 3 A+ | Redesign the memory layout for 512 MB before attempting a shell. |
| Pi 4, 400 and CM4 | A distinct BCM2711 platform port is needed. |

[Check your board revision](https://www.raspberrypi.com/documentation/computers/raspberry-pi.html#raspberry-pi-revision-codes).
Pi 1, Zero, Zero W and the earlier 32-bit Pi 2 revisions cannot run this ARM64 port.

## What changed from Malum

Cameron Payne (Cam396) and the Project Malum contributors built the Pi 5 port, boot and translation
infrastructure, drivers and Metal implementation. Their work made this experiment possible.
The [upstream README](UPSTREAM.md) documents the Pi 5. Its release installer targets that hardware.

| Pi 3 constraint | Implementation |
| --- | --- |
| Cortex-A53 lacks the required 16 KiB page granule | [EL2 shadow page tables](malum-xlate/pi3/shadow_mmu.c) map 16 KiB guest pages using 4 KiB pages |
| Different interrupts and missing ARM instructions | [Pi 3 platform code](malum-xlate/pi3/) handles core startup, timers, interrupts and instruction compatibility |
| Different USB and storage controllers | [DWC2 input](malum-kext/usb_dwc2.cpp) and [SD storage](malum-xlate/pi3/sd_disk.c) |
| VideoCore IV without the Pi 5 graphics backend | [CPU Metal plug-in](malum-metal/cpu/) adapts Malum’s rasterizer for WindowServer and [copies frames to the display](malum-kext/display_bcm2712.cpp) |
| A 16 GB card | [Desktop tooling](malum-xlate/pi3/desktop_image/) makes the system disk from Apple's images, trims it to 12 GiB and adds the boot partition |

The plug-in handles a subset of desktop drawing. Applications do not get a general-purpose Metal device.

## Building from source

From the checkout root, start with the host checks. Use Python 3.11 or later, Git, Make and Clang/LLVM.
Some tests depend on host architecture and available tools. Check for skips.

```sh
make test
make audit
```

Download Apple's restore file yourself and follow [Start from nothing](PI3_README.md#start-from-nothing): first to a root
shell, then to [the desktop](PI3_README.md#the-desktop) with `make desktop`. `extract_ipsw.py` unpacks everything both need:

| Stage | Local prerequisites |
| --- | --- |
| Kernel translation and shim | `build/work/vma2_raw.img`, written by `extract_ipsw.py`; compatible toolchain |
| QEMU shell | AArch64 QEMU with `raspi3b`; device tree, trust cache and RAM disk, all from `extract_ipsw.py --ramdisk` |
| Desktop disk and card image | Apple silicon Mac with APFS, LLVM, `lzfse`, the three system images from `extract_ipsw.py --images --decrypt`, and separate Raspberry Pi firmware |

The whole build has run on one Mac so far, and its result on one Pi 3 Model B; the board videos show an earlier disk. The desktop
tooling makes, changes and mounts disk images under `build/`. It only reads Apple's. Never pass a physical disk as an image.
`make sdcard` builds **shell** files. The [desktop card](PI3_README.md#a-card-for-the-desktop) is a separate target.
Keep the original single-core `config.txt` available when trying `config4.txt`.

## Contributing

The next milestones are the same build on a second person's Mac and board, reliable shutdown, faster application launches
and networking. See [contribution notes](CONTRIBUTING.md) and the [site preview instructions](SITE.md).
Please distinguish physical tests from emulator results. The 30-minute QEMU stress result used a RAM disk.
The documented desktop workload was ten minutes.

## Credits and licensing

Pi 3 work by [Sajid Khan](https://x.com/msfbeast007) with Claude Code, OpenAI Codex and Google Antigravity.
Based on [Cam396/ProjectMalum at 9e7ee66](https://github.com/Cam396/ProjectMalum/tree/9e7ee669cf7396244d7f8dba8023988901025196).
The [MIT license](LICENSE), [third-party notices](THIRD_PARTY_NOTICES.md) and [file-specific terms](REUSE.toml) apply.
The demo and poster are Sajid Khan’s footage. No rights to third-party materials shown in the footage are granted.
Keep Apple system images, caches and firmware out of this repository. Pumila is independent and unaffiliated with Apple or Raspberry Pi.
