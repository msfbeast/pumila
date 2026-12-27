# Pi 3 VideoCore IV handoff · 27 Dec 2026

Work on `codex/pi3-vc4`, based on `cdc921e`. The probe, tests and this handoff are tracked
on the VC4 branch. Build outputs, local logs and external tools are ignored and can be regenerated.
Keep the CPU renderer and GUI branch isolated. The four-core QEMU Language Chooser and pointer
fix is in separate commit `647c59a`. Single-core shell boot was reported, but single-core Recovery
GUI validation remains open. The GUI patch applied in a dry run. No combined build or merge was performed.

## What exists

Read the experimental Pi 3 section in `malum-kext/README.md` for commands, references and memory assumptions.
The default build still uses CPU scanout. No GPU plug-in, IOSurface import, display integration or new user client.

- `malum-kext/vc4_transfer.hpp` emits CT1 clear and copy lists. `malum-kext/vc4_qpu.hpp` emits a fixed
  single-QPU program for opaque BGRA output from RGhA or BGRA. Eight combinations cover 800×480 or
  400×240 doubled, with or without an 800×480 premultiplied overlay. RGhA uses a 256 KiB lookup table.
- `tests/pi/vc4_start.S`, `vc4_probe.cpp`, `vc4_frame.hpp`, `vc4_pixels.hpp` and `build_vc4_probe.py`
  build an exclusive, offscreen AArch64 EL2 test. It requires private physical memory, MMU and data cache
  off, and sole V3D ownership. Never run it alongside macOS. After a failed submission retain buffers
  until reset. A software deadline cannot recover a blocked MMIO transaction.
- `tests/drivers/vc4_transfer_test.cpp` and `vc4_qpu_test.cpp` decode the commands on the host.
  `tests/test_pi3_vc4.py` runs them and the QEMU refusal test separately from `make test`.

## Reproduce from this worktree

```sh
python3 tests/test_pi3_vc4.py -v
python3 tests/pi/build_vc4_probe.py --out build/vc4
shasum -a 256 build/vc4/vc4.img
make test
make audit
git diff --check
```

Both VC4 tests passed. ASan/UBSan and release builds matched the CPU canvas for all eight full frames
and exercised timeouts, invalid addresses, busy queues, corruption and output overrun. QEMU raspi3b
printed `VC4: start` and `VC4: firmware refused QPU`. This covers the refusal path only.
All 41 existing tests and the audit passed. Local logs in the original worktree are in `build/vc4/last-test.log` and `regression.log`.
The latter predates the final probe diagnostics. The final image is 13,896 bytes with SHA-256
`e4adc9e1b9b68d9d66b69f874f6e21cc4dc24da4a7f826c8e751b6a4448fc193`.

All eight shader binaries disassembled and reassembled byte-for-byte. Use
`export PATH="$PWD/build/vc4tools:$PATH"` for the optional README commands. The tools are local build
artifacts. Three RGB screenshots from Claude's wn1 run (sweep, click2, s6) converted to half floats
and replayed through the model round-tripped exactly. This checked screenshot replay only.
The CPU bundle rebuilt byte-identically on the cdc921e baseline with ten existing warnings.

## Next steps

1. Without a board, rerun the commands above and review register ordering, DMA bounds and fault handling.
   Keep the renderer disabled. The host model cannot establish hardware timing or cache visibility.
2. Only after the owner authorizes an identified board test and a maintainer reviews submission, use a separate
   standalone boot per the README. Record firmware, memory split, image hash, boot ID and raw UART.
   Require eight completed QPU cases, clear and copy, and `VC4: offscreen pixels passed` across repeated
   cold boots. On failure preserve the first failing stage and register dump. Do not retry live buffers.
3. Before any integration, benchmark CPU conversion, cache maintenance, staging, GPU completion and total
   frame time on the same four-core Pi under matching clocks, thermal conditions and workload. Earlier
   speed estimates were speculative. There is no physical VC4 result, FPS baseline or demonstrated speedup.
4. Only consider opt-in scanout after correctness, ownership, recovery and performance are demonstrated.
   Preserve CPU rendering by default, recheck single- and four-core boots and repeat click and cursor
   sweeps. Never hand the GPU a caller-supplied physical address or reclaim in-flight memory on timeout.
