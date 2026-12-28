/* SPDX-License-Identifier: MIT */
#pragma once
#include "bcm2837_hw.h"
#include "pi3_layout.h"
#ifndef PI3_CPUS
#define PI3_CPUS 1
#endif
#if PI3_CPUS != 1 && PI3_CPUS != 2 && PI3_CPUS != 4
#error Invalid Pi 3 CPU count
#endif

/* EL1 retries the same PC after a failed instruction lookup. Retain one
 * locked snapshot per CPU, freezing it on the first inconsistent mirror. */
typedef struct {
    uint64_t translation, access_flag, no_leaf, mismatches;
    uint64_t pc, par, guest_root, shadow_root, guest_pte, shadow_pte[4];
} RefetchStats;

/* Kept in memory rather than printed: several CPUs share the console. smp_check.py reads this through QEMU's monitor
 * and knows the layout. Each CPU writes only its own row; the rest is under translation_lock. */
typedef struct {
    struct {
        uint64_t timers, sgi_from[4], user_irqs, faults, lock_wait_ticks;
    } cpu[4];
    uint64_t shadow_bytes, roots_built, evictions, root_loads;
    RefetchStats refetch[4]; /* append only: preserve the original 36-word prefix */
} Pi3Stats;
_Static_assert(sizeof(Pi3Stats) == (36 + 4 * 13) * 8, "smp_check.py layout");
extern Pi3Stats pi3_stats;

extern void uart_puts_raw(const char *);
extern void uart_hex_raw(uint64_t);

static inline unsigned cpu_index(void) {
#if PI3_CPUS > 1
    uint64_t id;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(id));
    return id & 3u;
#else
    return 0;
#endif
}

/* EL2 exception handlers mask IRQs. Never nest these locks, wait on another
 * processor or return to the guest while holding one. No pre-MMU users. */
static inline void smp_lock(unsigned *lock) {
    if (PI3_CPUS == 1 || !__atomic_exchange_n(lock, 1, __ATOMIC_ACQUIRE)) return;
    uint64_t start = bcm_ticks(), limit = bcm_ticks_in_ms(2000);
    for (unsigned n = 1; __atomic_load_n(lock, __ATOMIC_RELAXED) || __atomic_exchange_n(lock, 1, __ATOMIC_ACQUIRE); ++n) {
        /* Reading the clock is slow, in QEMU very slow for every CPU: it takes the emulator's global lock. */
        if (!(n & 1023u) && bcm_ticks() - start >= limit) {
            ++pi3_stats.cpu[cpu_index()].faults;
            uart_puts_raw("[PI3-SMP] lock timeout "); uart_hex_raw((uintptr_t)lock);
            for (;;) __asm__ volatile("wfe");
        }
        __asm__ volatile("yield");
    }
    pi3_stats.cpu[cpu_index()].lock_wait_ticks += bcm_ticks() - start;
}
static inline void smp_unlock(unsigned *lock) {
    if (PI3_CPUS > 1) __atomic_store_n(lock, 0, __ATOMIC_RELEASE);
}
