#pragma once
/* Clean-room RP1 Synopsys DWC3 / USB 3.0 xHCI Host Controller & Native macOS IOHIDDevice
 * Keyboard/Mouse Driver for Project Malum (Raspberry Pi 5 / BCM2712 + RP1). */

#include <stdint.h>

namespace malum::xhci {

bool register_usb() noexcept;
/* Halt/restart path only: halt both controllers (RS off, wait HCH) and leave them offline. */
void quiesce() noexcept;

/* The IOHIDDevice half alone, for another controller's driver (usb_dwc2.cpp). attach_hid() returns nullptr if macOS
 * does not take the device; the others want what it returned. All three from one thread. */
void *attach_hid(uint16_t vid, uint16_t pid, uint8_t proto, uint16_t mps, const uint8_t *desc,
                 uint16_t desc_len) noexcept;
void hid_report(void *hid, const volatile uint8_t *bytes, uint32_t count) noexcept;
void detach_hid(void *hid) noexcept;

} // namespace malum::xhci
