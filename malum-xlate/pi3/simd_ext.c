/* SPDX-License-Identifier: MIT */
/* FEAT_DotProd, FEAT_RDM and FEAT_FP16 on saved registers (simd_ext.h).
 *
 * Half precision is done in double precision by the FPU, in the caller's rounding mode, and rounded to half at the
 * end. A double has more than twice the bits of a half plus two, so for one operation the second rounding gives what
 * a single one would. The exception is a sum with a product, which may need 81 bits: muladd() rounds it to odd first.
 *
 * The compiler never touches a SIMD&FP register here (-mgeneral-regs-only). The assembly below uses v0 to v2;
 * fp_begin() and fp_end() keep the values they hold, FPSR and FPCR for the kernel code around the shim, and mask
 * interrupts in between, for the reason fcma_fp.S gives. tests/test_pi3_simd.c compares every instruction with the
 * host's. */
#include "simd_ext.h"

typedef uint64_t u64;
typedef uint32_t u32;

#define IOC 0x01u
#define DZC 0x02u
#define OFC 0x04u
#define UFC 0x08u
#define IXC 0x10u
#define QC (1u << 27)
#define FPCR_FZ16 (1u << 19)
#define FPCR_DN (1u << 25)

#define FP ".arch_extension fp\n.arch_extension simd\n"
#define TOP (1ULL << 63)
#define INF64 0x7ff0000000000000ULL

struct fp_save {
    u64 q[6], fpcr, fpsr, daif;
};

static void fp_begin(struct fp_save *s, u32 fpcr) {
#ifndef MALUM_FP_AT_EL0 /* the tests run this in a process, which may not touch DAIF */
    __asm__ volatile("mrs %0, daif\nmsr daifset, #3" : "=r"(s->daif)::"memory");
#endif
    __asm__ volatile(FP "stp q0, q1, [%2]\nstr q2, [%2, #32]\nmrs %0, fpcr\nmrs %1, fpsr\nmsr fpcr, %3\nmsr fpsr, xzr"
                     : "=&r"(s->fpcr), "=&r"(s->fpsr)
                     : "r"(s->q), "r"((u64)fpcr & (FPCR_DN | (3u << 22)))
                     : "memory");
}

static u32 fp_end(struct fp_save *s) {
    u64 flags;
    __asm__ volatile(FP "mrs %0, fpsr\nmsr fpcr, %1\nmsr fpsr, %2\nldp q0, q1, [%3]\nldr q2, [%3, #32]"
                     : "=&r"(flags)
                     : "r"(s->fpcr), "r"(s->fpsr), "r"(s->q)
                     : "memory");
#ifndef MALUM_FP_AT_EL0
    __asm__ volatile("msr daif, %0" ::"r"(s->daif) : "memory");
#endif
    return (u32)flags & 0x9fu;
}

static u32 take_flags(void) {
    u64 f;
    __asm__ volatile(FP "mrs %0, fpsr\nmsr fpsr, xzr" : "=r"(f));
    return (u32)f & 0x9fu;
}

static void raise(u32 flags) {
    u64 f;
    __asm__ volatile(FP "mrs %0, fpsr" : "=r"(f));
    __asm__ volatile(FP "msr fpsr, %0" ::"r"(f | flags));
}

#define OP1(name, insn)                                                                                      \
    static u64 name(u64 a) {                                                                                 \
        u64 r;                                                                                               \
        __asm__ volatile(FP "fmov d0, %1\n" insn "\nfmov %0, d0" : "=r"(r) : "r"(a));                        \
        return r;                                                                                            \
    }
#define OP2(name, insn)                                                                                      \
    static u64 name(u64 a, u64 b) {                                                                          \
        u64 r;                                                                                               \
        __asm__ volatile(FP "fmov d0, %1\nfmov d1, %2\n" insn " d0, d0, d1\nfmov %0, d0" : "=r"(r) : "r"(a), \
                         "r"(b));                                                                            \
        return r;                                                                                            \
    }
OP2(f_add, "fadd")
OP2(f_sub, "fsub")
OP2(f_mul, "fmul")
OP2(f_div, "fdiv")
OP2(f_max, "fmax")
OP2(f_min, "fmin")
OP2(f_maxnm, "fmaxnm")
OP2(f_minnm, "fminnm")
OP2(f_mulx, "fmulx")
OP2(f_recps, "frecps")
OP2(f_rsqrts, "frsqrts")
OP2(f_eq, "fcmeq")
OP2(f_ge, "fcmge")
OP2(f_gt, "fcmgt")
OP1(f_sqrt, "fsqrt d0, d0")
OP1(f_rintn, "frintn d0, d0")
OP1(f_rintp, "frintp d0, d0")
OP1(f_rintm, "frintm d0, d0")
OP1(f_rintz, "frintz d0, d0")
OP1(f_rinta, "frinta d0, d0")
OP1(f_rintx, "frintx d0, d0")
OP1(f_rinti, "frinti d0, d0")
OP1(to_half, "fcvt h0, d0")
OP1(from_s64, "scvtf d0, d0")

typedef u64 (*fn1)(u64);
typedef u64 (*fn2)(u64, u64);

static u64 fused(u64 a, u64 n, u64 m) { /* a + n * m */
    u64 r;
    __asm__ volatile(FP "fmov d0, %1\nfmov d1, %2\nfmov d2, %3\nfmadd d0, d1, d2, d0\nfmov %0, d0"
                     : "=r"(r) : "r"(a), "r"(n), "r"(m));
    return r;
}

static int finite(u64 a) { return (a & INF64) != INF64; }
static int isnan64(u64 a) { return (a & ~TOP) > INF64; }

/* Half to double precision with no rounding, flags or quieting, so that the operation itself sees a signalling NaN. */
static u64 widen(u32 h) {
    const u64 sign = (u64)(h & 0x8000u) << 48, e = (h >> 10) & 31u, f = h & 0x3ffu;
    if (e == 31u) return sign | INF64 | (f << 42);
    if (e != 0u) return sign | ((e + 1008u) << 52) | (f << 42);
    if (f == 0u) return sign;
    const u32 p = 31u - (u32)__builtin_clz((u32)f);
    return sign | ((u64)(p + 999u) << 52) | ((f << (52u - p)) & 0xfffffffffffffULL);
}

static u32 narrow(u64 d, u32 fpcr) {
    const u64 a = d & ~TOP;
    if ((fpcr & FPCR_FZ16) && a != 0u && a < 0x3f10000000000000ULL) { /* below 2^-14 */
        raise(UFC);
        return (u32)(d >> 48) & 0x8000u;
    }
    return (u32)to_half(d) & 0xffffu;
}

/* a + n * m for half precision values: exact, or with the last bit set so that rounding to half comes out right.
 * The product of two halves is exact. */
static u64 muladd(u64 a, u64 n, u64 m) {
    u64 s = fused(a, n, m);
    if (!finite(s)) return s;
    const u64 p = f_mul(n, m);
    if ((p << 1) == 0u || (a << 1) == 0u) return s;
    const u32 before = take_flags();
    (void)fused(a, n, m);
    const u32 inexact = take_flags() & IXC;
    if (inexact) {
        u64 old;
        __asm__ volatile(FP "mrs %0, fpcr\nmsr fpcr, %1" : "=&r"(old) : "r"(3ULL << 22)); /* toward zero */
        s = fused(a, n, m) | 1u;
        __asm__ volatile(FP "msr fpcr, %0" ::"r"(old));
    }
    raise(before | inexact);
    return s;
}

static u32 flush_in(u32 h, u32 fpcr) {
    return (fpcr & FPCR_FZ16) && (h & 0x7c00u) == 0u ? h & 0x8000u : h;
}

static u32 get_h(const u64 v[2], u32 i) { return (u32)(v[i >> 2] >> (16u * (i & 3u))) & 0xffffu; }
static void put_h(u64 v[2], u32 i, u32 h) { v[i >> 2] |= (u64)(h & 0xffffu) << (16u * (i & 3u)); }

/* ---- two operands ---- */

enum op2 {
    MUL, DIV, ADD, SUB, MAX, MIN, MAXNM, MINNM, NMUL, MULX, RECPS, RSQRTS, ABD, CMEQ, CMGE, CMGT, ACGE, ACGT, NONE
};

static u32 do_op2(enum op2 op, u32 a, u32 b, u32 fpcr) {
    u64 n = widen(flush_in(a, fpcr)), m = widen(flush_in(b, fpcr)), r;
    switch (op) {
    case MUL: r = f_mul(n, m); break;
    case DIV: { /* a quotient that is flushed to zero raises UFC alone */
        const u32 before = take_flags();
        r = f_div(n, m);
        const u32 flags = take_flags(), h = narrow(r, fpcr), after = take_flags();
        raise(before | after | ((after & (UFC | IXC)) == UFC ? 0u : flags));
        return h;
    }
    case ADD: r = f_add(n, m); break;
    case SUB: r = f_sub(n, m); break;
    case MAX: r = f_max(n, m); break;
    case MIN: r = f_min(n, m); break;
    case MAXNM: r = f_maxnm(n, m); break;
    case MINNM: r = f_minnm(n, m); break;
    /* The sign changes after the rounding, which can depend on it. */
    case NMUL: return narrow(f_mul(n, m), fpcr) ^ 0x8000u;
    case ABD: return narrow(f_sub(n, m), fpcr) & 0x7fffu;
    case MULX: r = f_mulx(n, m); break;
    case RECPS:
        r = finite(n) && finite(m) ? muladd(0x4000000000000000ULL, n ^ TOP, m) : f_recps(n, m);
        break;
    case RSQRTS:
        r = finite(n) && finite(m) ? muladd(0x4008000000000000ULL, n ^ TOP, m) : f_rsqrts(n, m);
        if (finite(n) && finite(m) && (r << 1) != 0u) r -= 1ULL << 52; /* halve */
        break;
    case CMEQ: return (u32)f_eq(n, m) & 0xffffu;
    case CMGE: return (u32)f_ge(n, m) & 0xffffu;
    case CMGT: return (u32)f_gt(n, m) & 0xffffu;
    case ACGE: return (u32)f_ge(n & ~TOP, m & ~TOP) & 0xffffu;
    case ACGT: return (u32)f_gt(n & ~TOP, m & ~TOP) & 0xffffu;
    default: return 0u;
    }
    return narrow(r, fpcr);
}

static u32 do_mla(u32 a, u32 n, u32 m, u32 fpcr) {
    return narrow(muladd(widen(flush_in(a, fpcr)), widen(flush_in(n, fpcr)), widen(flush_in(m, fpcr))), fpcr);
}

/* ---- one operand ---- */

enum op1 {
    ABS, NEG, SQRT, RINTN, RINTP, RINTM, RINTZ, RINTA, RINTX, RINTI, RECPE, RSQRTE, RECPX,
    CMGT0, CMGE0, CMEQ0, CMLE0, CMLT0, CVT, /* CVT + a CVT_ value */ NONE1 = 0xff
};

static u32 recip_estimate(u32 h, u32 fpcr) {
    const u32 sign = h & 0x8000u, a = h & 0x7fffu;
    if (a == 0x7c00u) return sign;
    if (a == 0u) {
        raise(DZC);
        return sign | 0x7c00u;
    }
    if (a < 0x100u) { /* below 2^-16: the result overflows */
        const u32 rm = (fpcr >> 22) & 3u;
        raise(OFC | IXC);
        return sign | (rm == 0u || (rm == 1u && !sign) || (rm == 2u && sign) ? 0x7c00u : 0x7bffu);
    }
    if ((fpcr & FPCR_FZ16) && a >= 0x7400u) { /* from 2^14: the result is subnormal */
        raise(UFC);
        return sign;
    }
    int e = (int)(a >> 10);
    u32 f = a & 0x3ffu;
    if (e == 0) {
        if (!(f & 0x200u)) {
            e = -1;
            f <<= 2;
        } else {
            f <<= 1;
        }
        f &= 0x3ffu;
    }
    const u32 t = (0x100u | (f >> 2)) * 2u + 1u;
    const u32 est = ((1u << 19) / t + 1u) / 2u;
    e = 29 - e;
    f = (est & 0xffu) << 2;
    if (e <= 0) {
        f = (0x400u | f) >> (1 - e);
        e = 0;
    }
    return sign | ((u32)e << 10) | f;
}

static u32 rsqrt_estimate(u32 h) {
    if ((h & 0x7fffu) == 0u) {
        raise(DZC);
        return h | 0x7c00u;
    }
    if (h & 0x8000u) {
        raise(IOC);
        return 0x7e00u;
    }
    if (h == 0x7c00u) return 0u;
    int e = (int)(h >> 10);
    u32 f = h & 0x3ffu;
    if (e == 0) {
        while (!(f & 0x200u)) {
            f <<= 1;
            --e;
        }
        f = (f << 1) & 0x3ffu;
    }
    u32 a = (e & 1) ? 0x80u | (f >> 3) : 0x100u | (f >> 2);
    a = a < 256u ? a * 2u + 1u : ((a >> 1 << 1) + 1u) * 2u;
    u32 b = 512u;
    while ((u64)a * (b + 1u) * (b + 1u) < (1u << 28)) ++b;
    return ((u32)((44 - e) / 2) << 10) | ((((b + 1u) / 2u) & 0xffu) << 2);
}

/* rounding: 0 nearest even, 1 up, 2 down, 3 toward zero, 4 nearest away. The result is limited to `bits`. */
static u64 to_int(u64 d, u32 rounding, u32 uns, u32 bits) {
    const u32 before = take_flags();
    u64 r;
#define CVT_CASE(k, s, u)                                                                                     \
    case k:                                                                                                  \
        if (uns) __asm__ volatile(FP "fmov d0, %1\n" u " %0, d0" : "=r"(r) : "r"(d));                         \
        else __asm__ volatile(FP "fmov d0, %1\n" s " %0, d0" : "=r"(r) : "r"(d));                             \
        break;
    switch (rounding) {
        CVT_CASE(0, "fcvtns", "fcvtnu")
        CVT_CASE(1, "fcvtps", "fcvtpu")
        CVT_CASE(2, "fcvtms", "fcvtmu")
        CVT_CASE(3, "fcvtzs", "fcvtzu")
    default:
        if (uns) __asm__ volatile(FP "fmov d0, %1\nfcvtau %0, d0" : "=r"(r) : "r"(d));
        else __asm__ volatile(FP "fmov d0, %1\nfcvtas %0, d0" : "=r"(r) : "r"(d));
    }
    u32 flags = take_flags();
    if (bits < 64u) {
        const u64 max = uns ? (1ULL << bits) - 1u : (1ULL << (bits - 1u)) - 1u;
        if (uns ? r > max : (int64_t)r > (int64_t)max) {
            r = max;
            flags = IOC;
        } else if (!uns && (int64_t)r < -(int64_t)max - 1) {
            r = ~max;
            flags = IOC;
        }
        r &= (1ULL << bits) - 1u;
    }
    raise(before | flags);
    return r;
}

/* The integer v, sign-extended to 64 bits unless uns, divided by 2^fbits. */
static u32 from_int(u64 v, u32 uns, u32 fbits, u32 fpcr) {
    const u32 neg = !uns && (int64_t)v < 0;
    u64 mag = neg ? 0u - v : v;
    int e = -(int)fbits;
    if (mag >> 53) { /* keep what a double holds, and whether something was cut off */
        mag = (mag >> 11) | ((mag & 0x7ffu) != 0u);
        e += 11;
    }
    u64 d = from_s64(mag);
    if (d != 0u) d += (u64)((int64_t)e * (1LL << 52));
    return narrow(neg ? d | TOP : d, fpcr);
}

static u32 do_op1(enum op1 op, u32 a, u32 fpcr) {
    if (op == ABS) return a & 0x7fffu;
    if (op == NEG) return a ^ 0x8000u;
    a = flush_in(a, fpcr);
    const u64 n = widen(a);
    if (op >= RECPE && op <= RECPX) {
        if (isnan64(n)) return narrow(f_add(n, n), fpcr);
        if (op == RECPE) return recip_estimate(a, fpcr);
        if (op == RSQRTE) return rsqrt_estimate(a);
        const u32 e = (a >> 10) & 31u;
        return (a & 0x8000u) | ((e == 0u ? 30u : ~e & 31u) << 10);
    }
    u64 r;
    switch (op) {
    case SQRT: r = f_sqrt(n); break;
    case RINTN: r = f_rintn(n); break;
    case RINTP: r = f_rintp(n); break;
    case RINTM: r = f_rintm(n); break;
    case RINTZ: r = f_rintz(n); break;
    case RINTA: r = f_rinta(n); break;
    case RINTX: r = f_rintx(n); break;
    case RINTI: r = f_rinti(n); break;
    case CMGT0: return (u32)f_gt(n, 0u) & 0xffffu;
    case CMGE0: return (u32)f_ge(n, 0u) & 0xffffu;
    case CMEQ0: return (u32)f_eq(n, 0u) & 0xffffu;
    case CMLE0: return (u32)f_ge(0u, n) & 0xffffu;
    case CMLT0: return (u32)f_gt(0u, n) & 0xffffu;
    default: return 0u;
    }
    return narrow(r, fpcr);
}

/* ---- decoding ---- */

static enum op2 decode_3same(u32 w) { /* FMLA and FMLS are not here */
    switch (((w >> 26) & 8u) | ((w >> 11) & 7u) | ((w >> 19) & 16u)) { /* a:U:opcode */
    case 0x00: return MAXNM;
    case 0x02: return ADD;
    case 0x03: return MULX;
    case 0x04: return CMEQ;
    case 0x06: return MAX;
    case 0x07: return RECPS;
    case 0x10: return MINNM;
    case 0x12: return SUB;
    case 0x16: return MIN;
    case 0x17: return RSQRTS;
    case 0x08: return MAXNM; /* pairwise */
    case 0x0a: return ADD;   /* pairwise */
    case 0x0b: return MUL;
    case 0x0c: return CMGE;
    case 0x0d: return ACGE;
    case 0x0e: return MAX; /* pairwise */
    case 0x0f: return DIV;
    case 0x18: return MINNM; /* pairwise */
    case 0x1a: return ABD;
    case 0x1c: return CMGT;
    case 0x1d: return ACGT;
    case 0x1e: return MIN; /* pairwise */
    default: return NONE;
    }
}

struct unary {
    u32 op, rounding, uns, from; /* op CVT: to an integer, or from one */
};

static int decode_2misc(u32 w, struct unary *u) {
    const u32 a = (w >> 23) & 1u, U = (w >> 29) & 1u, opc = (w >> 12) & 31u;
    u->op = NONE1;
    u->rounding = u->uns = u->from = 0u;
    switch (opc) {
    case 0x0c: if (a) u->op = U ? CMGE0 : CMGT0; break;
    case 0x0d: if (a) u->op = U ? CMLE0 : CMEQ0; break;
    case 0x0e: if (a && !U) u->op = CMLT0; break;
    case 0x0f: if (a) u->op = U ? NEG : ABS; break;
    case 0x18: if (!(a && U)) u->op = a ? RINTP : U ? RINTA : RINTN; break;
    case 0x19: u->op = a ? (U ? RINTI : RINTZ) : (U ? RINTX : RINTM); break;
    case 0x1a:
    case 0x1b:
        u->op = CVT;
        u->uns = U;
        u->rounding = opc == 0x1au ? a : 2u + a; /* N P, M Z */
        break;
    case 0x1c:
        if (a) break;
        u->op = CVT;
        u->uns = U;
        u->rounding = 4u;
        break;
    case 0x1d:
        if (a) {
            u->op = U ? RSQRTE : RECPE;
        } else {
            u->op = CVT;
            u->uns = U;
            u->from = 1u;
        }
        break;
    case 0x1f: if (a) u->op = U ? SQRT : RECPX; break;
    default: break;
    }
    return u->op != NONE1;
}

static u32 do_unary(const struct unary *u, u32 h, u32 fpcr) {
    if (u->op != CVT) return do_op1((enum op1)u->op, h, fpcr);
    if (u->from) return from_int(u->uns ? h : (u64)(int64_t)(int16_t)h, u->uns, 0u, fpcr);
    return (u32)to_int(widen(flush_in(h, fpcr)), u->rounding, u->uns, 16u);
}

static int condition(u32 cond, u32 nzcv) {
    const u32 n = nzcv >> 31, z = (nzcv >> 30) & 1u, c = (nzcv >> 29) & 1u, v = (nzcv >> 28) & 1u;
    u32 r;
    switch (cond >> 1) {
    case 0: r = z; break;
    case 1: r = c; break;
    case 2: r = n; break;
    case 3: r = v; break;
    case 4: r = c && !z; break;
    case 5: r = n == v; break;
    case 6: r = n == v && !z; break;
    default: return 1;
    }
    return (int)(r ^ (cond & 1u));
}

static u32 compare(u32 a, u32 b, u32 signalling, u32 fpcr) {
    const u64 n = widen(flush_in(a, fpcr)), m = widen(flush_in(b, fpcr));
    u64 r;
    if (signalling) __asm__ volatile(FP "fmov d0, %1\nfmov d1, %2\nfcmpe d0, d1\nmrs %0, nzcv" : "=r"(r) : "r"(n), "r"(m) : "cc");
    else __asm__ volatile(FP "fmov d0, %1\nfmov d1, %2\nfcmp d0, d1\nmrs %0, nzcv" : "=r"(r) : "r"(n), "r"(m) : "cc");
    return (u32)r & 0xf0000000u;
}

static u32 imm8_half(u32 i) {
    const u32 b = (i >> 6) & 1u;
    return ((i & 0x80u) << 8) | ((b ^ 1u) << 14) | (b * 0x3000u) | ((i & 0x3fu) << 6);
}

/* Scalar half precision, 0001_1110_11 and 0001_1111_11. */
static int scalar_fp16(u32 w, const struct pi3_simd_regs *r, u64 out[2], int *to_v) {
    static const uint8_t two_source[16] = {MUL, DIV, ADD, SUB, MAX, MIN, MAXNM, MINNM, NMUL,
                                           NONE, NONE, NONE, NONE, NONE, NONE, NONE};
    static const uint8_t one_source[16] = {NONE1, ABS, NEG, SQRT, NONE1, NONE1, NONE1, NONE1, RINTN, RINTP, RINTM, RINTZ,
                                           RINTA, NONE1, RINTX, RINTI};
    const u32 fpcr = r->fpcr, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
    const u32 n = (u32)r->v[rn][0] & 0xffffu, m = (u32)r->v[rm][0] & 0xffffu;

    if ((w & 0xffc00000u) == 0x1fc00000u) { /* FMADD FMSUB FNMADD FNMSUB */
        const u32 o1 = (w >> 21) & 1u, o0 = (w >> 15) & 1u, a = (u32)r->v[(w >> 10) & 31u][0] & 0xffffu;
        out[0] = do_mla(a ^ (o1 << 15), n ^ ((o1 ^ o0) << 15), m, fpcr);
        return 1;
    }
    if ((w & 0x7fc00000u) == 0x1ec00000u && (w & 0x0020fc00u) == 0x00200000u) { /* to and from X and W registers */
        const u32 sf = w >> 31, rmode = (w >> 19) & 3u, opc = (w >> 16) & 7u, uns = opc & 1u;
        const u64 x = rn == 31u ? 0u : r->x[rn];
        if (opc == 7u && rmode == 0u) { /* FMOV Hd, Rn */
            out[0] = x & 0xffffu;
            return 1;
        }
        if ((opc & 6u) == 2u && rmode == 0u) {
            out[0] = from_int(sf ? x : uns ? (u32)x : (u64)(int64_t)(int32_t)x, uns, 0u, fpcr);
            return 1;
        }
        if (opc == 6u && rmode == 0u) out[0] = n; /* FMOV Rd, Hn */
        else if (opc <= 1u) out[0] = to_int(widen(flush_in(n, fpcr)), rmode, uns, sf ? 64u : 32u);
        else if ((opc & 6u) == 4u && rmode == 0u) out[0] = to_int(widen(flush_in(n, fpcr)), 4u, uns, sf ? 64u : 32u);
        else return 0;
        *to_v = 0;
        return 1;
    }
    if ((w & 0x7fe00000u) == 0x1ec00000u) { /* fixed point */
        const u32 sf = w >> 31, op = (w >> 16) & 31u, uns = op & 1u, fbits = 64u - ((w >> 10) & 63u);
        const u64 x = rn == 31u ? 0u : r->x[rn];
        if (!sf && fbits > 32u) return 0;
        if ((op & 30u) == 2u) {
            out[0] = from_int(sf ? x : uns ? (u32)x : (u64)(int64_t)(int32_t)x, uns, fbits, fpcr);
            return 1;
        }
        if ((op & 30u) != 24u) return 0;
        u64 d = widen(flush_in(n, fpcr));
        if (finite(d) && (d << 1) != 0u) d += (u64)fbits << 52;
        out[0] = to_int(d, 3u, uns, sf ? 64u : 32u);
        *to_v = 0;
        return 1;
    }
    if ((w & 0xffe00000u) != 0x1ee00000u) return 0;
    if ((w & 0xc00u) == 0x800u) {
        const enum op2 op = (enum op2)two_source[(w >> 12) & 15u];
        if (op == NONE) return 0;
        out[0] = do_op2(op, n, m, fpcr);
        return 1;
    }
    if ((w & 0xc00u) == 0xc00u) { /* FCSEL */
        out[0] = condition((w >> 12) & 15u, *r->nzcv) ? n : m;
        return 1;
    }
    if ((w & 0xc00u) == 0x400u) { /* FCCMP FCCMPE */
        *r->nzcv = (*r->nzcv & 0x0fffffffu) |
                   (condition((w >> 12) & 15u, *r->nzcv) ? compare(n, m, (w >> 4) & 1u, fpcr) : (w & 15u) << 28);
        *to_v = -1;
        return 1;
    }
    if ((w & 0x1fe0u) == 0x1000u) {
        out[0] = imm8_half((w >> 13) & 0xffu);
        return 1;
    }
    if ((w & 0xfc07u) == 0x2000u) { /* FCMP FCMPE, with a register or zero */
        *r->nzcv = (*r->nzcv & 0x0fffffffu) | compare(n, (w & 8u) ? 0u : m, (w >> 4) & 1u, fpcr);
        *to_v = -1;
        return 1;
    }
    if ((w & 0x7c00u) == 0x4000u) {
        const u32 opc = (w >> 15) & 63u;
        if (opc == 0u) {
            out[0] = n;
            return 1;
        }
        if (opc > 15u || one_source[opc] == NONE1) return 0;
        out[0] = do_op1((enum op1)one_source[opc], n, fpcr);
        return 1;
    }
    return 0;
}

/* Vector half precision, and its scalar forms in the SIMD encoding (s). */
static int vector_fp16(u32 w, const struct pi3_simd_regs *r, u64 out[2]) {
    const u32 s = (w >> 28) & 1u, q = (w >> 30) & 1u, U = (w >> 29) & 1u, a23 = (w >> 23) & 1u, fpcr = r->fpcr;
    const u32 lanes = s ? 1u : 4u << q;
    const u64 *n = r->v[(w >> 5) & 31u], *m = r->v[(w >> 16) & 31u], *d = r->v[w & 31u];
    if (s && !q) return 0;

    if ((w & 0x8f60c400u) == 0x0e400400u) { /* three registers */
        const u32 opc = (w >> 11) & 7u;
        if (opc == 1u) { /* FMLA FMLS */
            if (U || s) return 0;
            for (u32 i = 0; i < lanes; ++i)
                put_h(out, i, do_mla(get_h(d, i), get_h(n, i) ^ (a23 << 15), get_h(m, i), fpcr));
            return 1;
        }
        const enum op2 op = decode_3same(w);
        const int pairwise = U && (opc == 0u || opc == 6u || (opc == 2u && !a23));
        if (op == NONE) return 0;
        if (s && !(op == MULX || op == RECPS || op == RSQRTS || op == ABD || (op >= CMEQ && op <= ACGT))) return 0;
        for (u32 i = 0; i < lanes; ++i) {
            u32 x = get_h(n, i), y = get_h(m, i);
            if (pairwise) {
                const u64 *from = i < lanes / 2u ? n : m;
                const u32 k = (2u * i) & (lanes - 1u);
                x = get_h(from, k);
                y = get_h(from, k + 1u);
            }
            put_h(out, i, do_op2(op, x, y, fpcr));
        }
        return 1;
    }
    if ((w & 0x8f7e0c00u) == 0x0e780800u) { /* one register */
        struct unary u;
        if (!decode_2misc(w, &u)) return 0;
        if (s ? u.op == ABS || u.op == NEG || u.op == SQRT || (u.op >= RINTN && u.op <= RINTI) : u.op == RECPX) return 0;
        for (u32 i = 0; i < lanes; ++i) put_h(out, i, do_unary(&u, get_h(n, i), fpcr));
        return 1;
    }
    if ((w & 0x8f7e0c00u) == 0x0e300800u) { /* across lanes, or a pair in the scalar form */
        const u32 opc = (w >> 12) & 31u;
        enum op2 op = opc == 0x0cu ? (a23 ? MINNM : MAXNM) : opc == 0x0fu ? (a23 ? MIN : MAX) : NONE;
        if (s && opc == 0x0du && !a23) op = ADD;
        if (op == NONE || U) return 0;
        u32 t[8], k = s ? 2u : lanes;
        for (u32 i = 0; i < k; ++i) t[i] = get_h(n, i);
        for (; k > 1u; k /= 2u)
            for (u32 i = 0; i < k / 2u; ++i) t[i] = do_op2(op, t[2u * i], t[2u * i + 1u], fpcr);
        out[0] = t[0];
        return 1;
    }
    if ((w & 0x8fc00400u) == 0x0f000000u) { /* by element */
        const u32 opc = (w >> 12) & 15u;
        const u32 index = ((w >> 9) & 4u) | ((w >> 20) & 2u) | ((w >> 20) & 1u);
        const u32 e = get_h(r->v[(w >> 16) & 15u], index);
        if (opc != 9u && (U || (opc != 1u && opc != 5u))) return 0;
        for (u32 i = 0; i < lanes; ++i)
            put_h(out, i, opc == 9u ? do_op2(U ? MULX : MUL, get_h(n, i), e, fpcr)
                                    : do_mla(get_h(d, i), get_h(n, i) ^ ((opc >> 2) << 15), e, fpcr));
        return 1;
    }
    if (!s && (w & 0xbff8fc00u) == 0x0f00fc00u) { /* FMOV Vd.H, #imm */
        const u32 h = imm8_half(((w >> 11) & 0xe0u) | ((w >> 5) & 31u));
        for (u32 i = 0; i < lanes; ++i) put_h(out, i, h);
        return 1;
    }
    if ((w & 0x8ff00400u) == 0x0f100400u) { /* fixed point */
        const u32 opc = (w >> 11) & 31u, fbits = 32u - ((w >> 16) & 31u);
        if (opc != 0x1cu && opc != 0x1fu) return 0;
        for (u32 i = 0; i < lanes; ++i) {
            const u32 h = get_h(n, i);
            if (opc == 0x1cu) {
                put_h(out, i, from_int(U ? h : (u64)(int64_t)(int16_t)h, U, fbits, fpcr));
            } else {
                u64 v = widen(flush_in(h, fpcr));
                if (finite(v) && (v << 1) != 0u) v += (u64)fbits << 52;
                put_h(out, i, (u32)to_int(v, 3u, U, 16u));
            }
        }
        return 1;
    }
    return 0;
}

/* ---- integers ---- */

static u32 get_s(const u64 v[2], u32 i) { return (u32)(v[i >> 1] >> (32u * (i & 1u))); }

static int dot_product(u32 w, const struct pi3_simd_regs *r, u64 out[2]) {
    const int vec = (w & 0x9fe0fc00u) == 0x0e809400u, elem = (w & 0x9fc0f400u) == 0x0f80e000u;
    if (!vec && !elem) return 0;
    const u32 uns = (w >> 29) & 1u, lanes = 2u << ((w >> 30) & 1u);
    const u32 index = ((w >> 10) & 2u) | ((w >> 21) & 1u);
    const u64 *n = r->v[(w >> 5) & 31u], *m = r->v[(w >> 16) & 31u], *d = r->v[w & 31u];
    for (u32 i = 0; i < lanes; ++i) {
        const u32 a = get_s(n, i), b = get_s(m, elem ? index : i);
        u32 sum = get_s(d, i);
        for (u32 k = 0; k < 32u; k += 8u)
            sum += uns ? ((a >> k) & 255u) * ((b >> k) & 255u) : (u32)((int8_t)(a >> k) * (int8_t)(b >> k));
        out[i >> 1] |= (u64)sum << (32u * (i & 1u));
    }
    return 1;
}

static int rounding_multiply(u32 w, const struct pi3_simd_regs *r, u64 out[2], u32 *flags) {
    const u32 s = (w >> 28) & 1u, q = (w >> 30) & 1u, size = (w >> 22) & 3u, wide = size == 2u;
    const int vec = (w & 0xaf20f400u) == 0x2e008400u, elem = (w & 0xaf00d400u) == 0x2f00d000u;
    if ((!vec && !elem) || (s && !q) || size == 0u || size == 3u) return 0;
    const u32 sub = (w >> (vec ? 11 : 13)) & 1u, bits = wide ? 32u : 16u;
    const u32 lanes = s ? 1u : (wide ? 2u : 4u) << q;
    const u64 *n = r->v[(w >> 5) & 31u], *d = r->v[w & 31u];
    const u64 *m = r->v[(w >> 16) & (elem && !wide ? 15u : 31u)];
    const u32 h = (w >> 11) & 1u, l = (w >> 21) & 1u, index = wide ? h << 1 | l : h << 2 | l << 1 | ((w >> 20) & 1u);
    const int64_t max = (1LL << (bits - 1u)) - 1;
    for (u32 i = 0; i < lanes; ++i) {
        const u32 j = elem ? index : i;
        const int64_t a = wide ? (int32_t)get_s(n, i) : (int16_t)get_h(n, i);
        const int64_t b = wide ? (int32_t)get_s(m, j) : (int16_t)get_h(m, j);
        const int64_t c = wide ? (int32_t)get_s(d, i) : (int16_t)get_h(d, i);
        /* (c * 2^bits +- 2ab + 2^(bits-1)) >> bits, one bit lower so that it fits in 64 */
        const int64_t p = a * b;
        int64_t v = c * (1LL << (bits - 1u)) + (sub ? -p : p) + (1LL << (bits - 2u));
        v >>= bits - 1u;
        if (v > max || v < -max - 1) {
            v = v > max ? max : -max - 1;
            *flags |= QC;
        }
        if (wide) out[i >> 1] |= (u64)(u32)v << (32u * (i & 1u));
        else put_h(out, i, (u32)v);
    }
    return 1;
}

int pi3_simd_exec(uint32_t w, const struct pi3_simd_regs *r) {
    u64 out[2] = {0u, 0u};
    u32 flags = 0u;
    int to_v = 1, done;
    if ((w & 0x0e000000u) != 0x0e000000u) return 0;
    if (!(w >> 31) && (dot_product(w, r, out) || rounding_multiply(w, r, out, &flags))) {
        done = 1;
    } else {
        /* Every other one works on halves: leave the FPU alone for the words that cannot be one. */
        const u32 scalar = (w & 0x7e000000u) == 0x1e000000u;
        if (scalar ? (w & 0x00c00000u) != 0x00c00000u : (w >> 31) != 0u) return 0;
        struct fp_save save;
        fp_begin(&save, r->fpcr);
        done = scalar ? scalar_fp16(w, r, out, &to_v) : vector_fp16(w, r, out);
        flags = fp_end(&save);
    }
    if (!done) return 0;
    *r->fpsr |= flags;
    if (to_v > 0) {
        r->v[w & 31u][0] = out[0];
        r->v[w & 31u][1] = out[1];
    } else if (to_v == 0 && (w & 31u) != 31u) {
        r->x[w & 31u] = out[0];
    }
    return 1;
}
