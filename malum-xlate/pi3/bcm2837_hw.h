/* SPDX-License-Identifier: MIT */
#ifndef MALUM_PI3_BCM2837_HW_H
#define MALUM_PI3_BCM2837_HW_H

#include <stdint.h>

static inline uint64_t bcm_ticks(void) {
    uint64_t t = 0;
    __asm__ volatile("isb\nmrs %0, cntpct_el0" : "=r"(t));
    return t;
}

static inline uint64_t bcm_ticks_in_ms(uint64_t ms) {
    uint64_t f = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return f / 1000u * ms;
}

/* The rate of a firmware clock in Hz, or 0. Call with the EL2 MMU off. */
uint32_t bcm_clock_rate(uint32_t id);
#ifdef PI3_PROFILE /* one property with a 32-bit value, with the EL2 MMU on; one CPU at a time */
int bcm_property_live(uint32_t tag, uint32_t value, uint32_t out[2]);
#endif

/* Route the PL011 to GPIO 14/15 (header pins 8 and 10) at 115200 8N1. Call before the EL2 MMU is on. */
void bcm_uart_init(void);

/* Ask the firmware to power the USB controller, for the driver in malum-kext/usb_dwc2.cpp. Same condition. */
void bcm_usb_power_on(void);

/* End of the RAM the firmware leaves to the ARM cores, or 0 if it does not answer. Same condition. */
uint64_t bcm_arm_mem_end(void);

/* Blink the activity light, which needs neither a screen nor a serial port to be seen. */
void bcm_led_blink(uint32_t times, uint32_t half_period_ms);

/* The hardware test build (build_sd_pi3.py --test): report what the board says and blink for ever. */
void bcm_hardware_test(uint64_t mem_end);

/* The HDMI screen, for the hypervisor's own messages until macOS starts and for fatal ones after that. These do
 * nothing unless the build asks for the screen (build_sd_pi3.py --console screen) and the firmware provides one. */
void bcm_screen_init(void);     /* call before the EL2 MMU is on */
void bcm_screen_putc(char c);
void bcm_screen_to_guest(void); /* point boot_args at the screen and stop drawing; call last */
void bcm_screen_alert(void);    /* draw again, over macOS, because it will not continue */

/* Compare what the firmware loaded with what build_sd_pi3.py wrote; stops with a message if it differs.
 * Does nothing in a QEMU build. Call after the EL2 MMU is on. */
void bcm_check_payload(void);

#endif
