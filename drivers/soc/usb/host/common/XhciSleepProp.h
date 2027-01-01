// SPDX-License-Identifier: BSD-2-Clause-Patent
// Property set on Sm8750UsbHostNub by Sm8750UsbHost and read by Sm8750XhciHost slot 260 on wake.
#pragma once

namespace sm8750usbhost {

constexpr const char *kRetainedProp = "sm8750-xhci-state-retained";

// Slot 260 keeps existing xHCI slots on wake from sleep state 1 only when Sm8750UsbHost proved U3 + CSS/CRS survived.
inline bool shouldRetainOnWake(bool domainPoweredOn, unsigned long powerState, bool retainedTrue)
{
  return !(domainPoweredOn && powerState == 1) || retainedTrue;
}

}  // namespace sm8750usbhost
