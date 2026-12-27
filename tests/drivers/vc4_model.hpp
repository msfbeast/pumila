// SPDX-License-Identifier: MIT
// The parts of a VideoCore IV that the Pi 3 tests use: QPUs, their shared VPM and mutex, the user program queue and
// CT1. Ordering only, no timing. A broken rule aborts.
#pragma once
#include "../pi/vc4_frame.hpp"
#include "../pi/vc4_pixels.hpp"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#define CHECK(test)                                                                                          \
    do {                                                                                                     \
        if (!(test)) {                                                                                       \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #test);                                  \
            std::abort();                                                                                    \
        }                                                                                                    \
    } while (0)

namespace vc4_model {
using namespace malum::vc4;
constexpr uint32_t pa = 0x11000000, base = pa | 0xc0000000;
using Vector = std::array<uint32_t, 16>;

// What all QPUs share. `free`: nobody holds the mutex.
struct Shared {
    Frame &frame;
    unsigned source_bytes;
    bool overlay;
    unsigned reserved; // VPMBASE: this many blocks of four rows are for user programs
    Vector vpm[64]{};
    static constexpr unsigned free = ~0u;
    unsigned mutex = free, written = 0;
};

// Decode the emitted subset independently. Model ordering, not timing. Stricter than the chip may be: all use of the
// VPM needs the mutex, and only four TMU reads may be queued (more are unreliable, vc4asm's addendum says).
struct Machine {
    Shared &shared;
    Frame &frame = shared.frame;
    unsigned number;  // of this QPU
    uint32_t uniform; // next one's bus address
    uint32_t uniforms_end;
    Vector reg[37]{}, fifo[4]{};
    unsigned head = 0, pending = 0, first = 0, rows = 0, gap = 0, pc = 0, last = 39;
    bool ready = false, configured = false, waiting = false, nonzero = false, done = false;
    static constexpr uint64_t nop = 0x100009e7009e7000ULL;
    uint32_t fetch(uint32_t address) {
        const auto offset = address - base;
        CHECK(!(address & 3));
        CHECK(offset >= offsetof(Frame, lut));
        CHECK(offset < offsetof(Frame, source) + shared.source_bytes ||
              (shared.overlay && offset >= offsetof(Frame, overlay) && offset < offsetof(Frame, before)));
        uint32_t value;
        std::memcpy(&value, reinterpret_cast<const unsigned char *>(&frame) + offset, 4);
        return value;
    }
    void write(unsigned dest, bool b, Vector value) {
        if (dest < 36) {
            CHECK(dest >= 32 || !b);
            reg[dest] = value;
        } else if (dest == 56) {
            CHECK(pending < 4);
            auto &slot = fifo[(head + pending++) % 4];
            for (unsigned i = 0; i < 16; ++i)
                slot[i] = fetch(value[i]);
        } else if (dest == 48) {
            CHECK(ready && rows < 4 && !waiting && shared.mutex == number);
            shared.vpm[first + rows++] = value;
        } else if (dest == 49) {
            CHECK(b && !waiting && shared.mutex == number);
            const uint32_t v = value[0];
            if ((v & ~63u) == 0x1a00) {
                CHECK(rows == 0);
                first = v & 63;
                CHECK(first % 4 == 0 && first / 4 < shared.reserved);
                ready = true;
                gap = 0;
            } else if ((v >> 30) == 3) {
                gap = v & 0xffff;
                CHECK(gap == 3136);
            } else {
                CHECK(v >> 30 == 2 && ((v >> 23) & 127) == 4 && ((v >> 16) & 127) == 16 &&
                      (v & 65535) == (16384 | first << 7));
                configured = true;
            }
        } else if (dest == 50) {
            CHECK(b && configured && rows == 4 && gap && !waiting && shared.mutex == number);
            for (auto addr : value)
                CHECK(addr == value[0]);
            const unsigned offset = value[0] - base - unsigned(offsetof(Frame, output));
            CHECK(offset % 64 == 0);
            for (unsigned j = 0; j < 4; ++j)
                for (unsigned i = 0; i < 16; ++i) {
                    unsigned index = offset / 4 + j * (16 + gap / 4) + i;
                    CHECK(index < Frame::pixels && frame.output[index] == 0);
                    CHECK(shared.vpm[first + j][i] >> 24 == 255);
                    frame.output[index] = shared.vpm[first + j][i];
                    ++shared.written;
                }
            rows = 0;
            ready = configured = false;
            waiting = true;
        } else if (dest == 51) {
            CHECK(shared.mutex == number && !waiting && !rows && !ready);
            shared.mutex = Shared::free;
        } else
            CHECK(dest == 39);
    }
    // One instruction, or a branch with its delay slots. Does nothing while it waits for the mutex.
    void step() {
        do {
            CHECK(!done && pc < 512);
            if (((frame.code[pc] >> 18) & 63) == 51 && frame.code[pc] >> 60 == 1) {
                CHECK(shared.mutex != number);
                if (shared.mutex != Shared::free) return;
                shared.mutex = number;
            }
            const uint64_t word = frame.code[pc++];
            unsigned signal = word >> 60, prev = last;
            last = 39;
            if (signal == 15) {
                CHECK(word >> 32 == 0xf01809e7 && pc <= 509);
                for (unsigned i = 0; i < 3; ++i)
                    CHECK(frame.code[pc++] == nop);
                CHECK((word & 7) == 0);
                if (nonzero) pc += int32_t(word) / 8;
                continue;
            }
            unsigned dst = (word >> 38) & 63;
            bool ws = (word >> 44) & 1;
            Vector value{};
            if (signal == 14) {
                CHECK(((word >> 32) & 63) == 39 && ((word >> 45) & 0x7fff) == 16);
                value.fill(uint32_t(word));
                write(dst, ws, value);
                if (dst < 32) last = dst;
                continue;
            }
            if ((word & 0xfffffffffffffffULL) == (nop & 0xfffffffffffffffULL)) {
                if (signal == 3) {
                    CHECK(pc <= 510 && frame.code[pc] == nop && frame.code[pc + 1] == nop);
                    CHECK(!pending && !waiting && !rows && !ready && shared.mutex != number);
                    CHECK(uniform == uniforms_end);
                    done = true;
                    return;
                }
                if (signal == 10) {
                    CHECK(pending);
                    reg[36] = fifo[head++ % 4];
                    --pending;
                } else
                    CHECK(signal == 1);
                continue;
            }
            CHECK(signal == 1 || signal == 13);
            unsigned ra = (word >> 18) & 63, rb = (word >> 12) & 63;
            CHECK(ra == 39 || ra == 38 || ra == 32 || ra == 51 || (ra < 32 && ra != prev));
            uint32_t constant = 0;
            if (ra == 32) {
                CHECK(uniform >= base && uniform < uniforms_end);
                std::memcpy(&constant, reinterpret_cast<const unsigned char *>(&frame) + (uniform - base), 4);
                uniform += 4;
            }
            unsigned op = (word >> 24) & 31, mul = (word >> 29) & 7;
            CHECK(((word >> 52) & 255) == 0);
            if (mul) {
                CHECK(mul == 2 && !op && dst == 39 && ((word >> 46) & 63) == 1);
                dst = (word >> 32) & 63;
                ws = !ws;
            } else
                CHECK(((word >> 46) & 63) == 8 && ((word >> 32) & 63) == 39);
            if (rb == 50 && signal == 1) {
                CHECK(waiting && dst == 32);
                waiting = false;
            }
            unsigned shift = mul ? 0 : 6;
            nonzero = ((word >> 45) & 1) ? true : nonzero;
            for (unsigned lane = 0; lane < 16; ++lane) {
                auto read = [&](unsigned mux) -> uint32_t {
                    if (mux < 5) return reg[32 + mux][lane];
                    if (mux == 6) {
                        if (ra == 38) return lane;
                        if (ra == 32) return constant;
                        if (ra == 51) return 0;
                        CHECK(ra < 32);
                        return reg[ra][lane];
                    }
                    CHECK(mux == 7);
                    if (signal == 13) {
                        CHECK(rb < 16);
                        return rb;
                    }
                    CHECK(rb == 50);
                    return 0;
                };
                auto a = read((word >> (shift + 3)) & 7), b = read((word >> shift) & 7);
                uint32_t v = 0;
                switch (op) {
                case 0:
                    CHECK(mul == 2);
                    v = (a & 0xffffff) * (b & 0xffffff);
                    break;
                case 12:
                    v = a + b;
                    break;
                case 13:
                    v = a - b;
                    break;
                case 14:
                    v = a >> (b & 31);
                    break;
                case 17:
                    v = a << (b & 31);
                    break;
                case 20:
                    v = a & b;
                    break;
                case 21:
                    v = a | b;
                    break;
                case 30:
                    for (unsigned s = 0; s < 32; s += 8) {
                        auto sum = ((a >> s) & 255) + ((b >> s) & 255);
                        v |= (sum > 255 ? 255 : sum) << s;
                    }
                    break;
                default:
                    CHECK(false);
                }
                value[lane] = v;
                if ((word >> 45) & 1) nonzero &= v != 0;
            }
            write(dst, ws, value);
            if (dst < 32) last = dst;
        } while (false);
    }
};

// Programs queued with SRQUA and SRQPC, run to their ends with their instructions interleaved in a random order.
struct Queue {
    std::vector<uint32_t> uniforms;
    unsigned seed = 1;
    void run(Frame &frame, unsigned source_bytes, bool overlay, unsigned reserved) {
        CHECK(!uniforms.empty() && uniforms.size() <= 12);
        Shared shared{.frame = frame, .source_bytes = source_bytes, .overlay = overlay, .reserved = reserved};
        std::vector<Machine> qpus;
        for (unsigned i = 0; i < uniforms.size(); ++i)
            qpus.push_back(
                {.shared = shared, .number = i, .uniform = uniforms[i], .uniforms_end = uniforms[i] + 24});
        std::vector<Machine *> running;
        for (auto &q : qpus)
            running.push_back(&q);
        for (unsigned steps = 0; !running.empty(); ++steps) {
            CHECK(steps < 6000000);
            seed = seed * 1103515245 + 12345;
            const unsigned at = (seed >> 16) % running.size();
            running[at]->step();
            if (running[at]->done) running.erase(running.begin() + at);
        }
        CHECK(shared.written == Frame::pixels && shared.mutex == Shared::free);
        uniforms.clear();
    }
};

// Decode the actual CT1 packet stream. Independent constants for the 4 KiB
// command page and two 1,536,000-byte images. No GPU timing is inferred.
inline void execute(Scratch &mem, uint32_t bus, unsigned length) {
    unsigned pos = 0;
    auto byte = [&]() -> unsigned {
        CHECK(pos < length && pos < 4096);
        return mem.commands[pos++];
    };
    auto word = [&]() {
        uint32_t value = 0;
        for (unsigned shift = 0; shift < 32; shift += 8)
            value |= byte() << shift;
        return value;
    };
    const bool clear = mem.commands[0] == 114;
    uint32_t color = 0;
    if (clear) {
        CHECK(byte() == 114);
        color = word();
        CHECK(word() == color && word() == 0 && byte() == 0);
        CHECK(byte() == 115 && byte() == 0 && byte() == 0);
        CHECK(byte() == 28 && byte() == 0 && byte() == 0 && word() == 0);
    }
    CHECK(byte() == 113 && word() == bus + 4096 + 1536000);
    CHECK(word() == (480u << 16 | 800) && byte() == 4 && byte() == 0);
    bool seen[104] = {};
    for (unsigned i = 0; i < 104; ++i) {
        if (!clear) {
            CHECK(byte() == 29 && byte() == 1 && byte() == 0 && word() == bus + 4096);
        }
        CHECK(byte() == 115);
        const unsigned x = byte(), y = byte();
        CHECK(x < 13 && y < 8 && !seen[y * 13 + x]);
        seen[y * 13 + x] = true;
        CHECK(byte() == (i == 103 ? 25 : 24));
        for (unsigned row = y * 64; row < std::min(480u, y * 64 + 64); ++row)
            for (unsigned col = x * 64; col < std::min(800u, x * 64 + 64); ++col) {
                const unsigned index = row * 800 + col;
                mem.destination[index] = clear ? color : mem.source[index];
            }
    }
    CHECK(pos == length);
}
} // namespace vc4_model
