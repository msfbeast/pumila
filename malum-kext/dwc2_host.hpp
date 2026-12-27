#pragma once
/* SPDX-License-Identifier: MIT */
/* A small polled USB host for the DWC2 controller of the BCM2835 family (Raspberry Pi 3): mice, keyboards and the
 * hubs in front of them. One channel, one packet at a time, no interrupts. Devices slower than a high-speed hub they
 * hang off are reached with split transactions (USB 2.0 §11.14 to §11.22).
 *
 * No kernel calls, so tests/dwc2_host_driver.cpp runs it against a simulated controller. Io provides:
 *   uint32_t rd(uint32_t reg);  void wr(uint32_t reg, uint32_t value);
 *   volatile uint8_t *mem;      uint32_t bus;     kDmaBytes of memory and its address on the controller's bus
 *   void delay_us(unsigned);    void sleep_ms(unsigned);
 *   void *attach(const HidInfo &);  void report(void *hid, uint32_t bytes);  void detach(void *hid);
 *   void log(const char *what, uint32_t a, uint32_t b); */

#include <stdint.h>

#include "usb_config.hpp"
#include "usb_protocol.hpp"

namespace malum::dwc2 {

inline constexpr uint32_t kDmaBytes = 0x2000u;
inline constexpr uint32_t kSetupAt = 0u, kDataAt = 0x100u, kDataMax = 0x800u, kReportAt = 0x1000u, kScratchAt = 0x1800u;

/* Core registers */
inline constexpr uint32_t kGahbcfg = 0x008u, kGusbcfg = 0x00Cu, kGrstctl = 0x010u, kGintmsk = 0x018u;
inline constexpr uint32_t kGrxfsiz = 0x024u, kGnptxfsiz = 0x028u, kGsnpsid = 0x040u, kHptxfsiz = 0x100u;
inline constexpr uint32_t kHcfg = 0x400u, kHfnum = 0x408u, kHprt0 = 0x440u, kPcgctl = 0xE00u;
/* Host channel 0 */
inline constexpr uint32_t kHcchar = 0x500u, kHcsplt = 0x504u, kHcint = 0x508u, kHctsiz = 0x510u, kHcdma = 0x514u;

inline constexpr uint32_t kPrtConnected = 1u << 0, kPrtEnabled = 1u << 2, kPrtReset = 1u << 8, kPrtPower = 1u << 12;
inline constexpr uint32_t kPrtWriteClears = (1u << 1) | (1u << 2) | (1u << 3) | (1u << 5);
inline constexpr uint32_t kChEnable = 1u << 31, kChDisable = 1u << 30, kChOddFrame = 1u << 29;
inline constexpr uint32_t kSplitEnable = 1u << 31, kSplitComplete = 1u << 16, kSplitWhole = 3u << 14;
inline constexpr uint32_t kIntDone = 1u << 0, kIntHalted = 1u << 1, kIntStall = 1u << 3, kIntNak = 1u << 4;
inline constexpr uint32_t kIntAck = 1u << 5, kIntNyet = 1u << 6, kIntToggle = 1u << 10;

enum Speed : uint8_t { kHigh = 0u, kFull = 1u, kLow = 2u }; /* as in HPRT0 */
enum Pid : uint8_t { kData0 = 0u, kData1 = 2u, kSetup = 3u };
enum EpType : uint8_t { kControl = 0u, kInterrupt = 3u };
enum class Result : uint8_t { Ok, Nak, Stall, Toggle, Error };

struct HidInfo {
    uint16_t vid, pid;
    uint8_t proto; /* 1 keyboard, 2 mouse */
    uint16_t mps;
    const uint8_t *desc;
    uint16_t desc_len;
};

template <class Io> class Host {
  public:
    static constexpr uint32_t kMaxDevs = 12u, kMaxHids = 8u, kMaxPorts = 8u, kMaxTries = 4u;

    explicit Host(Io &io) noexcept : io_(io) {}

    /* Reset the core and power the root port. */
    bool start() noexcept {
        const uint32_t id = io_.rd(kGsnpsid);
        if ((id >> 16) != 0x4F54u) {
            io_.log("no DWC2 controller, id", id, 0u);
            return false;
        }
        io_.wr(kGahbcfg, 0u);
        io_.wr(kGintmsk, 0u);
        io_.wr(kPcgctl, 0u); /* clocks on */
        /* The internal 8-bit UTMI+ PHY, with neither the ULPI nor the OTG options. */
        io_.wr(kGusbcfg, io_.rd(kGusbcfg) & ~((1u << 22) | (1u << 20) | (1u << 9) | (1u << 8) | (1u << 4) | (1u << 3)));
        if (!wait_reg(kGrstctl, 1u << 31, 1u << 31)) return false;
        io_.wr(kGrstctl, 1u);
        if (!wait_reg(kGrstctl, 1u, 0u)) return false;
        io_.wr(kGusbcfg, io_.rd(kGusbcfg) | (1u << 29)); /* host mode; takes up to 25 ms */
        io_.sleep_ms(50u);
        io_.wr(kPcgctl, 0u);
        io_.wr(kHcfg, io_.rd(kHcfg) & ~7u);
        io_.wr(kGrxfsiz, 774u); /* FIFO sizes in words, as Linux sets them on this chip */
        io_.wr(kGnptxfsiz, (256u << 16) | 774u);
        io_.wr(kHptxfsiz, (512u << 16) | (774u + 256u));
        io_.wr(kGrstctl, (0x10u << 6) | (1u << 5));
        if (!wait_reg(kGrstctl, 1u << 5, 0u)) return false;
        io_.wr(kGrstctl, 1u << 4);
        if (!wait_reg(kGrstctl, 1u << 4, 0u)) return false;
        io_.wr(kGahbcfg, (1u << 5) | (1u << 4)); /* DMA; bit 4 is this chip's "wait for AXI writes" */
        io_.wr(kHprt0, port() | kPrtPower);
        io_.sleep_ms(100u);
        return true;
    }

    /* Look for devices that came or went. Call a few times a second. */
    void scan() noexcept {
        const uint32_t p = io_.rd(kHprt0);
        const bool up = (p & kPrtConnected) != 0u;
        if (root_ != 0u && (!up || (p & kPrtEnabled) == 0u)) {
            remove(root_);
            root_ = 0u;
        }
        if (!up) root_tries_ = 0u;
        if (up && root_ == 0u && root_tries_ < kMaxTries) {
            ++root_tries_;
            io_.sleep_ms(100u);
            io_.wr(kHprt0, port() | kPrtReset);
            io_.sleep_ms(60u);
            io_.wr(kHprt0, port() & ~kPrtReset);
            io_.sleep_ms(20u);
            const uint32_t now = io_.rd(kHprt0);
            if ((now & kPrtEnabled) != 0u) root_ = enumerate(0u, 0u, static_cast<Speed>((now >> 17) & 3u));
        }
        for (uint8_t a = 1u; a <= kMaxDevs; ++a)
            if (dev_[a].live && dev_[a].ports != 0u) scan_hub(a);
    }

    /* Ask every mouse and keyboard for a report. Call about every 8 ms. */
    void poll() noexcept {
        for (Hid &h : hid_) {
            if (h.handle == nullptr) continue;
            uint32_t got = 0u;
            const Result r = transaction(dev_[h.addr], h.ep, kInterrupt, true, h.pid, kReportAt, h.mps, h.mps, got);
            /* Toggle: an earlier report was lost on its way here. The device has gone on past this one too, so the
             * next has the PID this one should have had. */
            if (r == Result::Ok) h.pid = other(h.pid);
            if (r == Result::Ok && got != 0u) io_.report(h.handle, got);
            if (r == Result::Stall) {
                (void)control(dev_[h.addr], 0x02u, 1u, 0u, static_cast<uint16_t>(h.ep | 0x80u), 0u);
                h.pid = kData0;
            }
        }
    }

  private:
    struct Dev {
        bool live;
        Speed speed;
        uint8_t mps0;
        uint8_t parent, port;       /* the hub it hangs off; 0 is the root port */
        uint8_t tt_hub, tt_port;    /* the high-speed hub that translates for it; 0 is none */
        uint8_t ports;              /* of a hub */
        uint8_t child[kMaxPorts + 1u];
        uint8_t tries[kMaxPorts + 1u];
    };
    struct Hid {
        void *handle;
        uint8_t addr, ep;
        Pid pid;
        uint16_t mps;
    };

    Io &io_;
    Dev dev_[kMaxDevs + 1u]{}; /* by address; 0 is a device that has none yet */
    Hid hid_[kMaxHids]{};
    uint8_t root_ = 0u, root_tries_ = 0u;

    static constexpr Pid other(Pid p) noexcept { return p == kData0 ? kData1 : kData0; }
    /* HPRT0 without the bits that a written 1 would clear, the port's own enable bit among them. */
    uint32_t port() noexcept { return io_.rd(kHprt0) & ~kPrtWriteClears; }
    uint32_t le16(uint32_t at) noexcept { return io_.mem[at] | (static_cast<uint32_t>(io_.mem[at + 1u]) << 8); }

    bool wait_reg(uint32_t reg, uint32_t mask, uint32_t want) noexcept {
        for (uint32_t i = 0u; i < 100u; ++i) {
            if ((io_.rd(reg) & mask) == want) return true;
            io_.sleep_ms(1u);
        }
        io_.log("register did not settle", reg, io_.rd(reg));
        return false;
    }

    /* One packet on channel 0. Returns HCINT, or 0 if the channel had to be stopped. */
    uint32_t channel(const Dev &d, uint8_t addr, uint8_t ep, EpType type, bool in, Pid pid, uint32_t at, uint32_t len,
                     uint32_t mps, uint32_t split) noexcept {
        io_.wr(kHcint, ~0u);
        io_.wr(kHcsplt, split);
        io_.wr(kHctsiz, (static_cast<uint32_t>(pid) << 29) | (1u << 19) | len);
        io_.wr(kHcdma, io_.bus + at);
        uint32_t c = mps | (static_cast<uint32_t>(ep) << 11) | (in ? 1u << 15 : 0u) |
                     (d.speed == kLow ? 1u << 17 : 0u) | (static_cast<uint32_t>(type) << 18) | (1u << 20) |
                     (static_cast<uint32_t>(addr) << 22) | kChEnable;
        if (type == kInterrupt && (io_.rd(kHfnum) & 1u) == 0u) c |= kChOddFrame; /* in the next (micro)frame */
        io_.wr(kHcchar, c);
        for (uint32_t i = 0u; i < 220u; ++i) {
            const uint32_t s = io_.rd(kHcint);
            if ((s & kIntHalted) != 0u) return s;
            if (i < 200u) io_.delay_us(5u);
            else io_.sleep_ms(1u);
        }
        io_.wr(kHcchar, c | kChDisable);
        for (uint32_t i = 0u; i < 20u && (io_.rd(kHcint) & kIntHalted) == 0u; ++i)
            io_.sleep_ms(1u);
        return 0u;
    }

    static Result result(uint32_t s) noexcept {
        if ((s & kIntDone) != 0u) return Result::Ok;
        if ((s & kIntStall) != 0u) return Result::Stall;
        if ((s & kIntToggle) != 0u) return Result::Toggle;
        if ((s & kIntNak) != 0u) return Result::Nak;
        return Result::Error;
    }

    /* Wait for a microframe that `ok` accepts, at most about two frames. */
    template <class F> void wait_uframe(F ok) noexcept {
        for (uint32_t i = 0u; i < 400u && !ok(io_.rd(kHfnum) & 0x3FFFu); ++i)
            io_.delay_us(5u);
    }

    /* One packet, translated by a hub if it has to be. An IN packet leaves its size in `got`. */
    Result transaction(const Dev &d, uint8_t ep, EpType type, bool in, Pid pid, uint32_t at, uint32_t len, uint32_t mps,
                       uint32_t &got) noexcept {
        const uint8_t addr = static_cast<uint8_t>(&d - dev_);
        const uint32_t size = in ? mps : len;
        uint32_t s = 0u;
        if (d.tt_hub == 0u) {
            s = channel(d, addr, ep, type, in, pid, at, size, mps, 0u);
        } else {
            const uint32_t split =
                kSplitEnable | kSplitWhole | (static_cast<uint32_t>(d.tt_hub) << 7) | static_cast<uint32_t>(d.tt_port);
            /* An interrupt transfer has to start early in a frame, so that its answer comes in the same one. */
            if (type == kInterrupt) wait_uframe([](uint32_t f) { return (f & 7u) == 7u || (f & 7u) <= 1u; });
            const uint32_t begun = io_.rd(kHfnum) & 0x3FFFu;
            s = channel(d, addr, ep, type, in, pid, at, size, mps, split);
            if ((s & kIntAck) == 0u || (s & (kIntNak | kIntStall)) != 0u) {
                const Result r = result(s);
                return r == Result::Ok ? Result::Error : r;
            }
            const auto age = [begun](uint32_t f) { return (f - begun) & 0x3FFFu; };
            wait_uframe([&](uint32_t f) { return age(f) >= 2u; });
            do {
                s = channel(d, addr, ep, type, in, pid, at, size, mps, split | kSplitComplete);
            } while ((s & kIntNyet) != 0u && (s & kIntDone) == 0u &&
                     age(io_.rd(kHfnum) & 0x3FFFu) < (type == kInterrupt ? 7u : 40u));
        }
        const Result r = result(s);
        if (r == Result::Ok && in) {
            const uint32_t left = io_.rd(kHctsiz) & 0x7FFFFu;
            got = left <= size ? size - left : 0u;
        }
        return r;
    }

    /* The same, until the device takes it. */
    Result insist(const Dev &d, bool in, Pid pid, uint32_t at, uint32_t len, uint32_t &got) noexcept {
        uint32_t errors = 0u;
        for (uint32_t i = 0u; i < 300u; ++i) {
            const Result r = transaction(d, 0u, kControl, in, pid, at, len, d.mps0, got);
            if (r == Result::Ok || r == Result::Stall) return r;
            if (r != Result::Nak && ++errors > 3u) return r;
            io_.sleep_ms(1u);
        }
        return Result::Nak;
    }

    /* A control transfer with its data, if any, at kDataAt. Returns the bytes moved or -1. */
    int32_t control(const Dev &d, uint8_t type, uint8_t request, uint16_t value, uint16_t index, uint16_t length) noexcept {
        const uint8_t setup[8] = {type, request, static_cast<uint8_t>(value), static_cast<uint8_t>(value >> 8),
                                  static_cast<uint8_t>(index), static_cast<uint8_t>(index >> 8),
                                  static_cast<uint8_t>(length), static_cast<uint8_t>(length >> 8)};
        for (uint32_t i = 0u; i < 8u; ++i)
            io_.mem[kSetupAt + i] = setup[i];
        const bool in = (type & 0x80u) != 0u;
        uint32_t got = 0u, done = 0u;
        if (length > kDataMax || insist(d, false, kSetup, kSetupAt, 8u, got) != Result::Ok) return -1;
        Pid pid = kData1;
        while (done < length) {
            const uint32_t n = length - done < d.mps0 ? length - done : d.mps0;
            got = n;
            if (insist(d, in, pid, kDataAt + done, n, got) != Result::Ok) return -1;
            pid = other(pid);
            done += got < n ? got : n;
            if (got < d.mps0) break;
        }
        const bool status_in = !in || length == 0u;
        if (insist(d, status_in, kData1, kScratchAt, 0u, got) != Result::Ok) return -1;
        return static_cast<int32_t>(done);
    }

    /* A device that was just reset. Returns its new address, or 0. */
    uint8_t enumerate(uint8_t parent, uint8_t at_port, Speed speed) noexcept {
        uint8_t addr = 1u;
        while (addr <= kMaxDevs && dev_[addr].live)
            ++addr;
        if (addr > kMaxDevs) return 0u;
        Dev d{};
        d.speed = speed;
        d.mps0 = speed == kHigh ? 64u : 8u;
        d.parent = parent;
        d.port = at_port;
        if (parent != 0u && speed != kHigh) {
            const bool translates = dev_[parent].speed == kHigh;
            d.tt_hub = translates ? parent : dev_[parent].tt_hub;
            d.tt_port = translates ? at_port : dev_[parent].tt_port;
        }
        dev_[0] = d;
        if (control(dev_[0], 0x80u, 6u, 0x0100u, 0u, 8u) < 8) return fail("no device descriptor", parent, at_port);
        const uint8_t mps0 = io_.mem[kDataAt + 7u];
        if (mps0 != 8u && mps0 != 16u && mps0 != 32u && mps0 != 64u) return fail("bad packet size", parent, at_port);
        dev_[0].mps0 = d.mps0 = mps0;
        if (control(dev_[0], 0x00u, 5u, addr, 0u, 0u) < 0) return fail("no address", parent, at_port);
        io_.sleep_ms(10u);
        dev_[addr] = d;
        const Dev &n = dev_[addr];
        if (control(n, 0x80u, 6u, 0x0100u, 0u, 18u) < 18) return fail("no device descriptor", parent, at_port);
        const bool hub = io_.mem[kDataAt + 4u] == usb::kClassHub;
        const uint16_t vid = static_cast<uint16_t>(le16(kDataAt + 8u)), pid = static_cast<uint16_t>(le16(kDataAt + 10u));
        if (control(n, 0x80u, 6u, 0x0200u, 0u, 9u) < 9) return fail("no configuration", parent, at_port);
        const uint32_t total = le16(kDataAt + 2u);
        const uint32_t want = total < sizeof(config_) ? total : static_cast<uint32_t>(sizeof(config_));
        const int32_t size = control(n, 0x80u, 6u, 0x0200u, 0u, static_cast<uint16_t>(want));
        if (size < 9) return fail("no configuration", parent, at_port);
        for (int32_t i = 0; i < size; ++i)
            config_[i] = io_.mem[kDataAt + static_cast<uint32_t>(i)];
        if (control(n, 0x00u, 9u, config_[5], 0u, 0u) < 0) return fail("not configured", parent, at_port);
        dev_[addr].live = true;
        io_.log(hub ? "hub, address and id" : "device, address and id", addr, (static_cast<uint32_t>(vid) << 16) | pid);
        if (hub) start_hub(addr);
        else attach_hids(addr, vid, pid, static_cast<uint32_t>(size));
        return addr;
    }

    uint8_t fail(const char *why, uint8_t parent, uint8_t at_port) noexcept {
        io_.log(why, parent, at_port);
        return 0u;
    }

    void attach_hids(uint8_t addr, uint16_t vid, uint16_t pid, uint32_t size) noexcept {
        usb::ConfigWalk walk(config_, size);
        for (auto item = walk.next(); item != usb::ConfigWalk::Item::End; item = walk.next()) {
            if (item != usb::ConfigWalk::Item::HidEndpoint || (walk.ep_addr & 0x80u) == 0u || walk.ep_attr != 3u) continue;
            walk.in_hid_if = false; /* one report endpoint per interface */
            Hid *h = nullptr;
            for (Hid &x : hid_)
                if (x.handle == nullptr && h == nullptr) h = &x;
            if (h == nullptr || walk.ep_mps == 0u || walk.ep_mps > kScratchAt - kReportAt) continue;
            (void)control(dev_[addr], 0x21u, 0x0Au, 0u, walk.if_num, 0u); /* SET_IDLE; a mouse may refuse */
            const uint16_t want = walk.report_len < sizeof(report_desc_) ? walk.report_len : sizeof(report_desc_);
            const int32_t n = control(dev_[addr], 0x81u, 6u, 0x2200u, walk.if_num, want);
            if (n <= 0) {
                io_.log("no report descriptor", addr, walk.if_num);
                continue;
            }
            for (int32_t i = 0; i < n; ++i)
                report_desc_[i] = io_.mem[kDataAt + static_cast<uint32_t>(i)];
            const HidInfo info{vid, pid, walk.if_proto, walk.ep_mps, report_desc_, static_cast<uint16_t>(n)};
            h->addr = addr;
            h->ep = walk.ep_addr & 0x0Fu;
            h->pid = kData0;
            h->mps = walk.ep_mps;
            h->handle = io_.attach(info);
        }
    }

    void start_hub(uint8_t addr) noexcept {
        Dev &d = dev_[addr];
        if (control(d, 0xA0u, 6u, 0x2900u, 0u, 8u) < 7) {
            io_.log("no hub descriptor", addr, 0u);
            return;
        }
        const uint8_t n = io_.mem[kDataAt + 2u];
        const uint32_t good_ms = io_.mem[kDataAt + 5u] * 2u;
        d.ports = n < kMaxPorts ? n : static_cast<uint8_t>(kMaxPorts);
        for (uint8_t p = 1u; p <= d.ports; ++p)
            (void)control(d, 0x23u, 3u, usb::kHubFeatPortPower, p, 0u);
        io_.sleep_ms(good_ms + 100u);
    }

    bool port_status(const Dev &hub, uint8_t p, uint32_t &status, uint32_t &change) noexcept {
        if (control(hub, 0xA3u, 0u, 0u, p, 4u) < 4) return false;
        status = le16(kDataAt);
        change = le16(kDataAt + 2u);
        return true;
    }

    void scan_hub(uint8_t addr) noexcept {
        Dev &hub = dev_[addr];
        for (uint8_t p = 1u; p <= hub.ports; ++p) {
            uint32_t status = 0u, change = 0u;
            if (!port_status(hub, p, status, change)) return;
            const bool moved = (change & usb::kHubPortChangeConn) != 0u;
            if (moved) {
                (void)control(hub, 0x23u, 1u, usb::kHubFeatCPortConn, p, 0u);
                hub.tries[p] = 0u;
            }
            const bool up = (status & usb::kHubPortStatConn) != 0u;
            if (hub.child[p] != 0u && (moved || !up)) {
                remove(hub.child[p]);
                hub.child[p] = 0u;
            }
            if (!up || hub.child[p] != 0u || hub.tries[p] >= kMaxTries) continue;
            ++hub.tries[p];
            io_.sleep_ms(100u); /* let the plug settle */
            (void)control(hub, 0x23u, 3u, usb::kHubFeatPortReset, p, 0u);
            bool ready = false;
            for (uint32_t i = 0u; i < 20u && !ready; ++i) {
                io_.sleep_ms(10u);
                if (!port_status(hub, p, status, change)) return;
                ready = (status & usb::kHubPortStatReset) == 0u && (status & usb::kHubPortStatEnable) != 0u;
            }
            (void)control(hub, 0x23u, 1u, usb::kHubFeatCPortReset, p, 0u);
            if (!ready) continue;
            io_.sleep_ms(10u);
            const Speed speed = (status & usb::kHubPortStatLowSpeed) != 0u    ? kLow
                                : (status & usb::kHubPortStatHighSpeed) != 0u ? kHigh
                                                                              : kFull;
            hub.child[p] = enumerate(addr, p, speed);
        }
    }

    /* A device that is gone, with everything behind it. Hubs nest at most five deep (USB 2.0 §4.1.1). */
    void remove(uint8_t addr, uint32_t depth = 0u) noexcept {
        if (addr == 0u || !dev_[addr].live) return;
        dev_[addr].live = false;
        for (uint8_t p = 1u; p <= dev_[addr].ports && depth < 6u; ++p)
            remove(dev_[addr].child[p], depth + 1u);
        for (Hid &h : hid_) {
            if (h.handle == nullptr || h.addr != addr) continue;
            io_.detach(h.handle);
            h = {};
        }
        dev_[addr] = {};
        io_.log("device removed, address", addr, 0u);
    }

    uint8_t config_[512];
    uint8_t report_desc_[512];
};

} // namespace malum::dwc2
