# 12 GiB desktop image: results, 28 Dec 2026 (QEMU raspi3b only; no board, no card writes)

Image: `build/lite/macos12-c.img`, exactly 12,884,901,888 bytes, for a 16 GB card.
SHA-256 `deb1ecdde84d5cebdd5fa09201206d35405e1f5b5de0dffdafcd6e5f0c22cc53`.
Source: the cache-compressed checkpoint, `work.img`. `base.img` is still bit for bit the original 32 GiB image.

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
A real Pi 3, and GPU rendering (off). The scripts in this folder are the ones used, tidied up; an image rebuilt with them
passed `verify.py`, but only the image above was booted. The lists of removed and compressed files are written to
`build/lite/work/`.

# Card image: results, 28 Dec 2026 (QEMU only; no card written, no board)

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
