/* SPDX-License-Identifier: MIT */
/* USB mice and keyboards on the Raspberry Pi 3's DWC2 controller: dwc2_host.hpp on a kernel thread, with each
 * device published to macOS through the IOHIDDevice class in xhci_rp1.cpp. */

#include "dwc2_host.hpp"
#include "malum_platform.hpp"
#include "usb_dwc2.hpp"
#include "xhci_rp1.hpp"

inline void *operator new(size_t, void *memory) noexcept {
    return memory;
}

namespace malum::dwc2 {

namespace {

inline constexpr uint64_t kController = 0x3F980000ULL;
inline constexpr uint32_t kUncachedBusAlias = 0xC0000000u; /* RAM as the VideoCore bus sees it, past its cache */

struct KernelIo {
    MmioRegion regs;
    volatile uint8_t *mem;
    uint32_t bus;

    uint32_t rd(uint32_t reg) noexcept { return regs.rd32(reg); }
    void wr(uint32_t reg, uint32_t value) noexcept { regs.wr32(reg, value); }
    void delay_us(unsigned n) noexcept { kpi_IODelay(n); }
    void sleep_ms(unsigned n) noexcept { kpi_IOSleep(n); }
    void *attach(const HidInfo &info) noexcept {
        return xhci::attach_hid(info.vid, info.pid, info.proto, info.mps, info.desc, info.desc_len);
    }
    void report(void *hid, uint32_t bytes) noexcept { xhci::hid_report(hid, mem + kReportAt, bytes); }
    void detach(void *hid) noexcept { xhci::detach_hid(hid); }
    void log(const char *what, uint32_t a, uint32_t b) noexcept { klog("[MALUM-DWC2] %s 0x%x 0x%x\n", what, a, b); }
};

struct State {
    KernelIo io;
    Host<KernelIo> host{io};
};

void worker(void *arg) {
    auto *s = static_cast<State *>(arg);
    if (!s->host.start()) return;
    for (uint32_t tick = 0u;; ++tick) {
        if ((tick & 31u) == 0u) s->host.scan();
        s->host.poll();
        kpi_IOSleep(8u);
    }
}

} // namespace

bool register_usb() noexcept {
    const int rc = kpi_OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
    static_assert(kDmaBytes <= kHostPageSize);
    auto *md = kpi_IOBufferMemoryDescriptor_withOptions(kIODirectionInOut, kHostPageSize, kHostPageSize);
    auto *raw = kpi_IOMallocData(sizeof(State));
    if (rc || !md || !raw) return false;
    auto *general = reinterpret_cast<IOMemoryDescriptor *>(md);
    if (kpi_IOGeneralMemoryDescriptor_prepare(general, kIODirectionInOut) != kIOReturnSuccess) return false;
    IOByteCount len = 0;
    const uint64_t pa = kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(general, 0u, &len, 0u);
    void *cached = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(md);
    if (!pa || pa + kHostPageSize > 0x3F000000ULL || len < kHostPageSize || !cached) return false;
    mem_zero(cached, kHostPageSize);
    cpu_cache_clean_inv(cached, kHostPageSize);
    auto *s = new (raw) State;
    s->io.mem = reinterpret_cast<volatile uint8_t *>(kpi_ml_io_map(pa, kHostPageSize));
    s->io.bus = static_cast<uint32_t>(pa) | kUncachedBusAlias;
    if (!s->io.mem || !s->io.regs.map(kController, 0x1000u)) return false;
    return kpi_IOCreateThread(worker, s) != nullptr;
}

} // namespace malum::dwc2
