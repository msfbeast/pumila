/* IOBlockStorageDevice for the Raspberry Pi 3's SD card. See pi3_disk.hpp.
 *
 * One request at a time, through a buffer of its own: the card is the slow part. A write is on the card when EL2
 * returns, so there is nothing to flush. The thread sleeps while a longer read is under way. */

#include "pi3_disk.hpp"
#include "malum_platform.hpp"
#include "storage_media.hpp"
#include "storage_props.hpp"
#include "vma2_kpi.hpp"

namespace malum::pi3_disk {

namespace {

inline constexpr uint32_t kSector = 512u;
inline constexpr uint32_t kPiece = 64u * 1024u;
inline constexpr uint32_t kInstanceSize = 0x400u;

struct State {
    IOLock *lock;
    void *buffer;
    uint64_t buffer_pa;
    uint64_t sectors;
    bool writable;
    CustomMetaClass meta;
};
State *g = nullptr;

struct Answer {
    uint64_t x0, x1;
};

Answer call(uint64_t id, uint64_t lba, uint64_t pa, uint64_t count) noexcept {
    register uint64_t x0 __asm__("x0") = id;
    register uint64_t x1 __asm__("x1") = lba;
    register uint64_t x2 __asm__("x2") = pa;
    register uint64_t x3 __asm__("x3") = count;
    __asm__ volatile("hvc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)::"x4", "x5", "x6", "x7", "x8", "x9", "x10",
                     "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
    return {x0, x1};
}

void sleep_for(uint64_t us) noexcept {
    if (us < 50u) us = 50u;
    if (us > 10000u) us = 10000u;
    uint64_t ticks = 0u;
    kpi_nanoseconds_to_absolutetime(us * 1000u, &ticks);
    if (kpi_assert_wait_deadline(g, kThreadUnint, kpi_mach_absolute_time() + ticks) == kThreadWaiting)
        (void)kpi_thread_block(nullptr);
}

bool read_card(uint64_t lba, uint64_t blocks) noexcept {
    Answer a = call(kStart, lba, g->buffer_pa, blocks);
    while (a.x0 == 1u) {
        sleep_for(a.x1);
        a = call(kWait, 0u, g->buffer_pa, 0u);
    }
    return a.x0 == 0u || call(kRead, lba, g->buffer_pa, blocks).x0 == 0u;
}

const OSMetaClass *blk_getMetaClass(const void *) noexcept {
    return g->meta.as_meta();
}
OSObject *blk_alloc(const OSMetaClass *) noexcept {
    return nullptr;
}
void blk_dtor(void *) noexcept {}

storage::Media describe(void *) noexcept {
    return {"Malum", "Pi 3 SD card", "1", "Read and written by EL2", g->sectors, kSector, true, true, false, false};
}

IOReturn blk_flush(void *) noexcept {
    return kIOReturnSuccess;
}

IOReturn blk_write_protection(void *, bool *out) noexcept {
    if (out) *out = !g->writable;
    return kIOReturnSuccess;
}

IOReturn blk_io(void *, IOMemoryDescriptor *md, uint64_t lba, uint64_t count, IOStorageAttributes *,
                IOStorageCompletion *completion) noexcept {
    if (!md || !count || lba >= g->sectors || count > g->sectors - lba) return kIOReturnBadArgument;
    const bool write = (kpi_IOMemoryDescriptor_getDirection(md) & 3u) == kIODirectionOut;
    if (write && !g->writable) return kIOReturnLockedWrite;
    const uint64_t total = count * kSector;
    uint64_t done = 0u;
    {
        platform::ScopedIoLock guard(g->lock);
        while (done < total) {
            const uint64_t n = total - done < kPiece ? total - done : kPiece;
            if (write && kpi_IOMemoryDescriptor_readBytes(md, done, g->buffer, n) != n) break;
            const uint64_t at = lba + done / kSector;
            if (write ? call(kWrite, at, g->buffer_pa, n / kSector).x0 != 0u : !read_card(at, n / kSector)) break;
            if (!write && kpi_IOMemoryDescriptor_writeBytes(md, done, g->buffer, n) != n) break;
            done += n;
        }
    }
    complete_storage(completion, done == total ? kIOReturnSuccess : kIOReturnIOError, done);
    return kIOReturnSuccess;
}

bool make_buffer(State &s) noexcept {
    auto *md = kpi_IOBufferMemoryDescriptor_withOptions(
        kIODirectionInOut | 0x00000010u /* kIOMemoryPhysicallyContiguous */, kPiece, kPiece);
    if (!md) return false;
    auto *general = reinterpret_cast<IOMemoryDescriptor *>(md);
    if (kpi_IOGeneralMemoryDescriptor_prepare(general, kIODirectionInOut) != kIOReturnSuccess) return false;
    uint64_t length = 0u;
    s.buffer_pa = kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(general, 0u, &length, 0u);
    s.buffer = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(md);
    return s.buffer_pa && !(s.buffer_pa & 63u) && length >= kPiece && s.buffer;
}

bool publish() noexcept {
    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    const bool ok = g->meta.init("MalumPi3Disk", &kpi_gMetaClass_IOBlockStorageDevice, kInstanceSize, blk_alloc);
    if (mod) kpi_OSMetaClass_postModLoad(mod);
    uint64_t *vptr = clone_vtable(kpi_vtable_IOBlockStorageDevice, kpi::kVtableSlotsIOBlockStorageDevice);
    void *obj = kpi_IOMallocData(kInstanceSize);
    IOService *parent = kpi_IOService_getResourceService();
    if (!ok || !vptr || !obj || !parent) return false;
    set_vslot(vptr, kpi::kSlotDtorD1, blk_dtor);
    set_vslot(vptr, kpi::kSlotDtorD0, blk_dtor);
    set_vslot(vptr, kpi::kSlotGetMetaClass, blk_getMetaClass);
    storage::BlockService<describe, blk_flush, kIOReturnUnsupported>::install(vptr);
    set_vslot(vptr, kpi::kSlotBlkReportWriteProtection, blk_write_protection);
    set_vslot(vptr, kpi::kSlotBlkDoAsyncReadWrite, blk_io);

    mem_zero(obj, kInstanceSize);
    auto *blk = static_cast<IOService *>(obj);
    kpi_IOBlockStorageDevice_ctor(blk, g->meta.as_meta());
    install_vptr(blk, vptr);
    kpi_OSMetaClass_instanceConstructed(g->meta.as_meta());
    if (!kpi_IOBlockStorageDevice_init(blk, nullptr) || !kpi_IOService_attach(blk, parent)) return false;
    kpi_IORegistryEntry_setName(blk, "MalumPi3Disk", nullptr);
    kpi_IORegistryEntry_setPropStr(blk, "IOClass", "MalumPi3Disk");
    kpi_IORegistryEntry_setPropU64(blk, "IOMaximumByteCountRead", 1024u * 1024u, 64u);
    kpi_IORegistryEntry_setPropU64(blk, "IOMaximumByteCountWrite", 1024u * 1024u, 64u);
    /* Not "Virtual Interface": macOS takes that for a disk image and then never mounts Preboot (netdisk.cpp). */
    storage_props::publish(
        blk, {"Malum", "Pi 3 SD card", "1", nullptr, "Solid State", "Secure Digital", "Internal"});
    kpi_IOService_start(blk, parent);
    kpi_IOService_registerService(blk, 0u);
    return true;
}

} // namespace

bool register_disk() noexcept {
    const Answer info = call(kInfo, 0u, 0u, 0u);
    if (!info.x0 || info.x0 == ~0ull) return false;
    auto *s = static_cast<State *>(kpi_IOMallocData(sizeof(State)));
    if (!s) return false;
    mem_zero(s, sizeof(State));
    s->sectors = info.x0;
    s->writable = info.x1 == 1u;
    s->lock = kpi_IOLockAlloc();
    if (!s->lock || !make_buffer(*s)) {
        klog("[MALUM-PI3] no memory for the disk\n");
        return false;
    }
    g = s;
    const bool ok = publish();
    klog("[MALUM-PI3] disk %llu MiB, %s: %s\n", s->sectors >> 11, s->writable ? "writable" : "read-only",
         ok ? "registered" : "not registered");
    return ok;
}

} // namespace malum::pi3_disk
