// SPDX-License-Identifier: MIT
//
// ARMv8.1 atomics (CAS, SWP, LDADD..LDUMIN, 1 to 8 bytes) of programs, in the EL0 synchronous vector of the Pi 3.
//
// The Cortex-A53 has none of them, and the shared cache's malloc, free, CFRetain, swift_retain and their opposites
// each use one, so programs trap here all the time. Through XNU a trap saves and loads all registers twice, reads the
// clock several times and runs a few of the kernel's own atomics, which trap as well. Here it is two address
// translations and the LDAXR/STLXR loop.
//
// flagm_fast.S comes here for an undefined instruction, with
//   x0       where to go on if this is not one of them, or not a simple case (br x0)
//   sp       x0..x7 of the program at [sp, #0..56]; x8..x30 and SP_EL0 are still the program's
//   all exceptions masked
// Clobbers x1..x7. The slow path (malum_el1_shim.c, section 5) does what is left to it: CASP, unaligned addresses,
// and pages that are not mapped, not writable or not marked used yet, which have to fault first.
.text
.balign 4

.equ FRAME, 64

// \va = phystokv(\pa), as in flagm_fast.S; to .Lno if the direct map does not cover it. Clobbers x1, x6, x7.
.macro PHYSTOKV va, pa
    adrp    x1, flagm_ptov_table
    add     x1, x1, #:lo12:flagm_ptov_table
.irp i, 0, 1, 2, 3, 4, 5, 6, 7
    ldp     x6, x7, [x1], #16
    subs    \va, \pa, x6
    ldr     x6, [x1], #8
    cbz     x6, 881f
    ccmp    \va, x6, #2, hs
    b.lo    882f
.endr
881:
    adrp    x1, flagm_gphys_base
    ldr     x6, [x1, #:lo12:flagm_gphys_base]
    adrp    x1, flagm_real_phys_size
    ldr     x7, [x1, #:lo12:flagm_real_phys_size]
    subs    \va, \pa, x6
    ccmp    \va, x7, #2, hs
    b.hs    .Lno
    adrp    x1, flagm_gvirt_base
    ldr     x7, [x1, #:lo12:flagm_gvirt_base]
    cbz     x7, .Lno
882:
    add     \va, \va, x7
.endm

// \out = X[\n], \n = 0..31 in a W register; 31 is what \x31 says. Clobbers x7.
.macro READ_X out, n, x31:vararg
    adr     x7, 883f
    add     x7, x7, \n, uxtw #3
    br      x7
883:
.irp r, 0, 1, 2, 3, 4, 5, 6, 7
    ldr     \out, [sp, #(8 * \r)]
    b       884f
.endr
.irp r, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30
    mov     \out, x\r
    b       884f
.endr
    \x31
884:
.endm

.global pi3_lse_fast
pi3_lse_fast:
    mrs     x1, spsr_el1
    tbnz    x1, #21, .Lno                   // single-stepping
    tst     x1, #0x1f
    b.ne    .Lno                            // not AArch64 EL0t
    mrs     x2, elr_el1
    tst     x2, #3
    b.ne    .Lno
    at      s1e1r, x2                       // EL1: the code may be execute-only
    isb
    mrs     x3, par_el1
    tbnz    x3, #0, .Lno
    and     x3, x3, #0x0000fffffffff000
    bfxil   x3, x2, #0, #12
    PHYSTOKV x4, x3
    ldr     w2, [x4]                        // the instruction, from here on

    mov     w5, #0x7c00
    movk    w5, #0x3fa0, lsl #16
    and     w5, w2, w5
    mov     w6, #0x7c00
    movk    w6, #0x08a0, lsl #16
    cmp     w5, w6
    b.eq    1f                              // CAS
    mov     w5, #0xfc00
    movk    w5, #0x3f20, lsl #16
    and     w5, w2, w5
    mov     w6, #0x8000
    movk    w6, #0x3820, lsl #16
    cmp     w5, w6
    b.eq    1f                              // SWP
    mov     w5, #0x8c00
    movk    w5, #0x3f20, lsl #16
    and     w5, w2, w5
    mov     w6, #0x38200000
    cmp     w5, w6
    b.ne    .Lno                            // LDADD, LDCLR, LDEOR, LDSET, LDSMAX, LDSMIN, LDUMAX, LDUMIN
1:
#ifdef PI3_LIB_ATOMICS
    // Now and then the slow way, where lib_atomics.c may put a branch in this one's place: a busy one is soon there.
    mrs     x5, cntvct_el0
    tst     x5, #31
    b.eq    .Lno
#endif
    ubfx    w5, w2, #5, #5
    READ_X  x3, w5, mrs x3, sp_el0
    lsr     w5, w2, #30
    mov     w6, #1
    lsl     w6, w6, w5
    sub     w6, w6, #1
    tst     x3, x6
    b.ne    .Lno                            // not naturally aligned
    at      s1e0w, x3
    isb
    mrs     x4, par_el1
    tbnz    x4, #0, .Lno
    and     x4, x4, #0x0000fffffffff000
    bfxil   x4, x3, #0, #12
    PHYSTOKV x3, x4                         // x3 = the word, in the direct map

    ubfx    w5, w2, #16, #5
    READ_X  x4, w5, mov x4, xzr             // x4 = Xs
    tbz     w2, #29, .Lcas

    // x5 = operation * 4 + size; SWP is operation 8. (Bits 14:12 of SWP are 0, bit 15 is set.)
    ubfx    w5, w2, #12, #4
    lsl     w5, w5, #2
    add     w5, w5, w2, lsr #30
    adr     x7, .Lrmw
    add     x7, x7, x5, lsl #5
    br      x7

// Eight instructions each. x3 = address, x4 = operand; the old value, zero-extended, to x6. Clobbers x1, x7.
.macro SIMPLE op
    .balign 32
1:  ldaxrb  w6, [x3]
    \op     w1, w6, w4
    stlxrb  w7, w1, [x3]
    cbnz    w7, 1b
    b       .Lloaded
    .balign 32
1:  ldaxrh  w6, [x3]
    \op     w1, w6, w4
    stlxrh  w7, w1, [x3]
    cbnz    w7, 1b
    b       .Lloaded
    .balign 32
1:  ldaxr   w6, [x3]
    \op     w1, w6, w4
    stlxr   w7, w1, [x3]
    cbnz    w7, 1b
    b       .Lloaded
    .balign 32
1:  ldaxr   x6, [x3]
    \op     x1, x6, x4
    stlxr   w7, x1, [x3]
    cbnz    w7, 1b
    b       .Lloaded
.endm
.macro MINMAX keep, signed
    .balign 32
1:  ldaxrb  w6, [x3]
.if \signed
    sxtb    w1, w6
    cmp     w1, w4, sxtb
.else
    cmp     w6, w4, uxtb
.endif
    csel    w1, w6, w4, \keep
    stlxrb  w7, w1, [x3]
    cbnz    w7, 1b
    b       .Lloaded
    .balign 32
1:  ldaxrh  w6, [x3]
.if \signed
    sxth    w1, w6
    cmp     w1, w4, sxth
.else
    cmp     w6, w4, uxth
.endif
    csel    w1, w6, w4, \keep
    stlxrh  w7, w1, [x3]
    cbnz    w7, 1b
    b       .Lloaded
    .balign 32
1:  ldaxr   w6, [x3]
    cmp     w6, w4
    csel    w1, w6, w4, \keep
    stlxr   w7, w1, [x3]
    cbnz    w7, 1b
    b       .Lloaded
    .balign 32
1:  ldaxr   x6, [x3]
    cmp     x6, x4
    csel    x1, x6, x4, \keep
    stlxr   w7, x1, [x3]
    cbnz    w7, 1b
    b       .Lloaded
.endm

    .balign 32
.Lrmw:
    SIMPLE  add
    SIMPLE  bic
    SIMPLE  eor
    SIMPLE  orr
    MINMAX  gt, 1
    MINMAX  lt, 1
    MINMAX  hi, 0
    MINMAX  lo, 0
    .balign 32                              // SWP
1:  ldaxrb  w6, [x3]
    stlxrb  w7, w4, [x3]
    cbnz    w7, 1b
    b       .Lloaded
    .balign 32
1:  ldaxrh  w6, [x3]
    stlxrh  w7, w4, [x3]
    cbnz    w7, 1b
    b       .Lloaded
    .balign 32
1:  ldaxr   w6, [x3]
    stlxr   w7, w4, [x3]
    cbnz    w7, 1b
    b       .Lloaded
    .balign 32
1:  ldaxr   x6, [x3]
    stlxr   w7, x4, [x3]
    cbnz    w7, 1b
.Lloaded:
    and     w5, w2, #31                     // the old value goes to Xt
    b       .Lwrite

.Lcas:                                      // compare with Xs, store Xt, the old value goes to Xs
    and     w5, w2, #31
    READ_X  x5, w5, mov x5, xzr
    adr     x7, .Lcas_table
    lsr     w6, w2, #30
    add     x7, x7, x6, lsl #5
    br      x7
    .balign 32
.Lcas_table:
1:  ldaxrb  w6, [x3]
    cmp     w6, w4, uxtb
    b.ne    .Lcas_differs
    stlxrb  w7, w5, [x3]
    cbnz    w7, 1b
    b       .Lcas_done
    .balign 32
1:  ldaxrh  w6, [x3]
    cmp     w6, w4, uxth
    b.ne    .Lcas_differs
    stlxrh  w7, w5, [x3]
    cbnz    w7, 1b
    b       .Lcas_done
    .balign 32
1:  ldaxr   w6, [x3]
    cmp     w6, w4
    b.ne    .Lcas_differs
    stlxr   w7, w5, [x3]
    cbnz    w7, 1b
    b       .Lcas_done
    .balign 32
1:  ldaxr   x6, [x3]
    cmp     x6, x4
    b.ne    .Lcas_differs
    stlxr   w7, x5, [x3]
    cbnz    w7, 1b
    b       .Lcas_done
.Lcas_differs:
    clrex
.Lcas_done:
    ubfx    w5, w2, #16, #5

.Lwrite:                                    // X[w5] = x6; 31 is XZR
    dmb     ish
    mrs     x2, elr_el1
    add     x2, x2, #4
    msr     elr_el1, x2
    adr     x7, 1f
    add     x7, x7, x5, lsl #3
    br      x7
1:
.irp r, 0, 1, 2, 3, 4, 5, 6, 7
    str     x6, [sp, #(8 * \r)]
    b       .Lreturn
.endr
.irp r, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30
    mov     x\r, x6
    b       .Lreturn
.endr
.Lreturn:
    ldp     x2, x3, [sp, #16]
    ldp     x4, x5, [sp, #32]
    ldp     x6, x7, [sp, #48]
    ldp     x0, x1, [sp], #FRAME
    eret
    dsb     nsh
    isb

.Lno:
    br      x0
