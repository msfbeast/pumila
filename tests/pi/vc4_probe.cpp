// SPDX-License-Identifier: MIT
// Standalone offscreen bring-up only. Not linked into XNU or the boot path.
#include "vc4_pixels.hpp"
#include "vc4_frame.hpp"
extern "C" {
#include "bcm2837_hw.h"
}

inline void *operator new(size_t, void *p) noexcept {
    return p;
}

namespace {
using namespace malum::vc4;
struct Registers {
    volatile uint32_t *base;
    uint32_t read(unsigned offset) const noexcept { return base[offset / 4]; }
    void write(unsigned offset, uint32_t value) const noexcept { base[offset / 4] = value; }
    static void barrier() noexcept { __asm__ volatile("dsb sy" ::: "memory"); }
    uint64_t ticks() const noexcept { return bcm_ticks(); }
    uint64_t timeout_ticks() const noexcept { return bcm_ticks_in_ms(2000); }
};

void log_line(const char *s) {
    Registers uart{reinterpret_cast<volatile uint32_t *>(PI3_UART0_PA)};
    auto start = bcm_ticks();
    do {
        while (uart.read(0x18) & 32)
            if (bcm_ticks() - start >= bcm_ticks_in_ms(100)) return;
        uart.write(0, *s ? *s : '\n');
    } while (*s++);
}

// Sole mailbox owner. Never reuse the request buffer after a failed exchange.
bool property(uint32_t tag, uint32_t &value, uint32_t *length = nullptr) {
    const uint32_t bytes = length ? 8 : 4;
    const uint32_t end = length ? 7 : 6;
    alignas(16) static volatile uint32_t data[8];
    data[0] = bytes + 24;
    data[1] = 0;
    data[2] = tag;
    data[3] = bytes;
    data[4] = tag == 0x30012 ? 4 : 0;
    data[5] = value;
    data[6] = 0;
    data[7] = 0;
    const uint32_t request = uint32_t(uintptr_t(data)) | 0xc0000008;
    Registers mailbox{reinterpret_cast<volatile uint32_t *>(PI3_VC_MBOX_PA)};
    auto start = bcm_ticks();
    auto limit = bcm_ticks_in_ms(500);
    Registers::barrier();
    while (mailbox.read(0x38) & (1u << 31))
        if (bcm_ticks() - start >= limit) return false;
    mailbox.write(0x20, request);
    while (bcm_ticks() - start < limit) {
        if ((mailbox.read(0x18) & (1u << 30)) || mailbox.read(0) != request) continue;
        Registers::barrier();
        if (data[0] != bytes + 24 || data[1] != 0x80000000 || data[2] != tag || data[3] != bytes ||
            data[4] != (0x80000000 | bytes) || data[end])
            return false;
        value = data[5];
        if (length) *length = data[6];
        return true;
    }
    return false;
}

const char *result_name(Result result) {
    switch (result) {
    case Result::bad_memory:
        return "bad_memory";
    case Result::unavailable:
        return "unavailable";
    case Result::busy:
        return "busy";
    case Result::fault:
        return "fault";
    case Result::timeout:
        return "timeout";
    case Result::mismatch:
        return "mismatch";
    case Result::complete:
        return "complete";
    }
    __builtin_unreachable();
}
void report(Registers &gpu, Result result) {
    log_line(result_name(result));
    if (result == Result::complete || result == Result::unavailable || result == Result::bad_memory) return;
    // Diagnostic reads only. A timeout must never reset or reuse live buffers.
    auto dump = [](const char *name, uint32_t value) {
        char hex[9];
        for (unsigned i = 0; i < 8; ++i)
            hex[i] = "0123456789abcdef"[(value >> (28 - 4 * i)) & 15];
        hex[8] = 0;
        log_line(name);
        log_line(hex);
    };
    dump("SRQCS", gpu.read(0x43c));
    dump("ERRSTAT", gpu.read(0xf20));
    dump("CT1CS", gpu.read(0x104));
    dump("CT1CA", gpu.read(0x114));
    dump("RFC", gpu.read(0x138));
}
} // namespace

extern "C" void vc4_main() {
    bcm_uart_init();
    log_line("VC4: start");
    uint32_t revision = 0;
    if (!property(0x10002, revision) || !(revision & (1 << 23)) || ((revision >> 12) & 15) != 2 ||
        (((revision >> 4) & 255) != 8 && ((revision >> 4) & 255) != 13))
        return log_line("VC4: unsupported board");
    // Standalone image only, no initrd, OS, other cores or live payloads here.
    constexpr uintptr_t scratch_pa = 0x10000000, frame_pa = 0x11000000;
    static_assert(scratch_pa + sizeof(Scratch) <= frame_pa);
    uint32_t base = 0, length = 0;
    if (!property(0x10005, base, &length) || base || length > PI3_ARM_IO_BASE ||
        length < frame_pa + sizeof(Frame))
        return log_line("VC4: insufficient ARM memory");
    uint32_t enable = 1;
    if (!property(0x30012, enable) || enable) return log_line("VC4: firmware refused QPU");
    Registers gpu{reinterpret_cast<volatile uint32_t *>(PI3_ARM_IO_BASE + 0xc00000)};
    auto &frame = *new (reinterpret_cast<void *>(frame_pa)) Frame;
    for (unsigned i = 0; i < 8; ++i) {
        const Mode mode{bool(i & 2), bool(i & 1), bool(i & 4)};
        log_line(mode.bgra ? "VC4: BGRA" : "VC4: RGhA");
        if (mode.doubled) log_line("VC4: 2x");
        if (i & 1) log_line("VC4: overlay");
        auto result = check_frame(gpu, frame, frame_pa, mode);
        report(gpu, result);
        if (result != Result::complete) return;
    }
    log_line("VC4: clear and copy");
    auto &scratch = *new (reinterpret_cast<void *>(scratch_pa)) Scratch;
    Transfer transfer(gpu, scratch, scratch_pa);
    auto result = check_pixels(transfer, scratch);
    report(gpu, result);
    if (result == Result::complete) log_line("VC4: offscreen pixels passed");
}
