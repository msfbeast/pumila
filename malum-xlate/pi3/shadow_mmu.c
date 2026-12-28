/* SPDX-License-Identifier: MIT */
/* 16 KiB -> 4 KiB Shadow MMU & coherent EL2 identity MMU for BCM2837 (Cortex-A53, TGran16=0).
 *
 * Guest XNU (vma2) builds 3-level 16 KiB Stage-1 page tables (47-bit VA: L1[46:36], L2[35:25], L3[24:14]).
 * Cortex-A53 hardware only supports 4 KiB / 64 KiB granules, so EL2 traps TCR_EL1 / TTBR0_EL1 /
 * TTBR1_EL1 / SCTLR_EL1 / TLBI (via HCR_EL2.TVM | TTLB), mirrors active guest 16 KiB tables into
 * 4-level 4 KiB shadow tables (47-bit VA: L0[46:39], L1[38:30], L2[29:21], L3[20:12]), and write-protects
 * live guest PT pages in Stage-2 so guest PTE updates stay synchronized before EL1 uses them.
 */
#include "shadow_mmu.h"
#include "smp.h"
#include "lse_common.h"
#include "bcm2837_hw.h"

/* EL2 Arena layout inside [PI3_EL2_ARENA_BASE .. PI3_EL2_ARENA_END):
 *   0x00400000 .. 0x00404000 : Stage-2 L1, L2, L2_MMIO + EL2 Stage-1 L1, L2
 *   0x00404000 .. 0x00604000 : Stage-2 4 KiB L3 pages (512 * 4 KiB = 2 MiB covering 0..1 GiB)
 *   0x00608000 .. 0x00688000 : Guest PT metadata array (65,536 * 8 B = 512 KiB)
 *   0x00688000 .. 0x0069C000 : One PoolPage for each page of the pool below
 *   0x0069C000 .. 0x00700000 : L3Mirror records (12,800 * 32 B)
 *   0x00700000 .. 0x02E00000 : 4 KiB Shadow Stage-1 page-table pool (~39 MiB = 9,984 pages)
 */
#define S2_L1_PA       0x00400000ULL
#define S2_L2_PA       0x00401000ULL
#define S2_L2_MMIO     0x00402000ULL
#define EL2_L1_PA      0x00403000ULL
#define S2_L3_BASE     0x00404000ULL
#define EL2_L2_PA      0x00604000ULL
#define PT_META_PA     0x00608000ULL
#define POOL_INFO_PA   0x00688000ULL
#define L3_MIRRORS_PA  0x0069C000ULL
#define SHADOW_POOL_PA 0x00700000ULL
#ifndef SHADOW_POOL_END /* the tests use a small pool */
#define SHADOW_POOL_END 0x02E00000ULL
#endif

#define PT_NONE 0u
#define PT_L1   1u
#define PT_L2   2u
#define PT_L3   3u

typedef struct {
    uint8_t role;       /* PT_NONE, PT_L1, PT_L2, PT_L3 */
    uint8_t root_slot;  /* index into g_roots */
    uint16_t shared : 1;  /* also linked from other roots, at the same VA (the shared cache's L3s) */
    uint16_t mirror : 15; /* PT_L3: its L3Mirror */
    uint32_t va_hi36;     /* VA[46:36] (11 bits) for an L2, VA[46:25] (22 bits) for an L3 */
} GuestPtMeta;

/* A guest L3 maps 32 MiB: sixteen of our L3 pages. Every address space that links the guest's table links these same
 * pages, so each program's view of the shared cache costs pointers, not copies. A page exists exactly while some
 * shadow L2 entry points to it, and then agrees with the guest's 128 entries. 0 = no page. */
typedef struct {
    uint16_t page[16]; /* index into the pool; a free record keeps the next free one in page[0] */
} L3Mirror;
#define MAX_L3_MIRRORS ((uint32_t)((SHADOW_POOL_PA - L3_MIRRORS_PA) / sizeof(L3Mirror)))

typedef struct {
    uint16_t refs;   /* shadow L2 entries that point to this page; 0 for pages that are not a mirror's */
    uint16_t mirror; /* whose page this is, and which of its sixteen */
    uint16_t part;
    uint16_t pad;
} PoolPage;
_Static_assert(((SHADOW_POOL_END - SHADOW_POOL_PA) >> 12) * sizeof(PoolPage) <= L3_MIRRORS_PA - POOL_INFO_PA, "pool info");

#define MAX_SHADOW_ROOTS 256u
typedef struct {
    uint64_t guest_pa;    /* 16 KiB aligned guest root PA (bits [47:14]) */
    uint64_t shadow_l0;   /* 4 KiB aligned hardware L0 PA */
    uint32_t last_used;   /* g_root_clock when it was last loaded */
    uint8_t is_ttbr1;
    uint8_t valid;
} ShadowRoot;

static volatile GuestPtMeta *const g_pt_meta = (volatile GuestPtMeta *)PT_META_PA;
static PoolPage *const g_pool_info = (PoolPage *)POOL_INFO_PA;
static L3Mirror *const g_l3_mirrors = (L3Mirror *)L3_MIRRORS_PA;
static uint32_t g_mirror_next = 1; /* record 0 stays unused */
static uint32_t g_mirror_free = 0;
static ShadowRoot g_roots[MAX_SHADOW_ROOTS];
static uint32_t g_root_count = 0;
static uint32_t g_root_clock = 0;
static uint32_t g_busy_slot = MAX_SHADOW_ROOTS; /* the root whose shadow is being changed */
static uint64_t g_pool_next = SHADOW_POOL_PA + 0x1000ULL; /* page 0 is never used: 0 means "none" in L3Mirror */
static uint64_t g_free_head = 0;   /* freed shadow pages, linked through their first word */
static int g_free_needs_tlbi = 0;  /* a freed page or a removed block may still be in the TLB */

/* EL2 traps hold translation_lock from the guest store through the
 * broadcast TLBI. g_busy_slot belongs to that transaction. */
static unsigned translation_lock;
typedef struct {
    uint64_t guest_ttbr0, guest_ttbr1, guest_sctlr;
    uint64_t shadow_ttbr0, shadow_ttbr1;
} AddressSpace;
static AddressSpace spaces[PI3_CPUS];
#define current_space spaces[cpu_index()]

/* Pending software-step state when a Stage-2 PT fault isn't a simple 64-bit STR */
typedef struct {
    int active;
    uint32_t is_dczva;
    uint32_t faults;
    uint64_t fault_pa[2]; /* a store across a page boundary faults on each side */
    uint64_t saved_mdcr;
    uint64_t saved_mdscr;
    uint64_t saved_spsr_mask;
} StepState;

static StepState steps[PI3_CPUS];
#define g_step steps[cpu_index()]

extern void uart_puts_raw(const char *s);
extern void uart_hex_raw(uint64_t v);

static inline void dcache_clean_line(const void *p) {
    __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
}

static void zero_4k(uint64_t pa) {
    volatile uint64_t *p = (volatile uint64_t *)pa;
    for (uint32_t i = 0; i < 512u; ++i) p[i] = 0ULL;
}

static int evict_root(void);

static void flush_all_cpus(void) {
    __asm__ volatile("dsb ish\ntlbi vmalle1is\ndsb ish\nisb" ::: "memory");
}

static void flush_removed(void) {
    if (g_free_needs_tlbi) flush_all_cpus();
    g_free_needs_tlbi = 0;
}

static uint64_t alloc_shadow_4k(void) {
    if (!g_free_head && g_pool_next + 0x1000ULL > SHADOW_POOL_END) (void)evict_root();
    uint64_t pa = g_free_head;
    if (pa) {
        flush_removed();
        g_free_head = *(volatile uint64_t *)pa;
    } else {
        if (g_pool_next + 0x1000ULL > SHADOW_POOL_END) {
            bcm_screen_alert();
            ++pi3_stats.cpu[cpu_index()].faults;
            uart_puts_raw("[SHADOW-MMU] OUT OF SHADOW PT POOL!\n");
            for (;;) __asm__ volatile("wfe");
        }
        pa = g_pool_next;
        g_pool_next += 0x1000ULL;
        pi3_stats.shadow_bytes = g_pool_next - SHADOW_POOL_PA;
    }
    zero_4k(pa);
    return pa;
}

static void free_shadow_4k(uint64_t pa) {
    *(volatile uint64_t *)pa = g_free_head;
    g_free_head = pa;
    g_free_needs_tlbi = 1;
}

static inline uint32_t pool_index(uint64_t pa) { return (uint32_t)((pa - SHADOW_POOL_PA) >> 12); }
static inline uint64_t pool_pa(uint32_t index) { return SHADOW_POOL_PA + ((uint64_t)index << 12); }

static __attribute__((noreturn)) void mirror_stop(const char *why) {
    bcm_screen_alert();
    ++pi3_stats.cpu[cpu_index()].faults;
    uart_puts_raw(why);
    for (;;) __asm__ volatile("wfe");
}

static uint32_t mirror_alloc(void) {
    uint32_t i = g_mirror_free;
    if (i) g_mirror_free = g_l3_mirrors[i].page[0];
    else if (g_mirror_next < MAX_L3_MIRRORS) i = g_mirror_next++;
    else mirror_stop("[SHADOW-MMU] OUT OF L3 MIRRORS!\n");
    for (uint32_t k = 0; k < 16u; ++k) g_l3_mirrors[i].page[k] = 0;
    return i;
}

static void mirror_free(uint32_t i) {
    for (uint32_t k = 0; k < 16u; ++k) {
        if (g_l3_mirrors[i].page[k]) mirror_stop("[SHADOW-MMU] DEAD L3 STILL MIRRORED!\n");
    }
    g_l3_mirrors[i].page[0] = (uint16_t)g_mirror_free;
    g_mirror_free = i;
}

static void mirror_page_unref(uint64_t pa) {
    PoolPage *info = &g_pool_info[pool_index(pa)];
    if (info->refs == 0) mirror_stop("[SHADOW-MMU] L3 MIRROR FREED TWICE!\n");
    if (--info->refs) return;
    g_l3_mirrors[info->mirror].page[info->part] = 0;
    free_shadow_4k(pa);
}

/* Unhook the table at parent[idx], if any, and free it. level is the child's: 1, 2 or 3. */
static void shadow_free_entry(uint64_t *parent, uint32_t idx, uint32_t level) {
    const uint64_t e = parent[idx];
    if (e == 0ULL) return;
    parent[idx] = 0ULL;
    dcache_clean_line(&parent[idx]);
    g_free_needs_tlbi = 1;
    if ((e & 3ULL) != 3ULL) return; /* a 2 MiB block */
    uint64_t *child = (uint64_t *)(e & 0x0000fffffffff000ULL);
    if (level == 3u) {
        mirror_page_unref((uint64_t)child);
        return;
    }
    for (uint32_t i = 0; i < 512u; ++i) shadow_free_entry(child, i, level + 1u);
    free_shadow_4k((uint64_t)child);
}

static inline uint64_t *s2_pte_ptr(uint64_t ipa) {
    if (ipa >= 0x40000000ULL) return 0;
    uint32_t l2_idx = (uint32_t)((ipa >> 21) & 0x1ffu);
    uint32_t l3_idx = (uint32_t)((ipa >> 12) & 0x1ffu);
    return (uint64_t *)(S2_L3_BASE + ((uint64_t)l2_idx << 12) + ((uint64_t)l3_idx << 3));
}

static void s2_set_16k_ap(uint64_t pa16k, uint64_t s2ap) {
    for (uint64_t off = 0; off < 0x4000ULL; off += 0x1000ULL) {
        uint64_t *pte = s2_pte_ptr(pa16k + off);
        if (!pte) continue;
        uint64_t v = *pte;
        if ((v & 3ULL) == 0ULL) continue;
        *pte = (v & ~(3ULL << 6)) | ((s2ap & 3ULL) << 6);
        dcache_clean_line(pte);
    }
    __asm__ volatile("dsb ish" ::: "memory");
    /* Writable again: a CPU that still has the old entry faults once and drops it in s2_make_writable(). */
    if (s2ap == 3ULL) return;
    for (uint64_t off = 0; off < 0x4000ULL; off += 0x1000ULL) {
        uint64_t ipa_shifted = (pa16k + off) >> 12;
        __asm__ volatile("tlbi ipas2e1is, %0" :: "r"(ipa_shifted) : "memory");
    }
    __asm__ volatile("dsb ish\ntlbI vmalle1is\ndsb ish\nisb" ::: "memory");
}

/* After a fault on a page that needs no protection. The page may be writable already, with a stale entry here. */
static void s2_make_writable(uint64_t pa4k) {
    uint64_t *pte = s2_pte_ptr(pa4k);
    if (!pte || (*pte & 3ULL) == 0ULL) return;
    *pte |= 3ULL << 6;
    dcache_clean_line(pte);
    __asm__ volatile("dsb ish\ntlbi ipas2e1, %0\ndsb nsh\ntlbi vmalle1\ndsb nsh\nisb" :: "r"(pa4k >> 12) : "memory");
}

static void s2_set_4k_ap(uint64_t pa4k, uint64_t s2ap) {
    uint64_t *pte = s2_pte_ptr(pa4k);
    if (!pte) return;
    uint64_t v = *pte;
    if ((v & 3ULL) == 0ULL) return;
    *pte = (v & ~(3ULL << 6)) | ((s2ap & 3ULL) << 6);
    dcache_clean_line(pte);
    __asm__ volatile("dsb ish" ::: "memory");
    uint64_t ipa_shifted = pa4k >> 12;
    __asm__ volatile("tlbi ipas2e1is, %0\ndsb ish\ntlbi vmalle1is\ndsb ish\nisb" :: "r"(ipa_shifted) : "memory");
}

static uint64_t *shadow_get_or_alloc_table(uint64_t *parent, uint32_t idx) {
    uint64_t e = parent[idx];
    if ((e & 3ULL) == 3ULL) {
        return (uint64_t *)(e & 0x0000fffffffff000ULL);
    }
    uint64_t child = alloc_shadow_4k();
    parent[idx] = child | 3ULL;
    dcache_clean_line(&parent[idx]);
    return (uint64_t *)child;
}

static uint64_t *shadow_l2_for(uint64_t l0_pa, uint64_t va) {
    uint64_t *l1 = shadow_get_or_alloc_table((uint64_t *)l0_pa, (uint32_t)((va >> 39) & 0xffu));
    return shadow_get_or_alloc_table(l1, (uint32_t)((va >> 30) & 0x1ffu));
}

static void shadow_map_2m_block(uint64_t l0_pa, uint64_t va_2m, uint64_t desc_2m) {
    uint32_t l2_i = (uint32_t)((va_2m >> 21) & 0x1ffu);
    uint64_t *l2 = shadow_l2_for(l0_pa, va_2m);
    l2[l2_i] = desc_2m;
    dcache_clean_line(&l2[l2_i]);
}

static void shadow_unmap_32m(uint64_t l0_pa, uint64_t va_32m) {
    uint32_t l0_i = (uint32_t)((va_32m >> 39) & 0xffu);
    uint32_t l1_i = (uint32_t)((va_32m >> 30) & 0x1ffu);
    uint32_t l2_base = (uint32_t)((va_32m >> 21) & 0x1f0u);
    uint64_t *l0 = (uint64_t *)l0_pa;
    if ((l0[l0_i] & 3ULL) != 3ULL) return;
    uint64_t *l1 = (uint64_t *)(l0[l0_i] & 0x0000fffffffff000ULL);
    if ((l1[l1_i] & 3ULL) != 3ULL) return;
    uint64_t *l2 = (uint64_t *)(l1[l1_i] & 0x0000fffffffff000ULL);
    for (uint32_t k = 0; k < 16u; ++k) shadow_free_entry(l2, l2_base + k, 3u);
}

static void shadow_unmap_64g(uint64_t l0_pa, uint64_t va_64g) {
    uint64_t *l0 = (uint64_t *)l0_pa;
    const uint64_t e = l0[(va_64g >> 39) & 0xffu];
    if ((e & 3ULL) != 3ULL) return;
    uint64_t *l1 = (uint64_t *)(e & 0x0000fffffffff000ULL);
    const uint32_t base = (uint32_t)((va_64g >> 30) & 0x1c0u);
    for (uint32_t k = 0; k < 64u; ++k) shadow_free_entry(l1, base + k, 2u);
}

/* Convert guest 16 KiB leaf descriptor attributes to ARMv8.0 4 KiB leaf attributes.
 * Keep UXN (bit 54), PXN (bit 53), lower attrs [11:2] (nG, AF, SH, AP, NS, AttrIndx).
 * Strip Contiguous (bit 52) and upper software/IMPDEF bits [63:55].
 */
static inline uint64_t convert_leaf_attrs(uint64_t g_pte, uint64_t type_bits) {
    uint64_t upper = g_pte & ((1ULL << 54) | (1ULL << 53));
    uint64_t lower = g_pte & 0xffcULL;
    return upper | lower | type_bits;
}

/* Does this root still reach pt_pa as a table of this role at this VA? Reads the guest's own tables, which
 * cannot have changed unnoticed: they are write-protected for as long as they are linked. */
static int pt_linked(uint32_t slot, uint64_t pt_pa, uint8_t role, uint32_t va_hi36) {
    if (!g_roots[slot].valid) return 0;
    uint64_t pa = g_roots[slot].guest_pa;
    if (role == PT_L1) return pa == pt_pa;
    uint64_t e = ((const volatile uint64_t *)pa)[(role == PT_L2 ? va_hi36 : va_hi36 >> 11) & 0x7ffu];
    pa = e & 0x0000ffffffffc000ULL;
    if ((e & 3ULL) != 3ULL || pa >= 0x40000000ULL) return 0;
    if (role == PT_L2) return pa == pt_pa;
    e = ((const volatile uint64_t *)pa)[va_hi36 & 0x7ffu];
    return (e & 3ULL) == 3ULL && (e & 0x0000ffffffffc000ULL) == pt_pa;
}

static int root_is_current(uint64_t guest_pa) {
    for (unsigned c = 0; c < PI3_CPUS; ++c) {
        if (guest_pa == (spaces[c].guest_ttbr0 & 0x0000ffffffffc000ULL) ||
            guest_pa == (spaces[c].guest_ttbr1 & 0x0000ffffffffc000ULL)) return 1;
    }
    return 0;
}

static void release_root(uint32_t slot) {
    uint64_t root = g_roots[slot].shadow_l0 | 3ULL;
    g_roots[slot].valid = 0;
    shadow_free_entry(&root, 0u, 0u);
}

/* Out of room: drop the shadow of the address space that has been unused for longest. The next TTBR write that loads
 * it builds it again. Never the ones in use, by the guest or still in the hardware, nor the one being changed. */
static int evict_root(void) {
    const uint64_t in_hw0 = current_space.shadow_ttbr0 & 0x0000fffffffff000ULL, in_hw1 = current_space.shadow_ttbr1 & 0x0000fffffffff000ULL;
    uint32_t oldest = MAX_SHADOW_ROOTS;
    for (uint32_t i = 0; i < g_root_count; ++i) {
        const ShadowRoot *r = &g_roots[i];
        if (!r->valid || r->is_ttbr1 || i == g_busy_slot || root_is_current(r->guest_pa)) continue;
        if (r->shadow_l0 == in_hw0 || r->shadow_l0 == in_hw1) continue;
        if (oldest == MAX_SHADOW_ROOTS || r->last_used < g_roots[oldest].last_used) oldest = i;
    }
    if (oldest == MAX_SHADOW_ROOTS) return 0;
    ++pi3_stats.evictions;
    release_root(oldest);
    return 1;
}

/* Is the tracked page still a page table? Nothing tells us when the guest frees one, so look for a link to it.
 * Anything unlinked can be forgotten, because linking it again (or loading it into a TTBR) reads all of it.
 * The same goes for a root that no TTBR holds, so changing one drops its shadow; the next TTBR write rebuilds it. */
static int pt_is_live(uint64_t pt_pa) {
    volatile GuestPtMeta *m = &g_pt_meta[pt_pa >> 14];
    if (m->role == PT_L1) {
        if (root_is_current(pt_pa)) return 1;
        for (uint32_t i = 0; i < g_root_count; ++i) {
            if (g_roots[i].valid && g_roots[i].guest_pa == pt_pa) release_root(i);
        }
        return 0;
    }
    if (pt_linked(m->root_slot, pt_pa, m->role, m->va_hi36)) return 1;
    for (uint32_t i = 0; m->shared && i < g_root_count; ++i) {
        if (pt_linked(i, pt_pa, m->role, m->va_hi36)) {
            m->root_slot = (uint8_t)i;
            return 1;
        }
    }
    return 0;
}

/* About to write to a tracked page: if it is no longer a page table, stop tracking it. Returns 1 if so. */
static int release_if_dead(uint64_t pt_pa) {
    if (pt_is_live(pt_pa)) return 0;
    if (g_pt_meta[pt_pa >> 14].role == PT_L3) mirror_free(g_pt_meta[pt_pa >> 14].mirror);
    g_pt_meta[pt_pa >> 14].role = PT_NONE;
    s2_set_16k_ap(pt_pa, 3ULL);
    return 1;
}

static void register_guest_pt(uint64_t pt_pa, uint8_t role, uint8_t root_slot, uint32_t va_hi36) {
    if (pt_pa >= 0x40000000ULL) return;
    volatile GuestPtMeta *m = &g_pt_meta[pt_pa >> 14];
    const int tracked = m->role != PT_NONE;
    if (tracked && pt_is_live(pt_pa)) {
        if (m->role != role || m->va_hi36 != va_hi36) {
            bcm_screen_alert();
            ++pi3_stats.cpu[cpu_index()].faults;
            uart_puts_raw("[SHADOW-MMU] PAGE TABLE LINKED AT TWO ADDRESSES! pa=");
            uart_hex_raw(pt_pa);
            uart_puts_raw("\n");
            for (;;) __asm__ volatile("wfe");
        }
        if (m->root_slot != root_slot) m->shared = 1;
        return;
    }
    if (tracked && m->role == PT_L3) mirror_free(m->mirror);
    m->role = role;
    m->root_slot = root_slot;
    m->shared = 0;
    m->mirror = role == PT_L3 ? mirror_alloc() : 0u;
    m->va_hi36 = va_hi36;
    if (!tracked) s2_set_16k_ap(pt_pa, 1ULL); /* RO in Stage-2 */
}

/* One guest entry is four of ours. */
static void mirror_write_entry(uint64_t *l3, uint32_t index_in_page, uint64_t g_pte) {
    const uint64_t first = (g_pte & 3ULL) == 3ULL ? (g_pte & 0x0000ffffffffc000ULL) | convert_leaf_attrs(g_pte, 3ULL) : 0ULL;
    for (uint32_t m = 0; m < 4u; ++m) l3[index_in_page * 4u + m] = first ? first + ((uint64_t)m << 12) : 0ULL;
    dcache_clean_line(&l3[index_in_page * 4u]);
}

/* The page that mirrors part `part` of this guest L3, made now if it does not exist and has something to hold.
 * The caller gets a reference, or 0. Making one can evict address spaces, but not the busy one. */
static uint64_t mirror_page_ref(uint32_t mirror, uint64_t l3_pa, uint32_t part) {
    const volatile uint64_t *g_l3 = (const volatile uint64_t *)l3_pa + part * 128u;
    uint32_t index = g_l3_mirrors[mirror].page[part];
    if (!index) {
        uint32_t i = 0;
        while (i < 128u && (g_l3[i] & 3ULL) != 3ULL) ++i;
        if (i == 128u) return 0ULL;
        const uint64_t pa = alloc_shadow_4k();
        for (; i < 128u; ++i) {
            if ((g_l3[i] & 3ULL) == 3ULL) mirror_write_entry((uint64_t *)pa, i, g_l3[i]);
        }
        __asm__ volatile("dmb ishst" ::: "memory"); /* complete before any CPU can walk to it */
        index = pool_index(pa);
        g_pool_info[index].mirror = (uint16_t)mirror;
        g_pool_info[index].part = (uint16_t)part;
        g_l3_mirrors[mirror].page[part] = (uint16_t)index;
    }
    ++g_pool_info[index].refs;
    return pool_pa(index);
}

static void sync_guest_l3_table(uint8_t root_slot, uint64_t l3_pa, uint64_t va_32m_base) {
    if (l3_pa >= 0x40000000ULL) return;
    register_guest_pt(l3_pa, PT_L3, root_slot, (uint32_t)(va_32m_base >> 25));
    const uint32_t mirror = g_pt_meta[l3_pa >> 14].mirror;
    /* The caller has taken down what was here, so nothing in these sixteen entries is overwritten. */
    uint64_t *l2 = 0;
    for (uint32_t part = 0; part < 16u; ++part) {
        const uint64_t page = mirror_page_ref(mirror, l3_pa, part);
        if (!page) continue;
        if (!l2) l2 = shadow_l2_for(g_roots[root_slot].shadow_l0, va_32m_base);
        uint64_t *entry = &l2[((va_32m_base >> 21) & 0x1f0u) + part];
        *entry = page | 3ULL;
        dcache_clean_line(entry);
    }
}

/* The guest changed one entry of a tracked L3. */
static void sync_guest_l3_entry(uint64_t l3_pa, uint64_t va_32m_base, uint32_t l3_idx, uint64_t g_pte) {
    const uint32_t mirror = g_pt_meta[l3_pa >> 14].mirror, part = l3_idx >> 7;
    if (g_l3_mirrors[mirror].page[part]) { /* every root that links the table links this page */
        mirror_write_entry((uint64_t *)pool_pa(g_l3_mirrors[mirror].page[part]), l3_idx & 127u, g_pte);
        return;
    }
    if ((g_pte & 3ULL) != 3ULL) return;
    g_busy_slot = MAX_SHADOW_ROOTS;
    const uint64_t page = mirror_page_ref(mirror, l3_pa, part); /* our own reference, until all are linked */
    for (uint32_t slot = 0; slot < g_root_count; ++slot) {
        if (!pt_linked(slot, l3_pa, PT_L3, (uint32_t)(va_32m_base >> 25))) continue;
        g_busy_slot = slot;
        uint64_t *entry = &shadow_l2_for(g_roots[slot].shadow_l0, va_32m_base)[((va_32m_base >> 21) & 0x1f0u) + part];
        ++g_pool_info[pool_index(page)].refs;
        *entry = page | 3ULL;
        dcache_clean_line(entry);
    }
    mirror_page_unref(page);
}

static void sync_guest_l2_entry(uint8_t root_slot, uint64_t va_64g_base, uint32_t l2_idx, uint64_t g_pte) {
    g_busy_slot = root_slot;
    uint64_t l0_pa = g_roots[root_slot].shadow_l0;
    uint64_t va_32m = va_64g_base | ((uint64_t)l2_idx << 25);
    uint64_t kind = g_pte & 3ULL;
    shadow_unmap_32m(l0_pa, va_32m); /* the entry may have held another table or block */
    if (kind == 1ULL) {
        /* 32 MiB block -> 16 * 2 MiB hardware L2 blocks */
        uint64_t pa_base = g_pte & 0x0000fffffe000000ULL;
        uint64_t attrs = convert_leaf_attrs(g_pte, 1ULL);
        for (uint32_t k = 0; k < 16u; ++k) {
            shadow_map_2m_block(l0_pa, va_32m + ((uint64_t)k << 21), (pa_base + ((uint64_t)k << 21)) | attrs);
        }
    } else if (kind == 3ULL) {
        uint64_t l3_pa = g_pte & 0x0000ffffffffc000ULL;
        sync_guest_l3_table(root_slot, l3_pa, va_32m);
    }
}

static void sync_guest_l2_table(uint8_t root_slot, uint64_t l2_pa, uint64_t va_64g_base) {
    register_guest_pt(l2_pa, PT_L2, root_slot, (uint32_t)(va_64g_base >> 36));
    const volatile uint64_t *g_l2 = (const volatile uint64_t *)l2_pa;
    for (uint32_t i = 0; i < 2048u; ++i) {
        uint64_t pte = g_l2[i];
        if ((pte & 1ULL) == 0ULL) continue;
        sync_guest_l2_entry(root_slot, va_64g_base, i, pte);
    }
}

static void sync_guest_l1_entry(uint8_t root_slot, uint32_t l1_idx, uint64_t g_pte) {
    uint64_t va_64g = ((uint64_t)l1_idx << 36);
    shadow_unmap_64g(g_roots[root_slot].shadow_l0, va_64g);
    if ((g_pte & 3ULL) != 3ULL) return;
    uint64_t l2_pa = g_pte & 0x0000ffffffffc000ULL;
    sync_guest_l2_table(root_slot, l2_pa, va_64g);
}

static uint64_t shadow_root_for_guest(uint64_t guest_ttbr, uint8_t is_ttbr1) {
    uint64_t root_pa = guest_ttbr & 0x0000ffffffffc000ULL;
    if (root_pa == 0ULL || root_pa >= 0x40000000ULL) return 0ULL;

    for (uint32_t i = 0; i < g_root_count; ++i) {
        if (g_roots[i].valid && g_roots[i].guest_pa == root_pa && g_roots[i].is_ttbr1 == is_ttbr1) {
            g_roots[i].last_used = ++g_root_clock;
            ++pi3_stats.root_loads;
            return (guest_ttbr & 0xffff000000000000ULL) | g_roots[i].shadow_l0;
        }
    }

    g_busy_slot = MAX_SHADOW_ROOTS; /* none yet */
    uint32_t free_slot = 0;
    while (free_slot < g_root_count && g_roots[free_slot].valid) ++free_slot;
    if (free_slot >= MAX_SHADOW_ROOTS && evict_root()) {
        for (free_slot = 0; g_roots[free_slot].valid; ++free_slot) {}
    }
    if (free_slot >= MAX_SHADOW_ROOTS) {
        bcm_screen_alert();
        ++pi3_stats.cpu[cpu_index()].faults;
        uart_puts_raw("[SHADOW-MMU] OUT OF SHADOW ROOTS!\n");
        for (;;) __asm__ volatile("wfe");
    }
    if (free_slot == g_root_count) ++g_root_count;
    uint8_t slot = (uint8_t)free_slot;
    uint64_t l0 = alloc_shadow_4k();
    g_roots[slot].guest_pa = root_pa;
    g_roots[slot].shadow_l0 = l0;
    g_roots[slot].is_ttbr1 = is_ttbr1;
    g_roots[slot].valid = 1;
    g_roots[slot].last_used = ++g_root_clock;
    ++pi3_stats.roots_built;
    g_busy_slot = slot;

    register_guest_pt(root_pa, PT_L1, slot, 0u);
    const volatile uint64_t *g_l1 = (const volatile uint64_t *)root_pa;
    for (uint32_t i = 0; i < 2048u; ++i) {
        uint64_t pte = g_l1[i];
        if ((pte & 3ULL) == 3ULL) {
            sync_guest_l1_entry(slot, i, pte);
        }
    }
    __asm__ volatile("dsb ish\ntlbI vmalle1is\ndsb ish\nisb" ::: "memory");
    return (guest_ttbr & 0xffff000000000000ULL) | l0;
}

static uint64_t convert_tcr_to_4k(uint64_t g_tcr) {
    /* Replace TG0[15:14]=10 (16K) -> 00 (4K) and TG1[31:30]=01 (16K) -> 10 (4K).
     * Keep T0SZ, T1SZ, IPS, AS, TBI0/1, SH, ORGN, IRGN, A1, EPD0/1. Clear unsupported ARMv8.1+ upper bits.
     */
    uint64_t tcr = g_tcr & 0x0000007fffffffffULL;
    tcr &= ~((3ULL << 14) | (3ULL << 30));
    tcr |= (2ULL << 30); /* TG1 = 4 KiB */
    return tcr;
}

static uint64_t sanitize_sctlr(uint64_t g_sctlr) {
    /* Preserve ARMv8.0-A control bits; drop upper PAC/BTI bits [63:30] to avoid unknown behavior on A53. */
    return (g_sctlr & 0x3fffffffULL) | 0x30d00800ULL;
}

void shadow_mmu_init_cpu(void) {
    /* Enable EL2 1:1 cacheable identity MMU so EL2 and EL1 share coherent WB-cacheable L1/L2 D-caches. */
    uint64_t mair_el2 = 0x00000000000000ffULL; /* Attr0 = Normal WBWA, Attr1 = Device-nGnRnE */
    /* TCR_EL2: T0SZ=25 (39-bit = 512 GiB), IRGN0=WBWA, ORGN0=WBWA, SH0=IS, TG0=4K, PS=40-bit */
    uint64_t tcr_el2 = 25ULL | (1ULL << 8) | (1ULL << 10) | (3ULL << 12) | (2ULL << 16) | (1ULL << 23) | (1ULL << 31);
    __asm__ volatile("msr mair_el2, %0\nmsr tcr_el2, %1\nmsr ttbr0_el2, %2\nisb"
                     :: "r"(mair_el2), "r"(tcr_el2), "r"(EL2_L1_PA) : "memory");
    uint64_t sctlr_el2 = 0;
    __asm__ volatile("mrs %0, sctlr_el2" : "=r"(sctlr_el2));
    sctlr_el2 |= (1ULL << 0) | (1ULL << 2) | (1ULL << 12); /* M | C | I */
    __asm__ volatile("dsb sy\ntlbI alle2\ndsb sy\nisb\nmsr sctlr_el2, %0\nisb"
                     :: "r"(sctlr_el2) : "memory");

    /* Stage-2 VTCR_EL2 + VTTBR_EL2 */
    uint64_t vtcr = 25ULL | (1ULL << 6) | (1ULL << 8) | (1ULL << 10) | (3ULL << 12) | (2ULL << 16) | (1ULL << 31);
    __asm__ volatile("msr vtcr_el2, %0\nmsr vttbr_el2, %1\ndsb sy\ntlbI vmalls12e1is\ndsb sy\nisb"
                     :: "r"(vtcr), "r"(S2_L1_PA) : "memory");
}

void shadow_mmu_init(void) {
    for (unsigned c = 0; c < PI3_CPUS; ++c) spaces[c].guest_sctlr = 0x30d00800ULL;
    /* 1. Zero PT metadata + build EL2 1:1 identity map covering [0 .. 2 GiB) */
    volatile uint64_t *meta = (volatile uint64_t *)PT_META_PA;
    for (uint32_t i = 0; i < (SHADOW_POOL_PA - PT_META_PA) / 8u; ++i) meta[i] = 0ULL; /* and pool info, mirrors */

    zero_4k(EL2_L1_PA);
    zero_4k(EL2_L2_PA);
    uint64_t *el2_l1 = (uint64_t *)EL2_L1_PA;
    uint64_t *el2_l2 = (uint64_t *)EL2_L2_PA;
    el2_l1[0] = EL2_L2_PA | 3ULL;
    /* 1..2 GiB (0x40000000..0x7FFFFFFF) as 1 GiB Device-nGnRnE block for ARM-local 0x40000000 */
    el2_l1[1] = 0x40000000ULL | (1ULL << 2) | (1ULL << 10) | 1ULL;
    for (uint32_t b = 0; b < 512u; ++b) {
        uint64_t pa = (uint64_t)b << 21;
        if (pa < PI3_ARM_IO_BASE) {
            /* Normal WBWA (AttrIndx=0), SH=IS (3<<8), AF=1 (1<<10) */
            el2_l2[b] = pa | (0ULL << 2) | (3ULL << 8) | (1ULL << 10) | 1ULL;
        } else {
            /* Device-nGnRnE (AttrIndx=1), AF=1 */
            el2_l2[b] = pa | (1ULL << 2) | (1ULL << 10) | 1ULL;
        }
    }

    /* 2. Build 4 KiB-granule Stage-2 identity map */
    zero_4k(S2_L1_PA);
    zero_4k(S2_L2_PA);
    zero_4k(S2_L2_MMIO);
    uint64_t *s2_l1 = (uint64_t *)S2_L1_PA;
    uint64_t *s2_l2 = (uint64_t *)S2_L2_PA;
    uint64_t *s2_l2_hi = (uint64_t *)S2_L2_MMIO;
    s2_l1[0] = S2_L2_PA | 3ULL;
    s2_l1[1] = S2_L2_MMIO | 3ULL;
    (void)s2_l2_hi;

    for (uint32_t b = 0; b < 512u; ++b) {
        uint64_t l3_page = S2_L3_BASE + ((uint64_t)b << 12);
        s2_l2[b] = l3_page | 3ULL;
        uint64_t *pt = (uint64_t *)l3_page;
        for (uint32_t p = 0; p < 512u; ++p) {
            uint64_t pa = ((uint64_t)b << 21) | ((uint64_t)p << 12);
            if (pa < SHADOW_POOL_PA) {
                pt[p] = 0ULL;
            } else if (pa < PI3_EL2_ARENA_END) {
                /* Shadow Stage-1 pool must be readable (S2AP=RO=1) by EL1 hardware PT walks */
                pt[p] = pa | (0xFULL << 2) | (1ULL << 6) | (3ULL << 8) | (1ULL << 10) | 3ULL;
            } else if (pa < PI3_ARM_IO_BASE) {
                pt[p] = pa | (0xFULL << 2) | (3ULL << 6) | (3ULL << 8) | (1ULL << 10) | 3ULL;
            } else if (pa == PI3_VGICD_IPA || pa == PI3_VGICC_IPA || pa == (PI3_VGICC_IPA + 0x1000ULL)) {
                pt[p] = 0ULL;
            } else {
                pt[p] = pa | (0ULL << 2) | (3ULL << 6) | (1ULL << 10) | 3ULL;
            }
        }
    }

    __asm__ volatile("dsb sy" ::: "memory");
    shadow_mmu_init_cpu();
}

void shadow_mmu_sync_active_roots(void) {
    if (current_space.guest_ttbr0) {
        current_space.shadow_ttbr0 = shadow_root_for_guest(current_space.guest_ttbr0, 0u);
        __asm__ volatile("msr ttbr0_el1, %0" :: "r"(current_space.shadow_ttbr0) : "memory");
    }
    if (current_space.guest_ttbr1) {
        current_space.shadow_ttbr1 = shadow_root_for_guest(current_space.guest_ttbr1, 1u);
        __asm__ volatile("msr ttbr1_el1, %0" :: "r"(current_space.shadow_ttbr1) : "memory");
    }
    __asm__ volatile("dsb ish\ntlbI vmalle1is\ndsb ish\nisb" ::: "memory");
}

/* Read only complete tables in the matching RAM arena, never a device
 * address from a guest descriptor. Caller holds translation_lock. */
static const volatile uint64_t *user_leaf(uint64_t root, uint64_t va, int guest) {
    const unsigned bits = guest ? 11 : 9;
    const uint64_t mask = guest ? 0x0000ffffffffc000ULL : 0x0000fffffffff000ULL;
    const uint64_t low = guest ? PI3_PHYS_BASE : SHADOW_POOL_PA;
    const uint64_t end = guest ? PI3_ARM_IO_BASE : SHADOW_POOL_END;
    uint64_t table = root & mask;
    for (unsigned shift = guest ? 36 : 39; ; shift -= bits) {
        if (table < low || table >= end) return 0;
        const volatile uint64_t *entry = (const volatile uint64_t *)table + ((va >> shift) & ((1u << bits) - 1));
        if (shift == bits + 3) return entry;
        uint64_t desc = *entry;
        if ((desc & 3) != 3) return 0;
        table = desc & mask;
    }
}

/* The existing EL1 diagnostic HVC carries either an opcode and aligned PA
 * or 0xdead00<FST> and PAR_EL1. Match both fields and the shim's retry
 * classes so a real undefined word, permission fault or failed KVA lookup
 * cannot disappear from the hard fault count. */
int shadow_mmu_record_refetch(uint64_t pc, uint64_t marker, uint64_t par) {
    const unsigned fst = (par >> 1) & 63;
    /* Only the observed A53 stage-1 PAR fault format. Other syndromes,
     * including stage-2 / table-walk failures, stay on the fault path. */
    if ((pc & 3) || (pc >> 47) || par != (0x801u | (fst << 1)) || marker != (0xdead0000u | fst) ||
        fst < 4 || fst > 11) return 0;

    RefetchStats *r = &pi3_stats.refetch[cpu_index()];
    if (fst < 8) ++r->translation;
    else ++r->access_flag;
    if (r->mismatches) return 1;

    /* The two UART walks used to span guest updates by other cores. Read
     * both trees together. The original AT can still predate an update. */
    smp_lock(&translation_lock);
    r->pc = pc;
    r->par = par;
    r->guest_root = current_space.guest_ttbr0;
    r->shadow_root = current_space.shadow_ttbr0;
    const volatile uint64_t *guest = user_leaf(r->guest_root, pc, 1);
    const volatile uint64_t *shadow = user_leaf(r->shadow_root, pc & ~0x3fffULL, 0);
    r->guest_pte = guest ? *guest : 0;
    const uint64_t first = (r->guest_pte & 0x0000ffffffffc000ULL) | convert_leaf_attrs(r->guest_pte, 3);
    unsigned mismatch = 0;
    for (unsigned i = 0; i < 4; ++i) {
        r->shadow_pte[i] = shadow ? shadow[i] : 0;
        mismatch |= r->shadow_pte[i] != first + (i << 12);
    }
    if ((r->guest_pte & 3) != 3) {
        ++r->no_leaf;
        /* A disappeared mapping may legitimately fault again. A valid
         * subpage left behind by an unmap is a real discrepancy. */
        mismatch = 0;
        for (unsigned i = 0; i < 4; ++i) mismatch |= (r->shadow_pte[i] & 1);
    }
    if (mismatch) {
        ++r->mismatches;
        ++pi3_stats.cpu[cpu_index()].faults;
    }
    smp_unlock(&translation_lock);
    if (mismatch) {
        uart_puts_raw("[SHADOW-MMU] refetch mirror mismatch\n");
    } else {
        /* AT walked a missing/aged descriptor after an instruction fetch
         * succeeded. Drop stale local translations so ERET retries through
         * the normal XNU fault path. A VA-only TLBI failed to evict a warm
         * fetch at offset 0x800 under raspi3b TCG. This rare path leaves
         * other CPUs, guest access flags and permissions alone. */
        __asm__ volatile("dsb ishst\ntlbi vmalle1\ndsb ish\nisb" ::: "memory");
    }
    return 1;
}

void shadow_mmu_debug_walk_user(uint64_t va) {
    uint64_t g_l1_pa = current_space.guest_ttbr0 & 0x0000ffffffffc000ULL;
    uart_puts_raw("\n  [GWALK] g_ttbr0="); uart_hex_raw(current_space.guest_ttbr0);
    if (g_l1_pa && g_l1_pa < 0x40000000ULL) {
        uint64_t ge1 = ((const volatile uint64_t *)g_l1_pa)[(va >> 36) & 0x7ffu];
        uart_puts_raw(" gL1="); uart_hex_raw(ge1);
        if ((ge1 & 3u) == 3u) {
            uint64_t gl2_pa = ge1 & 0x0000ffffffffc000ULL;
            uint64_t ge2 = ((const volatile uint64_t *)gl2_pa)[(va >> 25) & 0x7ffu];
            uart_puts_raw(" gL2="); uart_hex_raw(ge2);
            if ((ge2 & 3u) == 3u) {
                uint64_t gl3_pa = ge2 & 0x0000ffffffffc000ULL;
                uint64_t ge3 = ((const volatile uint64_t *)gl3_pa)[(va >> 14) & 0x7ffu];
                uart_puts_raw(" gL3="); uart_hex_raw(ge3);
                uart_puts_raw(" role3="); uart_hex_raw(g_pt_meta[gl3_pa >> 14].role);
                uint32_t nz = 0;
                for (uint32_t k = 0; k < 2048u; ++k) {
                    if (((const volatile uint64_t *)gl3_pa)[k]) nz++;
                }
                uart_puts_raw(" nz3="); uart_hex_raw(nz);
                for (uint32_t k = 0; k < 2048u; ++k) {
                    uint64_t v = ((const volatile uint64_t *)gl3_pa)[k];
                    if (v) {
                        uart_puts_raw("\n    first_gL3 idx="); uart_hex_raw(k);
                        uart_puts_raw(" va="); uart_hex_raw(((va >> 25) << 25) | ((uint64_t)k << 14));
                        uart_puts_raw(" pte="); uart_hex_raw(v);
                        break;
                    }
                }
            }
        }
    }
}

static int handle_sysreg_locked(TrapFrame *tf, uint32_t iss) {
    uint32_t is_read = iss & 1u;
    uint32_t rt = (iss >> 5) & 31u;
    uint32_t op0 = (iss >> 20) & 3u;
    uint32_t op2 = (iss >> 17) & 7u;
    uint32_t op1 = (iss >> 14) & 7u;
    uint32_t crn = (iss >> 10) & 15u;
    uint32_t crm = (iss >> 1) & 15u;
    uint64_t val = (rt < 31u) ? tf->x[rt] : 0ULL;

    /* HCR_EL2.TID3: ID registers */
    if (is_read && op0 == 3u && op1 == 0u && crn == 0u) {
        uint64_t v = 0;
        if (crm == 7u && op2 == 0u) {
            /* ID_AA64MMFR0_EL1: TGran16 = 1 (bits 23:20) so XNU accepts 16K pages */
            v = 0x00101122ULL;
        } else if (crm == 4u && op2 == 0u) {
            __asm__ volatile("mrs %0, id_aa64pfr0_el1" : "=r"(v));
        } else if (crm == 4u && op2 == 1u) {
            __asm__ volatile("mrs %0, id_aa64pfr1_el1" : "=r"(v));
        } else if (crm == 6u && op2 == 0u) {
            __asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(v));
        } else if (crm == 6u && op2 == 1u) {
            __asm__ volatile("mrs %0, id_aa64isar1_el1" : "=r"(v));
        } else if (crm == 7u && op2 == 1u) {
            __asm__ volatile("mrs %0, id_aa64mmfr1_el1" : "=r"(v));
        } else if (crm == 7u && op2 == 2u) {
            __asm__ volatile("mrs %0, id_aa64mmfr2_el1" : "=r"(v));
        }
        if (rt < 31u) tf->x[rt] = v;
        tf->elr += 4;
        return 1;
    }

    if (is_read) return 0;

    if (op0 == 3u && op1 == 0u) {
        /* TCR_EL1: crn=2, crm=0, op2=2 */
        if (crn == 2u && crm == 0u && op2 == 2u) {
            uint64_t hw_tcr = convert_tcr_to_4k(val);
            __asm__ volatile("msr tcr_el1, %0\nisb" :: "r"(hw_tcr) : "memory");
            tf->elr += 4;
            return 1;
        }
        /* TTBR0_EL1: crn=2, crm=0, op2=0 */
        if (crn == 2u && crm == 0u && op2 == 0u) {
            current_space.guest_ttbr0 = val;
            if (current_space.guest_sctlr & 1ULL) {
                current_space.shadow_ttbr0 = shadow_root_for_guest(val, 0u);
                __asm__ volatile("msr ttbr0_el1, %0\nisb" :: "r"(current_space.shadow_ttbr0) : "memory");
            }
            tf->elr += 4;
            return 1;
        }
        /* TTBR1_EL1: crn=2, crm=0, op2=1 */
        if (crn == 2u && crm == 0u && op2 == 1u) {
            current_space.guest_ttbr1 = val;
            if (current_space.guest_sctlr & 1ULL) {
                current_space.shadow_ttbr1 = shadow_root_for_guest(val, 1u);
                __asm__ volatile("msr ttbr1_el1, %0\nisb" :: "r"(current_space.shadow_ttbr1) : "memory");
            }
            tf->elr += 4;
            return 1;
        }
        /* MAIR_EL1: crn=10, crm=2, op2=0 */
        if (crn == 10u && crm == 2u && op2 == 0u) {
            __asm__ volatile("msr mair_el1, %0\nisb" :: "r"(val) : "memory");
            tf->elr += 4;
            return 1;
        }
        /* SCTLR_EL1: crn=1, crm=0, op2=0 */
        if (crn == 1u && crm == 0u && op2 == 0u) {
            uint64_t was_on = current_space.guest_sctlr & 1ULL;
            current_space.guest_sctlr = val;
            if ((val & 1ULL) && !was_on) {
                shadow_mmu_sync_active_roots();
            }
            uint64_t hw_sctlr = sanitize_sctlr(val);
            __asm__ volatile("dsb ish\nmsr sctlr_el1, %0\nisb" :: "r"(hw_sctlr) : "memory");
            if ((val & 1ULL) != was_on) {
                /* HCR_EL2.DC is for the MMU-off phase only (see el2_setup_cpu) and overrides SCTLR_EL1.M. */
                uint64_t hcr = 0;
                __asm__ volatile("mrs %0, hcr_el2" : "=r"(hcr));
                hcr = (val & 1ULL) ? hcr & ~(1ULL << 12) : hcr | (1ULL << 12);
                __asm__ volatile("msr hcr_el2, %0\nisb\ntlbi vmalle1is\ndsb ish\nisb" :: "r"(hcr) : "memory");
            }
            tf->elr += 4;
            return 1;
        }
        /* CONTEXTIDR_EL1 / AMAIR_EL1 / AFSR0/1_EL1 / ESR_EL1 */
        if (crn == 5u && crm == 2u && op2 == 0u) {
            __asm__ volatile("msr esr_el1, %0\nisb" :: "r"(val) : "memory");
            tf->elr += 4;
            return 1;
        }
        if (crn == 13u && crm == 0u && op2 == 1u) {
            __asm__ volatile("msr contextidr_el1, %0\nisb" :: "r"(val) : "memory");
            tf->elr += 4;
            return 1;
        }
        if ((crn == 10u && crm == 3u && op2 == 0u) || (crn == 5u && crm == 1u)) {
            tf->elr += 4;
            return 1;
        }
    }
    return 0;
}

static void sync_guest_pt_entry_at(uint64_t fault_pa) {
    const uint64_t pt_pa = fault_pa & ~0x3fffULL;
    GuestPtMeta meta = g_pt_meta[fault_pa >> 14];
    uint32_t pte_idx = (uint32_t)((fault_pa & 0x3fffULL) >> 3);
    uint64_t val = *(const volatile uint64_t *)(fault_pa & ~7ULL);
    if (meta.role == PT_NONE) return;
    if (meta.role == PT_L3) {
        sync_guest_l3_entry(pt_pa, (uint64_t)meta.va_hi36 << 25, pte_idx, val);
        /* The guest invalidates a changed page itself (guest_tlbi()). */
        __asm__ volatile("dsb ish" ::: "memory");
        return;
    }

    /* Usually one root; a shared table is mirrored into every root that links it. */
    const int every = meta.shared || meta.role == PT_L1;
    for (uint32_t slot = every ? 0u : meta.root_slot; slot < (every ? g_root_count : meta.root_slot + 1u); ++slot) {
        if (!pt_linked(slot, pt_pa, meta.role, meta.va_hi36)) continue;
        if (meta.role == PT_L1) sync_guest_l1_entry((uint8_t)slot, pte_idx, val);
        else sync_guest_l2_entry((uint8_t)slot, (uint64_t)meta.va_hi36 << 36, pte_idx, val);
    }

    /* Tables and blocks we took away are ours to flush: the guest's own invalidation by address would only cover part
     * of them. */
    __asm__ volatile("dsb ish" ::: "memory");
    flush_removed();
}

/* Write one tracked entry. An unchanged value must not be synced: that takes a table's mappings down for a moment,
 * and another CPU may be using them. */
static void store_guest_entry(uint64_t pa, uint64_t val) {
    volatile uint64_t *const p = (volatile uint64_t *)pa;
    if (*p == val) return;
    *p = val;
    sync_guest_pt_entry_at(pa);
}

static void lse_hvc_locked(TrapFrame *tf) {
    uint64_t ipa = tf->x[1];
    uint64_t meta = tf->x[2];
    uint32_t bytes = (uint32_t)(meta & 0xffu);
    uint32_t kind = (uint32_t)((meta >> 8) & 0xffu);
    uint32_t opc = (uint32_t)((meta >> 16) & 0xffu);
#if PI3_CPUS > 1
    if (bytes == 0 || bytes > 8 || (bytes & (bytes-1)) || kind > 2 || (kind == 2 && bytes < 4) ||
        (ipa & ((kind == 2 ? 2u : 1u)*bytes-1u)) || ipa < PI3_PHYS_BASE || ipa >= PI3_PANIC_PA) {
        ++pi3_stats.cpu[cpu_index()].faults;
        uart_puts_raw("[PI3-SMP] unsupported EL1 atomic "); uart_hex_raw(ipa);
        for (;;) __asm__ volatile("wfe");
    }
#endif
    if (ipa >= 0x40000000ULL || bytes == 0u || bytes > 8u) {
        tf->x[0] = 0ULL;
        tf->x[1] = 0ULL;
        return;
    }
    if (g_pt_meta[ipa >> 14].role != PT_NONE) (void)release_if_dead(ipa & ~0x3fffULL);
    const volatile uint64_t *const entry = (const volatile uint64_t *)(ipa & ~7ULL);
    const uint64_t before = *entry;
    if (kind == 2u) {
        const volatile uint64_t *const second = (const volatile uint64_t *)((ipa + bytes) & ~7ULL);
        const int in_page = (ipa & 0x3fffULL) + bytes < 0x4000ULL;
        const uint64_t before2 = in_page ? *second : 0ULL;
        uint64_t old0 = 0, old1 = 0;
        pi3_lse_casp_split((volatile void *)ipa, (volatile void *)ipa, bytes * 2u, bytes,
                           tf->x[3], tf->x[4], tf->x[5], tf->x[6], &old0, &old1);
        if (*entry != before) sync_guest_pt_entry_at(ipa);
        if (in_page && *second != before2) sync_guest_pt_entry_at(ipa + bytes);
        tf->x[0] = old0;
        tf->x[1] = old1;
        return;
    }
    uint64_t old_v = (kind == 0u)
        ? pi3_lse_cas_split((volatile void *)ipa, (volatile void *)ipa, bytes, bytes, tf->x[3], tf->x[4])
        : pi3_lse_rmw_split((volatile void *)ipa, (volatile void *)ipa, bytes, bytes, opc, tf->x[3]);
    if (*entry != before) sync_guest_pt_entry_at(ipa);
    tf->x[0] = old_v;
}

static uint32_t read_guest_el1_insn(uint64_t elr) {
    uint64_t par = 1;
    __asm__ volatile("at s1e1r, %1\nisb\nmrs %0, par_el1" : "=r"(par) : "r"(elr) : "memory");
    if (par & 1ULL) return 0u;
    uint64_t pc_ipa = (par & 0x0000fffffffff000ULL) | (elr & 0xfffULL);
    if (pc_ipa >= 0x40000000ULL) return 0u;
    return *(const volatile uint32_t *)pc_ipa;
}

static int handle_s2_dabt_locked(TrapFrame *tf, uint64_t esr, uint64_t far, uint64_t hpfar) {
    uint32_t dfsc = (uint32_t)(esr & 0x3fu);
    uint32_t wnr = (uint32_t)((esr >> 6) & 1u);
    uint64_t ipa = ((hpfar >> 4) << 12) | (far & 0xfffULL);

    /* Only handle Stage-2 permission fault on writes to tracked guest PT pages */
    if (!wnr || (dfsc >> 2) != 0x3u || ipa >= 0x40000000ULL) return 0;

    uint32_t meta_idx = (uint32_t)(ipa >> 14);
    if (g_pt_meta[meta_idx].role == PT_NONE || release_if_dead(ipa & ~0x3fffULL)) {
        s2_make_writable(ipa & ~0xfffULL);
        if (g_step.active) tf->spsr |= 1ULL << 21; /* SPSR.SS = 1: the store being stepped has yet to run */
        return 1;
    }

    uint32_t isv = (uint32_t)((esr >> 24) & 1u);
    uint32_t sas = (uint32_t)((esr >> 22) & 3u);
    uint32_t srt = (uint32_t)((esr >> 16) & 31u);
    if (isv && sas == 3u && (ipa & 7ULL) == 0ULL) {
        store_guest_entry(ipa, (srt < 31u) ? tf->x[srt] : 0ULL);
        tf->elr += 4;
        return 1;
    }

    uint32_t insn = read_guest_el1_insn(tf->elr);
    /* Fast path STLR Xt, [Xn|SP] (reports ISV=0 in ESR_EL2 on Cortex-A53) */
    if ((insn & 0xfffffc00u) == 0xc89ffc00u && (ipa & 7ULL) == 0ULL) {
        uint32_t rt = insn & 31u;
        uint64_t val = (rt < 31u) ? tf->x[rt] : 0ULL;
        __asm__ volatile("dmb ish" ::: "memory");
        store_guest_entry(ipa, val);
        tf->elr += 4;
        return 1;
    }

    /* Exclusive stores (STXR/STLXR/STXP/STLXP): ERET clears the exclusive monitor,
     * so failing cleanly lets lse_el1.c fall back to HVC 0x77770010 atomic in EL2. */
    if ((insn & 0x3fe07c00u) == 0x08007c00u || (insn & 0xbfe00000u) == 0x88200000u) {
        uint32_t ws = (insn >> 16) & 31u;
        if (ws < 31u) tf->x[ws] = 1ULL;
        tf->elr += 4;
        return 1;
    }

#if PI3_CPUS > 1
    /* Never open a shared stage-2 page for a single CPU's software step. */
    if ((insn & 0xffffffe0u) == 0xd50b7420u) {
        uint64_t base = ipa & ~63ULL;
        for (unsigned i = 0; i < 8; ++i) store_guest_entry(base + i * 8, 0);
        tf->elr += 4;
        return 1;
    }
    unsigned rn = (insn >> 5) & 31u;
    if ((insn & 0xffe00400u) == 0xf8000400u && !(ipa & 7) && rn != 31 && rn != (insn & 31u)) {
        unsigned rt = insn & 31u;
        store_guest_entry(ipa, rt < 31 ? tf->x[rt] : 0);
        tf->x[rn] += (int32_t)(insn << 11) >> 23;
        tf->elr += 4;
        return 1;
    }
    if ((insn & 0xfe400000u) == 0xa8000000u && !(ipa & 7) && (ipa & 4095) <= 4080) {
        unsigned mode = (insn >> 23) & 3u, rt = insn & 31u, rt2 = (insn >> 10) & 31u;
        const int64_t offset = ((int32_t)(insn << 10) >> 25) * 8;
        /* The fault can be on the second half of a pair that straddles two pages: then far is not where it starts. */
        const int starts_here = rn != 31 && ((tf->x[rn] + (mode == 1u ? 0 : offset)) ^ far) << 8 == 0;
        if (!starts_here || ((mode & 1) && (rn == rt || rn == rt2))) {
            ++pi3_stats.cpu[cpu_index()].faults;
            uart_puts_raw("[PI3-SMP] unsupported protected pair "); uart_hex_raw(insn);
            return 0;
        }
        const uint64_t second = rt2 < 31 ? tf->x[rt2] : 0;
        store_guest_entry(ipa, rt < 31 ? tf->x[rt] : 0);
        store_guest_entry(ipa + 8, second);
        if (mode & 1) tf->x[rn] += offset;
        tf->elr += 4;
        return 1;
    }
    ++pi3_stats.cpu[cpu_index()].faults;
    uart_puts_raw("[PI3-SMP] unsupported protected store "); uart_hex_raw(insn);
    return 0;
#endif
    /* Complex store (STP, post-index, DC ZVA): single-step one instruction at EL1 */
    if (g_step.active) {
        /* The stepped store went on into the next page and faulted there too. It is still being stepped, so the
         * debug registers already hold the step state; saving them now would leave stepping on for good. */
        if (g_step.faults >= 2u) return 0;
        g_step.fault_pa[g_step.faults++] = ipa;
        s2_set_4k_ap(ipa & ~0xfffULL, 3ULL);
        tf->spsr |= 1ULL << 21; /* SPSR.SS = 1 */
        return 1;
    }
    uint64_t mdcr = 0, mdscr = 0;
    __asm__ volatile("mrs %0, mdcr_el2" : "=r"(mdcr));
    __asm__ volatile("mrs %0, mdscr_el1" : "=r"(mdscr));
    g_step.active = 1;
    g_step.is_dczva = ((insn & 0xffffffe0u) == 0xd50b7420u) ? 1u : 0u;
    g_step.fault_pa[0] = ipa;
    g_step.faults = 1;
    g_step.saved_mdcr = mdcr;
    g_step.saved_mdscr = mdscr;
    g_step.saved_spsr_mask = tf->spsr & (0xfULL << 6);

    s2_set_4k_ap(ipa & ~0xfffULL, 3ULL);
    __asm__ volatile("msr mdcr_el2, %0" :: "r"(mdcr | (1ULL << 8)) : "memory");   /* TDE = 1 */
    __asm__ volatile("msr mdscr_el1, %0" :: "r"(mdscr | (1ULL << 0)) : "memory"); /* SS = 1 */
    tf->spsr |= (1ULL << 21) | (0xfULL << 6); /* SPSR.SS = 1, mask DAIF during step */
    return 1;
}

int shadow_mmu_handle_step(TrapFrame *tf) {
    if (!g_step.active) return 0;
    g_step.active = 0;
    __asm__ volatile("msr mdcr_el2, %0" :: "r"(g_step.saved_mdcr) : "memory");
    __asm__ volatile("msr mdscr_el1, %0" :: "r"(g_step.saved_mdscr) : "memory");
    tf->spsr = (tf->spsr & ~((1ULL << 21) | (0xfULL << 6))) | g_step.saved_spsr_mask;

    for (uint32_t k = 0; k < g_step.faults; ++k) {
        /* DC ZVA writes 64 bytes; the largest store pair, STP Qt1, Qt2, writes 32, or 5 entries if unaligned.
         * Syncing an entry that was not written changes nothing. */
        const uint64_t pa = g_step.is_dczva ? g_step.fault_pa[k] & ~63ULL : g_step.fault_pa[k] & ~7ULL;
        const uint32_t entries = g_step.is_dczva ? 8u : 5u;
        s2_set_4k_ap(pa & ~0xfffULL, 1ULL);
        for (uint32_t i = 0; i < entries && (pa & 0xfffULL) + i * 8ULL < 0x1000ULL; ++i)
            sync_guest_pt_entry_at(pa + i * 8ULL);
    }
    return 1;
}

/* HCR_EL2.TTLB: the guest's TLBI instructions, made to reach every CPU. One of its pages is four of ours. Needs no lock. */
static void guest_tlbi(uint64_t val, uint32_t op2) {
    __asm__ volatile("dsb ishst" ::: "memory");
    if (op2 == 2u) {
        __asm__ volatile("tlbi aside1is, %0" :: "r"(val) : "memory");
    } else if (op2 & 1u) {
        val &= ~((0xfULL << 44) | 3ULL); /* the level hint is for its page size */
        for (uint64_t page = val; page < val + 4u; ++page) {
            if (op2 & 2u) __asm__ volatile("tlbi vaae1is, %0" :: "r"(page) : "memory");
            else __asm__ volatile("tlbi vae1is, %0" :: "r"(page) : "memory");
        }
    } else {
        __asm__ volatile("tlbi vmalle1is" ::: "memory");
    }
    __asm__ volatile("dsb ish\nisb" ::: "memory");
}

int shadow_mmu_handle_sysreg(TrapFrame *tf, uint32_t iss) {
    if (!(iss & 1u) && ((iss >> 20) & 3u) == 1u && ((iss >> 10) & 15u) == 8u) {
        const uint32_t rt = (iss >> 5) & 31u;
        guest_tlbi(rt < 31u ? tf->x[rt] : 0ULL, ((iss >> 14) & 7u) ? 0u : (iss >> 17) & 7u);
        tf->elr += 4;
        return 1;
    }
    smp_lock(&translation_lock);
    int handled = handle_sysreg_locked(tf, iss);
    smp_unlock(&translation_lock);
    return handled;
}

int shadow_mmu_handle_s2_dabt(TrapFrame *tf, uint64_t esr, uint64_t far, uint64_t hpfar) {
    smp_lock(&translation_lock);
    int handled = handle_s2_dabt_locked(tf, esr, far, hpfar);
    smp_unlock(&translation_lock);
    return handled;
}

void shadow_mmu_lse_hvc(TrapFrame *tf) {
    smp_lock(&translation_lock);
    lse_hvc_locked(tf);
    smp_unlock(&translation_lock);
}
