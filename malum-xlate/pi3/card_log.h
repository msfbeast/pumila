/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdint.h>

/* A readable log on the card, for the profiler's build: EL2's messages, the kernel's own message buffer, its panic
 * report, and every 10 seconds the board's state and macOS's memory. It goes to LOG.TXT, which has to be there already and start with
 * CARD_LOG_MAGIC. When the file is full the log ends. */
#define CARD_LOG_MAGIC "MALUM PI3 LOG\n"

#ifdef PI3_PROFILE
void card_log_init(void);
int card_log_on(void);
void card_log_putc(char c);        /* what EL2 prints */
void card_log_tick(uint64_t now);  /* on every CPU, PI3_PROFILE times a second */
void card_log_finish(void);        /* before EL2 stops for good */
#else
static inline void card_log_putc(char c) { (void)c; }
static inline void card_log_finish(void) {}
#endif

static inline _Noreturn void pi3_halt(void) {
    card_log_finish();
    for (;;) __asm__ volatile("wfe");
}
