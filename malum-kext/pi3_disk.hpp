#pragma once
/* The Raspberry Pi 3's SD card as a disk. The EL2 code owns the card's controller (malum-xlate/pi3/sd_disk.c); this
 * driver asks it to read and write blocks. EL2 answers only when it was built with PI3_DISK_CALLS. */

#include <stdint.h>

namespace malum::pi3_disk {

/* Hypervisor calls: x0 the call, x1 first block, x2 physical address, x3 blocks. x0 returns 0 when done. */
inline constexpr uint64_t kInfo = 0x8300ff20u; /* x0 returns the blocks, or -1; x1 is 1 if they can be written */
inline constexpr uint64_t kRead = 0x8300ff21u;
inline constexpr uint64_t kWrite = 0x8300ff22u;
/* A read that does not keep the CPU: 0 done, 1 call kWait with the same x2 in about x1 microseconds. An older EL2
 * does not know it and returns -1. */
inline constexpr uint64_t kStart = 0x8300ff23u;
inline constexpr uint64_t kWait = 0x8300ff24u;

/* Before macOS looks for its startup disk. False: this EL2 has no such disk. */
bool register_disk() noexcept;

} // namespace malum::pi3_disk
