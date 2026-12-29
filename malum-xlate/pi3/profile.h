/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdint.h>

/* A sampling profiler, built only with PI3_PROFILE. EL2's own timer stops each CPU PI3_PROFILE times a second and notes
 * what it was doing. The samples go to PROFILE.BIN on the card's first partition, which has to be there already, in a
 * few pieces at most, starting with PROFILE_MAGIC: nothing outside that file is written. desktop_image/profile.py reads it. */
#define PROFILE_MAGIC "MALUM PI3 PROFILE 2\n"

typedef struct {
    uint64_t pc;       /* bits 0-55; 56-57 the exception level; 58 set if EL2 was at work when the sample was due; 59-60 CPU */
    uint32_t ticks;    /* the system counter / 1024 */
    uint8_t last;      /* what EL2 did last: see profile_kind() */
    uint8_t unused[3];
    char process[16];
    uint64_t cause, from; /* in the kernel: ESR_EL1 and ELR_EL1, why and from where it was entered last */
} ProfileSample;
_Static_assert(sizeof(ProfileSample) == 48, "profile.py layout");

typedef struct {
    char magic[32];
    uint64_t hz, samples_written, dropped, unused;
    struct {
        uint64_t count, ticks;
    } kind[4][128]; /* per CPU: how often and how long EL2 ran, by kind */
} ProfileHeader;
_Static_assert(sizeof(ProfileHeader) == 64 + 4 * 128 * 16, "profile.py layout");

#ifdef PI3_PROFILE
void profile_init(void);     /* once, after sd_disk_init() and with the EL2 MMU on */
void profile_init_cpu(void); /* on each CPU, after vgic_init_cpu() */
void profile_irq(uint64_t pc, uint64_t spsr);
void profile_ran(unsigned kind, uint64_t since);
uint64_t profile_guest_pa(uint64_t va); /* this loses the guest's PAR_EL1: keep it with these two */
uint64_t profile_par(void);
void profile_set_par(uint64_t par);
const char *profile_process(unsigned cpu); /* at its last sample */
#else
static inline void profile_init(void) {}
static inline void profile_init_cpu(void) {}
static inline void profile_irq(uint64_t pc, uint64_t spsr) { (void)pc; (void)spsr; }
static inline void profile_ran(unsigned kind, uint64_t since) { (void)kind; (void)since; }
#endif
