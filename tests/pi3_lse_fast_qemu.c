/* SPDX-License-Identifier: MIT
 *
 * Driver for the bare-metal test of malum-xlate/pi3/lse_fast.S on an emulated Cortex-A53, with the vectors and the
 * EL0 entry of tests/flagm_fast_qemu.S. Each case runs one instruction at EL0, followed by SVC #0, with random
 * registers, and compares registers, NZCV, PC, memory and the path taken with a model of the instruction. */
#include <stdint.h>

#include "pi3/lse_common.h"

struct hframe {
    uint64_t x[31];
    uint64_t elr, spsr, esr;
    uint64_t fpsr, fpcr;
    uint64_t q[32][2];
} __attribute__((aligned(16))); /* device memory while the MMU is off: LDP Q needs it */
_Static_assert(sizeof(struct hframe) == 800, "frame layout");

void harness_run(const struct hframe *f);
uint64_t harness_cpacr = 3u << 20;

struct abi {
    uint64_t magic, record, flags, *kept;
};
struct abi flagm_trap_abi; /* no magic: flagm_fast.S leaves everything to the XNU stand-in */
uint64_t flagm_ptov_table[8 * 3];
uint64_t flagm_real_phys_size, flagm_gphys_base, flagm_gvirt_base;
static uint64_t fake_thread[0x300 / 8];

uint32_t flagm_fp_regs(uint32_t w, uint64_t v[2], uint32_t fpcr);
uint32_t flagm_fp_regs(uint32_t w, uint64_t v[2], uint32_t fpcr) {
    (void)w, (void)v, (void)fpcr;
    return 0;
}

static volatile uint32_t user_code[64] __attribute__((aligned(4096)));
static uint8_t data[64] __attribute__((aligned(64))), model[64] __attribute__((aligned(64)));

void *memcpy(void *d, const void *s, unsigned long n) {
    unsigned char *dp = d;
    const unsigned char *sp = s;
    while (n--) *dp++ = *sp++;
    return d;
}
void *memset(void *d, int c, unsigned long n) {
    unsigned char *dp = d;
    while (n--) *dp++ = (unsigned char)c;
    return d;
}

static void putc_(char c) { *(volatile uint32_t *)0x09000000ul = (uint32_t)c; }
static void puts_(const char *s) {
    while (*s) putc_(*s++);
}
static void puthex(uint64_t v) {
    for (int i = 60; i >= 0; i -= 4) putc_("0123456789abcdef"[(v >> i) & 15]);
}
static void putdec(uint64_t v) {
    char b[24];
    int n = 0;
    do b[n++] = (char)('0' + v % 10);
    while (v /= 10);
    while (n) putc_(b[--n]);
}
void harness_bad(uint64_t esr, uint64_t elr) {
    puts_("FAIL: unexpected exception ");
    puthex(esr);
    puts_(" ");
    puthex(elr);
    for (;;) __asm__ volatile("wfi");
}

static uint32_t slow;
static struct hframe result;
int harness_slow(struct hframe *f) {
    const uint32_t ec = (uint32_t)(f->esr >> 26) & 0x3fu;
    if (ec == 0x15u) {
        result = *f;
        return 1;
    }
    if (ec != 0u) harness_bad(f->esr, f->elr);
    ++slow;
    f->elr += 4;
    return 0;
}

static uint64_t rng = 0x2545f4914f6cdd1dull;
static uint64_t rnd(void) {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
}

static uint32_t cases, failures, fast;
static void fail(const char *what, uint32_t w, uint64_t got, uint64_t want) {
    if (failures++ >= 20) return;
    puts_("FAIL ");
    puts_(what);
    puts_(" insn=");
    puthex(w);
    puts_(" got=");
    puthex(got);
    puts_(" want=");
    puthex(want);
    puts_("\n");
}

/* op: 0..7 LDADD..LDUMIN, 8 SWP, 9 CAS */
static uint32_t encode(uint32_t op, uint32_t size, uint32_t ar, uint32_t rs, uint32_t rn, uint32_t rt) {
    const uint32_t regs = size << 30 | rs << 16 | rn << 5 | rt;
    if (op == 9u) return 0x08a07c00u | regs | (ar >> 1) << 22 | (ar & 1u) << 15;
    if (op == 8u) return 0x38208000u | regs | ar << 22;
    return 0x38200000u | regs | ar << 22 | op << 12;
}

/* taken: the instruction must be done in the vector; otherwise it must reach XNU with nothing changed */
static void run_case(uint32_t w, uint32_t op, uint32_t bytes, uint32_t offset, int taken) {
    const uint32_t rs = w >> 16 & 31u, rn = w >> 5 & 31u, rt = w & 31u;
    struct hframe in;
    memset(&in, 0, sizeof in);
    user_code[0] = w;
    user_code[1] = 0xd4000001u; /* svc #0 */
    __asm__ volatile("dsb sy\nic iallu\ndsb sy\nisb" ::: "memory");
    for (uint32_t i = 0; i < 64u; ++i) model[i] = data[i] = (uint8_t)(rnd() & 1 ? rnd() : (rnd() & 1 ? 0xff : 0));
    for (int i = 0; i < 31; ++i) in.x[i] = rnd() % 3 ? rnd() : (rnd() & 1 ? 0 : ~0ull);
    const uint64_t address = (uint64_t)(uintptr_t)data + offset;
    uint64_t sp_el0 = rn == 31u ? address : rnd() & ~15ull;
    __asm__ volatile("msr sp_el0, %0" ::"r"(sp_el0));
    uint64_t old = 0;
    memcpy(&old, model + offset, bytes);
    if (op == 9u && rs != 31u && rs != rn && rnd() % 3) in.x[rs] = old | (bytes < 8u ? rnd() << (8u * bytes) : 0); /* equal */
    if (rn != 31u) in.x[rn] = address;
    in.elr = (uint64_t)(uintptr_t)user_code;
    in.spsr = (rnd() & 0xf) << 28;

    struct hframe want = in;
    if (taken) {
        const uint64_t s = rs == 31u ? 0 : in.x[rs], t = rt == 31u ? 0 : in.x[rt];
        const uint64_t mask = bytes == 8u ? ~0ull : (1ull << (8u * bytes)) - 1u;
        const uint64_t new = op == 9u ? (((old ^ s) & mask) ? old : t) : lse_compute_op(op, bytes, old, s);
        memcpy(model + offset, &new, bytes);
        const uint32_t to = op == 9u ? rs : rt;
        if (to != 31u) want.x[to] = old;
    }
    slow = 0;
    harness_run(&in);
    ++cases;
    fast += !slow;
    for (uint32_t i = 0; i < 31u; ++i)
        if (result.x[i] != want.x[i]) fail("register", w, result.x[i], want.x[i]);
    for (uint32_t i = 0; i < 64u; i += 8u) {
        uint64_t got, expected;
        memcpy(&got, data + i, 8);
        memcpy(&expected, model + i, 8);
        if (got != expected) fail("memory", w, got, expected);
    }
    uint64_t after;
    __asm__ volatile("mrs %0, sp_el0" : "=r"(after));
    if (after != sp_el0) fail("sp", w, after, sp_el0);
    if ((result.spsr ^ in.spsr) >> 28 & 15u) fail("nzcv", w, result.spsr, in.spsr);
    if (result.elr != in.elr + 8u) fail("pc", w, result.elr, in.elr + 8u);
    if (slow != (taken ? 0u : 1u)) fail("path", w, slow, !taken);
}

static uint32_t reg(void) { return (uint32_t)rnd() & 31u; }

static void all(int taken, uint32_t rounds) {
    for (uint32_t op = 0; op < 10u; ++op)
        for (uint32_t size = 0; size < 4u; ++size) {
            const uint32_t n = 1u << size;
            for (uint32_t r = 0; r < 32u; ++r) { /* every register in every place */
                const uint32_t at = ((uint32_t)rnd() & 31u) & ~(n - 1u);
                run_case(encode(op, size, r & 3u, r, reg(), reg()), op, n, at, taken);
                run_case(encode(op, size, r & 3u, reg(), r, reg()), op, n, at, taken);
                run_case(encode(op, size, r & 3u, reg(), reg(), r), op, n, at, taken);
            }
            for (uint32_t k = 0; k < rounds; ++k)
                run_case(encode(op, size, k & 3u, reg(), reg(), reg()), op, n, ((uint32_t)rnd() & 63u) & ~(n - 1u), taken);
        }
}

void harness_main(void) {
    puts_("lse_fast: start\n");
    __asm__ volatile("msr tpidr_el1, %0" ::"r"(fake_thread));
    /* with the MMU off the direct map is the identity; the matching entry is not the first one */
    flagm_ptov_table[0] = 0x10000000ull;
    flagm_ptov_table[1] = 0xdead0000ull;
    flagm_ptov_table[2] = 0x1000ull;
    flagm_ptov_table[3] = flagm_ptov_table[4] = flagm_ptov_table[5] = 0x40000000ull;
    all(1, 200);
    /* not for the fast path: unaligned, CASP, LDAPR, other undefined words */
    for (uint32_t op = 0; op < 10u; ++op)
        for (uint32_t size = 1; size < 4u; ++size)
            for (uint32_t off = 1; off < 1u << size; ++off)
                run_case(encode(op, size, off & 3u, reg(), reg(), reg()), op, 1u << size, 8u + off, 0);
    for (uint32_t k = 0; k < 64u; ++k) {
        run_case(0x08207c00u | (k & 1u) << 30 | (reg() & ~1u) << 16 | reg() << 5 | (reg() & ~1u), 0, 8, 0, 0); /* CASP */
        run_case(0x38bfc000u | (k & 3u) << 30 | reg() << 5 | reg(), 0, 8, 0, 0);                             /* LDAPR */
        run_case(k, 0, 8, 0, 0);                                                                             /* UDF */
        run_case(0xd500401fu, 0, 8, 0, 0);                                                                   /* CFINV */
    }
    /* memory the direct map does not cover, then its other form */
    flagm_ptov_table[5] = 0x1000ull;
    all(0, 0);
    flagm_ptov_table[5] = 0;
    flagm_gphys_base = flagm_gvirt_base = flagm_real_phys_size = 0x40000000ull;
    all(1, 0);
    flagm_gvirt_base = 0;
    all(0, 0);

    putdec(cases);
    puts_(" cases, ");
    putdec(fast);
    puts_(" fast, ");
    putdec(failures);
    puts_(" failures\n");
    puts_(failures ? "FAIL\n" : "lse_fast: PASS\n");
}
