/* SPDX-License-Identifier: MIT */
#ifndef MALUM_PI3_SD_DISK_H
#define MALUM_PI3_SD_DISK_H

#include <stdint.h>

/* A disk image on the SD card, shown to macOS as a RAM disk at PI3_DISK_IPA, where the board has no memory.
 * Pieces are read when macOS first touches them. The card is never written: changes stay in memory. */
void sd_disk_init(void);                     /* call before the EL2 MMU is on */
void sd_disk_map(void);                      /* call after shadow_mmu_init() */
int sd_disk_fault(uint64_t ipa, uint64_t esr); /* returns 1 if handled */

#endif
