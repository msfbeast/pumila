/* SPDX-License-Identifier: MIT */
/* BCM2837 (Raspberry Pi 3 / Cortex-A53) EL2 micro-hypervisor for macOS 27.2.1 vma2. */
#include <stdint.h>
#include "pi3_layout.h"
#include "shadow_mmu.h"
#include "vgic_bcm2837.h"
#include "bcm2837_hw.h"
#include "sd_disk.h"
#include "card_log.h"
#include "profile.h"
#include "smp.h"

#define HCR_VM    (1ULL << 0)
#define HCR_IMO   (1ULL << 4)
#define HCR_VI    (1ULL << 7)
#define HCR_DC    (1ULL << 12)
#define HCR_TID3  (1ULL << 18)
#define HCR_TSC   (1ULL << 19)
#define HCR_TIDCP (1ULL << 20)
#define HCR_TTLB  (1ULL << 25)
#define HCR_TVM   (1ULL << 26)
#define HCR_RW    (1ULL << 31)

static void uart_putc(char c) {
    volatile uint32_t *dr = (volatile uint32_t *)(PI3_UART0_PA + 0x00ULL);
    volatile uint32_t *fr = (volatile uint32_t *)(PI3_UART0_PA + 0x18ULL);
    while (*fr & (1u << 5)) {}
    *dr = (uint32_t)(unsigned char)c;
    bcm_screen_putc(c);
    card_log_putc(c);
}

void uart_puts_raw(const char *s) {
    while (*s) {
        if (*s == '\n') uart_putc('\r');
        uart_putc(*s++);
    }
}

void uart_hex_raw(uint64_t v) {
    static const char h[] = "0123456789abcdef";
    uart_puts_raw("0x");
    for (int i = 60; i >= 0; i -= 4) uart_putc(h[(v >> i) & 0xf]);
}

static void el2_setup_cpu(uint64_t cpu_id) {
    uint64_t midr = 0;
    __asm__ volatile("mrs %0, midr_el1" : "=r"(midr));
    uint64_t hcr = HCR_RW | HCR_VM | HCR_IMO | HCR_TVM | HCR_TTLB | HCR_TID3 | HCR_TIDCP | HCR_TSC;
    /* Until the guest turns its MMU on, make its accesses cacheable. EL2 maps the same RAM cacheable, so it could
     * otherwise hold stale copies of the page tables the guest builds. shadow_mmu.c clears this. */
    hcr |= HCR_DC;
    __asm__ volatile("msr hcr_el2, %0" :: "r"(hcr));
    __asm__ volatile("msr cnthctl_el2, %0" :: "r"(3ULL));
    __asm__ volatile("msr cntvoff_el2, %0" :: "r"(0ULL));
    __asm__ volatile("msr cptr_el2, %0" :: "r"(0x33ffULL));
    /* Reset leaves these unknown, and the OS lock on: that would mask the software steps shadow_mmu.c relies on. */
    __asm__ volatile("mrs x9, pmcr_el0\nubfx x9, x9, #11, #5\nmsr mdcr_el2, x9" ::: "x9");
    __asm__ volatile("msr hstr_el2, xzr\nmsr mdscr_el1, xzr\nmsr oslar_el1, xzr");
    __asm__ volatile("msr vpidr_el2, %0" :: "r"(midr));
    __asm__ volatile("msr vmpidr_el2, %0" :: "r"(0x80000000ULL | cpu_id));
    __asm__ volatile("msr sctlr_el1, %0" :: "r"(0x30d00800ULL));
    __asm__ volatile("msr cpacr_el1, %0" :: "r"(3ULL << 20));
    __asm__ volatile("isb");
}

Pi3Stats pi3_stats;

extern void enter_el1_kernel(uint64_t entry_pa, uint64_t x0_arg);

#ifdef PI3_SECONDARY_PROBE
/* QEMU raspi3b waits at 0x300 for the armstub8 slot at 0xd8 + 8 * Aff0.
 * Stop inside the first CPU_ON, without reporting a successful guest start. */
static uint32_t secondary_ready;

static _Noreturn void probe_secondary(const TrapFrame *tf) {
    uart_puts_raw("[PI3-SMP] CPU_ON target="); uart_hex_raw(tf->x[1]);
    uart_puts_raw(" entry="); uart_hex_raw(tf->x[2]);
    uart_puts_raw(" context="); uart_hex_raw(tf->x[3]); uart_puts_raw("\n");
    if (tf->x[1] == 1 && tf->x[2] >= PI3_PHYS_BASE && tf->x[2] < PI3_PANIC_PA && !(tf->x[2] & 3u)) {
        volatile uint64_t *slot = (volatile uint64_t *)0xe0ULL;
        *slot = PI3_EL2_BASE;
        __asm__ volatile("dc cvac, %0\ndsb sy\nsev" :: "r"(slot) : "memory");
        const uint64_t start = bcm_ticks(), limit = bcm_ticks_in_ms(500);
        while (!__atomic_load_n(&secondary_ready, __ATOMIC_ACQUIRE) && bcm_ticks() - start < limit)
            __asm__ volatile("yield");
        uart_puts_raw(__atomic_load_n(&secondary_ready, __ATOMIC_ACQUIRE)
                      ? "[PI3-SMP] CPU1 reached EL2 with translation enabled\n"
                      : "[PI3-SMP] CPU1 timeout\n");
    } else {
        uart_puts_raw("[PI3-SMP] unexpected target or entry\n");
    }
    pi3_halt();
}
#endif

#if PI3_CPUS > 1
enum { OFFLINE, STARTING, ONLINE };
static struct {
    uint64_t entry, context;
    unsigned state;
} handoff[PI3_CPUS];

static int64_t cpu_on(uint64_t id, uint64_t entry, uint64_t context) {
    if (id >= PI3_CPUS) return -2;
    if (!id) return -4;
    if (entry < PI3_PHYS_BASE || entry >= PI3_PANIC_PA || (entry & 3u)) return -9;
    unsigned expected = OFFLINE;
    if (!__atomic_compare_exchange_n(&handoff[id].state, &expected, STARTING, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return expected == ONLINE ? -4 : -5;
    handoff[id].context = context;
    __atomic_store_n(&handoff[id].entry, entry, __ATOMIC_RELEASE);
    /* QEMU raspi3b spin table, also used by armstub8. Only CPU 0
     * initialized the EL2 tables. Secondary entry skips BSS clearing. */
    volatile uint64_t *slot = (volatile uint64_t *)(0xd8ULL + 8u * id);
    *slot = PI3_EL2_BASE;
    __asm__ volatile("dc cvac, %0\ndc cvac, %1\ndsb sy\nsev" ::
                     "r"(slot), "r"(&handoff[id].entry) : "memory");
    return 0;
}
#endif

void el2_secondary_main(uint64_t cpu_id) {
#if PI3_CPUS > 1
    if (cpu_id && cpu_id < PI3_CPUS) {
        shadow_mmu_init_cpu();
        el2_setup_cpu(cpu_id);
        vgic_init_cpu();
        profile_init_cpu();
        uint64_t entry = __atomic_load_n(&handoff[cpu_id].entry, __ATOMIC_ACQUIRE);
        if (entry) {
            uart_puts_raw("[PI3-SMP] entering XNU cpu="); uart_hex_raw(cpu_id); uart_puts_raw("\n");
            __atomic_store_n(&handoff[cpu_id].state, ONLINE, __ATOMIC_RELEASE);
            enter_el1_kernel(entry, handoff[cpu_id].context);
        }
    }
#elif defined(PI3_SECONDARY_PROBE)
    if (cpu_id == 1) {
        shadow_mmu_init_cpu();
        el2_setup_cpu(cpu_id);
        uint64_t sctlr, hcr;
        __asm__ volatile("mrs %0, sctlr_el2\nmrs %1, hcr_el2" : "=r"(sctlr), "=r"(hcr));
        if ((sctlr & 1u) && (hcr & HCR_VM))
            __atomic_store_n(&secondary_ready, 1u, __ATOMIC_RELEASE);
    }
#else
    (void)cpu_id;
#endif
    pi3_halt();
}

static uint32_t g_sysreg_logs[PI3_CPUS];
static uint32_t g_el0_logs[PI3_CPUS];
static uint32_t g_el0_unhandled[PI3_CPUS];

void el2_handle_irq(TrapFrame *tf) {
    profile_irq(tf->elr, tf->spsr);
#ifdef PI3_PROFILE
    const uint64_t since = bcm_ticks();
#endif
    if ((tf->spsr & 15u) == 0) ++pi3_stats.cpu[cpu_index()].user_irqs;
    static int logged;
    if (cpu_index() == 0 && !logged) {
        logged = 1;
        uart_puts_raw("[PI3-IRQ] first virtual timer IRQ delivered via vGICv2\n");
    }
    vgic_handle_phys_irq();
#ifdef PI3_PROFILE
    profile_ran(69, since);
#endif
}

void el2_handle_unhandled(TrapFrame *tf) {
    uint64_t esr = 0, far = 0;
    __asm__ volatile("mrs %0, esr_el2" : "=r"(esr));
    __asm__ volatile("mrs %0, far_el2" : "=r"(far));
    bcm_screen_alert();
    ++pi3_stats.cpu[cpu_index()].faults;
    uart_puts_raw("[PI3-EL2 UNHANDLED] ESR="); uart_hex_raw(esr);
    uart_puts_raw(" ELR="); uart_hex_raw(tf->elr);
    uart_puts_raw(" FAR="); uart_hex_raw(far); uart_puts_raw("\n");
    pi3_halt();
}

static void handle_sync(TrapFrame *tf) {
    uint64_t esr = 0, far = 0, hpfar = 0;
    __asm__ volatile("mrs %0, esr_el2" : "=r"(esr));
    __asm__ volatile("mrs %0, far_el2" : "=r"(far));
    __asm__ volatile("mrs %0, hpfar_el2" : "=r"(hpfar));
    uint32_t ec = (uint32_t)((esr >> 26) & 0x3f);
    uint32_t iss = (uint32_t)(esr & 0x1ffffff);

    if (ec == 0x24u) {
        if (shadow_mmu_handle_s2_dabt(tf, esr, far, hpfar)) return;
        uint64_t ipa = ((hpfar >> 4) << 12) | (far & 0xfffULL);
        if (sd_disk_fault(ipa, esr)) return;
        if (vgic_handle_mmio(tf, ipa, esr)) return;
        /* AppleVirtualPlatformARMPE probes hardcoded PV MMIO/string regs in [0x00400000..0x004FFFFF] (RAZ/WI). */
        if (ipa >= 0x00400000ULL && ipa < 0x00500000ULL) {
            uint32_t isv = (uint32_t)((esr >> 24) & 1u);
            uint32_t wnr = (uint32_t)((esr >> 6) & 1u);
            uint32_t srt = (uint32_t)((esr >> 16) & 31u);
            if (isv && !wnr && srt < 31u) tf->x[srt] = 0ULL;
            tf->elr += 4;
            return;
        }
    }

    if (ec == 0x32u) {
        if (shadow_mmu_handle_step(tf)) return;
    }

    if (ec == 0x16u || ec == 0x17u) {
        uint64_t fid = tf->x[0];
        if (fid == 0x77770010ULL) {
            shadow_mmu_lse_hvc(tf);
            if (ec == 0x17u) tf->elr += 4;
            return;
        }
        if ((fid & 0xffff0000ULL) == 0xc1000000ULL || fid == 0x77770007ULL || fid == 0x77770003ULL) {
            tf->x[0] = 0ULL;
            if (ec == 0x17u) tf->elr += 4;
            return;
        }
        if (fid == 0x77770001ULL && shadow_mmu_record_refetch(tf->x[1], tf->x[2], tf->x[3])) {
            tf->x[0] = 0;
            if (ec == 0x17u) tf->elr += 4;
            return;
        }
        if (fid == 0x77770001ULL || fid == 0x77770002ULL) {
            /* Rewritten instructions are routine: a few are enough. Each one we cannot run crashes a program. */
            uint32_t *const logs = fid == 0x77770001ULL ? &g_el0_unhandled[cpu_index()] : &g_el0_logs[cpu_index()];
            if (fid == 0x77770001ULL) ++pi3_stats.cpu[cpu_index()].faults;
            if (*logs < (fid == 0x77770001ULL ? 32u : 8u)) {
                ++*logs;
                uart_puts_raw(fid == 0x77770001ULL ? "[PI3-EL0 UNHANDLED] pc=" : "[PI3-EL0 TIER1] pc=");
                uart_hex_raw(tf->x[1]);
                uart_puts_raw(" insn="); uart_hex_raw(tf->x[2]);
                uart_puts_raw(" arg="); uart_hex_raw(tf->x[3]);
                if (fid == 0x77770001ULL && g_el0_unhandled[cpu_index()] == 1u) {
                    uint64_t t0 = 0, tcr = 0, sctlr = 0;
                    __asm__ volatile("mrs %0, ttbr0_el1\nmrs %1, tcr_el1\nmrs %2, sctlr_el1"
                                     : "=r"(t0), "=r"(tcr), "=r"(sctlr));
                    uart_puts_raw(" ttbr0="); uart_hex_raw(t0);
                    uart_puts_raw(" tcr="); uart_hex_raw(tcr);
                    uart_puts_raw(" sctlr="); uart_hex_raw(sctlr);
                    uint64_t va = tf->x[1];
                    uint64_t *pt = (uint64_t *)(t0 & 0x0000fffffffff000ULL);
                    uart_puts_raw("\n  [WALK] l0=");
                    uint64_t e0 = pt[(va >> 39) & 0xff]; uart_hex_raw(e0);
                    if ((e0 & 3) == 3) {
                        uint64_t e1 = ((uint64_t *)(e0 & 0x0000fffffffff000ULL))[(va >> 30) & 0x1ff];
                        uart_puts_raw(" l1="); uart_hex_raw(e1);
                        if ((e1 & 3) == 3) {
                            uint64_t e2 = ((uint64_t *)(e1 & 0x0000fffffffff000ULL))[(va >> 21) & 0x1ff];
                            uart_puts_raw(" l2="); uart_hex_raw(e2);
                            if ((e2 & 3) == 3) {
                                uint64_t e3 = ((uint64_t *)(e2 & 0x0000fffffffff000ULL))[(va >> 12) & 0x1ff];
                                uart_puts_raw(" l3="); uart_hex_raw(e3);
                            }
                        }
                    }
                    uint64_t par_hw = 1, par_u = 1;
                    __asm__ volatile("at s1e1r, %1\nisb\nmrs %0, par_el1" : "=r"(par_hw) : "r"(va) : "memory");
                    __asm__ volatile("at s1e0r, %1\nisb\nmrs %0, par_el1" : "=r"(par_u) : "r"(va) : "memory");
                    uart_puts_raw(" s1e1r="); uart_hex_raw(par_hw);
                    uart_puts_raw(" s1e0r="); uart_hex_raw(par_u);
                    shadow_mmu_debug_walk_user(va);
                    uint64_t esr1 = 0, elr1 = 0, far1 = 0;
                    __asm__ volatile("mrs %0, esr_el1\nmrs %1, elr_el1\nmrs %2, far_el1"
                                     : "=r"(esr1), "=r"(elr1), "=r"(far1));
                    uart_puts_raw("\n  [EL1] esr="); uart_hex_raw(esr1);
                    uart_puts_raw(" elr="); uart_hex_raw(elr1);
                    uart_puts_raw(" far="); uart_hex_raw(far1);
                }
                uart_puts_raw("\n");
            }
            tf->x[0] = 0ULL;
            if (ec == 0x17u) tf->elr += 4;
            return;
        }
#ifdef PI3_SECONDARY_PROBE
        if (fid == 0xc4000003ULL) probe_secondary(tf);
#endif
#if PI3_CPUS > 1
        if (fid == 0xc4000003ULL) {
            tf->x[0] = (uint64_t)cpu_on(tf->x[1], tf->x[2], tf->x[3]);
        } else if (fid == 0x8400000aULL) {
            uint64_t op = tf->x[1];
            tf->x[0] = (op == 0xc4000003ULL || op == 0x84000000ULL || op == 0x8400000aULL ||
                        op == 0x84000008ULL || op == 0x84000009ULL) ? 0 : UINT64_MAX;
        } else
#endif
        if (sd_disk_call(fid, tf->x)) {
            /* answered */
        } else if (fid == 0x84000000ULL) {
            tf->x[0] = 0x00010001ULL;
        } else if (fid == 0x84000008ULL || fid == 0x84000009ULL) {
            bcm_screen_alert();
            uart_puts_raw(fid == 0x84000008ULL ? "\n[PI3-EL2] PSCI SYSTEM_OFF\n" : "\n[PI3-EL2] PSCI SYSTEM_RESET\n");
            pi3_halt();
        } else {
            if (fid != 0x8300ff01ULL) {
                uart_puts_raw("[PI3-EL2 HVC/SMC] fid="); uart_hex_raw(fid);
                uart_puts_raw(" @ "); uart_hex_raw(tf->elr); uart_puts_raw("\n");
            }
            tf->x[0] = (uint64_t)-1LL;
        }
        if (ec == 0x17u) tf->elr += 4;
        return;
    }

    if (ec == 0x18u) {
        if (shadow_mmu_handle_sysreg(tf, iss)) return;
        uint32_t is_read = iss & 1u;
        uint32_t rt = (iss >> 5) & 31u;
        if (g_sysreg_logs[cpu_index()] < 24u) {
            g_sysreg_logs[cpu_index()]++;
            uart_puts_raw("[PI3-EL2 SYSREG] ");
            uart_puts_raw(is_read ? "MRS " : "MSR ");
            uart_hex_raw(iss);
            uart_puts_raw(" @ "); uart_hex_raw(tf->elr); uart_puts_raw("\n");
        }
        if (is_read && rt < 31u) tf->x[rt] = 0ULL;
        tf->elr += 4;
        return;
    }

    bcm_screen_alert();
    ++pi3_stats.cpu[cpu_index()].faults;
    uart_puts_raw("\n[PI3-EL2 SYNC] EC="); uart_hex_raw(ec);
    uart_puts_raw(" ESR="); uart_hex_raw(esr);
    uart_puts_raw(" ELR="); uart_hex_raw(tf->elr);
    uart_puts_raw(" FAR="); uart_hex_raw(far);
    uart_puts_raw(" HPFAR="); uart_hex_raw(hpfar); uart_puts_raw("\n");
    pi3_halt();
}

#ifdef PI3_PROFILE
/* For the profiler: the exception class, or a number from 64 for the ones worth telling apart. */
static unsigned sync_kind(const TrapFrame *tf) {
    uint64_t esr, hpfar;
    __asm__ volatile("mrs %0, esr_el2\nmrs %1, hpfar_el2" : "=r"(esr), "=r"(hpfar));
    const unsigned ec = (unsigned)(esr >> 26) & 0x3fu;
    if (ec == 0x24u && (hpfar >> 4 << 12) >= PI3_ARM_IO_BASE) return 64; /* a device, the interrupt controller */
    if (ec == 0x16u && tf->x[0] == PI3_CALL_DISK_READ) return 65;
    if (ec == 0x16u && tf->x[0] == PI3_CALL_DISK_WRITE) return 66;
    if (ec == 0x16u && tf->x[0] == PI3_CALL_DISK_START) return 70;
    if (ec == 0x16u && tf->x[0] == PI3_CALL_DISK_WAIT) return 71;
    if (ec == 0x16u && tf->x[0] == 0x77770010ULL) return 67; /* an atomic on a page table */
    if (ec == 0x18u && (esr >> 20 & 3u) == 1u) return 68;    /* TLB maintenance: op0 is 1 */
    return ec;
}
#endif

void el2_handle_sync(TrapFrame *tf) {
#ifdef PI3_PROFILE
    const uint64_t since = bcm_ticks();
    const unsigned kind = sync_kind(tf);
    handle_sync(tf);
    profile_ran(kind, since);
#else
    handle_sync(tf);
#endif
}

void el2_main(void) {
    bcm_uart_init();
    bcm_screen_init();
    bcm_usb_power_on();
#ifdef MALUM_PI3_SD
    bcm_led_blink(3u, 150u); /* our code is running */
#endif
    const uint64_t mem_end = bcm_arm_mem_end();
    uart_puts_raw("\n============================================================\n");
    uart_puts_raw("[PI3-M27-EL2] BCM2837 Cortex-A53 EL2 + Shadow MMU\n");
    uint64_t midr = 0, revidr = 0, mmfr0 = 0, cntfrq = 0;
    __asm__ volatile("mrs %0, midr_el1" : "=r"(midr));
    __asm__ volatile("mrs %0, revidr_el1" : "=r"(revidr));
    __asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(mmfr0));
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(cntfrq));
    uart_puts_raw("[PI3-M27-EL2] MIDR="); uart_hex_raw(midr);
    uart_puts_raw(" REVIDR="); uart_hex_raw(revidr);
    uart_puts_raw(" MMFR0="); uart_hex_raw(mmfr0);
    uart_puts_raw(" CNTFRQ="); uart_hex_raw(cntfrq);
    uart_puts_raw(" RAM_END="); uart_hex_raw(mem_end); uart_puts_raw("\n");
    bcm_hardware_test(mem_end);
    sd_disk_init();
#ifdef MALUM_PI3_SD
    if (mem_end != 0ULL && mem_end < PI3_MEM_TOP) {
        uart_puts_raw("[PI3-SD] Not enough RAM: this needs a 1 GB Pi 3 with gpu_mem=16 in config.txt. Stopped.\n");
        pi3_halt();
    }
#endif

    shadow_mmu_init();
    sd_disk_map();
    bcm_check_payload();
    vgic_init();
    profile_init();
    sd_disk_report();
    profile_init_cpu();
    el2_setup_cpu(0);
    uart_puts_raw("[PI3-M27-EL2] Shadow MMU + coherent EL2 MMU active; entering vma2 EL1 @ ");
    uart_hex_raw(PI3_KC_ENTRY_PA);
    uart_puts_raw(" boot_args="); uart_hex_raw(PI3_BA_PA); uart_puts_raw("\n");
    uart_puts_raw("============================================================\n");

    bcm_screen_to_guest();
    enter_el1_kernel(PI3_KC_ENTRY_PA, PI3_BA_PA);
}
