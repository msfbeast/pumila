# Built from Apple's images by the scripts: results, 29 Dec 2026 (QEMU)

`make xlate desktop` in a new clone of this repository, with only Apple's extracted and decrypted files and the Raspberry Pi
firmware linked in. MacBook with an M3 Max. One run went from start to finish untouched in 50 min 22 s, but its Dock showed
four missing apps. The run below, with that fixed, stopped once while compressing, because the disk was attached for a
look at the same time; the same command again went on from there. Its times:

| Step | Time | Check |
|---|---|---|
| Kernels, plug-in, `create.py disk` | 3 min | 8,149 and 3,253 cryptex items compared with Apple's, all equal |
| `create.py setup` | 11 min | owners and modes of Data against Apple's template: 0 different, 0 missing |
| `create.py login` | 31 min | flag cleared, nine apps in the Dock before and after, clean shutdown from the desktop, `fsck_apfs` OK |
| Compress, trim, shrink, card | 5 min | `verify.py`: no problems, iSC bit for bit the same, both GPT copies valid |

The lists of switched-off services are the same as on the earlier, hand-made disk (219 daemons, 439 agents). On the System
volume `start.sh` is the only file on both that differs. The new disk has fewer languages.

`card.img` (SHA-256 `bfd316805321ba5f7bbdbb0ea64eda9f75e59087d7cd617abb28da522efe76a1`) was then started in QEMU twice at
the same time, as a board would start it:

| | Four cores (`config4.txt`) | One core (`config.txt`) |
|---|---|---|
| Wallpaper and Dock | 9 min 40 s | Dock within 14 min, wallpaper after about 19 min 30 s |
| Used by mouse | Dock names, menu bar, Calculator opens in about 2.5 min | not repeated; the mouse moved the pointer on the run before |
| Faults, mismatches | 0, 0 | 0, 0 |

Found on the way, and now part of the scripts:
- The first login sets `MiniBuddyLaunch`. With Setup Assistant off, the Dock and Finder then never start.
- At the first login `DockUpdater.bundle` adds Maps, Photos, TV and iPhone Mirroring to the Dock. They are not on this disk.
  `setup.sh` empties its list.
- The first login fills the app catalogue and draws every icon. Done on the Mac, this takes the first start of a card on
  four cores from 16 minutes to the wallpaper down to 10.

**On the real Pi 3 Model B**, the same afternoon: this image with the profiler, the logger and fast card reads added to its boot
partition, four cores. The desktop came up. From `LOG.TXT` and `PROFILE.BIN`, one run each, next to run 5 of the earlier disk:

| Seconds after the kernel | Earlier disk | This disk |
|---|---|---|
| Dock's program starts | 113 | 118 |
| Wallpaper's program starts | 138 | 148 |
| Calculator, from its start to quiet | about 75 | about 80 |

It ran for 12 min 43 s, at full power and 1200 MHz throughout, at most 74 C, without faults, panics or swap. One core has not
been tried on the board with this disk.

# 12 GiB desktop image: results, 28 Dec 2026 (QEMU raspi3b)

Image: `build/lite/macos12-c.img`, exactly 12,884,901,888 bytes, for a 16 GB card.
SHA-256 `deb1ecdde84d5cebdd5fa09201206d35405e1f5b5de0dffdafcd6e5f0c22cc53`.
Source: the desktop disk with its caches compressed, `work.img`. `base.img` is still bit for bit the original 32 GiB image.

## Checks
| Check | Result |
|---|---|
| Kept files against the original | same content, size, mode, owner, flags; 48 protected files could not be read |
| Attributes | same, but for `com.apple.macl` and `com.apple.provenance`, which the Mac adds |
| Partition tables, iSC partition, fsck_apfs | both GPT copies valid; iSC bit for bit the same; container OK |
| Four cores, desktop | wallpaper, menu bar, Dock, Finder window, pointer, Calculator 7 x 6 = 42 by mouse |
| One core, desktop | wallpaper, menu bar, Dock, Calculator opens by mouse (sum not repeated) |
| `make smp-check CPUS=4 STRESS_SECONDS=1800` (RAM disk) | passed: 97 rounds, 1,813.7 s, 0 faults, 0 mismatches |
| Checked work on this disk, four cores, desktop open | passed: 4 rounds, 612 s, 0 faults (10 minutes, not 30) |
| Clean restart | volumes unmounted, fsck OK, 64 MiB test file identical, desktop came up again |
| Free space | 1.4 GB with the 1 GiB swap file, 2.4 GB without |

## Faults found
- Wallpaper stayed black in `macos12-b.img`. The trim had removed `CoreServices/RawCamera.bundle` and `/System/Library/Video`;
  a file trace showed WallpaperAgent looking for both. Putting both back fixed it. They were not tested one at a time.
- The menu bar goes away when the wallpaper is first drawn and returns when an app opens. The untrimmed `work.img` does it too. Cause not known.
- `[PI3-SMP] lock timeout` stopped two runs during which the Mac slept (lid closed 09:51). No run that stayed awake hit it.
  The sleep is the likely cause, not a proven one.
- Still open from before: Utilities icon missing, thin diagonal lines in Calculator, slow (desktop 10 to 20 minutes in QEMU).

## Not done
GPU rendering (off). For the real Pi 3 see the end of this file. The scripts in this folder are the ones used, tidied up; an image rebuilt with them
passed `verify.py`, but only the image above was booted. The lists of removed and compressed files are written to
`build/lite/work/`.

# Card image: results, 28 Dec 2026 (QEMU)

`build/lite/pi3-desktop-card.img`, 13,157,531,648 bytes, SHA-256
`9a578ea0a4b0412da0e83e3edfbc619fd51670007a2bd254d0d0ddcc93ef23ca`. It holds `macos12-c.img` unchanged. After the boots
below only `README.txt` on its FAT32 partition was replaced; the other nine files there were compared by SHA-256.

| Check | Result |
|---|---|
| Layout | MBR, FAT32 at block 8192 (`fsck_msdos` clean), desktop at block 532480 with a valid GPT |
| Four cores, `config4.txt` | menu bar after about 11 minutes, wallpaper after 14; Calculator opens by mouse; 0 faults |
| One core, `config.txt` | Dock and menu bar after about 14 minutes, wallpaper after 25; 0 faults |
| Writes, on a copy with a serial console and the earlier kernel | after saving a file and a shutdown: nothing changed outside the desktop's part, `fsck_apfs` OK |

Found on the way: with the console on the screen, the boot text kept drawing over the desktop. The display driver now
turns it off at the first frame.

# Real Raspberry Pi 3: results, 28 Dec 2026

Raspberry Pi 3 Model B (`a02082`, 1 GB), LCDWiki MPI5008 screen at 800x480 over HDMI, wired USB mouse, a 15.6 GB microSD
card. The card image above was written to the card and read back in full, with the same SHA-256. The initial observations in this section were
read from videos of the screen, so the EL2 counters are not known.

| | One core (`config.txt`) | Four cores (`config4.txt`) |
|---|---|---|
| Seen | wallpaper, menu bar, Dock, pointer, Finder window | the same, and the programs below |
| Dock | reported within 11 minutes of the card leaving the Mac | about 2 min 35 s after the kernel started |
| Wallpaper | there within 20 minutes of the card leaving the Mac | about 3 min 25 s after the kernel started |
| Length seen | two clips, 38 s together | 22 minutes, no red text or crash seen |

Times on four cores: the video starts at 13.7 s on the kernel's clock; the Dock is at 2 min 20 s in it and the wallpaper
at 3 min 12 s. The time the firmware takes before that was not filmed.

- Calculator opened about 90 seconds after the click, and 7 x 4 gave 28. Finder showed the Applications folder. Control
  Center, the menus, Safari's start page and Activity Monitor opened too. System Settings was in the menu bar, but its
  window was not seen.
- Activity Monitor: system 67 %, user 33 %, idle 0 %, 436 threads. Its list of processes stayed empty.
- The firmware's low-voltage sign showed three times, for one to three seconds each, late in the four-core run. Power delivery was a concern.
- After the one-core run the power was cut without a shutdown. The boot files were unchanged and the desktop started
  again.
- This initial demonstration did not test clean shutdown, Calculator on one core, networking or runs beyond 22 minutes.

# Real Raspberry Pi 3: logged runs, 28 and 29 Dec 2026

The same board on four cores, with the library atomics, the profiler and the log. One run each. Seconds after the kernel
started, as the profiler first saw each program; it shows on the screen a little later.

| Run | Changed | Dock | Wallpaper program | Length | Faults |
|---|---|---|---|---|---|
| 1 | supply too weak: 600 MHz for about 110 of the first 170 s | 177 | 202 | 67 min | 0 |
| 2 | the screen on its own USB cable: full power | 127 | 156 | 5 min | 0 |
| 4 | card reads by DMA, 25 MHz (50 MHz refused with the high speed bit) | 127 | 140 | 12 min | 0 |
| 5 | card at 41.7 MHz without that bit | 113 | 138 | 7 min | 0 |

- Run 3 left no log: DMA into a buffer that was not on a cache line, which QEMU cannot show. Fixed before run 4.
- Card reads took 133 s of processor time in run 2 and 4 s in run 4.
- Calculator took about 60, 72 and 77 s in runs 1, 4 and 5. WindowServer keeps one core busy with drawing meanwhile.
- In runs 1 and 2 the profiler's own search for its files delayed the kernel by almost 48 s. That is fixed.
- Memory: about 530 MB used by macOS and programs. No swap was used in runs 1, 2 and 5; 16 MB in run 4.
- No comparison with the first filmed runs was made: those have no log. A clean shutdown has still not been seen.

# Emulator comparison, 29 Dec 2026

### Time to wallpaper in QEMU

QEMU 11.1.2, raspi3b, Cortex-A53, CPU rendering at 800×480. One boot per table cell.
Elapsed wall time in seconds from launch until wallpaper was detected. The first two columns
used an instruction counter with multiple low-priority guests sharing the host. The repeat omitted
the counter and moved the pointer periodically. The original and combined one-core runs encountered
the lock screen. Compare only within a column.

| Development build | 1 core | 4 cores | 1 core repeat |
| --- | ---: | ---: | ---: |
| Original | 2605.88 | 1179.02 | 2211.94 |
| Kernel CAS and LDADD | 2210.90 | 1087.27 | 2256.77 |
| Library atomics | 1743.82 | 834.36 | 1087.92 |
| Both | 2183.44 | 796.97 | 1076.51 |

The four-core difference between original and combined was 382 seconds in this sample.
The library change is in this source, off by default; the kernel one is not. Host contention, profiling
and login state affect the measurements. They say nothing about speed on a board.

### Source preview

Exported source trees pass `make test` on an Apple silicon Mac with Python 3.11 and QEMU. These checks include synthetic fixtures and emulated instructions. They do not rebuild
or boot the desktop. The storage safeguards in this release still need a fresh end-to-end image test.
