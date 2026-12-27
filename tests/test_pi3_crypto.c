/* The Pi 3 port's AES, SHA-1, SHA-256 and PMULL emulation (malum-xlate/pi3/crypto_core.c) against the real
 * instructions. Hosts without them check a hash of the results, recorded where the comparison passed.
 *
 * Usage: test_pi3_crypto [CASES]   (random inputs per instruction, default 20000)
 * Prints one line per section and "PASS" at the end; exits non-zero on the first mismatch. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "el0_translate.h"
#define MALUM_PI3_CRYPTO_EL0
#include "pi3/crypto_common.h"

#define DEFAULT_CASES 20000
#define RECORDED_HASH 0x67ff486c2b23e464ULL

static uint64_t rng_state = 0x9e3779b97f4a7c15ULL;
static uint64_t rnd(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state * 2685821657736338717ULL;
}

/* name, encoding with all registers 0, uses Vm, the instruction on v0 (d), v1 (n), v2 (m) */
#define INSNS(X)                                                    \
    X("aese", 0x4e284800u, 0, "aese v0.16b, v1.16b")                \
    X("aesd", 0x4e285800u, 0, "aesd v0.16b, v1.16b")                \
    X("aesmc", 0x4e286800u, 0, "aesmc v0.16b, v1.16b")              \
    X("aesimc", 0x4e287800u, 0, "aesimc v0.16b, v1.16b")            \
    X("sha1c", 0x5e000000u, 1, "sha1c q0, s1, v2.4s")               \
    X("sha1p", 0x5e001000u, 1, "sha1p q0, s1, v2.4s")               \
    X("sha1m", 0x5e002000u, 1, "sha1m q0, s1, v2.4s")               \
    X("sha1su0", 0x5e003000u, 1, "sha1su0 v0.4s, v1.4s, v2.4s")     \
    X("sha256h", 0x5e004000u, 1, "sha256h q0, q1, v2.4s")           \
    X("sha256h2", 0x5e005000u, 1, "sha256h2 q0, q1, v2.4s")         \
    X("sha256su1", 0x5e006000u, 1, "sha256su1 v0.4s, v1.4s, v2.4s") \
    X("sha1h", 0x5e280800u, 0, "sha1h s0, s1")                      \
    X("sha1su1", 0x5e281800u, 0, "sha1su1 v0.4s, v1.4s")            \
    X("sha256su0", 0x5e282800u, 0, "sha256su0 v0.4s, v1.4s")        \
    X("pmull", 0x0ee0e000u, 1, "pmull v0.1q, v1.1d, v2.1d")         \
    X("pmull2", 0x4ee0e000u, 1, "pmull2 v0.1q, v1.2d, v2.2d")

#if defined(__aarch64__) && defined(__ARM_FEATURE_AES) && defined(__ARM_FEATURE_SHA2)
#define HAVE_REAL 1
#define REAL(id, word, uses_m, text)                                                            \
    case word:                                                                                  \
        __asm__("ldr q0, [%0]\nldr q1, [%1]\nldr q2, [%2]\n" text "\nstr q0, [%0]"              \
                :: "r"(d), "r"(n), "r"(m) : "v0", "v1", "v2", "memory");                        \
        break;
static void real(uint32_t word, uint64_t d[2], const uint64_t n[2], const uint64_t m[2]) {
    switch (word) { INSNS(REAL) }
}

/* Set all 32 registers from in[], call pi3_vreg_read or pi3_vreg_write, and store all 32 to after[]. */
void vreg_call(void (*fn)(uint32_t, uint64_t *), uint32_t r, uint64_t *arg, const uint64_t *in, uint64_t *after);
void pi3_vreg_read(uint32_t r, uint64_t out[2]);
void pi3_vreg_write(uint32_t r, const uint64_t in[2]);
#ifdef __APPLE__
#define SYM "_vreg_call"
#else
#define SYM "vreg_call"
#endif
#define EACH_PAIR(op)                                                                                            \
    op " q0, q1, [x9]\n" op " q2, q3, [x9, #32]\n" op " q4, q5, [x9, #64]\n" op " q6, q7, [x9, #96]\n"           \
    op " q8, q9, [x9, #128]\n" op " q10, q11, [x9, #160]\n" op " q12, q13, [x9, #192]\n"                         \
    op " q14, q15, [x9, #224]\n" op " q16, q17, [x9, #256]\n" op " q18, q19, [x9, #288]\n"                       \
    op " q20, q21, [x9, #320]\n" op " q22, q23, [x9, #352]\n" op " q24, q25, [x9, #384]\n"                       \
    op " q26, q27, [x9, #416]\n" op " q28, q29, [x9, #448]\n" op " q30, q31, [x9, #480]\n"
__asm__(".text\n.p2align 2\n.globl " SYM "\n" SYM ":\n"
        "stp x29, x30, [sp, #-96]!\nstp x19, x20, [sp, #16]\nstp d8, d9, [sp, #32]\nstp d10, d11, [sp, #48]\n"
        "stp d12, d13, [sp, #64]\nstp d14, d15, [sp, #80]\n"
        "mov x19, x4\nmov x10, x0\nmov x9, x3\n" EACH_PAIR("ldp")
        "mov w0, w1\nmov x1, x2\nblr x10\nmov x9, x19\n" EACH_PAIR("stp")
        "ldp d14, d15, [sp, #80]\nldp d12, d13, [sp, #64]\nldp d10, d11, [sp, #48]\nldp d8, d9, [sp, #32]\n"
        "ldp x19, x20, [sp, #16]\nldp x29, x30, [sp], #96\nret\n");

static int check_vregs(void) {
    for (uint32_t r = 0; r < 32u; ++r) {
        uint64_t in[64], after[64], want[64], v[2] = {0, 0};
        for (int i = 0; i < 64; ++i) in[i] = rnd();
        vreg_call(pi3_vreg_read, r, v, in, after);
        if (memcmp(in, after, sizeof in) || v[0] != in[2 * r] || v[1] != in[2 * r + 1]) return printf("read q%u\n", r), 1;
        v[0] = rnd();
        v[1] = rnd();
        memcpy(want, in, sizeof in);
        memcpy(&want[2 * r], v, sizeof v);
        vreg_call((void (*)(uint32_t, uint64_t *))pi3_vreg_write, r, v, in, after);
        if (memcmp(want, after, sizeof want)) return printf("write q%u\n", r), 1;
    }
    puts("registers: ok");
    return 0;
}
#else
#define HAVE_REAL 0
#endif

static const struct { const char *name; uint32_t word; int uses_m; } insns[] = {
#define ROW(id, word, uses_m, text) {id, word, uses_m},
    INSNS(ROW)
};
#define COUNT (sizeof insns / sizeof insns[0])

static uint64_t ctx_mem[0x350 / 8], want_mem[0x350 / 8];

int main(int argc, char **argv) {
    const int cases = argc > 1 ? atoi(argv[1]) : DEFAULT_CASES;
    uint64_t hash = 0xcbf29ce484222325ULL;

    /* PMULL .8H, the unallocated opcodes next to ours, and other instructions the handlers see */
    static const uint32_t others[] = {0x0e20e000u, 0x4e20e000u, 0x5e007000u, 0x5e283800u, 0x4e684800u, 0x0e284800u,
                                      0x4e288800u, 0x5e200000u, 0x5e000400u, 0x0ea0e000u, 0xce608000u, 0xb8200000u,
                                      0x88e07d0bu, 0xd503201fu, 0x00000000u};
    for (size_t i = 0; i < sizeof others / sizeof others[0]; ++i)
        if (pi3_crypto_match(others[i])) return printf("decode: %08x\n", others[i]), 1;
    puts("decode: ok");

    /* The user-space entry on random registers, which often name the same one twice. */
    arm_saved_state64_t *ctx = (arm_saved_state64_t *)ctx_mem;
    for (size_t k = 0; k < COUNT; ++k) {
        for (int c = 0; c < cases; ++c) {
            for (size_t i = 0; i < sizeof ctx_mem / 8; ++i) ctx_mem[i] = rnd();
            *(uint32_t *)((uint8_t *)ctx + CTX_NEON_FLAVOR_OFF) = ARM_NEON_SAVED_STATE64;
            const uint64_t r = rnd();
            const uint32_t few = (r >> 32) & 1u ? 3u : 31u;
            const uint32_t rd = (uint32_t)r & few, rn = (uint32_t)(r >> 8) & few, rm = (uint32_t)(r >> 16) & few;
            const uint32_t w = insns[k].word | rd | rn << 5 | (insns[k].uses_m ? rm << 16 : 0u);
            uint64_t d[2], n[2], m[2];
            read_qreg(ctx, rd, d);
            read_qreg(ctx, rn, n);
            read_qreg(ctx, rm, m);
            memcpy(want_mem, ctx_mem, sizeof ctx_mem);
            ((arm_saved_state64_t *)want_mem)->pc += 4;
            if (pi3_crypto_emulate(ctx, w) != SHIM_HANDLED) return printf("%s: not handled\n", insns[k].name), 1;
#if HAVE_REAL
            real(insns[k].word, d, n, m);
            write_qreg((arm_saved_state64_t *)want_mem, rd, d);
            if (memcmp(want_mem, ctx_mem, sizeof ctx_mem)) return printf("%s: mismatch, %08x\n", insns[k].name, w), 1;
#endif
            read_qreg(ctx, rd, d);
            hash = (hash ^ d[0]) * 0x100000001b3ULL;
            hash = (hash ^ d[1]) * 0x100000001b3ULL;
        }
        printf("%s: ok\n", insns[k].name);
    }
    if (cases == DEFAULT_CASES && hash != RECORDED_HASH) return printf("hash: %#llx\n", (unsigned long long)hash), 1;
    puts("hash: ok");
#if HAVE_REAL
    if (check_vregs()) return 1;
    puts("compared with real instructions");
#endif
    puts("PASS");
    return 0;
}
