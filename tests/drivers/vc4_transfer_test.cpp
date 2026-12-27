// SPDX-License-Identifier: MIT
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "display_scanout.hpp"
#include "../pi/vc4_pixels.hpp"

using namespace malum::vc4;
namespace scanout = malum::display::scanout;

#define CHECK(test)                                                                                          \
    do {                                                                                                     \
        if (!(test)) {                                                                                       \
            std::fprintf(stderr, "line %d: %s\n", __LINE__, #test);                                          \
            std::abort();                                                                                    \
        }                                                                                                    \
    } while (0)

static Scratch mem;
constexpr uint32_t physical = 0x10000000;
constexpr uint32_t bus = 0xd0000000;
constexpr unsigned pixels = 800 * 480;
static uint32_t reference[pixels];

// Decode the actual packet stream. Independent constants for the 4 KiB
// command page and two 1,536,000-byte images. No GPU timing is inferred.
static void execute(unsigned length) {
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

struct Model {
    uint32_t id = 0x02443356, control = 0, pipeline = 0, errors = 0xffff1000;
    uint32_t current = 0, count = 255, writes = 0, polls = 0;
    uint64_t tick = UINT64_MAX - 2, limit = 10;
    enum Mode { normal, stuck, fault, bad_end, corrupt } mode = normal;
    uint32_t read(unsigned reg) {
        switch (reg) {
        case 0:
            return id;
        case 0x100:
            return 0;
        case 0x104:
            return control;
        case 0x114:
            return current;
        case 0x130:
            return pipeline;
        case 0x138:
            // CT1 consumed all bytes immediately. The last store retires later.
            if (polls && mode != stuck && --polls == 0) count = (count + 1) & 255;
            return count;
        case 0xf20:
            return errors;
        default:
            std::abort();
        }
    }
    void write(unsigned reg, uint32_t value) {
        if ((writes++ & 1) == 0) {
            CHECK(reg == 0x114 && value == bus && !polls);
            current = value;
        } else {
            CHECK(reg == 0x10c && value > current && value <= bus + 4096);
            execute(value - current);
            current = mode == bad_end ? value - 1 : value;
            if (mode == fault) control |= 8;
            if (mode == corrupt) mem.destination[pixels - 1] ^= 1;
            polls = 3;
        }
    }
    void barrier() {}
    uint64_t ticks() { return tick++; }
    uint64_t timeout_ticks() { return limit; }
};

int main() {
    Model io;
    Transfer transfer(io, mem, physical);
    CHECK(check_pixels(transfer, mem) == Result::complete);
    CHECK(io.writes == 4 && io.count == 1 && !io.polls);

    scanout::Canvas canvas{reinterpret_cast<uint8_t *>(reference), 800, 480, 3200};
    canvas.clear(0xff813927);
    CHECK(transfer.clear(0xff273981) == Result::complete);
    CHECK(std::memcmp(reference, mem.destination, sizeof reference) == 0);
    const scanout::Image image{reinterpret_cast<const uint8_t *>(mem.source), 800, 480, 3200,
                               sizeof mem.source};
    const scanout::Rect full{0, 0, 800, 480};
    CHECK(canvas.draw(image, full, full, true));
    CHECK(transfer.copy() == Result::complete);
    CHECK(std::memcmp(reference, mem.destination, sizeof reference) == 0);

    Model rejected;
    for (uint64_t addr :
         {uint64_t{0}, uint64_t{physical + 1}, uint64_t{PI3_PANIC_PA - 4096}, uint64_t{UINT64_MAX - 4095}}) {
        Transfer invalid(rejected, mem, addr);
        CHECK(invalid.copy() == Result::bad_memory);
    }
    Transfer preflight(rejected, mem, physical);
    rejected.id = 0;
    CHECK(preflight.copy() == Result::unavailable);
    rejected = {};
    rejected.control = 0x20;
    CHECK(preflight.copy() == Result::busy);
    rejected.control = 0x10;
    CHECK(preflight.copy() == Result::busy);
    rejected.control = 0;
    rejected.pipeline = 4;
    CHECK(preflight.copy() == Result::busy);
    rejected.pipeline = 0;
    rejected.errors = 0x8000;
    CHECK(preflight.copy() == Result::fault);
    rejected.errors = 0;
    rejected.limit = 0;
    CHECK(preflight.copy() == Result::unavailable && !rejected.writes);
    for (auto mode : {Model::stuck, Model::fault, Model::bad_end, Model::corrupt}) {
        Model broken;
        broken.mode = mode;
        Transfer test(broken, mem, physical);
        const Result expected = mode == Model::stuck     ? Result::timeout
                                : mode == Model::corrupt ? Result::mismatch
                                                         : Result::fault;
        CHECK(check_pixels(test, mem) == expected);
        if (mode != Model::corrupt) {
            broken.control = 0;
            CHECK(test.copy() == Result::fault && broken.writes == 2);
        }
    }
}
