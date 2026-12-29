/* SPDX-License-Identifier: MIT */
#include "profile.h"
#include "bcm2837_hw.h"
#include "card_file.h"
#include "card_log.h"
#include "pi3_layout.h"
#include "sd_disk.h"
#include "smp.h"

#ifdef PI3_PROFILE
#define LOCAL_REG(o) (*(volatile uint32_t *)(PI3_ARM_LOCAL_PA + (o) + 4u * cpu_index()))
#define TIMER_CTRL   LOCAL_REG(0x40)
#define IRQ_SOURCE   LOCAL_REG(0x60)
#define HYP_TIMER    (1u << 2)

/* thread_ro of a thread, its proc, and the proc's name: from proc_selfname() in the 27.2.1 (26B131) kernel */
#define THREAD_RO 0x3f0u
#define RO_PROC   0x18u
#define PROC_NAME 0x5cdu

#define BANK 1024u /* samples; 96 blocks */
#define HEADER_BLOCKS ((uint32_t)((sizeof(ProfileHeader) + 511u) / 512u))

static union {
    ProfileHeader h;
    uint32_t words[HEADER_BLOCKS * 128u];
} header __attribute__((aligned(64)));
static ProfileSample bank[PI3_CPUS][2][BANK] __attribute__((aligned(64)));
static struct {
    uint32_t used[2], filling;
    uint64_t due, entered, left; /* the next sample; EL2's last run */
    uint8_t last;
    char name[16];
} local[PI3_CPUS];
static CardFile file; /* 0 blocks: off */
static uint32_t next_block;

void profile_init(void) {
    card_file_find(&file, "PROFILE BIN", PROFILE_MAGIC);
    uart_puts_raw(file.blocks ? "[PI3-PROFILE] on, blocks " : "[PI3-PROFILE] off: no usable PROFILE.BIN ");
    uart_hex_raw(file.blocks);
    uart_puts_raw("\n");
    next_block = HEADER_BLOCKS;
    for (unsigned i = 0; PROFILE_MAGIC[i]; ++i) header.h.magic[i] = PROFILE_MAGIC[i];
    header.h.hz = bcm_ticks_in_ms(1000);
    card_log_init();
}

#define ON (file.blocks || card_log_on())
static uint64_t period(void) { return bcm_ticks_in_ms(1000) / PI3_PROFILE; }

void profile_init_cpu(void) {
    if (!ON) return;
    local[cpu_index()].due = bcm_ticks() + period();
    __asm__ volatile("msr cnthp_cval_el2, %0\nmsr cnthp_ctl_el2, %1\nisb" ::"r"(local[cpu_index()].due), "r"(1ULL));
    TIMER_CTRL |= HYP_TIMER;
}

uint64_t profile_par(void) {
    uint64_t par;
    __asm__ volatile("mrs %0, par_el1" : "=r"(par));
    return par;
}

void profile_set_par(uint64_t par) { __asm__ volatile("msr par_el1, %0" ::"r"(par)); }

/* Where a kernel address is in memory, or 0 if it is not mapped just now. */
uint64_t profile_guest_pa(uint64_t va) {
    uint64_t par;
    if (va >> 48 != 0xffffu) return 0;
    __asm__ volatile("at s1e1r, %1\nisb\nmrs %0, par_el1" : "=r"(par) : "r"(va));
    if (par & 1u) return 0;
    const uint64_t pa = (par & 0x0000fffffffff000ULL) | (va & 0xfffu);
    return pa < PI3_PHYS_BASE || pa >= PI3_MEM_TOP ? 0 : pa;
}

/* Reads 8 bytes of the guest kernel's memory, if they are mapped. */
static uint64_t peek(uint64_t va) {
    const uint64_t pa = (va & 0xfffu) > 0xff8u ? 0 : profile_guest_pa(va);
    if (!pa) return 0;
    const volatile uint8_t *p = (const volatile uint8_t *)pa; /* a name can start anywhere */
    uint64_t v = 0;
    for (unsigned i = 8; i--;) v = v << 8 | p[i];
    return v;
}

static void name_process(char *to) {
    uint64_t thread, par, proc;
    __asm__ volatile("mrs %0, tpidr_el1\nmrs %1, par_el1" : "=r"(thread), "=r"(par));
    proc = peek(peek(thread + THREAD_RO) + RO_PROC);
    for (unsigned i = 0; i < 2u; ++i) {
        const uint64_t v = proc ? peek(proc + PROC_NAME + 8u * i) : 0;
        for (unsigned j = 0; j < 8u; ++j) to[8u * i + j] = (char)(v >> (8u * j));
    }
    __asm__ volatile("msr par_el1, %0" ::"r"(par)); /* the guest may be about to read its own */
}

/* Only when nobody uses the card. A full bank that finds no room stays full, and its samples are counted as dropped. */
static void save(unsigned cpu, unsigned full) {
    if (!sd_card_try_lock()) return;
    if (next_block + BANK * 48u / 512u <= file.blocks &&
        card_file_write(&file, next_block, (uint32_t *)bank[cpu][full], BANK * 48u / 512u)) {
        next_block += BANK * 48u / 512u;
        header.h.samples_written += BANK;
        (void)card_file_write(&file, 0, header.words, HEADER_BLOCKS);
        local[cpu].used[full] = 0;
    }
    sd_card_unlock();
}

const char *profile_process(unsigned cpu) { return local[cpu].name; }

void profile_irq(uint64_t pc, uint64_t spsr) {
    const unsigned cpu = cpu_index();
    if (!ON || !(IRQ_SOURCE & HYP_TIMER)) return;
    const uint64_t now = bcm_ticks(), due = local[cpu].due;
    const unsigned f = local[cpu].filling;
    if (local[cpu].used[f] < BANK) {
        ProfileSample *const s = &bank[cpu][f][local[cpu].used[f]++];
        s->pc = (pc & 0x00ffffffffffffffULL) | ((spsr >> 2 & 3u) << 56) |
                ((uint64_t)(due > local[cpu].entered && due <= local[cpu].left) << 58) | ((uint64_t)cpu << 59);
        s->ticks = (uint32_t)(now >> 10);
        s->last = local[cpu].last;
        name_process(s->process);
        for (unsigned i = 0; i < 16u; ++i) local[cpu].name[i] = s->process[i];
        __asm__ volatile("mrs %0, esr_el1\nmrs %1, elr_el1" : "=r"(s->cause), "=r"(s->from));
    } else {
        __atomic_fetch_add(&header.h.dropped, 1, __ATOMIC_RELAXED);
    }
    if (local[cpu].used[f] == BANK && !local[cpu].used[!f]) local[cpu].filling = !f;
    if (local[cpu].used[!local[cpu].filling] == BANK) save(cpu, !local[cpu].filling);
    card_log_tick(now);
    local[cpu].due = bcm_ticks() + period();
    __asm__ volatile("msr cnthp_cval_el2, %0\nisb" ::"r"(local[cpu].due));
}

void profile_ran(unsigned kind, uint64_t since) {
    const unsigned cpu = cpu_index();
    local[cpu].last = (uint8_t)kind;
    local[cpu].entered = since;
    local[cpu].left = bcm_ticks();
    ++header.h.kind[cpu][kind & 127u].count;
    header.h.kind[cpu][kind & 127u].ticks += local[cpu].left - since;
}
#endif
