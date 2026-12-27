/* SPDX-License-Identifier: MIT */
/* Standalone QEMU EL2 test. No Apple payload, EL1 or guest I/O. */
#include "smp.h"
#include "vgic_bcm2837.h"
#include "lse_common.h"

#define ITERATIONS 10000u
Pi3Stats pi3_stats;
static uint64_t counter;
static _Alignas(16) uint64_t pair[2];
static unsigned arrived[PI3_CPUS];

void uart_puts_raw(const char *s) {
    while (*s) *(volatile uint32_t *)PI3_UART0_PA = (unsigned char)*s++;
}

void uart_hex_raw(uint64_t n) {
    for (int shift = 60; shift >= 0; shift -= 4)
        *(volatile uint32_t *)PI3_UART0_PA = "0123456789abcdef"[(n >> shift) & 15];
}

static _Noreturn void fail(unsigned line) {
    uart_puts_raw("FAIL line ");
    uart_hex_raw(line);
    uart_puts_raw("\n");
    for (;;) __asm__ volatile("wfe");
}

#define CHECK(expr) do { if (!(expr)) fail(__LINE__); } while (0)

void el2_handle_irq(TrapFrame *tf) { (void)tf; fail(__LINE__); }
void el2_handle_sync(TrapFrame *tf) { (void)tf; fail(__LINE__); }
void el2_handle_unhandled(TrapFrame *tf) { (void)tf; fail(__LINE__); }

static void barrier(unsigned phase) {
    __atomic_store_n(&arrived[cpu_index()], phase, __ATOMIC_RELEASE);
    uint64_t start = bcm_ticks();
    for (unsigned i = 0; i < PI3_CPUS; ++i)
        while (__atomic_load_n(&arrived[i], __ATOMIC_ACQUIRE) < phase)
            CHECK(bcm_ticks() - start < bcm_ticks_in_ms(3000));
}

static unsigned access_gic(unsigned offset, unsigned write, unsigned value) {
    TrapFrame tf;
    tf.elr = 0;
    tf.x[0] = value;
    CHECK(vgic_handle_mmio(&tf, PI3_VGICD_IPA + offset, (1u << 24) | (2u << 22) | (write << 6)));
    CHECK(tf.elr == 4);
    return tf.x[0];
}

/* Each processor uses a distinct bank of zeroed QEMU RAM. Keep a root
 * pinned on CPU 0 while CPU 1 exceeds the 256-entry shadow root cache. */
static volatile uint64_t *shadow_entry(unsigned index) {
    uint64_t table;
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(table));
    for (unsigned level = 0; level < 3; ++level) {
        uint64_t desc = *(volatile uint64_t *)table;
        CHECK((desc & 3) == 3);
        table = desc & 0x0000fffffffff000ULL;
    }
    return (volatile uint64_t *)table + index * 4;
}

static void check_entry(unsigned index, uint64_t leaf) {
    for (unsigned i = 0; i < 4; ++i) CHECK(shadow_entry(index)[i] == leaf + 4096u*i);
}

static void check_translation(uint64_t leaf) { check_entry(0, leaf); }

static void switch_root(uint64_t base, unsigned first) {
    volatile uint64_t *pt = (volatile uint64_t *)base;
    pt[0] = (base + 0x4000) | 3;
    pt[2048] = (base + 0x8000) | 3;
    pt[4096] = (base + 0xc000) | 0x403;
    TrapFrame tf;
    tf.elr = 0;
    tf.x[0] = base;
    CHECK(shadow_mmu_handle_sysreg(&tf, (3u << 20) | (2u << 10))); /* TTBR0 */
    if (first) {
        tf.x[0] = 0x30d00801;
        CHECK(shadow_mmu_handle_sysreg(&tf, (3u << 20) | (1u << 10))); /* SCTLR */
    }
    check_translation(pt[4096]);
    tf.x[0] = 0x18000403;
    uint64_t ipa = base + 0x8000;
    CHECK(shadow_mmu_handle_s2_dabt(&tf, 0x1c0004f, 0, ipa >> 8));
    CHECK(pt[4096] == tf.x[0]);
    check_translation(tf.x[0]);
}

/* Storing the value already there must leave the shadow alone, at every level: another CPU may be using it. A mark in
 * a bit the hardware ignores shows whether the entry was written again. */
static void test_unchanged_store(uint64_t base) {
    const uint64_t mark = 1ULL << 58;
    volatile uint64_t *const entry = shadow_entry(0);
    *entry |= mark;
    for (unsigned level = 0; level < 3; ++level) {
        TrapFrame tf;
        tf.elr = 0;
        tf.x[0] = *(volatile uint64_t *)(base + level * 0x4000);
        CHECK(shadow_mmu_handle_s2_dabt(&tf, 0x1c0004f, 0, (base + level * 0x4000) >> 8) && tf.elr == 4);
        CHECK(shadow_entry(0) == entry && (*entry & mark));
    }
    *entry &= ~mark;
}

/* Pair stores to a live table: both halves, writeback, and a refused pair that began on the page before. */
static void test_pair_store(uint64_t base) {
    volatile uint64_t *leaf = (volatile uint64_t *)(base + 0x8000);
    volatile uint32_t *code = (volatile uint32_t *)(base + 0xc000); /* mapped at VA 0 by switch_root */
    TrapFrame tf;
    uint64_t hcr;
    __asm__ volatile("mrs %0, hcr_el2" : "=r"(hcr));
    __asm__ volatile("msr hcr_el2, %0\nisb" :: "r"(hcr | (1ULL << 31))); /* RW: EL1 is AArch64 */
    tf.x[0] = (1ULL << 32) | (2u << 14) | 17u; /* 16K guest pages, 47-bit addresses, 36-bit output */
    CHECK(shadow_mmu_handle_sysreg(&tf, (3u << 20) | (2u << 17) | (2u << 10))); /* TCR */
    tf.x[0] = (base + 0xc000) | 0x403;
    CHECK(shadow_mmu_handle_s2_dabt(&tf, 0x1c0004f, 0, (base + 0x8000) >> 8));
    check_translation(tf.x[0]);
    tf.elr = 0;
    tf.x[1] = (base + 0xc000) | 0x403;
    tf.x[2] = 0x1800c403;
    tf.x[0] = 0x1000;
    code[0] = 0xa8810801; /* stp x1, x2, [x0], #16 */
    CHECK(shadow_mmu_handle_s2_dabt(&tf, 0xc0004f, 0x1000, (base + 0x8000) >> 8));
    CHECK(leaf[0] == tf.x[1] && leaf[1] == tf.x[2] && tf.x[0] == 0x1010 && tf.elr == 4);
    check_entry(0, leaf[0]);
    check_entry(1, leaf[1]);
    tf.elr = 0;
    tf.x[0] = 0xff8;
    CHECK(!shadow_mmu_handle_s2_dabt(&tf, 0xc0004f, 0x1000, (base + 0x8000) >> 8));
    CHECK(leaf[0] == tf.x[1] && leaf[1] == tf.x[2] && tf.x[0] == 0xff8 && tf.elr == 0);
}

static void test_cpu(unsigned cpu) {
    access_gic(0x1000, 1, 3);
    CHECK(access_gic(0x800, 0, 0) == (0x01010101u << cpu));
    barrier(1);
    for (unsigned i = 0; i < ITERATIONS; ++i) {
        CHECK(pi3_lse_rmw_aligned(&counter, 8, 0, 1) < ITERATIONS * PI3_CPUS);
        uint64_t old, inverse, n = 0;
        for (unsigned attempt = 0; ; ++attempt) {
            CHECK(attempt < ITERATIONS * PI3_CPUS + 1);
            pi3_lse_casp_aligned(pair, 8, n, ~n, n + 1, ~(n + 1), &old, &inverse);
            CHECK(old == ~inverse);
            if (old == n) break;
            n = old;
        }
    }
    barrier(2);
    CHECK(counter == ITERATIONS * PI3_CPUS && pair[0] == counter && pair[1] == ~counter);

    /* All senders use one SGI ID. Each receiver must see every remote
     * sender exactly once. A second SGI is pending only on its sender. */
    access_gic(0xf00, 1, (1u << 24) | 1);
    access_gic(0xf00, 1, (2u << 24) | 2);
    barrier(3);
    unsigned received = 0;
    for (unsigned i = 1; i < PI3_CPUS; ++i) {
        unsigned iar = access_gic(0x100c, 0, 0);
        CHECK((iar & 1023) == 1 && (iar >> 10) < PI3_CPUS);
        received |= 1u << (iar >> 10);
        access_gic(0x1010, 1, iar);
    }
    CHECK(received == (((1u << PI3_CPUS) - 1) ^ (1u << cpu)));
    unsigned iar = access_gic(0x100c, 0, 0);
    CHECK(iar == ((cpu << 10) | 2));
    access_gic(0x1010, 1, iar);
    CHECK(access_gic(0x100c, 0, 0) == 1023);
    barrier(4);
    uint64_t base = 0x8000000ULL + cpu * 0x2000000ULL;
    switch_root(base, 1);
    barrier(5);
    if (cpu)
        for (unsigned i = 1; i < 270; ++i) switch_root(base + i * 0x10000ULL, 0);
    barrier(6);
    check_translation(0x18000403);
    if (!cpu) test_unchanged_store(base);
    if (!cpu) test_pair_store(base);
    if (!cpu) uart_puts_raw("SMP PASS\n");
}

void el2_secondary_main(uint64_t cpu) {
    shadow_mmu_init_cpu();
    vgic_init_cpu();
    test_cpu(cpu);
}

void el2_main(void) {
    bcm_uart_init();
    shadow_mmu_init();
    vgic_init();
    access_gic(0, 1, 3);
    pair[1] = UINT64_MAX;
    for (unsigned i = 1; i < PI3_CPUS; ++i) {
        volatile uint64_t *slot = (volatile uint64_t *)(0xd8ULL + 8u*i);
        *slot = PI3_EL2_BASE;
        __asm__ volatile("dc cvac, %0\ndsb sy\nsev" :: "r"(slot) : "memory");
    }
    test_cpu(0);
}
