// SPDX-License-Identifier: MIT
#include "../pi/vc4_frame.hpp"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace malum::vc4;
#define CHECK(test)                                                                                          \
    do {                                                                                                     \
        if (!(test)) {                                                                                       \
            std::fprintf(stderr, "line %d: %s\n", __LINE__, #test);                                          \
            std::abort();                                                                                    \
        }                                                                                                    \
    } while (0)
static Frame frame;
constexpr uint32_t pa = 0x11000000, base = pa | 0xc0000000;
using Vector = std::array<uint32_t, 16>;

// Decode the emitted subset independently. Model ordering, not timing.
struct Machine {
    Vector reg[37]{}, fifo[4]{}, vpm[4]{};
    unsigned head = 0, pending = 0, rows = 0, gap = 0, written = 0;
    bool configured = false, waiting = false;
    unsigned source_bytes;
    bool overlay;
    static constexpr uint64_t nop = 0x100009e7009e7000ULL;
    uint32_t fetch(uint32_t address) {
        const auto offset = address - base;
        CHECK(!(address & 3));
        CHECK(offset >= offsetof(Frame, lut));
        CHECK(offset < offsetof(Frame, source) + source_bytes ||
              (overlay && offset >= offsetof(Frame, overlay) && offset < offsetof(Frame, before)));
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
            CHECK(rows < 4 && !waiting);
            vpm[rows++] = value;
        } else if (dest == 49) {
            CHECK(b && !waiting);
            const uint32_t v = value[0];
            if (v == 0x1a00) {
                CHECK(rows == 0);
                gap = 0;
            } else if ((v >> 30) == 3) {
                gap = v & 0xffff;
                CHECK(gap == 3136);
            } else {
                CHECK(v >> 30 == 2 && ((v >> 23) & 127) == 4 && ((v >> 16) & 127) == 16 &&
                      (v & 65535) == 16384);
                configured = true;
            }
        } else if (dest == 50) {
            CHECK(b && configured && rows == 4 && gap && !waiting);
            for (auto addr : value)
                CHECK(addr == value[0]);
            const unsigned offset = value[0] - base - unsigned(offsetof(Frame, output));
            CHECK(offset % 64 == 0);
            for (unsigned j = 0; j < 4; ++j)
                for (unsigned i = 0; i < 16; ++i) {
                    unsigned index = offset / 4 + j * (16 + gap / 4) + i;
                    CHECK(index < Frame::pixels && frame.output[index] == 0);
                    CHECK(vpm[j][i] >> 24 == 255);
                    frame.output[index] = vpm[j][i];
                    ++written;
                }
            rows = 0;
            configured = false;
            waiting = true;
        } else
            CHECK(dest == 39);
    }
    void execute() {
        unsigned pc = 0, last = 39;
        bool nonzero = false;
        for (unsigned steps = 0; steps < 3000000; ++steps) {
            CHECK(pc < 512);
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
                    CHECK(!pending && !waiting && !rows && written == Frame::pixels);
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
            CHECK(ra == 39 || ra == 38 || (ra < 32 && ra != prev));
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
        }
        CHECK(false);
    }
};

struct Device {
    enum Injection { ok, stall, error, corrupt, overrun, unreserved } mode = ok;
    unsigned status = 0xffff00, clock = 0, vpm = 0, ct = 0, id = 0x02443356, writes = 0;
    Mode config{};
    unsigned limit = 10;
    unsigned read(unsigned reg) {
        switch (reg) {
        case 0:
            return id;
        case 0x504:
            return vpm;
        case 0x43c:
            return status;
        case 0x100:
            return ct;
        case 0x104:
        case 0x130:
        case 0xf20:
            return 0;
        default:
            CHECK(false);
        }
    }
    void write(unsigned reg, uint32_t v) {
        ++writes;
        switch (reg) {
        case 0x504:
            vpm = mode == unreserved ? 0 : v;
            break;
        case 0x20:
            CHECK(v == 4);
            break;
        case 0x24:
            CHECK(v == 0x0f0f0f0f);
            break;
        case 0x434:
        case 0x438:
            CHECK(!v);
            break;
        case 0x430:
            CHECK(v == base && vpm == 1);
            if (mode == stall) {
                status = 0xff0000;
                break;
            }
            if (mode == error) {
                status = 128;
                break;
            }
            Machine{.source_bytes =
                        unsigned(sizeof(frame.source)) >> ((config.doubled ? 2 : 0) + config.bgra),
                    .overlay = config.blend}
                .execute();
            if (mode == overrun) frame.after[0] ^= 1;
            if (mode == corrupt) frame.output[799] ^= 1;
            status = 0;
            break;
        default:
            CHECK(false);
        }
    }
    void barrier() {}
    unsigned ticks() { return clock++; }
    unsigned timeout_ticks() { return limit; }
};

Mode variant(unsigned index) {
    return {bool(index & 2), bool(index & 1), bool(index & 4)};
}

int main(int argc, char **argv) {
    if (argc == 2 && std::strcmp(argv[1], "--rgba16f") == 0) {
        CHECK(std::fread(frame.source, 1, sizeof(frame.source), stdin) == sizeof(frame.source));
        CHECK(std::fgetc(stdin) == EOF && !std::ferror(stdin));
        Device io;
        CHECK(run_frame(io, frame, pa, {}) == Result::complete);
        CHECK(std::fwrite(frame.output, 1, sizeof(frame.output), stdout) == sizeof(frame.output));
        CHECK(!std::fflush(stdout));
        return 0;
    }
    if (argc == 2) {
        // Export a raw shader on stdout for independent vc4dis verification.
        CHECK(argv[1][0] >= '0' && argv[1][0] <= '7' && !argv[1][1]);
        unsigned mode = argv[1][0] - '0';
        unsigned words = detail::Program(frame).build(base, variant(mode));
        CHECK(words && std::fwrite(frame.code, 8, words, stdout) == words);
        CHECK(!std::fflush(stdout));
        return 0;
    }
    CHECK(argc == 1);
    for (unsigned i = 0; i < 8; ++i) {
        auto mode = variant(i);
        const auto [doubled, blend, bgra] = mode;
        Device io{.config = mode};
        CHECK(check_frame(io, frame, pa, mode) == Result::complete);
        static uint32_t expected[Frame::pixels];
        namespace scan = malum::display::scanout;
        const unsigned width = 800 >> doubled, height = 480 >> doubled;
        scan::Canvas canvas{reinterpret_cast<uint8_t *>(expected), 800, 480, 3200};
        unsigned pitch = width * (bgra ? 4 : 8);
        scan::Image image{reinterpret_cast<uint8_t *>(frame.source), width, height, pitch, pitch * height};
        if (bgra) {
            CHECK(canvas.draw(image, {0, 0, int32_t(width), int32_t(height)}, {0, 0, 800, 480}, true));
        } else
            CHECK(canvas.draw_half(image));
        for (unsigned i = 0; i < Frame::pixels; ++i)
            CHECK(frame.output[i] == (blend ? scan::over(frame.overlay[i], expected[i]) : expected[i]));
    }
    Device io;
    auto run = [&](uint64_t address) { return run_frame(io, frame, address, {}); };
    CHECK(run(0) == Result::bad_memory && run(pa + 1) == Result::bad_memory &&
          run(UINT64_MAX - 4095) == Result::bad_memory);
    io.limit = 0;
    CHECK(run(pa) == Result::unavailable && io.writes == 0);
    io.limit = 10;
    io.id = 0;
    CHECK(run(pa) == Result::unavailable);
    io = Device{};
    io.ct = 32;
    CHECK(run(pa) == Result::busy);
    io.ct = 0;
    io.status = 1;
    CHECK(run(pa) == Result::busy);
    io.status = 256;
    CHECK(run(pa) == Result::busy);
    io.status = 128;
    CHECK(run(pa) == Result::fault && io.writes == 0);
    io = Device{Device::unreserved};
    CHECK(run(pa) == Result::unavailable);
    io = Device{Device::stall};
    CHECK(run(pa) == Result::timeout && io.clock == 11);
    io = Device{Device::error};
    CHECK(run(pa) == Result::fault);
    io = Device{Device::overrun};
    CHECK(check_frame(io, frame, pa, {}) == Result::mismatch);
    io = Device{Device::corrupt};
    CHECK(check_frame(io, frame, pa, {}) == Result::mismatch);
    std::puts("VC4 QPU model: eight 800x480 frames match CPU, failure checks passed");
}
