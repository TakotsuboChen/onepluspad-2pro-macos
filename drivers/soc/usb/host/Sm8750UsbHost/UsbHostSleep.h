// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-mode s2idle suspend/resume for the SM8750 DWC3 xHCI controller: move connected enabled root ports to U3,
// halt xHC and save/restore context via USBCMD.CSS/CRS, and reuse Sm8750Dwc3's UsbSleep.h for GCC clock gating and
// PWRSTS_RET_ON GDSCs. UsbSleep.h gates GCC branches (cf. dwc3-qcom.c:374) and TCSR USB2/USB3 clkrefs (TCSR gating is
// not covered by dwc3-qcom.c:374 and relies on SM8750 silicon retention; UsbSleep.h gdscCollapsed/poll bounds are pre-existing).
//
// References: yzddmr6/linux-sm8750 @ e87020348141
//   drivers/usb/host/xhci.h:136,141-142,169-177   CMD_HSEIE, CMD_CSS, CMD_CRS, STS_SAVE, STS_RESTORE, STS_SRE, STS_CNR, STS_HCE
//   drivers/usb/host/xhci.c:952-1049,1079-1150    xhci_suspend / xhci_resume halt, CNR, CSS/CRS handshakes and error checks
//   drivers/usb/host/xhci-hub.c:803,1436-1453     PORT_LINK_STROBE | XDEV_U3 and 16 x 4..8 ms U3 transition polling
//   drivers/usb/host/xhci-hub.c:1743-1761         bail out on PORT_OC (1743) or U0 PORT_CSC (1750); Pass 1 checks OC|CSC|OCC across all ports
//   drivers/usb/dwc3/core.c:2665-2691             skip dwc3_core_exit() in host role when wakeup-capable
//   drivers/usb/dwc3/dwc3-qcom.c:374              clk_bulk_disable_unprepare in host suspend
//   drivers/clk/qcom/gcc-sm8750.c:2937-2957       PWRSTS_RET_ON | RETAIN_FF_ENABLE (no SW_COLLAPSE)
//   xHCI 1.2 §4.23.2, §5.4.1, §5.4.2, §5.4.8      save/restore sequence, PORTSC RW1S (PR/WPR) and RW1CS bits
//   apple-oss-distributions/xnu @ xnu-12377.121.6 iokit/Kernel/IOCPU.cpp:363, IOPMrootDomain.cpp:3047,6492,7531-7554,9563,9590
//     IOPlatformActionsPostResume runs before willEnterFullWake() -> tellClients(kIOMessageSystemWillPowerOn), which waits before child kOn
#pragma once
#include <stdint.h>
#include "UsbSleep.h"
#include "XhciHost.h"
#include "../common/XhciSleepProp.h"

namespace sm8750usbhost {

// IOPlatformWakeAction priority: strictly after Sm8750Gpu (100000, Sm8750Gpu.cpp:934), ErhaiAdsp (80000,
// ErhaiAdsp.cpp:65), and Sm8750Dpu (50000, DpuSlices.cpp:1466 / drivers/soc/display/dpu/SleepScanout.h:17), and before willEnterFullWake()
// sends kIOMessageSystemWillPowerOn (which can deadlock waiting on an external USB root disk if clocks stay gated).
constexpr uint32_t kWakeActionPriority = 40000u;
// Non-blocking VBUS restore kickoff strictly after ErhaiAdsp (80000) and before Sm8750Dpu (50000).
constexpr uint32_t kVbusPreWakePriority = 75000u;

// xHCI operational register bits (drivers/usb/host/xhci.h:136,141-142,169-177).
constexpr uint32_t kUsbCmdHseie = 1u << 3;
constexpr uint32_t kUsbCmdCss = 1u << 8;
constexpr uint32_t kUsbCmdCrs = 1u << 9;
constexpr uint32_t kUsbStsSss = 1u << 8;    // STS_SAVE
constexpr uint32_t kUsbStsRss = 1u << 9;    // STS_RESTORE
constexpr uint32_t kUsbStsSre = 1u << 10;   // STS_SRE
constexpr uint32_t kUsbStsCnr = 1u << 11;   // STS_CNR
constexpr uint32_t kUsbStsHce = 1u << 12;   // STS_HCE

// PORTSC bits (xHCI 1.2 §5.4.8; drivers/usb/host/xhci-hub.c:803,1760).
constexpr uint32_t kPortPlsShift = 5;
constexpr uint32_t kPortPlsMask = 0xfu << kPortPlsShift;
constexpr uint32_t kPortLws = 1u << 16;
constexpr uint32_t kPortPlsU2 = 2u;
constexpr uint32_t kPortPlsU3 = 3u;
constexpr uint32_t kPortOc = 1u << 3;       // PORT_OC (xhci-port.h:10; xhci-hub.c:1743)
constexpr uint32_t kPortCsc = 1u << 17;
constexpr uint32_t kPortOcc = 1u << 20;
constexpr uint32_t kPortWpr = 1u << 31;     // Warm Port Reset (RW1S)
// RW1CS change bits (CSC/PEC/WRC/OCC/PRC/PLC/CEC) cleared on write so they are never accidentally acknowledged.
constexpr uint32_t kPortRwcBits = (1u << 17) | (1u << 18) | (1u << 19) | (1u << 20) |
                                  (1u << 21) | (1u << 22) | (1u << 23);

// Timeouts from Linux drivers/usb/host/xhci.c and xhci-hub.c.
constexpr uint32_t kHaltTimeoutUs = 64000;      // xhci.c:955 (XHCI_MAX_HALT_USEC * 2; xhci-ext-caps.h:12 defines 32000)
constexpr uint32_t kSaveTimeoutUs = 20000;      // xhci.c:1023 (20 * USEC_PER_MSEC)
constexpr uint32_t kCnrTimeoutUs = 10000000;    // xhci.c:1116 (10 s; aborts immediately on 0xffffffffu in PostResume)
constexpr uint32_t kRestoreTimeoutUs = 100000;  // xhci.c:1138 (100 * 1000)
constexpr uint32_t kU3Retries = 16;             // xhci-hub.c:1437
constexpr uint32_t kU3PollUs = 4000;            // xhci-hub.c:1449 (lower bound of usleep_range(4000, 8000); 64 ms vs Linux 128 ms upper bound)
// Poll step intervals matching XhciHost.h waitBits() conventions (100 us short handshakes, 1000 us long waits).
constexpr uint32_t kShortPollUs = 100;
constexpr uint32_t kLongPollUs = 1000;

// Serialized PM state shared between Sm8750UsbHost::setPowerState() and portThread under gPort.lock.
struct HostPmState {
  enum class Action : uint8_t { none, suspend, resume, ackOnly };

  bool asleep = false;       // requested by IOPM setPowerState()
  bool suspending = false;   // portThread is currently running hostSleepOff()
  bool suspended = false;    // hostSleepOff() saved or gated clocks and hostSleepOn() has not restored yet
  bool sleepDone = false;    // current kOff request finished (prevents re-entering suspend when !hostActive)
  bool resuming = false;     // portThread is currently running hostSleepOn()
  bool preResuming = false;  // IOPlatformWakeAction is currently running hostSleepOn()
  bool failed = false;       // hostSleepOn() failed to restore clocks; block all further MMIO
  bool ackPending = false;   // IOPM waits for acknowledgeSetPowerState()

  // Returns true when the caller must return kWorstUs and wait for portThread to ack.
  bool requestOff()
  {
    asleep = true;
    sleepDone = false;
    ackPending = true;
    return true;
  }

  bool requestOn()
  {
    asleep = false;
    sleepDone = false;
    if (suspending || suspended || resuming || preResuming || failed) {
      ackPending = true;
      return true;
    }
    ackPending = false;
    return false;
  }

  // Claims hostSleepOn() for IOPlatformWakeAction (PostResume), strictly before WillPowerOn and child kOn callbacks.
  bool beginPreResume()
  {
    if (!suspended || suspending || resuming || preResuming || failed) return false;
    preResuming = true;
    return true;
  }

  bool finishPreResume(bool clocksOn)
  {
    preResuming = false;
    suspended = false;
    if (!clocksOn) failed = true;
    if (asleep && !failed) return false;
    const bool ack = ackPending;
    ackPending = false;
    return ack;
  }

  // Defer back to portThread (keeping suspended=true) if PostResume VBUS restore timed out or failed.
  void abortPreResume() { preResuming = false; }

  Action nextAction()
  {
    if (failed) return ackPending ? Action::ackOnly : Action::none;
    if (preResuming) return Action::none;
    if (asleep && !suspended && !sleepDone) {
      suspending = true;
      return Action::suspend;
    }
    if (!asleep && suspended) {
      resuming = true;
      return Action::resume;
    }
    if (ackPending) return Action::ackOnly;
    return Action::none;
  }

  // Returns true when portThread should acknowledge sleep now; false if a wake arrived mid-suspend.
  bool finishSuspend(bool hostActive)
  {
    suspending = false;
    sleepDone = true;
    suspended = hostActive;
    if (!asleep) return false;
    const bool ack = ackPending;
    ackPending = false;
    return ack;
  }

  bool finishResume(bool clocksOn)
  {
    resuming = false;
    suspended = false;
    if (!clocksOn) failed = true;
    if (asleep && !failed) return false;
    const bool ack = ackPending;
    ackPending = false;
    return ack;
  }

  bool consumeAck()
  {
    if (!failed && (preResuming || (asleep && !suspended && !sleepDone) || (!asleep && suspended)))
      return false;
    const bool ack = ackPending;
    ackPending = false;
    return ack;
  }

  bool mmioAllowed() const { return !asleep && !suspending && !suspended && !resuming && !preResuming && !failed; }
};

// Post-VBUS-cut wake retry bounds: absorb transient AppleUSBXHCI power-state-0 races during
// IOPMrootDomain wake without extending or masking genuine deadlocks behind the 25 s watchdog.
constexpr uint32_t kVbusWakeMaxTries = 3u;
constexpr uint32_t kVbusWakeReadyWaitMs = 4000u;
constexpr uint32_t kVbusWakePowerKickMs = 300u;
constexpr uint32_t kVbusWakePmSettleMs = 150u;
constexpr uint32_t kVbusWakeRetryBudgetMs = 18000u;
constexpr uint32_t kVbusWakeMinTryMs = 4500u;

inline bool vbusWakeRetryable(const char *failure)
{
  if (!failure || !failure[0]) return false;
  auto eq = [](const char *a, const char *b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
  };
  return eq(failure, "the controller does not run") ||
         eq(failure, "Apple's driver did not start") ||
         eq(failure, "a root port has no power") ||
         eq(failure, "previous xHCI still stopping") ||
         eq(failure, "the role switch");
}

inline bool vbusWakeCanRetry(uint32_t triesDone, uint64_t nowMs, uint64_t deadlineMs, const char *failure)
{
  return triesDone < kVbusWakeMaxTries && vbusWakeRetryable(failure) && nowMs + kVbusWakeMinTryMs <= deadlineMs;
}

inline uint32_t vbusWakeBackoffMs(uint32_t triesDone)
{
  return triesDone <= 1u ? 500u : 1000u;
}

// Watchdog-aware bounds: when erhai-usb-sleep-wd=45 is set, hold Sm8750XhciHost alive past
// IOPMrootDomain's 30 s ack timeout instead of tearing it down repeatedly while pm=1.
constexpr uint32_t kVbusWakePmPreWaitLongMs = 1500u;
constexpr uint32_t kVbusWakePmHoldMaxMs = 33000u;
constexpr uint32_t kVbusWakeWdMarginMs = 6000u;

inline uint32_t vbusWakeTotalBudgetMs(uint32_t wdSec)
{
  if (wdSec == 0u) return kVbusWakeRetryBudgetMs;
  return wdSec > 7u ? wdSec * 1000u - kVbusWakeWdMarginMs : 1000u;
}

inline uint32_t vbusWakePmPreWaitMs(uint32_t wdSec)
{
  return (wdSec == 0u || wdSec >= 35u) ? kVbusWakePmPreWaitLongMs : kVbusWakePmSettleMs;
}

inline uint64_t vbusWakePmHoldDeadline(uint64_t waitStartMs, uint64_t wakeDeadlineMs, uint32_t wdSec)
{
  if (wakeDeadlineMs <= waitStartMs + kVbusWakeMinTryMs) return waitStartMs;
  const uint64_t budgetCap = wakeDeadlineMs - kVbusWakeMinTryMs;
  const uint64_t wdHold = (wdSec == 0u || wdSec >= 40u) ? kVbusWakePmHoldMaxMs
                        : (wdSec > 12u ? uint64_t(wdSec - 12u) * 1000u : 0u);
  const uint64_t byWd = waitStartMs + wdHold;
  return byWd < budgetCap ? byWd : budgetCap;
}

inline bool vbusWakeShouldHoldForPm(uint8_t pmStage, uint32_t xhciPwr, uint64_t nowMs, uint64_t holdEndMs)
{
  return pmStage == 1u && xhciPwr == 0u && nowMs < holdEndMs;
}

// Default to keeping Sm8750XhciHost attached under Sm8750UsbHost across VBUS-cut s2idle so
// IOPMrootDomain wakes xHCI inside trace point 0x27 (before notifying powerd/WindowServer in 0x28).
// Set erhai-usb-keep-xhci-pm=0 to restore the legacy liveDown() teardown path.
inline bool keepXhciOnVbusSleep(bool bootArgPresent, uint32_t bootArgValue)
{
  return !bootArgPresent || bootArgValue != 0u;
}

struct XhciHaltResult {
  bool halted = false;
  uint32_t usbcmd = 0;
  uint32_t usbsts = 0;
  const char *why = "";
};

// Stop xHC and mask interrupts before cutting VBUS while keeping Sm8750XhciHost alive as a power child.
template <class Hal>
XhciHaltResult haltXhciForVbusCut(Hal &h, const Xhci &x)
{
  XhciHaltResult r;
  if (!x.sane) {
    r.why = "xHCI caps invalid";
    return r;
  }
  const uint64_t op = opAt(x);
  const uint32_t stopMask = kUsbCmdRun | kUsbCmdInte | kUsbCmdHseie | kUsbCmdCss | kUsbCmdCrs;
  const uint32_t cmd = h.rd(op + kOpUsbCmd);
  if (cmd == 0xffffffffu) {
    r.usbcmd = cmd;
    r.why = "USBCMD read failed";
    return r;
  }
  r.usbcmd = cmd & ~stopMask;
  if (cmd != r.usbcmd) h.wr(op + kOpUsbCmd, r.usbcmd);
  if (!waitBits(h, op + kOpUsbSts, kUsbStsHalted, kUsbStsHalted, kHaltTimeoutUs, kShortPollUs, nullptr, true)) {
    r.usbsts = h.rd(op + kOpUsbSts);
    r.why = r.usbsts == 0xffffffffu ? "USBSTS read failed" : "xHC did not halt before VBUS cut";
    return r;
  }
  r.usbsts = h.rd(op + kOpUsbSts);
  r.halted = true;
  return r;
}

struct HostSleepOffResult {
  bool u3Ok = false;
  bool halted = false;
  bool saved = false;
  bool clocksGated = false;
  uint32_t usbsts = 0;
  uint8_t portsChecked = 0;
  const char *why = "";
};

struct HostSleepOnResult {
  bool clocksOn = false;
  bool usb30WasCollapsed = false;
  bool restored = false;
  bool retained = false;
  uint32_t usbsts = 0;
  const char *why = "";
};

// Reuses XhciHost.h waitBits(..., /*abortOnAllOnes=*/true) to match Linux xhci_handshake() returning -ENODEV on U32_MAX.

// Transition connected enabled ports in U0/U1/U2 into U3 in two passes (validate every port before writing any
// PORTSC) without clearing RW1CS or triggering RW1S bits (PR/WPR), halt xHC, clear interrupt enables, run CMD_CSS,
// and gate GCC clocks while preserving RETAIN_FF_ENABLE.
// hostSleepOn() leaves USBCMD.R/S, INTE, and HSEIE cleared for AppleUSBXHCI to restart on resume.
template <class Hal, class PowerHal>
HostSleepOffResult hostSleepOff(Hal &h, const Xhci &x, PowerHal &ph)
{
  HostSleepOffResult r;
  if (!x.sane) {
    r.why = "xHCI caps invalid";
    return r;
  }
  // Pass 1: validate all ports before writing U3 (xhci-hub.c:1743-1761; checks PORT_OC plus CSC|OCC across all ports).
  for (unsigned port = 1; port <= x.maxPorts; ++port) {
    const uint32_t sc = h.rd(portscAt(x, port));
    if (sc == 0xffffffffu) {
      r.why = "root port read failed";
      return r;
    }
    if (sc & (kPortOc | kPortCsc | kPortOcc)) {
      r.why = "root port change or over-current pending";
      return r;
    }
    if (!(sc & kPortCcs) || !(sc & kPortPed)) continue;
    const uint32_t pls = (sc & kPortPlsMask) >> kPortPlsShift;
    if (pls > kPortPlsU3) {
      r.why = "root port link state not suspendable";
      return r;
    }
  }
  // Pass 2: suspend connected enabled ports not already in U3.
  for (unsigned port = 1; port <= x.maxPorts; ++port) {
    const uint64_t reg = portscAt(x, port);
    uint32_t sc = h.rd(reg);
    if (sc == 0xffffffffu || (sc & (kPortOc | kPortCsc | kPortOcc))) {
      r.why = "root port changed during suspend";
      return r;
    }
    if (!(sc & kPortCcs) || !(sc & kPortPed)) continue;
    ++r.portsChecked;
    const uint32_t pls = (sc & kPortPlsMask) >> kPortPlsShift;
    if (pls != kPortPlsU3) {
      if (pls > kPortPlsU2) {
        r.why = "root port link state not suspendable";
        return r;
      }
      const uint32_t neutral = sc & ~(kPortRwcBits | kPortPed | kPortPr | kPortWpr | kPortPlsMask);
      h.wr(reg, neutral | kPortLws | (kPortPlsU3 << kPortPlsShift));
      bool inU3 = false;
      for (uint32_t attempt = 0; attempt < kU3Retries; ++attempt) {
        h.sleepMs(kU3PollUs / 1000);
        sc = h.rd(reg);
        if (sc == 0xffffffffu) {
          r.why = "root port read failed";
          return r;
        }
        if (((sc & kPortPlsMask) >> kPortPlsShift) == kPortPlsU3) {
          inU3 = true;
          break;
        }
      }
      if (!inU3) {
        r.why = "root port did not enter U3";
        return r;
      }
    }
  }
  r.u3Ok = true;

  const uint64_t op = opAt(x);
  const uint32_t stopMask = kUsbCmdRun | kUsbCmdInte | kUsbCmdHseie | kUsbCmdCss | kUsbCmdCrs;
  const uint32_t cmd = h.rd(op + kOpUsbCmd);
  if (cmd == 0xffffffffu) {
    r.why = "USBCMD read failed";
    return r;
  }
  h.wr(op + kOpUsbCmd, cmd & ~stopMask);
  if (!waitBits(h, op + kOpUsbSts, kUsbStsHalted, kUsbStsHalted, kHaltTimeoutUs, kShortPollUs, nullptr, true)) {
    r.usbsts = h.rd(op + kOpUsbSts);
    r.why = "xHC did not halt before CSS";
    return r;
  }
  r.halted = true;

  const uint32_t haltedCmd = h.rd(op + kOpUsbCmd);
  if (haltedCmd == 0xffffffffu) {
    r.why = "USBCMD read failed before CSS";
    return r;
  }
  h.wr(op + kOpUsbCmd, (haltedCmd & ~kUsbCmdCrs) | kUsbCmdCss);
  if (!waitBits(h, op + kOpUsbSts, kUsbStsSss, 0, kSaveTimeoutUs, kShortPollUs, nullptr, true)) {
    r.usbsts = h.rd(op + kOpUsbSts);
    r.why = "CMD_CSS save handshake timed out";
    return r;
  }
  r.usbsts = h.rd(op + kOpUsbSts);
  if (r.usbsts == 0xffffffffu || (r.usbsts & (kUsbStsSre | kUsbStsHce))) {
    r.why = "CMD_CSS reported SRE/HCE";
    return r;
  }
  r.saved = true;

  const sm8750usb::SleepPowerResult down = sm8750usb::sleepPowerDown(ph);
  if (!down.ok()) {
    r.why = "GCC clock gating rolled back";
    return r;
  }
  r.clocksGated = true;
  return r;
}

// Re-enable TCSR clkrefs, ensure both PWRSTS_RET_ON GDSCs are up, ungate GCC clocks in reverse order, wait for
// STS_CNR == 0, and run CMD_CRS only when save succeeded and USB30 did not lose power.
template <class Hal, class PowerHal>
HostSleepOnResult hostSleepOn(Hal &h, const Xhci &x, PowerHal &ph, const HostSleepOffResult &off)
{
  HostSleepOnResult r;
  if (!off.clocksGated && !off.saved) {
    r.clocksOn = true;
    r.why = "prior suspend did not gate clocks";
    return r;
  }
  const sm8750usb::SleepWakeResult wake = sm8750usb::sleepPowerUp(ph);
  r.usb30WasCollapsed = wake.usb30WasCollapsed;
  r.clocksOn = wake.ok();
  if (!r.clocksOn) {
    r.why = "GCC/GDSC restore failed";
    return r;
  }
  if (!off.saved) {
    r.why = "prior suspend did not save xHCI state";
    return r;
  }
  if (wake.usb30WasCollapsed) {
    r.why = "USB30 GDSC collapsed during sleep";
    return r;
  }
  const uint64_t op = opAt(x);
  if (!waitBits(h, op + kOpUsbSts, kUsbStsCnr, 0, kCnrTimeoutUs, kLongPollUs, nullptr, true)) {
    r.usbsts = h.rd(op + kOpUsbSts);
    r.why = "STS_CNR did not clear before CRS";
    return r;
  }
  const uint32_t cmd = h.rd(op + kOpUsbCmd);
  if (cmd == 0xffffffffu) {
    r.why = "USBCMD read failed before CRS";
    return r;
  }
  h.wr(op + kOpUsbCmd, (cmd & ~kUsbCmdCss) | kUsbCmdCrs);
  if (!waitBits(h, op + kOpUsbSts, kUsbStsRss, 0, kRestoreTimeoutUs, kLongPollUs, nullptr, true)) {
    r.usbsts = h.rd(op + kOpUsbSts);
    r.why = "CMD_CRS restore handshake timed out";
    return r;
  }
  r.usbsts = h.rd(op + kOpUsbSts);
  if (r.usbsts == 0xffffffffu || (r.usbsts & (kUsbStsSre | kUsbStsHce))) {
    r.why = "CMD_CRS reported SRE/HCE";
    return r;
  }
  r.restored = true;
  r.retained = true;
  return r;
}

}  // namespace sm8750usbhost
