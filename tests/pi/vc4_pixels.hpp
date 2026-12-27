// SPDX-License-Identifier: MIT
#pragma once
#include "vc4_transfer.hpp"

namespace malum::vc4 {
template <class Device> Result check_pixels(Transfer<Device> &transfer, Scratch &scratch) noexcept {
    constexpr unsigned count = Scratch::width * Scratch::height;
    constexpr uint32_t solid = 0xff1963c7;
    auto pattern = [](unsigned i) { return 0xff000000u | (i / Scratch::width << 12) | (i % Scratch::width); };
    for (unsigned i = 0; i < count; ++i) {
        scratch.source[i] = pattern(i);
        scratch.destination[i] = ~solid;
    }
    Result result = transfer.clear(solid);
    if (result != Result::complete) return result;
    for (unsigned i = 0; i < count; ++i)
        if (scratch.destination[i] != solid || scratch.source[i] != pattern(i)) return Result::mismatch;
    result = transfer.copy();
    if (result != Result::complete) return result;
    for (unsigned i = 0; i < count; ++i)
        if (scratch.destination[i] != pattern(i) || scratch.source[i] != pattern(i)) return Result::mismatch;
    return Result::complete;
}
} // namespace malum::vc4
