// SPDX-License-Identifier: MIT
.section .text.boot,"ax"
.global _start
_start:
    msr daifset,#15
    mrs x0,mpidr_el1
    tst x0,#0xff
    b.ne 2f
    mrs x0,CurrentEL
    cmp x0,#8
    b.ne 2f
    mrs x0,sctlr_el2
    tbnz x0,#0,2f
    tbnz x0,#2,2f
    mov x0,#0x7f000
    mov sp,x0
    ldr x0,=__bss_start
    ldr x1,=__bss_end
1:
    cmp x0,x1
    b.hs 3f
    stp xzr,xzr,[x0],#16
    b 1b
3:
    bl vc4_main
2:
    wfe
    b 2b
