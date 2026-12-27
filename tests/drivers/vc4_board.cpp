// SPDX-License-Identifier: MIT
// The model as a V3D for the real test image: test_pi3_vc4.py stops QEMU at each access to a V3D register and asks
// here. argv[1] is QEMU's RAM, shared. "r OFFSET" answers the value, "w OFFSET VALUE" 0, all in hex.
#include "vc4_model.hpp"
#include <fcntl.h>
#include <sys/mman.h>

using namespace vc4_model;

int main(int argc, char **argv) {
    CHECK(argc == 2);
    const int file = open(argv[1], O_RDWR);
    void *ram =
        file < 0 ? MAP_FAILED : mmap(nullptr, 0x40000000, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
    CHECK(ram != MAP_FAILED);
    auto &frame = *reinterpret_cast<Frame *>(static_cast<char *>(ram) + pa);
    constexpr unsigned scratch_pa = 0x10000000;
    auto &scratch = *reinterpret_cast<Scratch *>(static_cast<char *>(ram) + scratch_pa);
    unsigned reserved = 0, uniforms = 0, made = 0, done = 0, current = 0, frames = 0, offset, value;
    Queue queue;
    char op;
    while (std::scanf(" %c %x", &op, &offset) == 2) {
        if (op == 'r') {
            // Programs run when the CPU asks whether they have finished. The first answer still shows them queued.
            const bool running = offset == 0x43c && !queue.uniforms.empty();
            switch (offset) {
            case 0:
                value = 0x02443356;
                break;
            case 4:
                value = 0x430;
                break;
            case 0x114:
                value = current;
                break;
            case 0x138:
                value = frames & 255;
                break;
            case 0x43c:
                value = (made & 255) << 16 | (done & 255) << 8 | unsigned(running);
                break;
            case 0x504:
                value = reserved;
                break;
            case 0x100:
            case 0x104:
            case 0x130:
                value = 0;
                break;
            case 0xf20:
                value = 0x1000;
                break;
            default:
                CHECK(false);
            }
            if (running) {
                done += unsigned(queue.uniforms.size());
                queue.run(frame, sizeof(frame.source), true, reserved);
            }
        } else {
            CHECK(op == 'w' && std::scanf("%x", &value) == 1);
            switch (offset) {
            case 0x20:
                CHECK(value == 4);
                break;
            case 0x24:
                CHECK(value == 0x0f0f0f0f);
                break;
            case 0x114:
                current = value;
                break;
            case 0x10c:
                CHECK(current == (scratch_pa | 0xc0000000) && value > current && value <= current + 4096);
                execute(scratch, current, value - current);
                current = value;
                ++frames;
                break;
            case 0x434:
                uniforms = value;
                break;
            case 0x438:
                CHECK(value >= 24 && value < 4096);
                break;
            case 0x430:
                CHECK(value == base && uniforms >= base + offsetof(Frame, uniforms) &&
                      uniforms < base + offsetof(Frame, lut));
                queue.uniforms.push_back(uniforms);
                ++made;
                break;
            case 0x504:
                reserved = value & 31;
                break;
            default:
                CHECK(false);
            }
            value = 0;
        }
        std::printf("%x\n", value);
        std::fflush(stdout);
    }
}
