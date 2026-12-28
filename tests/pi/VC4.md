# Pi 3 VideoCore IV test

A standalone test of the Pi 3's graphics chip. It is not part of the desktop, has only run on a simulated chip, and is not a
graphics driver.

## Read first: this shader cannot speed up the desktop

Replaying one Language Chooser frame with the plug-in's CPU rasteriser on a Mac
takes about 2,100 million instructions, without its blur and mask. The conversion these shaders do takes
6 to 32 million, 0.3 to 1.4 %. WindowServer's own drawing is the cost. One plain 1:1 image blend takes about
1,050 to 1,170 instructions a pixel; a NEON loop did it in 6 to 13, closer to the exact result (0.0002 off at
most, against 0.011). The CPU renderer now has that path, and one for
window shadows: 477 million instructions remain, of which the conversion is still a small part. Time
that before any GPU drawing. These are Mac instruction counts, not Pi times: on a Pi, memory speed will
limit the gain.

macOS card files use `gpu_mem=16`, for which the firmware loads its cut-down version without 3D. Any use of
the V3D under macOS also needs `start.elf`, a larger `gpu_mem` and a new layout in `pi3_layout.h`.

## What exists

Read the experimental Pi 3 section in `malum-kext/README.md` for commands, references and memory assumptions.
The default build still uses CPU scanout. No GPU plug-in, IOSurface import, display integration or new user client.

- `malum-kext/vc4_transfer.hpp` emits CT1 clear and copy lists. `malum-kext/vc4_qpu.hpp` emits a fixed
  program for 1 to 12 QPUs, each on its own band and VPM rows, for opaque BGRA output from RGhA or BGRA. Eight combinations cover 800×480 or
  400×240 doubled, with or without an 800×480 premultiplied overlay. RGhA uses a 256 KiB lookup table.
  The VPM is used under the hardware mutex, because no source we read says that is unnecessary.
- `Engine` owns the V3D for QPU programs and control lists. A fault or timeout in either stops both until reset.
  Before, a failed QPU job did not stop later work.
- `tests/pi/vc4_start.S`, `vc4_probe.cpp`, `vc4_frame.hpp`, `vc4_pixels.hpp` and `build_vc4_probe.py`
  build an exclusive, offscreen AArch64 EL2 test. It requires private physical memory, MMU and data cache
  off, and sole V3D ownership. Never run it alongside macOS. After a failed submission retain buffers
  until reset. A software deadline cannot recover a blocked MMIO transaction.
- `tests/drivers/vc4_transfer_test.cpp` and `vc4_qpu_test.cpp` decode the commands on the host.
  Both use `vc4_model.hpp`, which runs QPUs interleaved and enforces the mutex, VPM ownership and four queued TMU reads.
  `tests/test_pi3_vc4.py` runs them and the QEMU refusal test separately from `make test`.
- `test_image_on_a_model_gpu` runs the real image in QEMU to `VC4: offscreen pixels passed`, 40 QPU jobs, a clear and a copy.
  `vc4_board.cpp` answers for the missing V3D over QEMU's debugger port.
- The probe prints the QPU count, V3D clock and time of each job on 1, 4, 8 and 12 QPUs.

## Run it

```sh
python3 tests/test_pi3_vc4.py -v
python3 tests/pi/build_vc4_probe.py --out build/vc4
shasum -a 256 build/vc4/vc4.img
make test
make audit
git diff --check
```

All three VC4 tests pass, with Apple Clang and LLVM 23. The models matched the CPU canvas for all eight modes on 1, 2, 4,
7 and 12 QPUs, under ASan/UBSan and in release, and cover timeouts, faults, refused reuse after them, bad addresses, busy queues,
corruption and overrun. 15 deliberate faults were tried in the code; the one that passed led to another check. The
existing Pi 3 tests and the audit pass. The final image has SHA-256
`0b84d4d382c99f7d5215cfe5010f0cae62fc43af0e4cd173ebdbd851a7e1950a`.

All eight shader binaries were disassembled and reassembled byte for byte.

## Next steps

1. Keep the renderer disabled. The host model cannot establish hardware timing or cache visibility. Little is left to
   learn here without a board.
2. On a board, use a separate standalone boot per the README. Record firmware, memory split, image hash, boot ID and raw UART.
   Require 40 completed QPU cases, clear and copy, and `VC4: offscreen pixels passed` across repeated
   cold boots. On failure preserve the first failing stage and register dump. Do not retry live buffers.
3. Before any integration, benchmark CPU conversion, cache maintenance, staging, GPU completion and total
   frame time on the same four-core Pi under matching clocks, thermal conditions and workload. Earlier
   speed estimates were speculative. There is no physical VC4 result, FPS baseline or demonstrated speedup.
4. Only consider opt-in scanout after correctness, ownership, recovery and performance are demonstrated.
   Preserve CPU rendering by default, recheck single- and four-core boots and repeat click and cursor
   sweeps. Never hand the GPU a caller-supplied physical address or reclaim in-flight memory on timeout.
