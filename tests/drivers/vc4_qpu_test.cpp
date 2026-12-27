// SPDX-License-Identifier: MIT
#include "vc4_model.hpp"

using namespace vc4_model;
static Frame frame;

struct Device {
    enum Injection { ok, stall, error, corrupt, overrun, unreserved } mode = ok;
    unsigned status = 0xffff00, clock = 0, vpm = 0, ct = 0, id = 0x02443356, writes = 0;
    Mode config{};
    unsigned limit = 10, qpus = 1, uniforms = 0, ident = 0x430; // three slices of four QPUs
    Queue queue{};
    unsigned read(unsigned reg) {
        switch (reg) {
        case 0:
            return id;
        case 4:
            return ident;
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
            CHECK(v == base + offsetof(Frame, uniforms) + 24 * queue.uniforms.size());
            uniforms = v;
            break;
        case 0x438:
            CHECK(v >= 24 && v < 4096);
            break;
        case 0x430:
            CHECK(v == base && vpm == qpus && uniforms);
            queue.uniforms.push_back(uniforms);
            uniforms = 0;
            if (queue.uniforms.size() < qpus) break;
            if (mode == stall) {
                status = 0xff0000 + ((qpus - 1) << 16);
                break;
            }
            if (mode == error) {
                status = 128;
                break;
            }
            queue.run(frame, unsigned(sizeof(frame.source)) >> ((config.doubled ? 2 : 0) + config.bgra),
                      config.blend, vpm);
            if (mode == overrun) frame.after[0] ^= 1;
            if (mode == corrupt) frame.output[799] ^= 1;
            status = ((0xff + qpus) & 255) * 0x10100;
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
        Engine engine(io);
        CHECK(run_frame(engine, frame, pa, {}) == Result::complete);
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
    // Every mode on every number of QPUs that gives a different split; 7 does not divide the 120 rows of blocks.
    for (unsigned n = 0; n < 40; ++n) {
        const unsigned i = n % 8, qpus = std::array{1u, 2u, 4u, 7u, 12u}[n / 8];
        auto mode = variant(i);
        const auto [doubled, blend, bgra] = mode;
        Device io{.config = mode, .qpus = qpus};
        io.queue.seed = n + 1;
        Engine engine(io);
        uint64_t elapsed = 0;
        CHECK(check_frame(engine, frame, pa, mode, qpus, &elapsed) == Result::complete && elapsed == 1);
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
    auto run = [&](Device &io, uint64_t address, unsigned qpus = 1) {
        Engine engine(io);
        return run_frame(engine, frame, address, {}, qpus);
    };
    Device io;
    CHECK(run(io, 0) == Result::bad_memory && run(io, pa + 1) == Result::bad_memory &&
          run(io, UINT64_MAX - 4095) == Result::bad_memory);
    CHECK(run(io, pa, 0) == Result::unavailable && run(io, pa, 13) == Result::unavailable && !io.writes);
    io.ident = 0x410;
    CHECK(run(io, pa, 5) == Result::unavailable && !io.writes);
    io.limit = 0;
    CHECK(run(io, pa) == Result::unavailable && io.writes == 0);
    io.limit = 10;
    io.id = 0;
    CHECK(run(io, pa) == Result::unavailable);
    io = Device{};
    io.ct = 32;
    CHECK(run(io, pa) == Result::busy);
    io.ct = 0;
    io.status = 1;
    CHECK(run(io, pa) == Result::busy);
    io.status = 256;
    CHECK(run(io, pa) == Result::busy);
    io.status = 128;
    CHECK(run(io, pa) == Result::fault && io.writes == 0);
    io = Device{Device::unreserved};
    CHECK(run(io, pa) == Result::unavailable);
    // After a failure nothing may touch the GPU again, neither QPU programs nor control lists.
    static Scratch scratch;
    for (auto [failure, expected] :
         {std::pair{Device::stall, Result::timeout}, {Device::error, Result::fault}}) {
        Device broken{failure};
        broken.qpus = 3;
        Engine engine(broken);
        CHECK(run_frame(engine, frame, pa, {}, 3) == expected);
        CHECK(failure != Device::stall || broken.clock == 11);
        const auto writes = broken.writes;
        broken.status = 0;
        CHECK(run_frame(engine, frame, pa, {}, 3) == Result::fault);
        CHECK(Transfer(engine, scratch, 0x10000000).clear(0) == Result::fault && broken.writes == writes);
    }
    for (auto damage : {Device::overrun, Device::corrupt}) {
        Device bad{damage};
        Engine engine(bad);
        CHECK(check_frame(engine, frame, pa, {}) == Result::mismatch);
    }
    std::puts("VC4 QPU model: 40 frames on 1 to 12 QPUs match the CPU, failure checks passed");
}
