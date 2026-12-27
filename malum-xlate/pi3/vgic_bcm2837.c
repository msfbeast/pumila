/* SPDX-License-Identifier: MIT */
/* Software GICv2 virtualizer & BCM2837 ARM-local timer IRQ bridge for Raspberry Pi 3 EL2. */
#include "vgic_bcm2837.h"
#include "smp.h"

#define VGIC_NUM_IRQS   128u
#define VGIC_NUM_WORDS  (VGIC_NUM_IRQS / 32u)
#define HCR_VI          (1ULL << 7)

#define ARM_LOCAL_TIMER_CTRL(cpu) (*(volatile uint32_t *)(PI3_ARM_LOCAL_PA + 0x40ULL + 4ULL * (cpu)))
#define ARM_LOCAL_IRQ_SRC(cpu)    (*(volatile uint32_t *)(PI3_ARM_LOCAL_PA + 0x60ULL + 4ULL * (cpu)))
#define BCM_TIMER_CNTVIRQ_BIT     (1u << 3)
#define PPI_VTIMER_ID             27u

/* BCM2836 local mailbox 0 is a doorbell. Pending SGIs and their
 * sources live under gic_lock, not in the mailbox. */
#define MAILBOX_CTRL(c) (*(volatile uint32_t *)(PI3_ARM_LOCAL_PA + 0x50 + 4*(c)))
#define MAILBOX_SET(c) (*(volatile uint32_t *)(PI3_ARM_LOCAL_PA + 0x80 + 16*(c)))
#define MAILBOX_CLEAR(c) (*(volatile uint32_t *)(PI3_ARM_LOCAL_PA + 0xc0 + 16*(c)))

static unsigned gic_lock;
static uint32_t distributor;
static struct {
    uint8_t sources[16];
    uint32_t igroupr[VGIC_NUM_WORDS];
    uint32_t isenabler[VGIC_NUM_WORDS];
    uint32_t ispendr[VGIC_NUM_WORDS];
    uint32_t isactiver[VGIC_NUM_WORDS];
    uint8_t  ipriorityr[VGIC_NUM_IRQS];
    uint8_t  itargetsr[VGIC_NUM_IRQS];
    uint32_t icfgr[8];
    uint32_t gicc_ctlr;
    uint32_t gicc_pmr;
    uint32_t gicc_bpr;
} banks[PI3_CPUS];
#define local banks[cpu_index()]
/* IDs 32+ have one shared distributor bank. Only private IRQs are
 * physically wired on this target. */
#define IRQ_BANK(id) banks[(id) < 32u ? cpu_index() : 0u]

static void change_sources(unsigned cpu, unsigned id, unsigned sources, int set) {
    uint8_t *pending = &banks[cpu].sources[id];
    if (set) *pending |= sources & ((1u << PI3_CPUS) - 1);
    else *pending &= ~sources;
    if (*pending) banks[cpu].ispendr[0] |= 1u << id;
    else banks[cpu].ispendr[0] &= ~(1u << id);
}

static uint32_t highest_pending_irq(void) {
    if ((distributor & 3u) == 0u || (local.gicc_ctlr & 3u) == 0u) {
        return 1023u;
    }
    uint32_t best_id = 1023u;
    uint32_t best_prio = local.gicc_pmr & 0xffu;
    for (uint32_t w = 0; w < VGIC_NUM_WORDS; ++w) {
        uint32_t ready = IRQ_BANK(w * 32u).ispendr[w] & IRQ_BANK(w * 32u).isenabler[w] & ~IRQ_BANK(w * 32u).isactiver[w];
        while (ready != 0u) {
            uint32_t bit = (uint32_t)__builtin_ctz(ready);
            ready &= ~(1u << bit);
            uint32_t id = w * 32u + bit;
            if (id >= 32 && !(banks[0].itargetsr[id] & (1u << cpu_index()))) continue;
            uint32_t prio = IRQ_BANK(id).ipriorityr[id];
            if (prio < best_prio || (prio == best_prio && id < best_id)) {
                best_id = id;
                best_prio = prio;
            }
        }
    }
    return best_id;
}

void vgic_sync_hcr_vi(void) {
    uint64_t hcr = 0;
    __asm__ volatile("mrs %0, hcr_el2" : "=r"(hcr));
    if (highest_pending_irq() < 1020u) {
        hcr |= HCR_VI;
    } else {
        hcr &= ~HCR_VI;
    }
    __asm__ volatile("msr hcr_el2, %0\nisb" :: "r"(hcr) : "memory");
}

void vgic_init(void) {
    distributor = 0u;
    vgic_init_cpu();
}

void vgic_init_cpu(void) {
    smp_lock(&gic_lock);
    for (uint32_t i = 0; i < VGIC_NUM_WORDS; ++i) {
        local.igroupr[i] = 0xffffffffu;
        local.isenabler[i] = (i == 0u) ? 0x0000ffffu : 0u; /* SGIs enabled */
        local.ispendr[i] = 0u;
        local.isactiver[i] = 0u;
    }
    for (uint32_t i = 0; i < VGIC_NUM_IRQS; ++i) {
        local.ipriorityr[i] = 0u;
        local.itargetsr[i] = 1u << cpu_index();
    }
    for (uint32_t i = 0; i < 8u; ++i) local.icfgr[i] = 0u;
    local.gicc_ctlr = 0u;
    local.gicc_pmr = 0xffu;
    local.gicc_bpr = 3u;
    if (PI3_CPUS > 1) MAILBOX_CTRL(cpu_index()) = 1;
    ARM_LOCAL_TIMER_CTRL(cpu_index()) = 0u;
    __asm__ volatile("dsb sy\nisb" ::: "memory");
    smp_unlock(&gic_lock);
}

void vgic_handle_phys_irq(void) {
    smp_lock(&gic_lock);
    uint32_t src = ARM_LOCAL_IRQ_SRC(cpu_index());
    if (PI3_CPUS > 1 && (src & (1u << 4))) {
        MAILBOX_CLEAR(cpu_index()) = 1;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    if (src & BCM_TIMER_CNTVIRQ_BIT) {
        /* Mask physical CNTVIRQ until XNU EOIs PPI 27 to prevent EL2 IRQ storm on level-high CNTV. */
        ARM_LOCAL_TIMER_CTRL(cpu_index()) &= ~BCM_TIMER_CNTVIRQ_BIT;
        __asm__ volatile("dsb sy\nisb" ::: "memory");
        local.ispendr[0] |= (1u << PPI_VTIMER_ID);
    }
    vgic_sync_hcr_vi();
    smp_unlock(&gic_lock);
}

static uint32_t vgic_read_word(uint64_t ipa) {
    if (ipa >= PI3_VGICD_IPA && ipa < PI3_VGICD_IPA + 0x1000ULL) {
        uint32_t off = (uint32_t)(ipa - PI3_VGICD_IPA);
        uint32_t w = (off & 0x7fu) >> 2;
        if (off == 0x000u) return distributor;
        if (off == 0x004u) return ((PI3_MAX_CPUS - 1u) << 5) | 3u;
        if (off == 0x008u) return 0x0102043bu;
        if (off >= 0x080u && off < 0x090u) return IRQ_BANK(w * 32u).igroupr[w];
        if (off >= 0x100u && off < 0x110u) return IRQ_BANK(w * 32u).isenabler[w];
        if (off >= 0x180u && off < 0x190u) return IRQ_BANK(w * 32u).isenabler[w];
        if (off >= 0x200u && off < 0x210u) return IRQ_BANK(w * 32u).ispendr[w];
        if (off >= 0x280u && off < 0x290u) return IRQ_BANK(w * 32u).ispendr[w];
        if (off >= 0x300u && off < 0x310u) return IRQ_BANK(w * 32u).isactiver[w];
        if (off >= 0x380u && off < 0x390u) return IRQ_BANK(w * 32u).isactiver[w];
        if (off >= 0x400u && off < 0x480u) {
            uint32_t b = (off - 0x400u) & ~3u;
            return (uint32_t)IRQ_BANK(b).ipriorityr[b] | ((uint32_t)IRQ_BANK(b + 1u).ipriorityr[b + 1u] << 8) |
                   ((uint32_t)IRQ_BANK(b + 2u).ipriorityr[b + 2u] << 16) | ((uint32_t)IRQ_BANK(b + 3u).ipriorityr[b + 3u] << 24);
        }
        if (off >= 0x800u && off < 0x880u) {
            uint32_t b = (off - 0x800u) & ~3u;
            return (uint32_t)IRQ_BANK(b).itargetsr[b] | ((uint32_t)IRQ_BANK(b + 1u).itargetsr[b + 1u] << 8) |
                   ((uint32_t)IRQ_BANK(b + 2u).itargetsr[b + 2u] << 16) | ((uint32_t)IRQ_BANK(b + 3u).itargetsr[b + 3u] << 24);
        }
        if (off >= 0xC00u && off < 0xC20u) return IRQ_BANK((off - 0xC00u) * 4u).icfgr[(off - 0xC00u) >> 2];
        if (off >= 0xf10u && off < 0xf30u) {
            uint32_t v = 0;
            for (unsigned i = 0; i < 4; i++) v |= (uint32_t)local.sources[(off & 12u) + i] << (8*i);
            return v;
        }
        return 0u;
    }

    uint32_t off = (uint32_t)(ipa - PI3_VGICC_IPA);
    if (off == 0x000u) return local.gicc_ctlr;
    if (off == 0x004u) return local.gicc_pmr;
    if (off == 0x008u) return local.gicc_bpr;
    if (off == 0x00cu) {
        uint32_t id = highest_pending_irq();
        if (id < 1020u) {
            uint32_t w = id >> 5;
            uint32_t mask = 1u << (id & 31u);
            if (id == PPI_VTIMER_ID) ++pi3_stats.cpu[cpu_index()].timers;
            if (id < 16 && local.sources[id]) {
                unsigned source = __builtin_ctz(local.sources[id]);
                ++pi3_stats.cpu[cpu_index()].sgi_from[source];
                change_sources(cpu_index(), id, 1u << source, 0);
                id |= source << 10;
            } else IRQ_BANK(w * 32u).ispendr[w] &= ~mask;
            IRQ_BANK(w * 32u).isactiver[w] |= mask;
            vgic_sync_hcr_vi();
        }
        return id;
    }
    if (off == 0x018u) return highest_pending_irq();
    if (off == 0x0fcu) return 0x0102143bu;
    return 0u;
}

static void vgic_write_val(uint64_t ipa, uint32_t val, uint32_t sas) {
    if (ipa >= PI3_VGICD_IPA && ipa < PI3_VGICD_IPA + 0x1000ULL) {
        uint32_t off = (uint32_t)(ipa - PI3_VGICD_IPA);
        uint32_t bytes = 1u << sas;
        if (off >= 0x400u && off < 0x480u) {
            uint32_t base = off - 0x400u;
            for (uint32_t i = 0; i < bytes && base + i < VGIC_NUM_IRQS; ++i) {
                IRQ_BANK(base + i).ipriorityr[base + i] = (uint8_t)(val >> (8u * i));
            }
            vgic_sync_hcr_vi();
            return;
        }
        if (off >= 0x800u && off < 0x880u) {
            uint32_t base = off - 0x800u;
            for (uint32_t i = 0; i < bytes && base + i < VGIC_NUM_IRQS; ++i) {
                if (base + i >= 32u) IRQ_BANK(base + i).itargetsr[base + i] = (uint8_t)(val >> (8u * i));
            }
            return;
        }
        if (off >= 0xf10u && off < 0xf30u) {
            for (unsigned i = 0; i < bytes; i++)
                change_sources(cpu_index(), (off & 15u) + i, (val >> (8*i)) & 255u, off >= 0xf20u);
            vgic_sync_hcr_vi();
            return;
        }
        uint32_t w = (off & 0x7fu) >> 2;
        if (off == 0x000u) {
            distributor = val & 3u;
        } else if (off >= 0x080u && off < 0x090u) {
            IRQ_BANK(w * 32u).igroupr[w] = val;
        } else if (off >= 0x100u && off < 0x110u) {
            IRQ_BANK(w * 32u).isenabler[w] |= val;
            if (w == 0u && (val & (1u << PPI_VTIMER_ID))) {
                ARM_LOCAL_TIMER_CTRL(cpu_index()) |= BCM_TIMER_CNTVIRQ_BIT;
                __asm__ volatile("dsb sy\nisb" ::: "memory");
            }
        } else if (off >= 0x180u && off < 0x190u) {
            IRQ_BANK(w * 32u).isenabler[w] &= ~(val & ((w == 0u) ? ~0xffffu : ~0u));
            if (w == 0u && (val & (1u << PPI_VTIMER_ID))) {
                ARM_LOCAL_TIMER_CTRL(cpu_index()) &= ~BCM_TIMER_CNTVIRQ_BIT;
                __asm__ volatile("dsb sy\nisb" ::: "memory");
            }
        } else if (off >= 0x200u && off < 0x210u) {
            IRQ_BANK(w * 32u).ispendr[w] |= val;
        } else if (off >= 0x280u && off < 0x290u) {
            IRQ_BANK(w * 32u).ispendr[w] &= ~val;
        } else if (off >= 0x300u && off < 0x310u) {
            IRQ_BANK(w * 32u).isactiver[w] |= val;
        } else if (off >= 0x380u && off < 0x390u) {
            IRQ_BANK(w * 32u).isactiver[w] &= ~val;
        } else if (off >= 0xC00u && off < 0xC20u) {
            IRQ_BANK((off - 0xC00u) * 4u).icfgr[(off - 0xC00u) >> 2] = val;
        } else if (off == 0xF00u) {
            uint32_t filter = (val >> 24) & 3u;
            uint32_t target = (val >> 16) & 0xffu;
            if (filter == 1) target = ~(1u << cpu_index());
            if (filter == 2) target = 1u << cpu_index();
            if (filter == 3) return;
            for (unsigned c = 0; c < PI3_CPUS; c++) {
                if (!(target & (1u << c))) continue;
                change_sources(c, val & 15u, 1u << cpu_index(), 1);
                if (c != cpu_index()) {
                    __asm__ volatile("dsb sy" ::: "memory");
                    MAILBOX_SET(c) = 1;
                    __asm__ volatile("dsb sy" ::: "memory");
                }
            }
        }
        vgic_sync_hcr_vi();
        return;
    }

    uint32_t off = (uint32_t)(ipa - PI3_VGICC_IPA);
    if (off == 0x000u) {
        local.gicc_ctlr = val & 0x7ffu;
    } else if (off == 0x004u) {
        local.gicc_pmr = val & 0xffu;
    } else if (off == 0x008u) {
        local.gicc_bpr = val & 7u;
    } else if (off == 0x010u || off == 0x1000u) {
        uint32_t id = val & 0x3ffu;
        if (id < VGIC_NUM_IRQS) {
            IRQ_BANK(id).isactiver[id >> 5] &= ~(1u << (id & 31u));
            if (id == PPI_VTIMER_ID && (local.isenabler[0] & (1u << PPI_VTIMER_ID))) {
                ARM_LOCAL_TIMER_CTRL(cpu_index()) |= BCM_TIMER_CNTVIRQ_BIT;
                __asm__ volatile("dsb sy\nisb" ::: "memory");
            }
        }
    }
    vgic_sync_hcr_vi();
}

int vgic_handle_mmio(TrapFrame *tf, uint64_t ipa, uint64_t esr) {
    if (ipa < PI3_VGICD_IPA || ipa >= PI3_VGICC_IPA + 0x2000ULL) return 0;
    uint32_t isv = (uint32_t)((esr >> 24) & 1u);
    uint32_t sas = (uint32_t)((esr >> 22) & 3u);
    uint32_t wnr = (uint32_t)((esr >> 6) & 1u);
    uint32_t srt = (uint32_t)((esr >> 16) & 31u);
    if (!isv) {
        tf->elr += 4;
        return 1;
    }
    if (sas > 2 || (ipa & ((1u << sas) - 1))) return 0;
    smp_lock(&gic_lock);
    if (wnr) {
        uint32_t val = (srt < 31u) ? (uint32_t)tf->x[srt] : 0u;
        vgic_write_val(ipa, val, sas);
    } else {
        uint32_t v = vgic_read_word(ipa & ~3ULL);
        uint32_t shift = (uint32_t)(ipa & 3ULL) * 8u;
        v >>= shift;
        if (sas == 0u) v &= 0xffu;
        else if (sas == 1u) v &= 0xffffu;
        if (srt < 31u) tf->x[srt] = (uint64_t)v;
    }
    smp_unlock(&gic_lock);
    tf->elr += 4;
    return 1;
}
