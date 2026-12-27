// SPDX-License-Identifier: MIT
#pragma once
#include "vc4_qpu.hpp"
namespace malum::vc4 {
template <class Device>
Result check_frame(Engine<Device> &engine, Frame &frame, uint64_t pa, Mode mode, unsigned qpus = 1,
                   uint64_t *elapsed = nullptr) {
    constexpr unsigned guard = 0x96cd7b24;
    for (auto &v : frame.before)
        v = guard;
    for (auto &v : frame.after)
        v = guard;
    // Odd multipliers exercise every half bit pattern, including NaNs.
    for (unsigned i = 0; i < Frame::pixels; ++i) {
        frame.source[i] = uint16_t(i) | (uint64_t(uint16_t(71 * i + 9)) << 16) |
                          (uint64_t(uint16_t(257 * i + 13)) << 32) | (uint64_t(uint16_t(i * 19)) << 48);
        const unsigned a = i % 256;
        frame.overlay[i] = (a << 24) | ((a & (i >> 8)) << 16) | ((a / 2) << 8) | a;
        frame.output[i] = 0;
    }
    auto status = run_frame(engine, frame, pa, mode, qpus, elapsed);
    if (status != Result::complete) return status;
    for (unsigned i = 0; i < Frame::pixels; ++i) {
        unsigned src = mode.doubled ? (i / 1600) * 400 + (i % 800) / 2 : i;
        auto pixel = mode.bgra ? (0xff000000u | uint32_t(frame.source[src / 2] >> (32 * (src % 2))))
                               : display::scanout::half_to_bgra(frame.source[src]);
        if (mode.blend) pixel = display::scanout::over(frame.overlay[i], pixel);
        if (frame.output[i] != pixel) return Result::mismatch;
    }
    for (auto v : frame.before)
        if (v != guard) return Result::mismatch;
    for (auto v : frame.after)
        if (v != guard) return Result::mismatch;
    return Result::complete;
}
} // namespace malum::vc4
