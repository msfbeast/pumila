/* SPDX-License-Identifier: MIT */
#include "profile.h"
#include "bcm2837_hw.h"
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
} local[PI3_CPUS];
static uint32_t file_blocks, next_block; /* 0 blocks: off */
#define PIECES 32u
static struct {
    uint32_t block, lba; /* of the file, of the card */
} piece[PIECES + 1u];    /* the last one is only an end */
static uint32_t pieces;

static uint32_t le(const uint8_t *p, unsigned bytes) {
    uint32_t v = 0;
    for (unsigned i = bytes; i--;) v = v << 8 | p[i];
    return v;
}

static int same(const uint8_t *p, const char *text) {
    while (*text)
        if (*p++ != (uint8_t)*text++) return 0;
    return 1;
}

/* Finds PROFILE.BIN in the top folder of the FAT32 volume in the card's first partition. READ gets one block.
 * Returns its size in blocks, with where they are in piece[], or 0 if anything is not as expected. */
uint32_t profile_find(int (*read)(uint32_t lba, uint32_t *to)) {
    static uint32_t words[128];
    const uint8_t *const b = (const uint8_t *)words;
    if (!read(0, words) || b[510] != 0x55u || b[511] != 0xaau || b[446 + 4] != 0x0cu) return 0;
    const uint32_t volume = le(b + 446 + 8, 4);
    if (!read(volume, words) || !same(b + 82, "FAT32   ") || le(b + 11, 2) != 512u || !b[13]) return 0;
    const uint32_t sectors = le(b + 32, 4), per_cluster = b[13], fat = volume + le(b + 14, 2), data = fat + b[16] * le(b + 36, 4);
    uint32_t cluster = le(b + 44, 4), start = 0, size = 0;
#define NEXT(c) (read(fat + (c) / 128u, words) ? words[(c) % 128u] & 0x0fffffffu : 0u)
    for (unsigned guard = 0; !start && guard < 64u && cluster >= 2u && cluster < 0x0ffffff8u; ++guard) {
        for (uint32_t s = 0; s < per_cluster && !start; ++s) {
            if (!read(data + (cluster - 2u) * per_cluster + s, words)) return 0;
            for (unsigned e = 0; e < 512u; e += 32u) {
                if (!b[e]) return 0; /* no more entries */
                if (!same(b + e, "PROFILE BIN") || (b[e + 11] & 0x18u)) continue;
                start = le(b + e + 20, 2) << 16 | le(b + e + 26, 2);
                size = le(b + e + 28, 4) / 512u;
                break;
            }
        }
        if (!start) cluster = NEXT(cluster);
    }
    if (start < 2u || size < 2u * HEADER_BLOCKS) return 0;
    size -= size % per_cluster;
    const uint32_t clusters = (volume + sectors - data) / per_cluster + 2u;
    pieces = 0;
    for (uint32_t i = 0, before = 0; i < size / per_cluster; ++i) {
        if (start < 2u || start >= clusters) return 0;
        if (!i || start != before + 1u) {
            if (pieces == PIECES) return 0;
            piece[pieces].block = i * per_cluster;
            piece[pieces++].lba = data + (start - 2u) * per_cluster;
        }
        before = start;
        start = NEXT(start);
    }
    piece[pieces].block = size;
    return read(piece[0].lba, words) && same(b, PROFILE_MAGIC) ? size : 0u;
#undef NEXT
}

/* Writes blocks of the file, wherever they are. */
static int file_write(uint32_t block, uint32_t *from, uint32_t blocks) {
    if (block >= file_blocks || blocks > file_blocks - block) return 0;
    for (uint32_t p = 0; p < pieces && blocks; ++p) {
        if (block >= piece[p + 1u].block) continue;
        const uint32_t room = piece[p + 1u].block - block, n = blocks < room ? blocks : room;
        if (!sd_card_write(piece[p].lba + (block - piece[p].block), from, n)) return 0;
        block += n;
        from += n * 128u;
        blocks -= n;
    }
    return !blocks;
}

static int read_one(uint32_t lba, uint32_t *to) { return sd_card_read(lba, to, 1); }

void profile_init(void) {
    file_blocks = profile_find(read_one);
    uart_puts_raw(file_blocks ? "[PI3-PROFILE] on, blocks " : "[PI3-PROFILE] off: no usable PROFILE.BIN ");
    uart_hex_raw(file_blocks);
    uart_puts_raw("\n");
    next_block = HEADER_BLOCKS;
    for (unsigned i = 0; PROFILE_MAGIC[i]; ++i) header.h.magic[i] = PROFILE_MAGIC[i];
    header.h.hz = bcm_ticks_in_ms(1000);
}

static uint64_t period(void) { return bcm_ticks_in_ms(1000) / PI3_PROFILE; }

void profile_init_cpu(void) {
    if (!file_blocks) return;
    local[cpu_index()].due = bcm_ticks() + period();
    __asm__ volatile("msr cnthp_cval_el2, %0\nmsr cnthp_ctl_el2, %1\nisb" ::"r"(local[cpu_index()].due), "r"(1ULL));
    TIMER_CTRL |= HYP_TIMER;
}

/* Reads 8 bytes of the guest kernel's memory, if they are mapped. */
static uint64_t peek(uint64_t va) {
    uint64_t par;
    if (va >> 48 != 0xffffu || (va & 0xfffu) > 0xff8u) return 0;
    __asm__ volatile("at s1e1r, %1\nisb\nmrs %0, par_el1" : "=r"(par) : "r"(va));
    if (par & 1u) return 0;
    const uint64_t pa = (par & 0x0000fffffffff000ULL) | (va & 0xfffu);
    if (pa < PI3_PHYS_BASE || pa >= PI3_MEM_TOP) return 0;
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
    if (next_block + BANK * 48u / 512u <= file_blocks &&
        file_write(next_block, (uint32_t *)bank[cpu][full], BANK * 48u / 512u)) {
        next_block += BANK * 48u / 512u;
        header.h.samples_written += BANK;
        (void)file_write(0, header.words, HEADER_BLOCKS);
        local[cpu].used[full] = 0;
    }
    sd_card_unlock();
}

void profile_irq(uint64_t pc, uint64_t spsr) {
    const unsigned cpu = cpu_index();
    if (!file_blocks || !(IRQ_SOURCE & HYP_TIMER)) return;
    const uint64_t now = bcm_ticks(), due = local[cpu].due;
    const unsigned f = local[cpu].filling;
    if (local[cpu].used[f] < BANK) {
        ProfileSample *const s = &bank[cpu][f][local[cpu].used[f]++];
        s->pc = (pc & 0x00ffffffffffffffULL) | ((spsr >> 2 & 3u) << 56) |
                ((uint64_t)(due > local[cpu].entered && due <= local[cpu].left) << 58) | ((uint64_t)cpu << 59);
        s->ticks = (uint32_t)(now >> 10);
        s->last = local[cpu].last;
        name_process(s->process);
        __asm__ volatile("mrs %0, esr_el1\nmrs %1, elr_el1" : "=r"(s->cause), "=r"(s->from));
    } else {
        __atomic_fetch_add(&header.h.dropped, 1, __ATOMIC_RELAXED);
    }
    if (local[cpu].used[f] == BANK && !local[cpu].used[!f]) local[cpu].filling = !f;
    if (local[cpu].used[!local[cpu].filling] == BANK) save(cpu, !local[cpu].filling);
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
