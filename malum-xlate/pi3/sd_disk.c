/* SPDX-License-Identifier: MIT */
#include "card_log.h"
#include "sd_disk.h"
#include "bcm2837_hw.h"
#include "pi3_layout.h"
#include "smp.h"

#ifdef PI3_DISK_BYTES /* set by the build, with PI3_DISK_LBA */

#ifndef PI3_DISK_FAST
#define PI3_DISK_FAST 0 /* 1: try DMA and 50 MHz at the start, and use what gives the right data */
#endif
#define PROOF_BLOCKS 128u
#define PROOF_PLACES 16u
#define PROOF_BYTES  (2u * PROOF_PLACES * PROOF_BLOCKS * 512u) /* 1 MiB read the plain way, and again */
static void prove(uint32_t lba, uint64_t blocks, uint32_t *memory);

static void __attribute__((noreturn)) stop(const char *why, uint64_t value) {
    bcm_screen_alert();
    uart_puts_raw("\n[PI3-DISK] ");
    uart_puts_raw(why);
    uart_puts_raw(" ");
    uart_hex_raw(value);
    uart_puts_raw(". Stopped.\n");
    pi3_halt();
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

static uint32_t g_hz = 0, g_base = 0; /* the card's clock, as set, and the controller's own */

static int set_clock(uint32_t hz) {
    if (g_base == 0u) g_base = bcm_clock_rate(1); /* asked for once, before the EL2 caches are on */
    if (g_base == 0u) g_base = 250000000u;
    uint32_t div = g_base <= hz ? 0u : (g_base + 2u * hz - 1u) / (2u * hz); /* 0: undivided */
    if (div > 0x3ffu) div = 0x3ffu;
    g_hz = div ? g_base / (2u * div) : g_base;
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
#ifdef PI3_DISK_CALLS
    if (PI3_DISK_FAST) {
        volatile uint64_t *const memory = (volatile uint64_t *)PI3_RD_PA; /* where macOS has nothing yet, */
        prove(PI3_DISK_LBA, PI3_DISK_BYTES / 512u, (uint32_t *)PI3_RD_PA);
        for (uint32_t i = 0; i < PROOF_BYTES / 8u; ++i) memory[i] = 0u; /* and relies on it */
    }
#endif
}

/* ---- DMA ---- */

static int g_dma = 0;              /* set once prove() has seen it give the same data as DATA in a loop */
static uint32_t g_kb_per_s = 1000; /* measured by prove() */

#define DMA(o) REG(PI3_ARM_IO_BASE + 0x7500ULL + (o)) /* channel 5 */

static void drop_lines(uint64_t start, uint64_t bytes) {
    for (uint64_t a = start; a < start + bytes; a += 64u) __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

/* 32 bits at a time, paced by the card controller (request 11), to or from memory at rising addresses, each write
 * acknowledged. */
static void dma_start(uint32_t *memory, uint32_t bytes, int to_card) {
    static uint32_t __attribute__((aligned(64))) cb[16]; /* a line of its own */
    const uint64_t start = (uint64_t)memory;
    cb[0] = (11u << 16) | (to_card ? (1u << 8) | (1u << 6) : (1u << 10) | (1u << 4)) | (1u << 3);
    cb[1] = to_card ? 0xc0000000u | (uint32_t)start : 0x7e300020u;
    cb[2] = to_card ? 0x7e300020u : 0xc0000000u | (uint32_t)start;
    cb[3] = bytes;
    cb[4] = cb[5] = 0u;
    drop_lines((uint64_t)cb, sizeof cb);
    drop_lines(start, bytes);
    REG(PI3_ARM_IO_BASE + 0x7ff0ULL) |= 1u << 5;
    DMA(0) = 1u << 31;
    delay_us(1);
    DMA(4) = 0xc0000000u | (uint32_t)(uint64_t)cb;
    DMA(0) = 1u;
}

/* 0 while it runs, 1 when all is moved, -1 if it failed. */
static int dma_state(void) {
    const uint32_t s = DMA(0);
#ifdef PI3_DISK_TEST_US /* for QEMU, whose DMA takes no time and never fails */
    static unsigned n;
    static uint64_t until;
    if (!until) until = bcm_ticks() + bcm_ticks_in_ms(1) * PI3_DISK_TEST_US / 1000u;
    if (bcm_ticks() < until) return 0;
    until = 0;
    if (++n % 5000u == 0) return -1;
#endif
    if ((s & (1u << 8)) || (INTERRUPT & INT_ERROR)) return -1; /* after a card error no more data comes */
    if (!(s & 2u)) return 0;
    DMA(0) = 2u;
    return 1;
}

/* DMA goes past the caches, so memory that shares a cache line with something else must be read the plain way. */
static int whole_lines(const uint32_t *memory) { return !((uint64_t)memory & 63u); }

static void dma_stop(void) {
    DMA(0) = 1u << 31;
    delay_us(1);
}

static int dma_wait(void) {
    const uint64_t end = bcm_ticks() + bcm_ticks_in_ms(1000);
    int state;
    while (!(state = dma_state()))
        if (bcm_ticks() > end) break;
    if (state <= 0) dma_stop();
    return state > 0;
}

static int ask_for(uint32_t lba, uint32_t blocks) {
    if (!wait_reg(0x24, 3u, 0, 1000)) return 0;
    BLKSIZECNT = (blocks << 16) | 512u;
    return command(18, g_block_addressed ? lba : lba * 512u, RSP_48 | CHECKED | READ_MULTI);
}

static int read_once(uint32_t lba, uint32_t *to, uint32_t blocks, int dma) {
    if (!ask_for(lba, blocks)) return 0;
    if (dma && whole_lines(to)) {
        const uint64_t start = (uint64_t)to, bytes = blocks * 512u;
        dma_start(to, blocks * 512u, 0);
        const int moved = dma_wait() && wait_int(INT_DONE);
        drop_lines(start, bytes); /* what the cache fetched meanwhile */
        return moved;
    }
    for (; blocks; --blocks) {
        if (!wait_int(INT_READ)) return 0;
        for (uint32_t w = 0; w < 128u; ++w) *to++ = DATA;
    }
    return wait_int(INT_DONE);
}

/* After a few faults, go back to the slow and plain way for good. */
static void fault_seen(void) {
    static unsigned faults;
    if (++faults != 4u) return;
    g_dma = 0;
    CONTROL0 &= ~4u;
    (void)set_clock(25000000u);
    g_kb_per_s = 8000u;
}

static int try_read(uint32_t lba, uint32_t *to, uint32_t blocks) {
    for (int tries = 0; tries < 4; ++tries) {
        if (read_once(lba, to, blocks, g_dma && !tries)) return 1; /* after a fault, the plain way */
        reset_lines();
        (void)command(12, 0, RSP_48BUSY | CHECKED);
        reset_lines();
        fault_seen();
    }
    return 0;
}

#ifdef PI3_DISK_WRITE
static int write_once(uint32_t lba, uint32_t *from, uint32_t blocks) {
    if (!wait_reg(0x24, 3u, 0, 1000)) return 0;
    BLKSIZECNT = (blocks << 16) | 512u;
    if (!command(25, g_block_addressed ? lba : lba * 512u, RSP_48 | CHECKED | WRITE_MULTI)) return 0;
    if (g_dma && whole_lines(from)) {
        if (!wait_int(INT_WRITE)) return 0;
        dma_start(from, blocks * 512u, 1);
        if (!dma_wait()) return 0;
        blocks = 0;
    }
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

/* ---- Faster, if the card and the board really manage it ---- */

/* Switches the card to High Speed, up to 50 MHz. Returns 1, or 0 with what went wrong in g_switch. */
static uint32_t g_switch = 0;
static int high_speed(void) {
    uint32_t w[16];
    const uint8_t *const b = (const uint8_t *)w; /* its status, 64 bytes: 13 what it can do, 16 what it does now */
    if (!wait_reg(0x24, 3u, 0, 1000)) return 0;
    BLKSIZECNT = (1u << 16) | 64u;
    if (!command(6, 0x80fffff1u, RSP_48 | CHECKED | (1u << 21) | (1u << 4)) || !wait_int(INT_READ)) {
        g_switch = INTERRUPT;
        return 0;
    }
    for (unsigned i = 0; i < 16u; ++i) w[i] = DATA;
    const int done = wait_int(INT_DONE);
    g_switch = done ? (uint32_t)b[13] << 8 | b[16] : INTERRUPT;
    delay_us(10); /* it needs 8 clocks */
    return done && (b[13] & 2u) && (b[16] & 15u) == 1u;
}

/* What to try, the best first. Linux never sets the controller's own high speed bit on this chip
 * (SDHCI_QUIRK_NO_HISPD_BIT in sdhci-iproc.c): it moves the edge on which data leaves, which the card then misses. */
static const struct {
    uint32_t hz, bit;
} ways[] = {{50000000u, 0u}, {50000000u, 4u}, {33400000u, 0u}};
#define WAYS (sizeof ways / sizeof ways[0])
static uint32_t g_refused[WAYS]; /* 0 not tried or good, 1 other data, else the controller's error bits */

/* Reads the same places as before and compares. Returns how long it took in ticks, or 0, with why in *WHY. */
static uint64_t proof(uint32_t lba, uint64_t stride, uint32_t *good, uint32_t *again, int dma, uint32_t *why) {
    const uint64_t start = bcm_ticks();
    for (uint32_t i = 0; i < PROOF_PLACES; ++i)
        if (!read_once(lba + (uint32_t)(i * stride), again + i * PROOF_BLOCKS * 128u, PROOF_BLOCKS, dma)) {
            *why = INTERRUPT | 2u;
            return 0;
        }
    const uint64_t took = bcm_ticks() - start;
#ifdef PI3_DISK_TEST_REFUSE /* for QEMU, where every way works: the first few, after DMA at 25 MHz, give other data */
    static unsigned calls;
    if (calls++ && calls - 1u <= PI3_DISK_TEST_REFUSE) again[12345] ^= 1u;
#endif
    for (uint32_t i = 0; i < PROOF_PLACES * PROOF_BLOCKS * 128u; ++i)
        if (again[i] != good[i]) {
            *why = 1u;
            return 0;
        }
    *why = 0u;
    return took ? took : 1u;
}

static void recover(void) {
    dma_stop();
    reset_lines();
    (void)command(12, 0, RSP_48BUSY | CHECKED);
    reset_lines();
}

/* First the plain way at 25 MHz. DMA and a faster clock are then used only if they give the same data. MEMORY is free. */
static uint32_t g_no_dma = 0;
static void prove(uint32_t lba, uint64_t blocks, uint32_t *memory) {
    uint32_t *const good = memory, *const again = memory + PROOF_PLACES * PROOF_BLOCKS * 128u;
    const uint64_t stride = (blocks - PROOF_BLOCKS) / PROOF_PLACES;
    for (uint32_t i = 0; i < PROOF_PLACES; ++i)
        if (!read_once(lba + (uint32_t)(i * stride), good + i * PROOF_BLOCKS * 128u, PROOF_BLOCKS, 0)) {
            recover();
            return;
        }
    uint32_t why;
    uint64_t took = proof(lba, stride, good, again, 1, &g_no_dma);
    g_dma = took != 0u;
    if (!g_dma) {
        recover();
        took = proof(lba, stride, good, again, 0, &why);
    }
    const uint64_t plain = took;
    took = 0;
    if (high_speed()) {
        for (unsigned i = 0; i < WAYS && !took; ++i) {
            CONTROL0 = (CONTROL0 & ~4u) | ways[i].bit;
            if (set_clock(ways[i].hz)) took = proof(lba, stride, good, again, g_dma, &g_refused[i]);
            else g_refused[i] = 3u;
            if (!took) recover();
        }
    }
    if (!took) { /* back to where it surely works */
        recover();
        CONTROL0 &= ~4u;
        (void)set_clock(25000000u);
        took = plain;
    }
    if (took) g_kb_per_s = (uint32_t)(PROOF_PLACES * PROOF_BLOCKS / 2u * bcm_ticks_in_ms(1000) / took);
}

static void put_number(uint32_t v) {
    char t[12];
    unsigned n = sizeof t - 1u;
    t[n] = 0;
    do t[--n] = (char)('0' + v % 10u);
    while (v /= 10u);
    uart_puts_raw(t + n);
}

void sd_disk_report(void) {
    if (!PI3_DISK_FAST) return;
    uart_puts_raw(g_dma ? "[PI3-DISK] DMA, " : "[PI3-DISK] no DMA, ");
    put_number(g_hz / 1000u);
    uart_puts_raw(CONTROL0 & 4u ? " kHz with the high speed bit, " : " kHz, ");
    put_number(g_kb_per_s);
    uart_puts_raw(" KB/s; controller ");
    put_number(g_base / 1000u);
    uart_puts_raw(" kHz, card switch ");
    uart_hex_raw(g_switch);
    if (g_no_dma) {
        uart_puts_raw("; DMA refused ");
        uart_hex_raw(g_no_dma);
    }
    for (unsigned i = 0; i < WAYS; ++i) {
        if (!g_refused[i]) continue;
        uart_puts_raw("; way ");
        put_number(i);
        uart_puts_raw(" refused ");
        uart_hex_raw(g_refused[i]);
    }
    uart_puts_raw("\n");
}

static unsigned disk_lock; /* one CPU at a time uses the controller */

/* A read that macOS does not wait for in EL2. The lock is free meanwhile, so everyone who takes it looks here. */
static struct {
    uint32_t lba, blocks; /* 0 blocks: none */
    uint64_t pa, start;
} moving;

#ifdef PI3_PROFILE
int sd_card_try_lock(void) {
    if (__atomic_exchange_n(&disk_lock, 1, __ATOMIC_ACQUIRE)) return 0;
    if (!moving.blocks) return 1;
    __atomic_store_n(&disk_lock, 0, __ATOMIC_RELEASE); /* a read is under way */
    return 0;
}
void sd_card_unlock(void) { __atomic_store_n(&disk_lock, 0, __ATOMIC_RELEASE); }
int sd_card_read(uint32_t lba, uint32_t *to, uint32_t blocks) { return try_read(lba, to, blocks); }
int sd_card_write(uint32_t lba, uint32_t *from, uint32_t blocks) { return try_write(lba, from, blocks); }
#endif

#ifdef PI3_DISK_CALLS
/* ---- Calls from the disk driver in macOS (malum-kext/pi3_disk.cpp) ---- */

#define SECTORS    (PI3_DISK_BYTES / 512u)
#define PIECE      128u /* blocks in one call, at most */

_Static_assert(PI3_DISK_LBA + SECTORS <= 0xffffffffULL, "the card's block numbers have 32 bits");

#define SHORT_US 500u /* a read this short is not worth putting a thread to sleep for */

static uint32_t expected_us(uint32_t blocks) { return 200u + blocks * 500000u / (g_kb_per_s ? g_kb_per_s : 1u); }

static uint32_t us_since(uint64_t start) { return (uint32_t)((bcm_ticks() - start) * 1000u / bcm_ticks_in_ms(1)); }

/* 1: it is under way. */
static int start_read(uint32_t lba, uint64_t pa, uint32_t blocks) {
    if (!ask_for(lba, blocks)) return 0;
    moving.lba = lba;
    moving.blocks = blocks;
    moving.pa = pa;
    moving.start = bcm_ticks();
    dma_start((uint32_t *)pa, blocks * 512u, 0);
    return 1;
}

/* Looks after the read under way: 0 not finished, 1 done, -1 failed. */
static int finish_read(void) {
    int state = dma_state();
    if (!state && us_since(moving.start) < 1000000u) return 0;
    if (state > 0 && !wait_int(INT_DONE)) state = -1;
    const uint32_t blocks = moving.blocks;
    moving.blocks = 0;
    if (state <= 0) { /* the plain way, here and now */
        recover();
        fault_seen();
        state = try_read(moving.lba, (uint32_t *)moving.pa, blocks) ? 1 : -1;
    }
    drop_lines(moving.pa, blocks * 512u); /* what the cache fetched meanwhile */
#ifdef PI3_DISK_TEST_US /* everything once more, the plain way */
    static uint32_t again[128u * 128u];
    static uint32_t checked;
    if (state > 0) {
        if (!read_once(moving.lba, again, blocks, 0)) stop("test: no second read at", moving.lba);
        for (uint32_t i = 0; i < blocks * 128u; ++i)
            if (again[i] != ((const uint32_t *)moving.pa)[i]) stop("test: wrong data at", moving.lba);
        if (!(++checked & 4095u)) {
            uart_puts_raw("[PI3-DISK] test: reads checked ");
            uart_hex_raw(checked);
            uart_puts_raw("\n");
        }
    }
#endif
    return state;
}

int sd_disk_call(uint64_t id, uint64_t x[4]) {
    if (id == PI3_CALL_DISK_WAIT) {
        const uint64_t pa = x[2];
        x[0] = UINT64_MAX;
        x[1] = 0u;
        smp_lock(&disk_lock);
        if (moving.blocks && moving.pa == pa) {
            const uint32_t all = expected_us(moving.blocks), gone = us_since(moving.start);
            const int state = finish_read();
            if (state >= 0) x[0] = state ? 0u : 1u;
            if (!state) x[1] = gone < all ? all - gone : 100u;
        }
        smp_unlock(&disk_lock);
        return 1;
    }
    if (id == PI3_CALL_DISK_INFO) {
        x[0] = SECTORS;
#ifdef PI3_DISK_WRITE
        x[1] = 1u;
#else
        x[1] = 0u;
#endif
        return 1;
    }
    if (id != PI3_CALL_DISK_READ && id != PI3_CALL_DISK_START && id != PI3_CALL_DISK_WRITE) return 0;
    const uint64_t lba = x[1], pa = x[2], count = x[3];
    x[0] = UINT64_MAX;
    x[1] = 0u;
    /* Only blocks of this disk, and only macOS's own memory. */
    if (count == 0u || count > PIECE || lba >= SECTORS || count > SECTORS - lba) return 1;
    if ((pa & 63u) || pa < PI3_PHYS_BASE || pa > PI3_PANIC_PA - count * 512u) return 1;
    int ok = 0;
    smp_lock(&disk_lock);
    if (moving.blocks) { /* the driver asks for one thing at a time: this is not ours */
        smp_unlock(&disk_lock);
        return 1;
    }
    if (id == PI3_CALL_DISK_START && g_dma && expected_us((uint32_t)count) > SHORT_US &&
        start_read((uint32_t)(PI3_DISK_LBA + lba), pa, (uint32_t)count)) {
        x[0] = 1u; /* under way: PI3_CALL_DISK_WAIT, in about x1 microseconds */
        x[1] = expected_us((uint32_t)count);
        smp_unlock(&disk_lock);
        return 1;
    }
    if (id != PI3_CALL_DISK_WRITE) {
        ok = try_read((uint32_t)(PI3_DISK_LBA + lba), (uint32_t *)pa, (uint32_t)count);
        drop_lines(pa, count * 512u); /* to memory, in case macOS maps it uncached */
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
void sd_disk_report(void) {}
int sd_disk_fault(uint64_t ipa, uint64_t esr) { (void)ipa; (void)esr; return 0; }
int sd_disk_call(uint64_t id, uint64_t x[4]) { (void)id; (void)x; return 0; }
#endif
