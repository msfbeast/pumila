// SPDX-License-Identifier: MIT
#pragma once
#include "vc4_transfer.hpp"
#include "display_scanout.hpp"

namespace malum::vc4 {
// What one QPU reads at its start, in this order.
struct Uniforms {
    uint32_t source, overlay, output, blocks, vpm, store;
};

// Private contiguous memory for exclusive QPUs. No externally supplied
// code, uniforms or addresses. Only tight RGhA or BGRA and premultiplied BGRA inputs.
struct alignas(4096) Frame {
    static constexpr unsigned pixels = Scratch::width * Scratch::height;
    static constexpr unsigned max_qpus = 12;
    uint64_t code[512];
    union {
        Uniforms uniforms[max_qpus];
        uint32_t uniform_page[1024];
    };
    uint32_t lut[65536];
    uint64_t source[pixels];
    uint32_t overlay[pixels];
    uint32_t before[1024];
    uint32_t output[pixels];
    uint32_t after[1024];
};

struct Mode {
    bool doubled = false;
    bool blend = false;
    bool bgra = false;
};

namespace detail {
// Broadcom VC4 Architecture Reference, sections 3, 4, 7. Fixed schedule
// with one A-file source and either accumulators or a small immediate.
class Program {
    Frame &mem;
    unsigned count = 0;
    enum Reg : unsigned {
        input,
        layer,
        output,
        x,
        y,
        sixteen,
        mask,
        table,
        opaque,
        twenty_four,
        byte_mask,
        rounding,
        step,
        foreground,
        weight,
        row, // four rows of a block, until this QPU may use the VPM
        vpm_setup = row + 4,
        store_setup,
        r0 = 32,
        r1,
        r2,
        r3,
        r4,
        element = 38,
        discard = 39,
        vpm = 48,
        setup = 49,
        dma = 50,
        mutex = 51,
        tmu = 56,
        uniform = 128 // read address 32, which is r0's number here
    };
    enum Op { add = 12, sub = 13, shr = 14, shl = 17, band = 20, bor = 21, sat = 30 };
    static constexpr unsigned imm(unsigned n) { return 64 + n; }
    void emit(uint64_t word) {
        if (count < 512) mem.code[count] = word;
        ++count;
    }
    void load(uint64_t dest, uint32_t value, bool b = false) {
        emit(0xe002002700000000ULL | (uint64_t(b) << 44) | (dest << 38) | value);
    }
    void nop(unsigned signal = 1) { emit((uint64_t(signal) << 60) | 0x000009e7009e7000ULL); }
    void alu(unsigned op, uint64_t dst, unsigned a, unsigned b, bool flags = false, bool swap = false) {
        uint64_t ra = discard, rb = discard, signal = 1;
        auto mux = [&](unsigned src) -> uint64_t {
            if (src == uniform) {
                ra = 32;
                return 6;
            }
            if (src >= 64) {
                signal = 13;
                rb = src - 64;
                return 7;
            }
            if (src == dma) {
                rb = dma;
                return 7;
            }
            if (src >= r0 && src <= r4) return src - r0;
            ra = src;
            return 6;
        };
        const auto left = mux(a);
        const auto right = mux(b);
        uint64_t word = (signal << 60) | (uint64_t(flags) << 45) | (ra << 18) | (rb << 12);
        if (op == 0) { // mul24 via multiply ALU
            word |=
                (1ULL << 46) | (uint64_t(discard) << 38) | (dst << 32) | (2ULL << 29) | (left << 3) | right;
        } else {
            word |= (1ULL << 49) | (uint64_t(swap) << 44) | (dst << 38) | (uint64_t(discard) << 32) |
                    (uint64_t(op) << 24) | (left << 9) | (right << 6);
        }
        emit(word);
    }
    void move(unsigned dst, unsigned src, bool b = false) { alu(bor, dst, src, src, false, b); }
    void loop(Reg counter, unsigned target) {
        alu(sub, counter, counter, imm(1), true);
        // All lanes nonzero. Relative to PC after the three delay slots.
        emit(0xf01809e700000000ULL | uint32_t((target - count - 4) * 8));
        nop();
        nop();
        nop();
    }
    void convert(unsigned offset) {
        load(r0, offset);
        alu(add, r0, input, r0);
        move(tmu, r0);
        alu(add, tmu, r0, imm(4));
        nop(10);
        alu(band, r0, r4, mask);
        alu(shr, r1, r4, sixteen);
        nop(10);
        alu(band, r2, r4, mask);
        for (unsigned c = r0; c <= r2; ++c) {
            alu(shl, c, c, imm(2));
            alu(add, tmu, table, c);
        }
        nop(10);
        alu(shl, r3, r4, sixteen);
        nop(10);
        alu(shl, r0, r4, imm(8));
        alu(bor, r3, r3, r0);
        nop(10);
        alu(bor, r3, r3, r4);
        alu(bor, r3, r3, opaque);
    }
    void blend(unsigned offset) {
        load(r0, offset);
        alu(add, tmu, layer, r0);
        nop(10);
        move(foreground, r4);
        alu(shr, r0, r4, twenty_four);
        alu(sub, weight, byte_mask, r0);
        move(r2, opaque);
        // Divide by 255 with the same integer rounding as scanout::over.
        for (unsigned i = 0; i < 3; ++i) {
            unsigned shift = i == 2 ? unsigned(sixteen) : imm(i * 8);
            alu(shr, r0, r3, shift);
            alu(band, r0, r0, byte_mask);
            alu(0, r0, r0, weight);
            alu(add, r0, r0, rounding);
            alu(shr, r1, r0, imm(8));
            alu(add, r0, r0, r1);
            alu(shr, r0, r0, imm(8));
            alu(shl, r0, r0, shift);
            alu(bor, r2, r2, r0);
        }
        alu(sat, r3, r2, foreground);
    }

  public:
    explicit Program(Frame &f) : mem(f) {}
    static constexpr unsigned pitch = Scratch::width * 4;
    static constexpr unsigned source_pitch(Mode mode) {
        return (pitch * (mode.bgra ? 1 : 2)) >> mode.doubled;
    }
    // One program for every QPU, so that a slice's instruction cache holds it once. Each QPU gets a band
    // of 16x4 blocks and four VPM rows of its own.
    void bands(uint32_t bus, Mode mode, unsigned qpus) {
        constexpr unsigned blocks = Scratch::height / 4;
        for (unsigned i = 0; i < qpus; ++i) {
            const unsigned first = blocks * i / qpus, line = 4 * first;
            mem.uniforms[i] = {
                uint32_t(bus + offsetof(Frame, source) + (line >> mode.doubled) * source_pitch(mode)),
                uint32_t(bus + offsetof(Frame, overlay) + line * pitch),
                uint32_t(bus + offsetof(Frame, output) + line * pitch),
                blocks * (i + 1) / qpus - first,
                0x1a00 | 4 * i,           // horizontal 32-bit VPM, stride one
                0x82104000 | 4 * i << 7}; // store four rows, 16 words, horizontal
        }
    }
    unsigned build(uint32_t bus, Mode mode) {
        const auto [double_size, composite, bgra] = mode;
        static_assert(Scratch::width % 16 == 0 && Scratch::height % 4 == 0);
        const unsigned src_pitch = source_pitch(mode);
        move(r0, uniform);
        alu(shr, r1, element, imm(double_size));
        alu(shl, r1, r1, imm(bgra ? 2 : 3));
        alu(add, input, r0, r1);
        move(r0, uniform);
        alu(shl, r1, element, imm(2));
        alu(add, layer, r0, r1);
        move(output, uniform);
        move(y, uniform);
        move(vpm_setup, uniform);
        move(store_setup, uniform);
        load(sixteen, 16);
        load(mask, 65535);
        load(table, bus + offsetof(Frame, lut));
        load(opaque, 0xff000000);
        load(twenty_four, 24);
        load(byte_mask, 255);
        load(rounding, 128);
        load(step, 64);
        const unsigned vertical = count;
        load(x, Scratch::width / 16);
        const unsigned horizontal = count;
        for (unsigned j = 0; j < 4; ++j) {
            const unsigned offset = (j >> double_size) * src_pitch;
            if (bgra) {
                load(r0, offset);
                alu(add, tmu, input, r0);
                nop(10);
                alu(bor, r3, r4, opaque);
            } else
                convert(offset);
            if (composite) blend(j * pitch);
            move(row + j, r3);
        }
        // The references do not say whether QPUs may set up and start stores at the same time, so one at a time.
        move(r0, mutex); // waits for it
        move(setup, vpm_setup, true);
        for (unsigned j = 0; j < 4; ++j)
            move(vpm, row + j);
        load(setup, 0xc0000000 | (pitch - 64), true);
        move(setup, store_setup, true);
        move(dma, output, true);
        move(r0, dma); // VPM store wait
        move(mutex, r0);
        load(r0, (bgra ? 64 : 128) >> double_size);
        alu(add, input, input, r0);
        move(r0, step);
        alu(add, layer, layer, r0);
        alu(add, output, output, r0);
        loop(x, horizontal);
        load(r0, ((4 >> double_size) - 1) * src_pitch);
        alu(add, input, input, r0);
        load(r0, 3 * pitch);
        alu(add, layer, layer, r0);
        alu(add, output, output, r0);
        loop(y, vertical);
        nop();
        nop();
        nop();
        nop(3);
        nop();
        nop();
        return count <= 512 ? count : 0;
    }
};
} // namespace detail

// Standalone firmware test only. Exclusive, cache-disabled ARM mapping and
// reset-lifetime allocation. No concurrent CT jobs or firmware V3D clients.
// On any post-submit failure the harness must stop until a board reset.
// `elapsed`: ticks from the first submission until all QPUs had finished.
template <class Device>
Result run_frame(Engine<Device> &engine, Frame &frame, uint64_t pa, Mode mode, unsigned qpus = 1,
                 uint64_t *elapsed = nullptr) {
    Device &io = engine.io;
    if (engine.quarantined) return Result::fault;
    if ((pa & 4095) || pa < PI3_PHYS_BASE || pa > PI3_PANIC_PA - sizeof(Frame)) return Result::bad_memory;
    const auto limit = io.timeout_ticks();
    if (!limit) return Result::unavailable;
    if (io.read(0) != 0x02443356) return Result::unavailable;
    const auto ident = io.read(4); // slices in bits 4-7, QPUs in each in bits 8-11
    if (!qpus || qpus > Frame::max_qpus || qpus > ((ident >> 4) & 15) * ((ident >> 8) & 15))
        return Result::unavailable;
    constexpr unsigned queue = 0x43c, errors = 0xf20;
    auto state = io.read(queue);
    const auto ct = io.read(0x100) | io.read(0x104);
    if ((ct & 8) || (state & 128) || (io.read(errors) & 0xefff)) return Result::fault;
    if ((ct & 0x30) || (io.read(0x130) & 0x10f) || (state & 63) ||
        uint8_t(state >> 8) != uint8_t(state >> 16))
        return Result::busy;
    const uint32_t bus = uint32_t(pa) | 0xc0000000u;
    detail::Program program(frame);
    if (!program.build(bus, mode)) return Result::bad_memory;
    program.bands(bus, mode, qpus);
    if (!mode.bgra)
        for (unsigned i = 0; i < 65536; ++i)
            frame.lut[i] = display::scanout::half_to_byte(i);
    io.barrier();
    io.write(0x504, qpus); // reserve 256 bytes of VPM for each before any vertex work
    io.barrier();
    if ((io.read(0x504) & 31) != qpus) return Result::unavailable;
    io.write(0x20, 4);          // L2 clear
    io.write(0x24, 0x0f0f0f0f); // clear all four slice caches
    io.barrier();
    engine.quarantined = true;
    const auto start = io.ticks();
    const uint8_t expected = uint8_t((state >> 8) + qpus);
    for (unsigned i = 0; i < qpus; ++i) {
        io.write(0x434, uint32_t(bus + offsetof(Frame, uniforms) + i * sizeof(Uniforms)));
        io.write(0x438, sizeof(frame.uniform_page) / 4); // a limit, in words or bytes: enough for both
        io.write(0x430, bus);                            // queues the program with the two above
        io.barrier();
    }
    do {
        state = io.read(queue);
        if ((state & 128) || (io.read(errors) & 0xefff)) return Result::fault;
        if (!(state & 63) && uint8_t(state >> 8) == expected && uint8_t(state >> 16) == expected) {
            if (elapsed) *elapsed = io.ticks() - start;
            io.barrier();
            engine.quarantined = false;
            return Result::complete;
        }
    } while (io.ticks() - start < limit);
    return Result::timeout;
}
} // namespace malum::vc4
