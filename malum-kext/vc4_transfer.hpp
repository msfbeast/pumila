// SPDX-License-Identifier: MIT
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "../malum-xlate/pi3/pi3_layout.h"

// BCM2837 only. Broadcom VideoCore IV 3D Architecture Reference Guide (2013),
// pp. 46, 66-67, 71 (tile stores and control records), 82, 85-88 and 96 (CT1).
namespace malum::vc4 {

// One physically contiguous, driver-private allocation. Only linear, tightly packed
// 32-bit pixels. No IOSurface pointers, shader addresses or caller-supplied packets.
struct alignas(4096) Scratch {
    static constexpr unsigned width = 800, height = 480;
    uint8_t commands[4096];
    uint32_t source[width * height];
    uint32_t destination[width * height];
};

enum class Result { complete, bad_memory, unavailable, busy, fault, timeout, mismatch };

namespace detail {
constexpr unsigned columns = (Scratch::width + 63) / 64;
constexpr unsigned rows = (Scratch::height + 63) / 64;
static_assert(columns <= 128 && rows <= 128);
static_assert(11 + columns * rows * 11 <= sizeof(Scratch::commands));
static_assert(24 + 11 + columns * rows * 4 <= sizeof(Scratch::commands));

// CT1 consumes little-endian records with unaligned operands. A None store
// primes the first tile with the new clear color, without touching memory.
inline unsigned encode(Scratch &mem, uint32_t bus, bool copy, uint32_t bgra) noexcept {
    auto *p = mem.commands;
    auto word = [&](uint32_t v) {
        *p++ = uint8_t(v);
        *p++ = uint8_t(v >> 8);
        *p++ = uint8_t(v >> 16);
        *p++ = uint8_t(v >> 24);
    };
    auto tile = [&](unsigned x, unsigned y) {
        *p++ = 115;
        *p++ = uint8_t(x);
        *p++ = uint8_t(y);
    };
    if (!copy) {
        *p++ = 114;
        word(bgra);
        word(bgra);
        word(0);
        *p++ = 0;
        tile(0, 0);
        *p++ = 28;
        *p++ = 0;
        *p++ = 0;
        word(0);
    }
    *p++ = 113;
    word(bus + offsetof(Scratch, destination));
    word(Scratch::width | (Scratch::height << 16));
    *p++ = 4; // 8888, linear, no MSAA
    *p++ = 0;
    for (unsigned y = 0; y < rows; ++y) {
        for (unsigned x = 0; x < columns; ++x) {
            if (copy) {
                *p++ = 29; // Load color from this tile of the source, before coordinates.
                *p++ = 1;
                *p++ = 0;
                word(bus + offsetof(Scratch, source));
            }
            tile(x, y);
            *p++ = (x + 1 == columns && y + 1 == rows) ? 25 : 24;
        }
    }
    return unsigned(p - mem.commands);
}
} // namespace detail

// The one owner of a powered, exclusively acquired V3D, shared by control lists and
// QPU programs. A fault or timeout after launch quarantines the engine and all memory
// it was given until platform reset: the job may still be running.
template <class Device> struct Engine {
    Device &io;
    bool quarantined = false;
    explicit Engine(Device &device) noexcept : io(device) {}
    Engine(const Engine &) = delete;
    Engine &operator=(const Engine &) = delete;
};

// The owner must supply the actual PA of mem, pinned non-cacheable with no cacheable aliases.
template <class Device> class Transfer {
    Engine<Device> &engine;
    Scratch &mem;
    const uint64_t pa;

    Result run(bool copy, uint32_t bgra) noexcept {
        Device &io = engine.io;
        if (engine.quarantined) return Result::fault;
        if ((pa & 4095) || pa < PI3_PHYS_BASE || pa > PI3_PANIC_PA - sizeof(Scratch))
            return Result::bad_memory;
        if (io.read(0) != 0x02443356u) return Result::unavailable;
        constexpr unsigned ct0cs = 0x100, ct1cs = 0x104, ct1ea = 0x10c, ct1ca = 0x114;
        constexpr unsigned pcs = 0x130, rfc = 0x138, errstat = 0xf20;
        constexpr unsigned errors = 0xefff; // Table 87: bit 12 is VCD idle, high half reserved.
        const auto state = io.read(ct0cs) | io.read(ct1cs);
        if ((state & 8) || (io.read(errstat) & errors)) return Result::fault;
        if ((state & 0x30) || (io.read(pcs) & 0x10f)) return Result::busy;

        // BCM2837 direct bus alias, as used by the Pi 3 firmware mailbox.
        const uint32_t bus = uint32_t(pa) | 0xc0000000u;
        const uint32_t end = bus + detail::encode(mem, bus, copy, bgra);
        const uint8_t expected = uint8_t(io.read(rfc) + 1);
        const auto start = io.ticks();
        const auto limit = io.timeout_ticks();
        if (!limit) return Result::unavailable;
        engine.quarantined = true;
        io.barrier();
        io.write(ct1ca, bus);
        io.barrier();
        io.write(ct1ea, end);
        io.barrier();
        do {
            // RFC advances only when the final tile reaches memory. Reading
            // CT1CA alone can race the outstanding stores.
            const auto count = uint8_t(io.read(rfc));
            const auto status = io.read(ct1cs);
            if ((status & 8) || (io.read(errstat) & errors)) return Result::fault;
            if (count == expected && !(status & 0x30) && !(io.read(pcs) & 0x0c)) {
                if (io.read(ct1ca) != end) return Result::fault;
                io.barrier();
                engine.quarantined = false;
                return Result::complete;
            }
        } while (io.ticks() - start < limit);
        return Result::timeout;
    }

  public:
    Transfer(Engine<Device> &owner, Scratch &scratch, uint64_t phys_addr) noexcept
        : engine(owner), mem(scratch), pa(phys_addr) {}
    Transfer(const Transfer &) = delete;
    Transfer &operator=(const Transfer &) = delete;
    Result clear(uint32_t bgra) noexcept { return run(false, bgra); }
    Result copy() noexcept { return run(true, 0); }
};

} // namespace malum::vc4
