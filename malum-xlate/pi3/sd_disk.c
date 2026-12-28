/* SPDX-License-Identifier: MIT */
#include "sd_disk.h"
#include "bcm2837_hw.h"
#include "pi3_layout.h"
#include "smp.h"

#ifdef PI3_DISK_BYTES /* set by the build, with PI3_DISK_LBA */

static void __attribute__((noreturn)) stop(const char *why, uint64_t value) {
    bcm_screen_alert();
    uart_puts_raw("\n[PI3-DISK] ");
    uart_puts_raw(why);
    uart_puts_raw(" ");
    uart_hex_raw(value);
    uart_puts_raw(". Stopped.\n");
    for (;;) __asm__ volatile("wfe");
}

/* ---- SD card, through the Arasan controller. Polled. Written only with PI3_DISK_WRITE. ---- */

#define REG(pa)  (*(volatile uint32_t *)(pa))
#define GPIO(o)  REG(PI3_ARM_IO_BASE + 0x200000ULL + (o))
#define EMMC(o)  REG(PI3_ARM_IO_BASE + 0x300000ULL + (o))
#define BLKSIZECNT EMMC(0x04)
#define ARG1       EMMC(0x08)
#define CMDTM      EMMC(0x0c)
#define RESP0      EMMC(0x10)
#define DATA       EMMC(0x20)
#define STATUS     EMMC(0x24)
#define CONTROL0   EMMC(0x28)
#define CONTROL1   EMMC(0x2c)
#define INTERRUPT  EMMC(0x30)

#define RSP_136    (1u << 16)
#define RSP_48     (2u << 16)
#define RSP_48BUSY (3u << 16)
#define CHECKED    (3u << 19) /* response CRC and index */
#define READ_MULTI ((1u << 21) | (1u << 5) | (1u << 4) | (1u << 2) | (1u << 1)) /* data, many, read, auto CMD12, count */
#define WRITE_MULTI (READ_MULTI & ~(1u << 4))
#define INT_CMD    0x01u
#define INT_DONE   0x02u
#define INT_WRITE  0x10u
#define INT_READ   0x20u
#define INT_ERROR  0xffff8000u

static uint32_t g_rca = 0;
static int g_block_addressed = 0;
static int g_slow = 1; /* still at the 400 kHz that finding the card takes */

static void delay_us(uint64_t us) {
    const uint64_t end = bcm_ticks() + bcm_ticks_in_ms(1000) / 1000000u * us + 1u;
    while (bcm_ticks() < end) {}
}

/* Wait until (reg & mask) is nonzero (or zero, if !set). */
static int wait_reg(uint64_t off, uint32_t mask, int set, uint64_t ms) {
    const uint64_t end = bcm_ticks() + bcm_ticks_in_ms(ms);
    while (((EMMC(off) & mask) != 0u) != (set != 0)) {
        if (bcm_ticks() > end) return 0;
    }
    return 1;
}

static int wait_int(uint32_t bit) {
    if (!wait_reg(0x30, bit | INT_ERROR, 1, 1000)) return 0;
    if (INTERRUPT & INT_ERROR) return 0;
    INTERRUPT = bit;
    return 1;
}

static int command(uint32_t index, uint32_t arg, uint32_t flags) {
    const uint32_t busy = (flags & (1u << 21)) || (flags & RSP_48BUSY) == RSP_48BUSY ? 3u : 1u;
    if (!wait_reg(0x24, busy, 0, 1000)) return 0;
    /* The controller can lose a second write to a register within two clocks of the card, 5 us at the slow one, and
     * wait_int() has just written this one. */
    if (g_slow) delay_us(10);
    INTERRUPT = 0xffffffffu;
    ARG1 = arg;
    CMDTM = (index << 24) | flags;
    return wait_int(INT_CMD);
}

static int app_command(uint32_t index, uint32_t arg, uint32_t flags) {
    return command(55, g_rca, RSP_48 | CHECKED) && command(index, arg, flags);
}

static int set_clock(uint32_t hz) {
    uint32_t base = bcm_clock_rate(1);
    if (base == 0u) base = 250000000u;
    uint32_t div = (base + 2u * hz - 1u) / (2u * hz);
    if (div > 0x3ffu) div = 0x3ffu;
    (void)wait_reg(0x24, 3u, 0, 100);
    CONTROL1 &= ~4u;
    delay_us(20);
    CONTROL1 = (CONTROL1 & ~0xffc0u) | ((div & 0xffu) << 8) | ((div >> 8) << 6);
    delay_us(20);
    if (!wait_reg(0x2c, 2u, 1, 100)) return 0;
    CONTROL1 |= 4u;
    delay_us(20);
    return 1;
}

/* Clear a failed command and data transfer. */
static void reset_lines(void) {
    CONTROL1 |= 3u << 25;
    (void)wait_reg(0x2c, 3u << 25, 0, 100);
    INTERRUPT = 0xffffffffu;
}

void sd_disk_init(void) {
    /* The card slot, GPIO 48 to 53, to this controller (ALT3), with pull-ups on all but the clock. */
    GPIO(0x10) = GPIO(0x10) | (7u << 24) | (7u << 27);
    GPIO(0x14) = GPIO(0x14) | 0xfffu;
    GPIO(0x94) = 2u;
    delay_us(10);
    GPIO(0x9c) = 0x3eu << 16;
    delay_us(10);
    GPIO(0x94) = 0u;
    GPIO(0x9c) = 0u;

    CONTROL0 = 0u;
    CONTROL1 = 1u << 24;
    if (!wait_reg(0x2c, 7u << 24, 0, 100)) stop("SD controller did not reset", CONTROL1);
    CONTROL1 = (0xeu << 16) | 1u;
    if (!set_clock(400000u)) stop("SD clock is not stable", CONTROL1);
    EMMC(0x38) = 0u;          /* no interrupt lines; the status bits below are polled */
    EMMC(0x34) = 0xffffffffu;
    delay_us(2000);

    if (!command(0, 0, 0)) stop("SD card did not reset", INTERRUPT);
    if (!command(8, 0x1aa, RSP_48 | CHECKED)) reset_lines(); /* an older card */
    const uint64_t end = bcm_ticks() + bcm_ticks_in_ms(2000);
    do {
        if (!app_command(41, 0x40ff8000u, RSP_48)) stop("SD card did not answer", INTERRUPT);
        if (bcm_ticks() > end) stop("SD card stayed busy", RESP0);
    } while (!(RESP0 & (1u << 31)));
    g_block_addressed = (RESP0 >> 30) & 1u;
    if (!command(2, 0, RSP_136)) stop("SD card has no identity", INTERRUPT);
    if (!command(3, 0, RSP_48 | CHECKED)) stop("SD card has no address", INTERRUPT);
    g_rca = RESP0 & 0xffff0000u;
    if (!command(7, g_rca, RSP_48BUSY | CHECKED)) stop("SD card was not selected", INTERRUPT);
    if (!command(16, 512, RSP_48 | CHECKED)) stop("SD card refused the block size", INTERRUPT);
    if (!app_command(6, 2, RSP_48 | CHECKED)) stop("SD card refused four data lines", INTERRUPT);
    CONTROL0 |= 2u;
    if (!set_clock(25000000u)) stop("SD clock is not stable", CONTROL1);
    g_slow = 0;
}

#ifdef PI3_DISK_DMA /* only tried in QEMU, where it is far faster than reading DATA in a loop */
#define DMA(o) REG(PI3_ARM_IO_BASE + 0x7500ULL + (o)) /* channel 5 */
static int dma_copy(uint32_t *memory, uint32_t bytes, int to_card) {
    static uint32_t __attribute__((aligned(64))) cb[16]; /* a line of its own */
    const uint64_t start = (uint64_t)memory;
    /* 32 bits at a time paced by the card controller (request 11), memory at rising addresses, each write
     * acknowledged. */
    cb[0] = (11u << 16) | (to_card ? (1u << 8) | (1u << 6) : (1u << 10) | (1u << 4)) | (1u << 3);
    cb[1] = to_card ? 0xc0000000u | (uint32_t)start : 0x7e300020u;
    cb[2] = to_card ? 0x7e300020u : 0xc0000000u | (uint32_t)start;
    cb[3] = bytes;
    cb[4] = cb[5] = 0u;
    __asm__ volatile("dc civac, %0" :: "r"(cb) : "memory");
    for (uint64_t a = start; a < start + bytes; a += 64u) __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
    REG(PI3_ARM_IO_BASE + 0x7ff0ULL) |= 1u << 5;
    DMA(0) = 1u << 31;
    delay_us(1);
    DMA(4) = 0xc0000000u | (uint32_t)(uint64_t)cb;
    DMA(0) = 1u;
    const uint64_t end = bcm_ticks() + bcm_ticks_in_ms(1000);
    while (!(DMA(0) & 2u)) {
        if ((DMA(0) & (1u << 8)) || bcm_ticks() > end) return 0;
    }
    DMA(0) = 2u;
    return 1; /* the caller drops what the cache may have fetched meanwhile */
}
#endif

static int read_once(uint32_t lba, uint32_t *to, uint32_t blocks) {
    if (!wait_reg(0x24, 3u, 0, 1000)) return 0;
    BLKSIZECNT = (blocks << 16) | 512u;
    if (!command(18, g_block_addressed ? lba : lba * 512u, RSP_48 | CHECKED | READ_MULTI)) return 0;
#ifdef PI3_DISK_DMA
    if (!wait_int(INT_READ) || !dma_copy(to, blocks * 512u, 0)) return 0;
    blocks = 0;
#endif
    for (; blocks; --blocks) {
        if (!wait_int(INT_READ)) return 0;
        for (uint32_t w = 0; w < 128u; ++w) *to++ = DATA;
    }
    return wait_int(INT_DONE);
}

static int try_read(uint32_t lba, uint32_t *to, uint32_t blocks) {
    for (int tries = 0; tries < 4; ++tries) {
        if (read_once(lba, to, blocks)) return 1;
        reset_lines();
        (void)command(12, 0, RSP_48BUSY | CHECKED);
        reset_lines();
    }
    return 0;
}

#ifdef PI3_DISK_WRITE
static int write_once(uint32_t lba, uint32_t *from, uint32_t blocks) {
    if (!wait_reg(0x24, 3u, 0, 1000)) return 0;
    BLKSIZECNT = (blocks << 16) | 512u;
    if (!command(25, g_block_addressed ? lba : lba * 512u, RSP_48 | CHECKED | WRITE_MULTI)) return 0;
#ifdef PI3_DISK_DMA
    if (!wait_int(INT_WRITE) || !dma_copy(from, blocks * 512u, 1)) return 0;
    blocks = 0;
#endif
    for (; blocks; --blocks) {
        if (!wait_int(INT_WRITE)) return 0;
        for (uint32_t w = 0; w < 128u; ++w) DATA = *from++;
    }
    return wait_int(INT_DONE) && wait_reg(0x24, 3u, 0, 1000); /* the card is busy until it has stored them */
}

static int try_write(uint32_t lba, uint32_t *from, uint32_t blocks) {
    for (int tries = 0; tries < 4; ++tries) {
        if (write_once(lba, from, blocks)) return 1;
        reset_lines();
        (void)command(12, 0, RSP_48BUSY | CHECKED);
        reset_lines();
    }
    return 0;
}
#endif

static unsigned disk_lock; /* one CPU at a time uses the controller */

#ifdef PI3_PROFILE
int sd_card_try_lock(void) { return !__atomic_exchange_n(&disk_lock, 1, __ATOMIC_ACQUIRE); }
void sd_card_unlock(void) { __atomic_store_n(&disk_lock, 0, __ATOMIC_RELEASE); }
int sd_card_read(uint32_t lba, uint32_t *to, uint32_t blocks) { return try_read(lba, to, blocks); }
int sd_card_write(uint32_t lba, uint32_t *from, uint32_t blocks) { return try_write(lba, from, blocks); }
#endif

#ifdef PI3_DISK_CALLS
/* ---- Calls from the disk driver in macOS (malum-kext/pi3_disk.cpp) ---- */

#define SECTORS    (PI3_DISK_BYTES / 512u)
#define PIECE      128u /* blocks in one call, at most */

_Static_assert(PI3_DISK_LBA + SECTORS <= 0xffffffffULL, "the card's block numbers have 32 bits");

int sd_disk_call(uint64_t id, uint64_t x[4]) {
    if (id == PI3_CALL_DISK_INFO) {
        x[0] = SECTORS;
#ifdef PI3_DISK_WRITE
        x[1] = 1u;
#else
        x[1] = 0u;
#endif
        return 1;
    }
    if (id != PI3_CALL_DISK_READ && id != PI3_CALL_DISK_WRITE) return 0;
    const uint64_t lba = x[1], pa = x[2], count = x[3];
    x[0] = UINT64_MAX;
    /* Only blocks of this disk, and only macOS's own memory. */
    if (count == 0u || count > PIECE || lba >= SECTORS || count > SECTORS - lba) return 1;
    if ((pa & 63u) || pa < PI3_PHYS_BASE || pa > PI3_PANIC_PA - count * 512u) return 1;
    int ok = 0;
    smp_lock(&disk_lock);
    if (id == PI3_CALL_DISK_READ) {
        ok = try_read((uint32_t)(PI3_DISK_LBA + lba), (uint32_t *)pa, (uint32_t)count);
        /* DMA wrote to memory: drop what the cache fetched meanwhile. */
        for (uint64_t a = pa; a < pa + count * 512u; a += 64u) __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
        __asm__ volatile("dsb sy" ::: "memory");
    }
#ifdef PI3_DISK_WRITE
    if (id == PI3_CALL_DISK_WRITE) ok = try_write((uint32_t)(PI3_DISK_LBA + lba), (uint32_t *)pa, (uint32_t)count);
#endif
    smp_unlock(&disk_lock);
    if (ok) x[0] = 0u;
    return 1;
}

void sd_disk_map(void) {}
int sd_disk_fault(uint64_t ipa, uint64_t esr) { (void)ipa; (void)esr; return 0; }
#else
int sd_disk_call(uint64_t id, uint64_t x[4]) { (void)id; (void)x; return 0; }

static void read_blocks(uint32_t lba, uint32_t *to, uint32_t blocks) {
    if (!try_read(lba, to, blocks)) stop("SD card could not be read at block", lba);
}

/* ---- Pager ---- */

#define CHUNK       0x10000ULL
#define NONE        0xffffffffu
#define CHUNKS      ((PI3_DISK_BYTES + CHUNK - 1u) / CHUNK)
#define L3_PAGES    ((PI3_DISK_BYTES + 0x1fffffULL) >> 21)
#define L2_PA       PI3_DISK_POOL_PA
#define L3_PA       (L2_PA + 0x4000ULL)
#define FRAMES_PA   ((L3_PA + (L3_PAGES << 12) + CHUNK - 1u) & ~(CHUNK - 1u))
#define FRAMES      ((uint32_t)((PI3_DISK_POOL_PA + PI3_DISK_POOL_SIZE - FRAMES_PA) / CHUNK))
#define S2_READ     (1ULL << 6)
#define S2_WRITE    (2ULL << 6)

_Static_assert(PI3_DISK_BYTES <= (4ULL << 30), "the window holds 4 GiB");
_Static_assert(FRAMES_PA + 256u * CHUNK <= PI3_DISK_POOL_PA + PI3_DISK_POOL_SIZE, "too little cache");

static struct { uint32_t chunk, dirty; } g_frame[PI3_DISK_POOL_SIZE / CHUNK];
static uint32_t g_next = 0, g_dirty = 0;

static uint64_t *l3_entry(uint64_t offset) {
    return (uint64_t *)L3_PA + (offset >> 12);
}

static void set_chunk(uint32_t chunk, uint64_t entry) {
    uint64_t *pte = l3_entry((uint64_t)chunk * CHUNK);
    for (uint32_t i = 0; i < CHUNK >> 12; ++i) pte[i] = entry ? entry + ((uint64_t)i << 12) : 0ULL;
    for (uint32_t i = 0; i < CHUNK >> 12; i += 8u) __asm__ volatile("dc cvac, %0" :: "r"(&pte[i]) : "memory");
    __asm__ volatile("dsb ish" ::: "memory");
}

static void flush_chunk(uint32_t chunk) {
    const uint64_t ipa = PI3_DISK_IPA + (uint64_t)chunk * CHUNK;
    for (uint64_t o = 0; o < CHUNK; o += 0x1000u) __asm__ volatile("tlbi ipas2e1is, %0" :: "r"((ipa + o) >> 12));
    __asm__ volatile("dsb ish\ntlbi vmalle1is\ndsb ish\nisb" ::: "memory");
}

void sd_disk_map(void) {
    for (uint64_t *p = (uint64_t *)L2_PA; p < (uint64_t *)(L3_PA + (L3_PAGES << 12)); ++p) *p = 0ULL;
    for (uint64_t i = 0; i < L3_PAGES; ++i) ((uint64_t *)L2_PA)[i] = (L3_PA + (i << 12)) | 3ULL;
    uint64_t *s2_l1 = (uint64_t *)PI3_EL2_ARENA_BASE; /* S2_L1_PA in shadow_mmu.c */
    for (uint64_t i = 0; i < 4u; ++i) s2_l1[(PI3_DISK_IPA >> 30) + i] = (L2_PA + (i << 12)) | 3ULL;
    for (uint32_t i = 0; i < FRAMES; ++i) g_frame[i].chunk = NONE;
    __asm__ volatile("dsb ish\ntlbi vmalls12e1is\ndsb ish\nisb" ::: "memory");
    uart_puts_raw("[PI3-DISK] bytes="); uart_hex_raw(PI3_DISK_BYTES);
    uart_puts_raw(" cache pieces="); uart_hex_raw(FRAMES); uart_puts_raw("\n");
}

/* Caller holds disk_lock. */
static int disk_fault(uint64_t ipa, uint64_t esr) {
    if (ipa < PI3_DISK_IPA || ipa >= PI3_DISK_IPA + CHUNKS * CHUNK) return 0;
    const uint32_t chunk = (uint32_t)((ipa - PI3_DISK_IPA) / CHUNK);
    const uint64_t old = *l3_entry((uint64_t)chunk * CHUNK);
    if (old) {
        if (!((esr >> 6) & 1u) || (old & S2_WRITE)) return 1; /* already there: another access won */
        const uint32_t f = (uint32_t)(((old & 0xfffff000ULL) - FRAMES_PA) / CHUNK);
        g_frame[f].dirty = 1u;
        if (++g_dirty > FRAMES - 64u) stop("macOS changed too much of the disk, pieces", g_dirty);
        set_chunk(chunk, old | S2_WRITE);
        flush_chunk(chunk);
        return 1;
    }
    while (g_frame[g_next].dirty) g_next = (g_next + 1u) % FRAMES;
    const uint32_t f = g_next;
    g_next = (g_next + 1u) % FRAMES;
    if (g_frame[f].chunk != NONE) {
        set_chunk(g_frame[f].chunk, 0ULL);
        flush_chunk(g_frame[f].chunk);
    }
    const uint64_t pa = FRAMES_PA + (uint64_t)f * CHUNK;
    read_blocks((uint32_t)(PI3_DISK_LBA + (uint64_t)chunk * (CHUNK / 512u)), (uint32_t *)pa, CHUNK / 512u);
    /* To memory, in case macOS maps the disk uncached. */
    for (uint64_t a = pa; a < pa + CHUNK; a += 64u) __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
    g_frame[f].chunk = chunk;
    set_chunk(chunk, pa | (0xfULL << 2) | S2_READ | (3ULL << 8) | (1ULL << 10) | 3ULL);
    return 1;
}

/* One CPU at a time uses the controller, the frames and the disk's Stage-2 tables. A piece is taken from macOS by
 * flush_chunk(), which waits until no CPU still uses it, before its memory is read over. */
int sd_disk_fault(uint64_t ipa, uint64_t esr) {
    smp_lock(&disk_lock);
    const int handled = disk_fault(ipa, esr);
    smp_unlock(&disk_lock);
    return handled;
}
#endif /* PI3_DISK_CALLS */

#else
void sd_disk_init(void) {}
void sd_disk_map(void) {}
int sd_disk_fault(uint64_t ipa, uint64_t esr) { (void)ipa; (void)esr; return 0; }
int sd_disk_call(uint64_t id, uint64_t x[4]) { (void)id; (void)x; return 0; }
#endif
