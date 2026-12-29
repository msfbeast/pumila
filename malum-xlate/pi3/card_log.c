/* SPDX-License-Identifier: MIT */
#include "card_log.h"
#include "bcm2837_hw.h"
#include "card_file.h"
#include "pi3_layout.h"
#include "profile.h"
#include "sd_disk.h"
#include "smp.h"

#ifdef PI3_PROFILE
/* The kernel's struct msgbuf: magic, size, where it writes next, where dmesg reads, and the text's address */
#ifndef PI3_MSGBUF
#define PI3_MSGBUF 0xfffffe000ab86ff8ULL /* 27.2.1 (26B131); profile.py looks it up */
#endif
#define MSGBUF_MAGIC 0x063061u

/* The kernel's counters, 27.2.1 (26B131): where its sysctls vm.page_free_count, vm.page_pageable_internal_count,
 * vm.compressor_segment_pages_compressed and so on point, and what vm.swapusage is worked out from. Pages are 16 KiB. */
#define VM_INTERNAL   0xfffffe000ac2a0c4ULL /* programs' own pages */
#define VM_EXTERNAL   0xfffffe000ac2a0c8ULL /* pages of files */
#define VM_FREE       0xfffffe000ac2a6b0ULL
#define VM_WIRED      0xfffffe000ac2a6c0ULL
#define VM_SQUEEZED   0xfffffe000ac2a2fcULL /* pages the compressor holds now, */
#define VM_COMPRESSOR 0xfffffe000ac03af0ULL /* and the bytes they were made into */
#define VM_SWAP_ALL   0xfffffe000ac2a3e0ULL /* segments of the swap files */
#define VM_SWAP_USED  0xfffffe000ac2a3e8ULL
#define VM_SWAP_UNIT  0xfffffe000abbdf48ULL /* bytes in a segment */

#define RING  65536u /* characters waiting for the card */
#define CHUNK 16u    /* blocks written at once */

static CardFile file;
static char ring[RING] __attribute__((aligned(64)));
static uint32_t head, tail; /* characters put in and written, counted from the start */
static uint32_t chunk[CHUNK * 128u] __attribute__((aligned(64)));
static uint32_t block, in_block; /* where the next character goes in the file */
static uint32_t lost, busy, line_open;
static uint32_t seen, panic_first, panic_wait;
static uint64_t next_look, next_write, next_status;

int card_log_on(void) { return file.blocks != 0u; }

static void raw(char c) {
    if (__atomic_load_n(&head, __ATOMIC_RELAXED) - __atomic_load_n(&tail, __ATOMIC_ACQUIRE) >= RING - 64u) {
        __atomic_fetch_add(&lost, 1u, __ATOMIC_RELAXED);
        return;
    }
    ring[__atomic_fetch_add(&head, 1u, __ATOMIC_ACQ_REL) % RING] = c;
}

static void number(uint64_t v, unsigned width) {
    char t[20];
    unsigned n = 0;
    do t[n++] = (char)('0' + v % 10u);
    while (v /= 10u);
    while (width > n) {
        raw(' ');
        --width;
    }
    while (n) raw(t[--n]);
}

/* Every line starts with the time since power-on, and with who wrote it. */
static void put(char c, char who) {
    if (c == '\r' || !c) return;
    if (!line_open) {
        const uint64_t tenths = bcm_ticks() / (bcm_ticks_in_ms(1000) / 10u);
        line_open = 1;
        number(tenths / 10u, 5);
        raw('.');
        raw((char)('0' + tenths % 10u));
        raw(' ');
        raw(who);
        raw(' ');
    }
    raw(c == '\n' || c == '\t' || ((uint8_t)c >= 32u && (uint8_t)c < 127u) ? c : '?');
    if (c == '\n') line_open = 0;
}

static void text(const char *s) {
    while (*s) put(*s++, '=');
}

void card_log_putc(char c) {
    if (file.blocks) put(c, '#');
}

void card_log_init(void) {
    card_file_find(&file, "LOG     TXT", CARD_LOG_MAGIC);
    uart_puts_raw(file.blocks ? "[PI3-LOG] on\n" : "[PI3-LOG] off: no usable LOG.TXT\n");
    if (!file.blocks) return;
    block = 1; /* the first one keeps the file's name for itself, so it can be found again */
    panic_first = *(volatile uint32_t *)PI3_PANIC_PA;
}

/* With the card's lock. The last block is written again when more comes. */
static void write_out(void) {
    char *const to = (char *)chunk;
    while (tail != __atomic_load_n(&head, __ATOMIC_ACQUIRE)) {
        const uint32_t end = __atomic_load_n(&head, __ATOMIC_ACQUIRE);
        uint32_t n = in_block; /* what is in chunk[] already */
        uint32_t t = tail;
        while (t != end && n < sizeof chunk) to[n++] = ring[t++ % RING];
        const uint32_t blocks = (n + 511u) / 512u;
        for (uint32_t i = n; i < blocks * 512u; ++i) to[i] = '\n';
        if (block + blocks > file.blocks || !card_file_write(&file, block, chunk, blocks)) {
            file.blocks = 0; /* full, or the card refused: stop here */
            return;
        }
        __atomic_store_n(&tail, t, __ATOMIC_RELEASE);
        block += n / 512u;
        in_block = n % 512u;
        for (uint32_t i = 0; i < in_block; ++i) to[i] = to[n - in_block + i];
    }
}

static uint32_t word(uint64_t va, int *ok) {
    const uint64_t pa = profile_guest_pa(va);
    if (!pa) *ok = 0;
    return pa ? *(volatile uint32_t *)pa : 0u;
}

static uint64_t word64(uint64_t va, int *ok) {
    const uint64_t low = word(va, ok);
    return (uint64_t)word(va + 4u, ok) << 32 | low;
}

/* macOS's memory in MB. Nothing if a counter cannot be read just now or makes no sense. */
static void memory(void) {
    int ok = 1;
    const uint32_t own = word(VM_INTERNAL, &ok), files = word(VM_EXTERNAL, &ok), unused = word(VM_FREE, &ok);
    const uint32_t wired = word(VM_WIRED, &ok), all = word(VM_SWAP_ALL, &ok), swapped = word(VM_SWAP_USED, &ok);
    const uint32_t before = word(VM_SQUEEZED, &ok);
    const uint64_t after = word64(VM_COMPRESSOR, &ok), unit = word64(VM_SWAP_UNIT, &ok);
    const uint64_t most = PI3_MEM_TOP >> 14;
    if (!ok || !wired || own > most || files > most || unused > most || wired > most || after > PI3_MEM_TOP ||
        before > 8u * most || swapped > all || all > 65536u || unit > (1u << 24))
        return;
    text("; memory MB: system ");
    number(wired >> 6, 0);
    text(", programs ");
    number(own >> 6, 0);
    text(", compressed ");
    number(before >> 6, 0);
    text(" into ");
    number(after >> 20, 0);
    text(", files ");
    number(files >> 6, 0);
    text(", free ");
    number(unused >> 6, 0);
    text("; swap ");
    number(swapped * unit >> 20, 0);
    text(" of ");
    number(all * unit >> 20, 0);
}

/* What the kernel wrote since the last look, up to the end of a line. */
static void kernel_messages(void) {
    int ok = 1;
    const uint32_t magic = word(PI3_MSGBUF, &ok), size = word(PI3_MSGBUF + 4u, &ok), next = word(PI3_MSGBUF + 8u, &ok);
    const uint64_t at = (uint64_t)word(PI3_MSGBUF + 20u, &ok) << 32 | word(PI3_MSGBUF + 16u, &ok);
    if (!ok || magic != MSGBUF_MAGIC || size < 4096u || size > (1u << 22) || next >= size) return;
    if (seen >= size) seen = 0;
    uint32_t end = seen, i = seen;
    for (uint32_t n = 0; i != next && n < RING / 4u; ++n, i = i + 1u == size ? 0 : i + 1u) {
        const uint64_t pa = profile_guest_pa(at + i);
        if (!pa) break;
        if (*(volatile char *)pa == '\n' || n >= 1024u) end = i + 1u == size ? 0 : i + 1u;
    }
    for (i = seen; i != end; i = i + 1u == size ? 0 : i + 1u) {
        const uint64_t pa = profile_guest_pa(at + i);
        if (!pa) break;
        put(*(volatile char *)pa, ' ');
    }
    seen = i;
}

/* macOS may write there without the caches. EL2 never writes there, so nothing of ours can go back. */
static void fresh(uint64_t pa, uint32_t bytes) {
    for (uint32_t i = 0; i < bytes; i += 64u) __asm__ volatile("dc civac, %0" ::"r"(pa + i) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

/* A panicking kernel fills its report's memory. Give it 3 seconds, then keep the readable parts. */
static void panic_report(void) {
    const volatile char *const p = (const volatile char *)PI3_PANIC_PA;
    fresh(PI3_PANIC_PA, 64u);
    if (*(const volatile uint32_t *)p == panic_first || panic_wait > 30u) return;
    if (++panic_wait != 30u) return;
    fresh(PI3_PANIC_PA, 48u * 1024u);
    uint32_t found = 0; /* the kernel also writes there as it starts, and memory holds anything at power-on */
    for (uint32_t i = 0; i < 8192u && !found; ++i)
        found = p[i] == 'p' && p[i + 1u] == 'a' && p[i + 2u] == 'n' && p[i + 3u] == 'i' && p[i + 4u] == 'c' && p[i + 5u] == '(';
    if (!found) {
        panic_first = *(const volatile uint32_t *)p;
        panic_wait = 0;
        return;
    }
    text("KERNEL PANIC, its report:\n");
    for (uint32_t i = 0; i < 48u * 1024u; ++i) {
        uint32_t n = 0;
        while (i + n < 48u * 1024u && (p[i + n] == '\n' || p[i + n] == '\t' || (p[i + n] >= 32 && p[i + n] < 127))) ++n;
        if (n >= 6u)
            for (uint32_t k = 0; k < n; ++k) put(p[i + k], '!');
        i += n;
    }
    text("\nend of the report\n");
}

static void status(void) {
    static uint32_t deaf; /* the firmware did not answer once: each try could take 0.1 s */
    uint32_t v[2] = {0u, 0u};
    text("status");
    if (!deaf && bcm_property_live(0x00030006u, 0u, v)) { /* thousandths of a degree */
        text(" ");
        number(v[1] / 1000u, 0);
        text(" C,");
        if (bcm_property_live(0x00030047u, 3u, v) && v[1]) {
            text(" ");
            number(v[1] / 1000000u, 0);
            text(" MHz,");
        }
        if (bcm_property_live(0x00030046u, 0u, v)) { /* bits 0-3 now, 16-19 since power-on */
            text(v[0] & 1u ? " LOW POWER NOW," : v[0] & 0x10000u ? " power was low earlier," : " power fine,");
            if (v[0] & 0xeu) text(" SLOWED DOWN NOW,");
        }
    } else {
        deaf = 1;
    }
    text(" running");
    for (unsigned c = 0; c < PI3_CPUS; ++c) {
        const char *const name = profile_process(c);
        text(c ? ", " : " ");
        for (unsigned i = 0; i < 16u && name[i]; ++i) put(name[i], '=');
    }
    uint64_t faults = 0;
    for (unsigned c = 0; c < PI3_CPUS; ++c) faults += pi3_stats.cpu[c].faults;
    text("; faults ");
    number(faults, 0);
    memory();
    if (lost) {
        text("; characters lost ");
        number(lost, 0);
    }
    text("\n");
}

void card_log_tick(uint64_t now) {
    if (!file.blocks || now < __atomic_load_n(&next_look, __ATOMIC_RELAXED)) return;
    if (__atomic_exchange_n(&busy, 1u, __ATOMIC_ACQUIRE)) return;
    if (now >= next_look) {
        const uint64_t par = profile_par(); /* the guest may be about to read its own */
        kernel_messages();
        panic_report();
        if (now >= next_status) {
            if (!line_open) status();
            next_status = now + bcm_ticks_in_ms(10000);
        }
        profile_set_par(par);
        if ((now >= next_write || head - tail > RING / 4u) && sd_card_try_lock()) {
            write_out();
            sd_card_unlock();
            next_write = now + bcm_ticks_in_ms(1000);
        }
        __atomic_store_n(&next_look, now + bcm_ticks_in_ms(100), __ATOMIC_RELAXED);
    }
    __atomic_store_n(&busy, 0u, __ATOMIC_RELEASE);
}

void card_log_finish(void) {
    if (!file.blocks) return;
    const uint64_t end = bcm_ticks() + bcm_ticks_in_ms(500);
    while (__atomic_exchange_n(&busy, 1u, __ATOMIC_ACQUIRE))
        if (bcm_ticks() > end) return;
    while (!sd_card_try_lock())
        if (bcm_ticks() > end) return; /* maybe this CPU has it */
    write_out();
    sd_card_unlock();
    __atomic_store_n(&busy, 0u, __ATOMIC_RELEASE);
}
#endif
