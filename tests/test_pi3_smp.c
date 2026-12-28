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
            CHECK(bcm_ticks() - start < bcm_ticks_in_ms(phase == 6 ? 15000 : 3000)); /* 6: test_sharing is long */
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

/* A guest store of one page-table entry, the way EL1 would make it: a protected page traps, any other does not. */
static void guest_store(uint64_t pa, uint64_t value) {
    TrapFrame tf;
    tf.elr = 0;
    tf.x[0] = value;
    CHECK(shadow_mmu_handle_s2_dabt(&tf, 0x1c0004f, pa & 0xfff, (pa & ~0xfffULL) >> 8));
    if (tf.elr == 0) *(volatile uint64_t *)pa = value;
    CHECK(*(volatile uint64_t *)pa == value);
}

static void load_ttbr0(uint64_t base) {
    TrapFrame tf;
    tf.elr = 0;
    tf.x[0] = base;
    CHECK(shadow_mmu_handle_sysreg(&tf, (3u << 20) | (2u << 10)));
}

/* What the hardware would find for va in the tables it was given, and what the guest's own tables say, as a 4 KiB leaf. */
static uint64_t walk_shadow(uint64_t va) {
    uint64_t table;
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(table));
    for (int shift = 39; ; shift -= 9) {
        const uint64_t desc = ((volatile uint64_t *)(table & 0x0000fffffffff000ULL))[(va >> shift) & 511];
        if (!(desc & 1)) return 0;
        if (shift == 12) return desc;
        if ((desc & 3) == 1) {
            CHECK(shift == 21);
            return (desc | 3) + (va & 0x1ff000);
        }
        table = desc;
    }
}

static uint64_t walk_guest(uint64_t root, uint64_t va) {
    const uint64_t keep = (3ULL << 53) | 0xffc;
    uint64_t desc = ((volatile uint64_t *)root)[(va >> 36) & 2047];
    if ((desc & 3) != 3) return 0;
    desc = ((volatile uint64_t *)(desc & 0x0000ffffffffc000ULL))[(va >> 25) & 2047];
    if ((desc & 3) == 1) return (desc & keep) | (desc & 0x0000fffffe000000ULL) | (va & 0x1fff000) | 3;
    if ((desc & 3) != 3) return 0;
    desc = ((volatile uint64_t *)(desc & 0x0000ffffffffc000ULL))[(va >> 14) & 2047];
    if ((desc & 3) != 3) return 0;
    return (desc & keep) | (desc & 0x0000ffffffffc000ULL) | (va & 0x3000) | 3;
}

/* Address spaces that share level-3 tables, changed at random; the shadow must agree with the guest's tables after
 * every step, whatever is evicted or shared at the time. Six roots, each with two L2s; six L3s, two for each of three
 * places in the address space, so that one can also replace the other. */
#define ROOTS 6u
#define LEAVES 6u
static uint64_t sharing_rng = 0x9e3779b97f4a7c15ULL;
static unsigned rnd(unsigned n) {
    sharing_rng ^= sharing_rng << 13;
    sharing_rng ^= sharing_rng >> 7;
    sharing_rng ^= sharing_rng << 17;
    return (unsigned)(sharing_rng >> 33) % n;
}

static void test_sharing(uint64_t base, unsigned steps) {
    static const uint16_t l1_at[3] = {0, 0, 1}, l2_at[3] = {0, 5, 2047}, low[4] = {0, 1, 64, 127};
    const uint64_t l1 = base, l2 = l1 + ROOTS * 0x4000, l3 = l2 + 2 * ROOTS * 0x4000;
    unsigned current = 0, shared_now = 0;
    for (volatile uint64_t *p = (volatile uint64_t *)base; p < (volatile uint64_t *)(l3 + LEAVES * 0x4000); ++p) *p = 0;
    for (unsigned r = 0; r < ROOTS; ++r)
        for (unsigned k = 0; k < 2; ++k) ((volatile uint64_t *)(l1 + r * 0x4000))[k] = (l2 + (2 * r + k) * 0x4000) | 3;
    load_ttbr0(l1);
    for (unsigned step = 0; step < steps; ++step) {
        const unsigned op = rnd(100), r = rnd(ROOTS), t = rnd(LEAVES), at = t % 3;
        const uint64_t l2_entry = l2 + (2 * r + l1_at[at]) * 0x4000 + l2_at[at] * 8;
        if (op < 55) {
            const uint64_t leaf = ((uint64_t)(0x1000 + rnd(0x8000)) << 14) | ((uint64_t)rnd(4) << 53) | 0x403;
            guest_store(l3 + t * 0x4000 + (rnd(16) * 128 + low[rnd(4)]) * 8, rnd(3) ? leaf : 0);
        } else if (op < 78) {
            guest_store(l2_entry, (l3 + t * 0x4000) | 3);
        } else if (op < 84) {
            guest_store(l2_entry, rnd(4) ? 0 : ((uint64_t)rnd(16) << 25) | 0x401);
        } else if (op < 87) {
            const unsigned k = rnd(2);
            guest_store(l1 + r * 0x4000 + k * 8, rnd(3) ? (l2 + (2 * r + k) * 0x4000) | 3 : 0);
        } else if (op < 88) { /* the guest frees this L3 and uses the page for something else, then clears it */
            for (unsigned i = 0; i < ROOTS; ++i) guest_store(l2 + (2 * i + l1_at[at]) * 0x4000 + l2_at[at] * 8, 0);
            for (unsigned i = 0; i < 2048; i += 1 + rnd(200)) guest_store(l3 + t * 0x4000 + i * 8, sharing_rng);
            for (unsigned i = 0; i < 2048; ++i) guest_store(l3 + t * 0x4000 + i * 8, 0);
        } else {
            current = r;
            load_ttbr0(l1 + r * 0x4000);
        }
        const unsigned every = step % 256 == 0 ? 1 : 0;
        for (unsigned p = 0; p < 3; ++p) {
            const uint64_t place = ((uint64_t)l1_at[p] << 36) | ((uint64_t)l2_at[p] << 25);
            for (unsigned i = 0; i < 2048; ++i) {
                if (!every && (i & 127) != 0 && (i & 127) != 1 && (i & 127) != 64 && (i & 127) != 127) continue;
                for (uint64_t va = place | ((uint64_t)i << 14), n = 0; n < 4; ++n, va += 0x1000)
                    CHECK(walk_shadow(va) == walk_guest(l1 + current * 0x4000, va));
            }
        }
        unsigned links = 0;
        for (unsigned i = 0; i < ROOTS; ++i)
            links += *(volatile uint64_t *)(l2 + (2 * i + l1_at[at]) * 0x4000 + l2_at[at] * 8) == ((l3 + t * 0x4000) | 3);
        shared_now += links > 1;
    }
    CHECK(shared_now > steps / 20); /* the point of the test */
    load_ttbr0(0x8000000ULL);
}

/* Retry reports are distinct from real EL0 opcodes, even a word that
 * happens to have the same value as the shim's synthetic marker. */
static void test_refetch(uint64_t base) {
    unsigned cpu = cpu_index();
    RefetchStats *r = &pi3_stats.refetch[cpu];
    uint64_t faults = pi3_stats.cpu[cpu].faults;
    const uint64_t leaf = base + 0x8000;
    CHECK(!shadow_mmu_record_refetch(0, 0xdead000b, 0x18000814)); /* aligned opcode PA */
    CHECK(!shadow_mmu_record_refetch(0, 0xdead000b, 0x80f)); /* mismatched FST */
    CHECK(!shadow_mmu_record_refetch(0, 0xdead000f, 0x81f)); /* permission */
    CHECK(!shadow_mmu_record_refetch(0, 0xdead0100, 0x18000000)); /* phystokv */
    CHECK(!shadow_mmu_record_refetch(0, 0xdead000b, 0xa17)); /* stage 2 */
    CHECK(!shadow_mmu_record_refetch(1, 0xdead000b, 0x817));
    CHECK(!shadow_mmu_record_refetch(1ULL << 47, 0xdead000b, 0x817));
    CHECK(!r->translation && !r->access_flag);
    guest_store(leaf, 0);
    CHECK(shadow_mmu_record_refetch(0x1000, 0xdead0007, 0x80f));
    CHECK(r->translation == 1 && r->no_leaf == 1);
    for (unsigned af = 0; af < 2; ++af) {
        uint64_t entry = 0x80200000180002c3ULL | (af << 10);
        guest_store(leaf, entry);
        CHECK(shadow_mmu_record_refetch(0x3ffc, 0xdead000b, 0x817));
        CHECK(r->guest_pte == entry && r->guest_root == base && r->pc == 0x3ffc);
        for (unsigned i = 0; i < 4; ++i)
            CHECK(r->shadow_pte[i] == (entry & ~(1ULL << 63)) + i * 4096);
    }
    CHECK(r->access_flag == 2 && !r->mismatches && pi3_stats.cpu[cpu].faults == faults);
    /* Desynchronise only the fourth subpage. A lookup on the first must detect it. */
    shadow_entry(0)[3] ^= 0x400;
    CHECK(shadow_mmu_record_refetch(0, 0xdead000b, 0x817));
    CHECK(r->mismatches == 1 && pi3_stats.cpu[cpu].faults == faults + 1);
    CHECK(!(r->shadow_pte[3] & 0x400));
    guest_store(leaf, 0x18000403);
    check_translation(0x18000403);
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
    else
        test_sharing(base + 0x1200000ULL, 12000);
    barrier(6);
    check_translation(0x18000403);
    if (!cpu) test_refetch(base);
    if (!cpu) test_unchanged_store(base);
    if (!cpu) test_pair_store(base);
#ifdef SHADOW_POOL_END
    if (!cpu) CHECK(pi3_stats.evictions > 100);
#endif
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
