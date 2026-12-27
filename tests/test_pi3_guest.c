/* SPDX-License-Identifier: MIT */
/* A small EL1 guest, loaded where XNU goes, under the unmodified hypervisor. Checks what a guest sees of PSCI, CPU
 * identity, timers and SGIs. Runs with its MMU off throughout. */
#include "pi3_layout.h"
#include <stdint.h>

#define REG(a) (*(volatile uint32_t *)(a))
#define TIMER_PPI 27u
#define SPURIOUS 1023u
#define CONTEXT(cpu) (0x5a5a000000000000ULL | (cpu))

__asm__(".section .text.boot, \"ax\"\n"
        ".global _start\n_start:\n"
        "mrs x9, mpidr_el1\nand x9, x9, #3\nadd x9, x9, #1\nadrp x10, stacks\nadd x10, x10, :lo12:stacks\n"
        "add x10, x10, x9, lsl #12\nmov sp, x10\nb guest_main\n.text\n");

_Alignas(16) uint8_t stacks[4][4096];
static unsigned arrived[4];
extern void _start(void);

static void print(const char *s) {
    while (*s) REG(PI3_UART0_PA) = (unsigned char)*s++;
}

static uint64_t ticks(void) {
    uint64_t t;
    __asm__ volatile("isb\nmrs %0, cntvct_el0" : "=r"(t));
    return t;
}

static uint64_t ms(uint64_t n) {
    uint64_t f;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return f / 1000 * n;
}

static _Noreturn void fail(unsigned line) {
    char s[] = "GUEST FAIL line 000\n";
    s[16] += line / 100;
    s[17] += line / 10 % 10;
    s[18] += line % 10;
    print(s);
    for (;;) __asm__ volatile("wfe");
}
#define CHECK(e) do { if (!(e)) fail(__LINE__); } while (0)

static int64_t psci(uint64_t fid, uint64_t a, uint64_t b, uint64_t c) {
    register uint64_t x0 __asm__("x0") = fid, x1 __asm__("x1") = a, x2 __asm__("x2") = b, x3 __asm__("x3") = c;
    __asm__ volatile("hvc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) :: "memory", "x4", "x5", "x6", "x7", "x8", "x9",
                     "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17");
    return (int64_t)x0;
}

static void barrier(unsigned cpu, unsigned step) {
    __atomic_store_n(&arrived[cpu], step, __ATOMIC_RELEASE);
    const uint64_t start = ticks();
    for (unsigned i = 0; i < PI3_CPUS; ++i)
        while (__atomic_load_n(&arrived[i], __ATOMIC_ACQUIRE) < step) CHECK(ticks() - start < ms(3000));
}

/* The next interrupt, slept for: a lost wake-up hangs here and the host's deadline fails the test. */
static uint32_t wait_irq(void) {
    for (;;) {
        const uint32_t iar = REG(PI3_VGICC_IPA + 0xc);
        if ((iar & 1023u) != SPURIOUS) return iar;
        __asm__ volatile("dsb sy\nwfi");
    }
}

static void eoi(uint32_t iar) { REG(PI3_VGICC_IPA + 0x10) = iar; }

static void test_cpu_on(void) {
    CHECK(psci(0x84000000, 0, 0, 0) == 0x10001);
    CHECK(psci(0x8400000a, 0xc4000003, 0, 0) == 0);
    CHECK(psci(0x8400000a, 0xc4000001, 0, 0) == -1);
    const uint64_t entry = (uint64_t)_start;
    CHECK(psci(0xc4000003, PI3_CPUS, entry, 0) == -2);      /* INVALID_PARAMETERS */
    CHECK(psci(0xc4000003, 0x100, entry, 0) == -2);         /* no such cluster */
    CHECK(psci(0xc4000003, 0, entry, 0) == -4);             /* ALREADY_ON: the caller */
    CHECK(psci(0xc4000003, 1, entry + 2, 0) == -9);         /* INVALID_ADDRESS */
    CHECK(psci(0xc4000003, 1, PI3_EL2_BASE, 0) == -9);      /* the hypervisor's own memory */
    for (unsigned c = PI3_CPUS - 1; c; --c) {
        CHECK(__atomic_load_n(&arrived[c], __ATOMIC_ACQUIRE) == 0); /* nobody starts unasked */
        CHECK(psci(0xc4000003, c, entry, CONTEXT(c)) == 0);
        const int64_t again = psci(0xc4000003, c, entry, 0);
        CHECK(again == -4 || again == -5);                  /* ALREADY_ON or ON_PENDING */
        const uint64_t start = ticks();
        while (!__atomic_load_n(&arrived[c], __ATOMIC_ACQUIRE)) CHECK(ticks() - start < ms(3000));
        CHECK(psci(0xc4000003, c, entry, 0) == -4);
    }
}

static void test_timers(unsigned cpu) {
    REG(PI3_VGICD_IPA + 0x100) = 1u << TIMER_PPI;
    for (unsigned turn = 0; turn < PI3_CPUS; ++turn) { /* one at a time: nobody else may see it */
        barrier(cpu, 10 + turn * 2);
        if (cpu == turn) {
            const uint64_t deadline = ticks() + ms(20);
            __asm__ volatile("msr cntv_cval_el0, %0\nmsr cntv_ctl_el0, %1\nisb" :: "r"(deadline), "r"(1ULL));
            const uint32_t iar = wait_irq();
            CHECK(iar == TIMER_PPI && ticks() >= deadline);
            __asm__ volatile("msr cntv_ctl_el0, xzr\nisb");
            eoi(iar);
        }
        barrier(cpu, 11 + turn * 2);
        CHECK(REG(PI3_VGICC_IPA + 0xc) == SPURIOUS);
    }
    barrier(cpu, 20);
    for (unsigned i = 0; i < 20; ++i) { /* all at once, each at its own rate */
        const uint64_t deadline = ticks() + ms(1 + cpu);
        __asm__ volatile("msr cntv_cval_el0, %0\nmsr cntv_ctl_el0, %1\nisb" :: "r"(deadline), "r"(1ULL));
        const uint32_t iar = wait_irq();
        CHECK(iar == TIMER_PPI && ticks() >= deadline);
        __asm__ volatile("msr cntv_ctl_el0, xzr\nisb");
        eoi(iar);
    }
}

static void test_sgis(unsigned cpu) {
    unsigned step = 30;
    for (unsigned from = 0; from < PI3_CPUS; ++from) {
        for (unsigned to = 0; to < PI3_CPUS; ++to) { /* targeted, itself included */
            barrier(cpu, step++);
            if (cpu == from) REG(PI3_VGICD_IPA + 0xf00) = 1u << (16 + to) | 5u;
            if (cpu == to) {
                const uint32_t iar = wait_irq();
                CHECK(iar == (from << 10 | 5u));
                eoi(iar);
            }
            barrier(cpu, step++);
            CHECK(REG(PI3_VGICC_IPA + 0xc) == SPURIOUS);
        }
        barrier(cpu, step++);
        if (cpu == from) {
            REG(PI3_VGICD_IPA + 0xf00) = 1u << 24 | 6u; /* everyone else */
        } else {
            const uint32_t iar = wait_irq();
            CHECK(iar == (from << 10 | 6u));
            eoi(iar);
        }
        barrier(cpu, step++);
        CHECK(REG(PI3_VGICC_IPA + 0xc) == SPURIOUS);
    }
}

_Noreturn void guest_main(uint64_t context) {
    uint64_t mpidr, sctlr;
    __asm__ volatile("mrs %0, mpidr_el1\nmrs %1, sctlr_el1" : "=r"(mpidr), "=r"(sctlr));
    const unsigned cpu = mpidr & 3u;
    CHECK(mpidr == (0x80000000ULL | cpu) && cpu < PI3_CPUS && !(sctlr & 1u));
    CHECK(context == (cpu ? CONTEXT(cpu) : PI3_BA_PA));
    if (!cpu) {
        REG(PI3_VGICD_IPA) = 3;
        test_cpu_on();
    }
    REG(PI3_VGICC_IPA + 4) = 0xff;
    REG(PI3_VGICC_IPA) = 3;
    barrier(cpu, 1);
    test_timers(cpu);
    test_sgis(cpu);
    barrier(cpu, 1000);
    if (!cpu) print("GUEST PASS\n");
    for (;;) __asm__ volatile("wfe");
}
