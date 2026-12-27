// SPDX-License-Identifier: MIT
// malum-kext/dwc2_host.hpp against a simulated DWC2 core with a hub and a mouse. The devices are strict: a wrong
// address, data PID, packet size, speed or split token is an error, and a hub's transaction translator only answers
// a complete-split that comes after its start-split and, for interrupt transfers, in the same frame.

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "dwc2_host.hpp"

using namespace malum;
using namespace malum::dwc2;

#define CHECK(x)                                                                                                        \
    do {                                                                                                               \
        if (!(x)) {                                                                                                    \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x);                                               \
            std::exit(1);                                                                                              \
        }                                                                                                              \
    } while (0)

using Bytes = std::vector<uint8_t>;
enum class Reply { Ack, Nak, Stall, None }; // None: no answer at all, a transaction error

struct Device {
    Speed speed;
    uint8_t mps0;
    Bytes device, config, extra; // extra: the hub or report descriptor
    uint8_t extra_type;
    uint8_t addr = 0u, next_addr = 0u, configured = 0u;
    Device *port[5]{};             // of a hub
    uint32_t status[5]{}, change[5]{};
    Bytes setup, data;
    size_t done = 0u;
    int toggle = 1, ep1_toggle = 0;
    bool stalled = false, ep1_halted = false;
    std::vector<Bytes> reports;
    int naks = 0; // before each control packet is taken

    void reset() {
        addr = next_addr = configured = 0u;
        ep1_toggle = 0;
    }

    void take_setup() {
        const uint8_t type = setup[0], req = setup[1], value_hi = setup[3];
        const uint32_t value = setup[2] | (setup[3] << 8), index = setup[4] | (setup[5] << 8);
        const size_t length = setup[6] | (setup[7] << 8);
        data.clear();
        done = 0u;
        toggle = 1;
        stalled = false;
        if (type == 0x80 && req == 6 && value_hi == 1) data = device;
        else if (type == 0x80 && req == 6 && value_hi == 2) data = config;
        else if ((type == 0xA0 || type == 0x81) && req == 6 && value_hi == extra_type) data = extra;
        else if (type == 0x00 && req == 5) next_addr = uint8_t(value);
        else if (type == 0x00 && req == 9) configured = uint8_t(value);
        else if (type == 0x02 && req == 1 && index == 0x81u) ep1_halted = false, ep1_toggle = 0;
        else if (type == 0xA3 && req == 0 && index >= 1 && index <= 4)
            data = {uint8_t(status[index]), uint8_t(status[index] >> 8), uint8_t(change[index]), 0};
        else if (type == 0x23 && req == 3 && value == usb::kHubFeatPortPower) {
            status[index] |= 1u << 8;
            if (port[index]) plug(index, port[index]);
        } else if (type == 0x23 && req == 3 && value == usb::kHubFeatPortReset) {
            port[index]->reset();
            status[index] |= usb::kHubPortStatEnable;
        } else if (type == 0x23 && req == 1) {
            if (value == usb::kHubFeatCPortConn) change[index] = 0u;
        } else stalled = true; // SET_IDLE too, which a mouse may refuse
        if (data.size() > length) data.resize(length);
    }

    void plug(size_t p, Device *d) {
        port[p] = d;
        change[p] = 1u;
        status[p] = 1u << 8;
        if (d) status[p] |= 1u | (d->speed == kLow ? 1u << 9 : d->speed == kHigh ? 1u << 10 : 0u);
    }

    // One packet to or from this device. `buf` is the payload, sent or received.
    Reply packet(uint8_t ep, bool in, Pid pid, Bytes &buf, uint32_t mps) {
        if (ep == 1u) {
            CHECK(in && configured != 0u);
            if (ep1_halted) return Reply::Stall;
            if (reports.empty()) return Reply::Nak;
            buf = reports.front();
            reports.erase(reports.begin());
            (void)pid;
            ep1_toggle ^= 1;
            return Reply::Ack;
        }
        CHECK(ep == 0u && (mps == mps0 || (mps == 8u && addr == 0u) || (mps == 64u && speed == kHigh)));
        if (naks > 0 && pid != kSetup) {
            --naks;
            return Reply::Nak;
        }
        if (pid == kSetup) {
            CHECK(!in && buf.size() == 8u);
            setup = buf;
            take_setup();
            return Reply::Ack;
        }
        if (stalled) return Reply::Stall;
        const bool reads = (setup[0] & 0x80u) != 0u;
        if (in && reads) {
            CHECK(pid == (toggle ? kData1 : kData0));
            const size_t n = std::min<size_t>(mps0, data.size() - done);
            buf.assign(data.begin() + long(done), data.begin() + long(done + n));
            done += n;
            toggle ^= 1;
            return Reply::Ack;
        }
        CHECK(pid == kData1 && (in ? !reads : buf.empty())); // the status stage
        buf.clear();
        if (next_addr) addr = next_addr, next_addr = 0u;
        return Reply::Ack;
    }
};

struct SimIo {
    Device *root = nullptr;
    uint32_t reg[0x1000 / 4]{};
    uint8_t memory[kDmaBytes]{};
    volatile uint8_t *mem = memory;
    uint32_t bus = 0xC0100000u;
    uint64_t us = 0u;
    int splits = 0, attached = 0, detached = 0;
    uint32_t lose = 0u; // answers to interrupt packets to lose on the bus
    std::vector<Bytes> got;
    HidInfo info{};
    struct { bool held; uint64_t at; uint8_t addr, ep; bool in; Reply reply; Bytes buf; Pid pid; } tt{};

    uint32_t uframe() const { return uint32_t(us / 125u) & 0x3FFFu; }
    uint32_t rd(uint32_t r) {
        us += 1u;
        if (r == kHfnum) return uframe();
        if (r == kGrstctl) return 1u << 31;
        if (r == kGsnpsid) return 0x4F54280Au;
        return reg[r / 4];
    }
    void wr(uint32_t r, uint32_t v) {
        us += 1u;
        if (r == kHcint) reg[r / 4] &= ~v;
        else if (r == kHprt0) port_write(v);
        else reg[r / 4] = v;
        if (r == kHcchar && (v & kChEnable) && !(v & kChDisable)) run(v);
        if (r == kHcchar && (v & kChDisable)) reg[kHcint / 4] |= kIntHalted;
    }
    void port_write(uint32_t v) {
        uint32_t &p = reg[kHprt0 / 4];
        CHECK((v & kPrtEnabled) == 0u); // a written 1 would switch the port off
        const bool was = (p & kPrtReset) != 0u;
        p = (v & (kPrtReset | kPrtPower)) | (p & (kPrtEnabled | (3u << 17)));
        if (root && (v & kPrtPower)) p |= kPrtConnected;
        if (was && !(v & kPrtReset) && root) {
            root->reset();
            p = (p & ~(3u << 17)) | kPrtEnabled | (uint32_t(root->speed) << 17);
        }
    }
    void unplug_root() {
        root = nullptr;
        reg[kHprt0 / 4] &= ~(kPrtConnected | kPrtEnabled);
    }

    static Device *find(Device *d, uint8_t addr, Device **parent, uint32_t *at) {
        if (!d) return nullptr;
        if (d->addr == addr) return d;
        for (uint32_t p = 1; p < 5; ++p) {
            if (!d->port[p] || !(d->status[p] & usb::kHubPortStatEnable)) continue;
            if (Device *x = find(d->port[p], addr, parent, at)) {
                if (*parent == nullptr) *parent = d, *at = p;
                return x;
            }
        }
        return nullptr;
    }

    void finish(uint32_t bits) { reg[kHcint / 4] |= bits | kIntHalted; }
    void deliver(Reply r, const Bytes &buf, bool in, Pid pid, bool toggle_ok) {
        if (r == Reply::Nak) return finish(kIntNak);
        if (r == Reply::Stall) return finish(kIntStall);
        if (r == Reply::None) return finish(1u << 7);
        if (!toggle_ok) return finish(kIntToggle);
        (void)pid;
        uint32_t &size = reg[kHctsiz / 4];
        if (in) {
            const uint32_t at = reg[kHcdma / 4] - bus;
            CHECK(at % 4u == 0u && at + buf.size() <= sizeof(memory) && buf.size() <= (size & 0x7FFFFu));
            std::copy(buf.begin(), buf.end(), memory + at);
            size -= uint32_t(buf.size());
        }
        finish(kIntDone | kIntAck);
    }

    void run(uint32_t c) {
        us += 125u;
        const uint8_t addr = (c >> 22) & 0x7Fu, ep = (c >> 11) & 0xFu;
        const bool in = (c >> 15) & 1u, periodic = ((c >> 18) & 3u) == kInterrupt;
        const uint32_t size = reg[kHctsiz / 4], split = reg[kHcsplt / 4];
        const Pid pid = Pid(size >> 29);
        CHECK(((size >> 19) & 0x3FFu) == 1u && ((c >> 20) & 3u) == 1u);
        Device *parent = nullptr;
        uint32_t at_port = 0u;
        Device *d = find(root, addr, &parent, &at_port);
        if (!d) return finish(1u << 7);
        CHECK(((c >> 17) & 1u) == (d->speed == kLow ? 1u : 0u));
        const bool translated = parent && parent->speed == kHigh && d->speed != kHigh;
        CHECK(translated == ((split & kSplitEnable) != 0u));
        Bytes buf;
        if (!in) buf.assign(memory + (reg[kHcdma / 4] - bus), memory + (reg[kHcdma / 4] - bus) + (size & 0x7FFFFu));
        const auto exchange = [&](bool &toggle_ok) {
            toggle_ok = !(ep == 1u) || pid == (d->ep1_toggle ? kData1 : kData0);
            return d->packet(ep, in, pid, buf, c & 0x7FFu);
        };
        bool toggle_ok = true;
        if (!translated) {
            const Reply r = exchange(toggle_ok);
            return deliver(r, buf, in, pid, toggle_ok);
        }
        ++splits;
        CHECK(((split >> 7) & 0x7Fu) == parent->addr && (split & 0x7Fu) == at_port && ((split >> 14) & 3u) == 3u);
        if (!(split & kSplitComplete)) {
            tt = {true, us / 125u, addr, ep, in, Reply::Ack, {}, pid};
            if (periodic) CHECK((uframe() & 7u) <= 3u); // or the answer comes in the next frame
            return finish(kIntAck);
        }
        const uint64_t age = us / 125u - tt.at;
        CHECK(tt.addr == addr && tt.ep == ep && tt.in == in && tt.pid == pid);
        if (!tt.held || (periodic && tt.at / 8u != us / 1000u)) return finish(1u << 7);
        if (age < 3u) return finish(kIntNyet);
        tt.held = false;
        Reply r = exchange(toggle_ok);
        if (periodic && r == Reply::Ack && lose) --lose, r = Reply::None;
        deliver(r, buf, in, pid, toggle_ok);
    }

    void delay_us(unsigned n) { us += n; }
    void sleep_ms(unsigned n) { us += n * 1000u; }
    void *attach(const HidInfo &i) {
        ++attached;
        info = i;
        return this;
    }
    void report(void *, uint32_t n) { got.emplace_back(memory + kReportAt, memory + kReportAt + n); }
    void detach(void *) { ++detached; }
    void log(const char *what, uint32_t a, uint32_t b) { std::printf("%s 0x%x 0x%x\n", what, a, b); }
};

Device make_mouse(Speed speed) {
    Device m{};
    m.speed = speed;
    m.mps0 = 8u;
    m.device = {18, 1, 0x10, 1, 0, 0, 0, 8, 0x34, 0x12, 0x78, 0x56, 0, 1, 0, 0, 0, 1};
    m.config = {9, 2, 34, 0, 1, 1, 0, 0xA0, 50, 9, 4, 0, 0, 1, 3, 1, 2, 0, 9, 0x21, 0x11, 1, 0, 1, 0x22, 52, 0,
                7, 5, 0x81, 3, 4, 0, 10};
    m.extra = Bytes(52);
    for (size_t i = 0; i < 52; ++i)
        m.extra[i] = uint8_t(i * 5u + 1u);
    m.extra_type = 0x22u;
    return m;
}

Device make_hub(Speed speed) {
    Device h{};
    h.speed = speed;
    h.mps0 = speed == kHigh ? 64u : 8u;
    h.device = {18, 1, 0, 2, 9, 0, 1, h.mps0, 0x24, 0x04, 0x14, 0x95, 0, 2, 0, 0, 0, 1};
    h.config = {9, 2, 25, 0, 1, 1, 0, 0xE0, 1, 9, 4, 0, 0, 1, 9, 0, 0, 0, 7, 5, 0x81, 3, 1, 0, 12};
    h.extra = {9, 0x29, 4, 9, 0, 50, 1, 0, 0xFF};
    h.extra_type = 0x29u;
    return h;
}

void test(Speed hub_speed, Speed mouse_speed) {
    Device hub = make_hub(hub_speed), mouse = make_mouse(mouse_speed);
    hub.port[3] = &mouse;
    hub.naks = mouse.naks = 5;
    static SimIo io;
    io = {};
    io.mem = io.memory;
    io.root = &hub;
    io.reg[kHprt0 / 4] = kPrtEnabled | kPrtPower | kPrtConnected; // as firmware that used USB may leave it
    Host<SimIo> host(io);
    CHECK(host.start());
    host.scan();
    CHECK(io.attached == 1 && hub.addr == 1u && mouse.addr == 2u && mouse.configured == 1u);
    CHECK(io.info.vid == 0x1234u && io.info.pid == 0x5678u && io.info.proto == 2u && io.info.mps == 4u);
    CHECK(io.info.desc_len == 52u && std::memcmp(io.info.desc, mouse.extra.data(), 52u) == 0);
    CHECK((io.splits != 0) == (hub_speed == kHigh && mouse_speed != kHigh));

    host.poll();
    CHECK(io.got.empty());
    for (uint8_t i = 0; i < 40u; ++i) { // at every point of a frame
        mouse.reports.push_back({uint8_t(i & 1u), i, uint8_t(255u - i), 0u});
        host.poll();
        io.us += 8000u + 77u;
        CHECK(io.got.size() == i + 1u && io.got.back() == Bytes({uint8_t(i & 1u), i, uint8_t(255u - i), 0u}));
    }
    if (hub_speed == kHigh) { // one lost report costs at most the next one
        io.lose = 1u;
        for (uint8_t i = 0; i < 4u; ++i)
            mouse.reports.push_back({0u, i, i, 0u});
        for (int i = 0; i < 4; ++i)
            host.poll();
        CHECK(io.got.size() == 42u && io.got.back() == Bytes({0u, 3u, 3u, 0u}));
    }
    mouse.reports.push_back({0u, 7u, 7u, 0u}); // so that the PID is not DATA0 when the halt resets it
    host.poll();
    const size_t before = io.got.size();
    mouse.ep1_halted = true;
    host.poll();
    mouse.reports.push_back({1u, 2u, 3u, 0u});
    host.poll();
    CHECK(io.got.size() == before + 1u);

    hub.plug(3, nullptr);
    host.scan();
    CHECK(io.detached == 1);
    host.poll();
    mouse.reset();
    hub.plug(1, &mouse); // into another port
    host.scan();
    CHECK(io.attached == 2 && mouse.addr == 2u);
    mouse.reports.push_back({0u, 9u, 9u, 0u});
    host.poll();
    CHECK(io.got.size() == before + 2u);

    io.unplug_root();
    host.scan();
    CHECK(io.detached == 2);
    host.poll();
}

int main() {
    test(kHigh, kLow);  // most mice on the Pi 3's own hub
    test(kHigh, kFull);
    test(kFull, kFull); // QEMU
    test(kFull, kLow);

    static SimIo io; // straight into the root port, as on a Pi 3 A+
    io.mem = io.memory;
    Device mouse = make_mouse(kFull);
    io.root = &mouse;
    Host<SimIo> host(io);
    CHECK(host.start());
    host.scan();
    mouse.reports.push_back({0u, 1u, 1u, 0u});
    host.poll();
    CHECK(io.attached == 1 && io.got.size() == 1u && io.splits == 0);
}
