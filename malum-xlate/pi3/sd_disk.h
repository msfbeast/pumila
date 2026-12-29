/* SPDX-License-Identifier: MIT */
#ifndef MALUM_PI3_SD_DISK_H
#define MALUM_PI3_SD_DISK_H

#include <stdint.h>

/* A disk image on the SD card, shown to macOS as a RAM disk at PI3_DISK_IPA, where the board has no memory.
 * Pieces are read when macOS first touches them. The card is never written: changes stay in memory. */
void sd_disk_init(void);                     /* call before the EL2 MMU is on */
void sd_disk_map(void);                      /* call after shadow_mmu_init() */
int sd_disk_fault(uint64_t ipa, uint64_t esr); /* returns 1 if handled */

/* With PI3_DISK_CALLS there is no window: macOS's own driver (malum-kext/pi3_disk.cpp) asks for blocks instead.
 * x0 the call, x1 first block, x2 physical address, x3 blocks; x0 returns 0 when done. PI3_DISK_WRITE allows writes. */
#define PI3_CALL_DISK_INFO  0x8300ff20ULL
#define PI3_CALL_DISK_READ  0x8300ff21ULL
#define PI3_CALL_DISK_WRITE 0x8300ff22ULL
/* A read during which the CPU can do other things. x0 returns 0 if it is done already, or 1: then call WAIT with the same
 * x2 in about x1 microseconds, until x0 is no longer 1. Nothing else is read or written meanwhile. */
#define PI3_CALL_DISK_START 0x8300ff23ULL
#define PI3_CALL_DISK_WAIT  0x8300ff24ULL
void sd_disk_report(void);                   /* prints how the card is read */
int sd_disk_call(uint64_t id, uint64_t x[4]); /* returns 1 if it was one of these */

#ifdef PI3_PROFILE /* the whole card, for profile.c; hold the lock, except before other CPUs run */
int sd_card_try_lock(void);
void sd_card_unlock(void);
int sd_card_read(uint32_t lba, uint32_t *to, uint32_t blocks);
int sd_card_write(uint32_t lba, uint32_t *from, uint32_t blocks);
#endif

#endif
