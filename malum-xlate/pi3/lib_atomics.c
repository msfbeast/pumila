/* SPDX-License-Identifier: MIT */
#include "lib_atomics.h"

/* Like the other rewrites in malum_el1_shim.c this changes the page in memory through the kernel's own mapping. The page
 * stays clean: if macOS drops it and reads it again, the original instruction, or an empty hole, traps and is replaced
 * again. All processes share these pages, at one address. */

static int writable(uint64_t kva) {
#ifdef LIB_ATOMICS_TEST
    (void)kva;
    return 1;
#else
    uint64_t par;
    __asm__ volatile("at s1e1w, %1\nisb\nmrs %0, par_el1" : "=r"(par) : "r"(kva) : "memory");
    return !(par & 1u);
#endif
}

static void publish(uint64_t from, uint64_t to) {
#ifdef LIB_ATOMICS_TEST
    (void)from;
    (void)to;
#else
    for (uint64_t a = from & ~63ULL; a < to; a += 64u) __asm__ volatile("dc cvau, %0" ::"r"(a) : "memory");
    __asm__ volatile("dsb ish\nic ialluis\ndsb ish\nisb" ::: "memory");
#endif
}

/* The cache moves by whole pages, so an address keeps its last 14 bits. */
static int learn(LibAtomics *t, uint64_t pc, uint64_t kva) {
    if ((kva & 0xfffu) < 16u || (kva & 0xfffu) > 0xff0u) return 0;
    for (uint32_t i = 0; i < t->anchors; ++i) {
        const uint64_t there = t->base + t->anchor[i].site;
        uint32_t same = 0;
        if (((pc ^ there) & 0x3fffu) || pc < there) continue;
        while (same < 8u && ((const volatile uint32_t *)kva)[(int)same - 4] == t->anchor[i].words[same]) ++same;
        if (same < 8u) continue;
        __atomic_store_n(&t->slide, pc - there, __ATOMIC_RELEASE);
        return 1;
    }
    return 0;
}

int pi3_lib_atomics(LibAtomics *t, uint64_t pc, uint64_t kva, uint32_t w) {
    if (t->magic != LIB_ATOMICS_MAGIC) return 0;
    if (__atomic_load_n(&t->slide, __ATOMIC_ACQUIRE) == 1u && !learn(t, pc, kva)) return 0;
    const uint64_t at = pc - t->slide - t->base;
    if (at >> 28 || !writable(kva)) return 0; /* not in this part of the cache */

    if (w == 0u) { /* a detour that is not there yet: put in all of its page */
        const uint32_t *const code = (const uint32_t *)((const uint8_t *)t + t->code);
        const uint64_t page = kva & ~0x3fffULL, first = at - (kva & 0x3fffu);
        if (at - t->hole >= t->hole_bytes) return 0;
        for (uint32_t i = 0; i < 0x4000u; i += 4u) {
            const uint64_t o = first + i - t->hole;
            if (o < t->hole_bytes) *(volatile uint32_t *)(page + i) = code[o / 4u];
        }
        publish(page, page + 0x4000u);
        return 1;
    }

    uint32_t i = (((uint32_t)at >> 2) * 0x9e3779b1u) >> 19 & (t->slots - 1u);
    while (t->slot[i].site != (uint32_t)at) {
        if (t->slot[i].site == 0xffffffffu) return 0;
        i = (i + 1u) & (t->slots - 1u);
    }
    /* Only over the instruction that trapped: another CPU may have been here first. */
    uint32_t old, failed = 1;
    const uint32_t branch = 0x14000000u | ((t->slot[i].detour - t->slot[i].site) >> 2 & 0x3ffffffu);
    while (failed) {
        __asm__ volatile("ldaxr %w0, [%1]" : "=&r"(old) : "r"(kva) : "memory");
        if (old != w) {
            __asm__ volatile("clrex" ::: "memory");
            return 1;
        }
        __asm__ volatile("stlxr %w0, %w1, [%2]" : "=&r"(failed) : "r"(branch), "r"(kva) : "memory");
    }
    publish(kva, kva + 4u);
    return 1;
}
