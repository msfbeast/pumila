// The Pi 3 port's FEAT_DotProd, FEAT_RDM and FEAT_FP16 emulation (malum-xlate/pi3/simd_ext.c) against the host's
// real instructions. Apple silicon only.
//
// Takes random words from the encoding groups these features live in and runs each on random registers, in every
// rounding mode with FZ16 and DN on and off. When the host runs a word that ARMv8.0 lacks, the emulation must give
// the same V and X registers, NZCV and FPSR; when the host refuses it, so must the emulation.
//
// Usage: test_pi3_simd [WORDS per group]
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ucontext.h>

#include "pi3/simd_ext.h"

struct state {
    uint64_t v[32][2], x[31], nzcv, fpsr, fpcr;
};

// Runs code(state): loads v0-v31, x0-x7, NZCV, FPSR and FPCR, calls the word, stores them again.
void run_word(struct state *s, const void *code);
__asm__(".text\n.p2align 2\n.globl _run_word\n_run_word:\n"
        "stp x29, x30, [sp, #-112]!\nstp d8, d9, [sp, #16]\nstp d10, d11, [sp, #32]\nstp d12, d13, [sp, #48]\n"
        "stp d14, d15, [sp, #64]\nstp x19, x20, [sp, #80]\n"
        "mov x19, x0\nmov x16, x1\nmrs x20, fpcr\n"
        ".irp n,0,2,4,6,8,10,12,14,16,18,20,22,24,26,28,30\nldr q\\n, [x19, #16*\\n]\n.endr\n"
        ".irp n,1,3,5,7,9,11,13,15,17,19,21,23,25,27,29,31\nldr q\\n, [x19, #16*\\n]\n.endr\n"
        "add x17, x19, #512\nldr x9, [x17, #248]\nmsr nzcv, x9\nldr x9, [x17, #256]\nmsr fpsr, x9\n"
        "ldr x9, [x17, #264]\nmsr fpcr, x9\n"
        "ldp x0, x1, [x17]\nldp x2, x3, [x17, #16]\nldp x4, x5, [x17, #32]\nldp x6, x7, [x17, #48]\n"
        "blr x16\n"
        "add x17, x19, #512\nmrs x9, nzcv\nstr x9, [x17, #248]\nmrs x9, fpsr\nstr x9, [x17, #256]\nmsr fpcr, x20\n"
        "stp x0, x1, [x17]\nstp x2, x3, [x17, #16]\nstp x4, x5, [x17, #32]\nstp x6, x7, [x17, #48]\n"
        ".irp n,0,2,4,6,8,10,12,14,16,18,20,22,24,26,28,30\nstr q\\n, [x19, #16*\\n]\n.endr\n"
        ".irp n,1,3,5,7,9,11,13,15,17,19,21,23,25,27,29,31\nstr q\\n, [x19, #16*\\n]\n.endr\n"
        "ldp x19, x20, [sp, #80]\nldp d14, d15, [sp, #64]\nldp d12, d13, [sp, #48]\nldp d10, d11, [sp, #32]\n"
        "ldp d8, d9, [sp, #16]\nldp x29, x30, [sp], #112\nret\n");

static volatile sig_atomic_t refused;
static void on_sigill(int sig, siginfo_t *info, void *uc) {
    (void)sig, (void)info;
    refused = 1;
    ((ucontext_t *)uc)->uc_mcontext->__ss.__pc += 4;
}

static uint64_t rng_state = 0x2545f4914f6cdd1dULL;
static uint64_t rnd(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state * 2685821657736338717ULL;
}

static uint32_t half(void) {
    const uint32_t sign = (uint32_t)(rnd() & 1u) << 15, f = (uint32_t)rnd() & 0x3ffu;
    switch (rnd() % 14) {
    case 0: return sign | 0x7c00u;
    case 1: return sign | 0x7e00u | f;
    case 2: return sign | 0x7c01u | (f & 0x1ffu);
    case 3: return sign;
    case 4: return sign | f;
    case 5: return sign | 0x7800u | f;
    case 6: return sign | (uint32_t)(1u + rnd() % 3u) << 10 | f;
    case 7: return sign | (uint32_t)(15u + rnd() % 3u) << 10 | (f & 0x300u);
    case 8: case 9: case 10: return sign | (uint32_t)(11u + rnd() % 8u) << 10 | f;
    case 11: return sign | (uint32_t)(rnd() % 31u) << 10 | (rnd() & 1u);
    default: return (uint32_t)rnd() & 0xffffu;
    }
}

struct group {
    const char *name;
    uint32_t mask, match; // the bits that say what group a word is in
    int x;                // Rd or Rn is a general register: keep to x0-x7
    uint32_t skip_mask, skip_match; // words in the group that are something else
};
static const struct group groups[] = {
    {"SDOT UDOT", 0x9fe0fc00, 0x0e809400, 0, 0, 1},
    {"SDOT UDOT by element", 0x9fc0f400, 0x0f80e000, 0, 0, 1},
    {"SQRDMLAH SQRDMLSH", 0xaf20f400, 0x2e008400, 0, 0, 1},
    {"SQRDMLAH SQRDMLSH by element", 0xaf00d400, 0x2f00d000, 0, 0, 1},
    {"FP16 three registers", 0x8f60c400, 0x0e400400, 0, 0, 1},
    {"FP16 one register", 0x8f7e0c00, 0x0e780800, 0, 0, 1},
    {"FP16 across lanes, pairwise", 0x8f7fcc00, 0x0e30c800, 0, 0x20000000, 0x20000000}, // U=1: ARMv8.0, single,
    {"FP16 by element", 0x8fc00400, 0x0f000000, 0, 0xbfc0f400, 0x0f00f000}, // SUDOT,
    {"FP16 vector immediate", 0xbff8fc00, 0x0f00fc00, 0, 0, 1},
    {"FP16 vector fixed point", 0x8ff0e400, 0x0f10e400, 0, 0, 1},
    {"FP16 multiply-add", 0xffc00000, 0x1fc00000, 0, 0, 1},
    {"FP16 two sources", 0xffe00c00, 0x1ee00800, 0, 0, 1},
    {"FP16 one source", 0xffe07c00, 0x1ee04000, 0, 0x001f0000, 0x00020000}, // FCVT Sd|Dd, Hn: ARMv8.0,
    {"FP16 compare", 0xffe0fc00, 0x1ee02000, 0, 0, 1},
    {"FP16 conditional compare", 0xffe00c00, 0x1ee00400, 0, 0, 1},
    {"FP16 select", 0xffe00c00, 0x1ee00c00, 0, 0, 1},
    {"FP16 immediate", 0xffe01c00, 0x1ee01000, 0, 0, 1},
    {"FP16 and integers", 0x7fe0fc00, 0x1ee00000, 1, 0, 1},
    {"FP16 and fixed point", 0x7fe00000, 0x1ec00000, 1, 0, 1},
};

enum { BATCH = 2048 };

int main(int argc, char **argv) {
    const int words = argc > 1 ? atoi(argv[1]) : 20480;
    uint32_t *code = mmap(NULL, BATCH * 8, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (code == MAP_FAILED) return perror("mmap"), 1;
    struct sigaction sa = {.sa_sigaction = on_sigill, .sa_flags = SA_SIGINFO};
    sigaction(SIGILL, &sa, NULL);
    int bad_total = 0;
    for (size_t g = 0; g < sizeof(groups) / sizeof(groups[0]); ++g) {
        const struct group *G = &groups[g];
        int ran = 0, refusals = 0, bad = 0;
        for (int done = 0; done < words; done += BATCH) {
            pthread_jit_write_protect_np(0);
            for (int i = 0; i < BATCH; ++i) {
                uint32_t w = ((uint32_t)rnd() & ~G->mask) | G->match;
                if (G->x) {
                    if (rnd() % 8u) w &= ~0x18u;
                    else w |= 0x1fu;
                    if (rnd() % 8u) w &= ~0x300u;
                    else w |= 0x3e0u;
                }
                code[2 * i] = w;
                code[2 * i + 1] = 0xd65f03c0u;
            }
            pthread_jit_write_protect_np(1);
            sys_icache_invalidate(code, BATCH * 8);
            for (int i = 0; i < BATCH; ++i) {
                const uint32_t w = code[2 * i];
                if (G->skip_mask != 0u && (w & G->skip_mask) == G->skip_match) continue;
                if (!(G->mask & 0x10000000u) && (w & 0x50000000u) == 0x10000000u) continue; // ARMv8.0 scalar FP
                for (int c = 0; c < 8; ++c) {
                    struct state in, a, b;
                    memset(&in, 0, sizeof in);
                    for (int r = 0; r < 32; ++r)
                        for (int h = 0; h < 8; ++h) in.v[r][h >> 2] |= (uint64_t)(g < 4 && (c & 1) ? rnd() & 0xffffu : half()) << (16 * (h & 3));
                    for (int r = 0; r < 8; ++r) in.x[r] = (uint64_t)((int64_t)rnd() >> (rnd() & 63u));
                    in.nzcv = rnd() & 0xf0000000u;
                    in.fpcr = (rnd() & 3u) << 22 | (rnd() % 4u ? 0u : 1u << 19) | (rnd() % 4u ? 0u : 1u << 25);
                    a = b = in;
                    refused = 0;
                    run_word(&a, &code[2 * i]);
                    uint32_t nzcv = (uint32_t)b.nzcv, fpsr = (uint32_t)b.fpsr;
                    const struct pi3_simd_regs regs = {b.x, b.v, &nzcv, &fpsr, (uint32_t)b.fpcr};
                    const int ok = pi3_simd_exec(w, &regs);
                    b.nzcv = nzcv, b.fpsr = fpsr;
                    if (refused) ++refusals;
                    else ++ran;
                    if (ok == !refused && (!ok || memcmp(&a, &b, sizeof a) == 0)) continue;
                    if (bad++ < 6) {
                        const unsigned d = w & 31u, n = (w >> 5) & 31u, m = (w >> 16) & 31u;
                        printf("  %08x fpcr=%08llx host %s, emulation %s\n", w, in.fpcr, refused ? "refused" : "ran", ok ? "ran" : "refused");
                        printf("    d=%016llx %016llx n=%016llx %016llx m=%016llx %016llx\n", in.v[d][1], in.v[d][0], in.v[n][1], in.v[n][0], in.v[m][1], in.v[m][0]);
                        printf("    host %016llx %016llx x=%016llx nzcv=%llx fpsr=%llx\n", a.v[d][1], a.v[d][0], a.x[d < 8 ? d : 0], a.nzcv, a.fpsr);
                        printf("    emul %016llx %016llx x=%016llx nzcv=%llx fpsr=%llx\n", b.v[d][1], b.v[d][0], b.x[d < 8 ? d : 0], b.nzcv, b.fpsr);
                    }
                    break;
                }
            }
        }
        printf("%s: %s (%d runs, %d refused%s)\n", G->name, bad ? "BAD" : "ok", ran, refusals, ran ? "" : ", NOTHING RAN");
        bad_total += bad + !ran;
    }
    printf("%s\n", bad_total ? "FAIL" : "PASS");
    return bad_total != 0;
}
