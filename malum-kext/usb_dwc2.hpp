#pragma once
/* SPDX-License-Identifier: MIT */

namespace malum::dwc2 {

/* Start the USB host of the Raspberry Pi 3 for mice and keyboards. Boot-arg malum_pi3=1 only. */
bool register_usb() noexcept;

} // namespace malum::dwc2
