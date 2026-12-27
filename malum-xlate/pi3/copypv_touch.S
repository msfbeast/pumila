/* SPDX-License-Identifier: MIT */
/* The disk that sd_disk.c shows macOS is outside RAM. XNU copies from such an address through a window, with
 * preemption off, and a fault on the other side of the copy is then a panic ("Kernel data abort"). Real RAM
 * disks are in RAM, copied with preemption on, where the fault just maps the page. So touch the kernel side
 * of the next piece here, before the copy routine turns preemption off.
 *
 * In: x19 options, x20 bytes left, x21 destination, x22 source. x8 to x15 are free. */
    .text
    .globl malum_copypv_touch
malum_copypv_touch:
    tbz     w19, #6, 9f             /* not a kernel address */
    mov     x9, #0x4000             /* the most one piece copies */
    cmp     x20, x9
    csel    x9, x20, x9, lo
    sub     x9, x9, #1
    tbnz    w19, #0, 3f             /* the destination is physical */
    add     x10, x21, x9
1:  ldxrb   w11, [x21]              /* write each end without changing it */
    stxrb   w12, w11, [x21]
    cbnz    w12, 1b
2:  ldxrb   w11, [x10]
    stxrb   w12, w11, [x10]
    cbnz    w12, 2b
    b       9f
3:  tbnz    w19, #1, 9f             /* so is the source */
    ldrb    wzr, [x22]
    ldrb    wzr, [x22, x9]
9:  mrs     x8, tpidr_el1           /* the instruction this replaced */
    b       xnu_copypv_resume
