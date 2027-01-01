// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan tests for UsbHostSleep.h against a strict model of xHCI PORTSC/USBCMD/USBSTS, GCC clocks, GDSCs,
// TCSR clkrefs, and HostPmState transitions (including sleep/wake races).
#include "UsbHostSleep.h"
#include <cstdio>
#include <map>

using namespace sm8750usbhost;
using namespace sm8750hw;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

namespace {

struct XhciModel {
  uint32_t cmd = kUsbCmdRun | kUsbCmdInte | kUsbCmdHseie, sts = 0;
  uint32_t port1 = kPortCcs | kPortPed | kPortPp;  // connected, enabled, powered, U0
  uint32_t port2 = kPortPp;                        // empty
  bool refuseU3 = false, refuseHalt = false, saveSre = false, restoreSre = false, hce = false;
  bool saveTimeout = false, restoreTimeout = false, cnrStuck = false;
  bool lwsU3Written = false;
  int u3DelayReads = 2, saveReads = 1, restoreReads = 1, cnrReads = 0;
  bool cssSeen = false, crsSeen = false;
  bool refusePort2U3 = false, faultAllOnes = false, faultSts = false;
  uint32_t port1Writes = 0, port1LastWrite = 0, timeUs = 0;

  uint32_t rd(uint64_t pa)
  {
    if (faultAllOnes) return 0xffffffffu;
    if (pa == kXhci + 0x20 + kOpUsbCmd) return cmd;
    if (pa == kXhci + 0x20 + kOpUsbSts) {
      if (faultSts) return 0xffffffffu;
      if ((sts & kUsbStsCnr) && !cnrStuck && --cnrReads <= 0) sts &= ~kUsbStsCnr;
      if ((sts & kUsbStsSss) && !saveTimeout && --saveReads <= 0) {
        sts &= ~kUsbStsSss;
        if (saveSre) sts |= kUsbStsSre;
        if (hce) sts |= kUsbStsHce;
      }
      if ((sts & kUsbStsRss) && !restoreTimeout && --restoreReads <= 0) {
        sts &= ~kUsbStsRss;
        if (restoreSre) sts |= kUsbStsSre;
        if (hce) sts |= kUsbStsHce;
      }
      return sts;
    }
    if (pa == kXhci + 0x20 + kOpPortBase) {
      if (lwsU3Written && !refuseU3 && --u3DelayReads <= 0) {
        port1 = (port1 & ~kPortPlsMask) | (kPortPlsU3 << kPortPlsShift);
      }
      return port1;
    }
    if (pa == kXhci + 0x20 + kOpPortBase + kOpPortStride) return port2;
    return 0;
  }
  void wr(uint64_t pa, uint32_t v)
  {
    if (pa == kXhci + 0x20 + kOpPortBase + kOpPortStride) {
      CHECK((v & kPortRwcBits) == 0);
      CHECK((v & kPortPed) == 0);
      CHECK((v & kPortPr) == 0);
      CHECK((v & kPortWpr) == 0);
      CHECK((v & kPortLws) != 0);
      CHECK(((v & kPortPlsMask) >> kPortPlsShift) == kPortPlsU3);
      if (!refusePort2U3) port2 = (port2 & ~kPortPlsMask) | (kPortPlsU3 << kPortPlsShift);
      return;
    }
    if (pa == kXhci + 0x20 + kOpPortBase) {
      ++port1Writes;
      port1LastWrite = v;
      CHECK((v & kPortRwcBits) == 0);
      CHECK((v & kPortPed) == 0);
      CHECK((v & kPortPr) == 0);
      CHECK((v & kPortWpr) == 0);
      CHECK((v & kPortLws) != 0);
      CHECK(((v & kPortPlsMask) >> kPortPlsShift) == kPortPlsU3);
      lwsU3Written = true;
      return;
    }
    if (pa == kXhci + 0x20 + kOpUsbCmd) {
      // Hardware rejects or misbehaves when CSS and CRS are asserted simultaneously.
      CHECK(!((v & kUsbCmdCss) && (v & kUsbCmdCrs)));
      cmd = v;
      if (!(v & kUsbCmdRun) && !refuseHalt) sts |= kUsbStsHalted;
      if (v & kUsbCmdCss) {
        cssSeen = true;
        sts |= kUsbStsSss;
        cmd &= ~kUsbCmdCss;  // self-clearing after model latches it (still checked above before clearing)
      }
      if (v & kUsbCmdCrs) {
        CHECK((sts & kUsbStsCnr) == 0);
        crsSeen = true;
        sts |= kUsbStsRss;
        cmd &= ~kUsbCmdCrs;
      }
    }
  }
  void delayUs(uint32_t us) { timeUs += us; }
  void sleepMs(uint32_t ms) { timeUs += ms * 1000u; }
};

struct PowerModel {
  std::map<uint32_t, uint32_t> regs;
  uint32_t u2 = 1, u3 = 1;
  bool swCollapseSeen = false, collapseOnWake = false, failGate = false, failWake = false;
  unsigned gatedBranches = 0, tcsrReads = 0;

  PowerModel()
  {
    for (unsigned i = 0; i < sm8750usb::kSleepBranchCount; ++i)
      regs[sm8750usb::kSleepBranches[i].offset] = kCbcrClkEnable;
    regs[kGccUsb30Gdsc] = kGdscPwrOn | kGdscRetainFf;
    regs[kGccUsb30Gdsc + kGdscCfgOff] = kGdscPowerUpComplete;
    regs[kGccUsb3PhyGdsc] = kGdscPwrOn | kGdscRetainFf;
    regs[kGccUsb3PhyGdsc + kGdscCfgOff] = kGdscPowerUpComplete;
  }
  uint32_t gcc(uint32_t off)
  {
    if (failGate && off == sm8750usb::kSleepBranches[0].offset) return regs[off] & ~kCbcrClkOff;
    if (failWake && off == kGccUsb3PhyGdsc + kGdscCfgOff) return 0;
    const uint32_t v = regs[off];
    if (off == kGccUsb30Gdsc + kGdscCfgOff && collapseOnWake) {
      collapseOnWake = false;
      return 0;
    }
    return v;
  }
  void gccWrite(uint32_t off, uint32_t v)
  {
    if ((off == kGccUsb30Gdsc || off == kGccUsb3PhyGdsc) && (v & kGdscSwCollapse)) swCollapseSeen = true;
    regs[off] = v;
    if ((v & kCbcrClkEnable) == 0 && off != kGccUsb30Gdsc && off != kGccUsb3PhyGdsc) {
      regs[off] |= kCbcrClkOff;
      ++gatedBranches;
    } else if ((v & kCbcrClkEnable) != 0 && off != kGccUsb30Gdsc && off != kGccUsb3PhyGdsc) {
      regs[off] &= ~kCbcrClkOff;
    }
  }
  uint32_t tcsrUsb2() { ++tcsrReads; return u2; }
  void tcsrUsb2Write(uint32_t v) { u2 = v; }
  uint32_t tcsrUsb3() { return u3; }
  void tcsrUsb3Write(uint32_t v) { u3 = v; }
  void udelay(unsigned) {}
};

Xhci makeXhci()
{
  Xhci x;
  x.sane = true;
  x.capLength = 0x20;
  x.maxPorts = 2;
  return x;
}

void testPmStateRaces()
{
  // kOff -> kOn before portThread runs: must cancel pending suspend and never gate clocks while awake.
  {
    HostPmState pm;
    CHECK(pm.requestOff());
    CHECK(!pm.requestOn());
    CHECK(pm.nextAction() == HostPmState::Action::none);
    CHECK(pm.mmioAllowed());
  }
  // kOn arrives mid-hostSleepOff(): requestOn() must wait (return true), finishSuspend() returns false, then resume acks.
  {
    HostPmState pm;
    CHECK(pm.requestOff());
    CHECK(pm.nextAction() == HostPmState::Action::suspend);
    CHECK(pm.requestOn());
    CHECK(!pm.finishSuspend(true));
    CHECK(!pm.mmioAllowed());
    CHECK(pm.nextAction() == HostPmState::Action::resume);
    CHECK(pm.finishResume(true));
    CHECK(pm.mmioAllowed());
  }
  // Clock restore failure latches failed=true so MMIO stays permanently blocked, and future kOff acks cleanly.
  {
    HostPmState pm;
    pm.requestOff();
    CHECK(pm.finishSuspend(true));
    CHECK(pm.requestOn());
    CHECK(pm.finishResume(false));
    CHECK(!pm.mmioAllowed());
    CHECK(pm.nextAction() == HostPmState::Action::none);
    CHECK(pm.requestOff());
    CHECK(pm.nextAction() == HostPmState::Action::ackOnly);
    CHECK(pm.consumeAck());
    CHECK(pm.nextAction() == HostPmState::Action::none);
  }
  // finishSuspend(false) must mark sleepDone so nextAction() returns none (no spin / duplicate ack / log storm).
  {
    HostPmState pm;
    pm.requestOff();
    CHECK(pm.nextAction() == HostPmState::Action::suspend);
    CHECK(pm.finishSuspend(false));
    CHECK(!pm.suspended && !pm.ackPending);
    CHECK(pm.nextAction() == HostPmState::Action::none);
    CHECK(!pm.finishSuspend(false));
    CHECK(!pm.requestOn());
    CHECK(pm.nextAction() == HostPmState::Action::none);
    CHECK(pm.mmioAllowed());
  }
  // kOn arriving mid-suspend when !hostActive must still ack via ackOnly instead of spinning or dropping the ack.
  {
    HostPmState pm;
    pm.requestOff();
    CHECK(pm.nextAction() == HostPmState::Action::suspend);
    CHECK(pm.requestOn());
    CHECK(!pm.finishSuspend(false));
    CHECK(pm.nextAction() == HostPmState::Action::ackOnly);
    CHECK(pm.consumeAck());
    CHECK(pm.nextAction() == HostPmState::Action::none);
  }
  // Pre-resume timeout abort keeps suspended=true so portThread runs full retry after kOn.
  {
    HostPmState pm;
    CHECK(pm.requestOff());
    CHECK(pm.nextAction() == HostPmState::Action::suspend);
    CHECK(pm.finishSuspend(true));
    CHECK(pm.beginPreResume());
    CHECK(pm.preResuming && pm.suspended && !pm.mmioAllowed());
    pm.abortPreResume();
    CHECK(!pm.preResuming && pm.suspended && !pm.mmioAllowed());
    CHECK(pm.requestOn());
    CHECK(pm.nextAction() == HostPmState::Action::resume);
    CHECK(pm.finishResume(true));
    CHECK(pm.mmioAllowed());
  }
  // Pre-resume success clears suspended so subsequent kOn returns kAckNow without double-resume.
  {
    HostPmState pm;
    CHECK(pm.requestOff());
    CHECK(pm.nextAction() == HostPmState::Action::suspend);
    CHECK(pm.finishSuspend(true));
    CHECK(pm.beginPreResume());
    CHECK(!pm.finishPreResume(true));
    CHECK(!pm.suspended && !pm.preResuming && !pm.mmioAllowed());
    CHECK(!pm.requestOn());
    CHECK(pm.mmioAllowed());
  }
  // kOff arriving in the Action::ackOnly window must not be swallowed by consumeAck(); suspend must run first.
  {
    HostPmState pm;
    pm.requestOff();
    CHECK(pm.nextAction() == HostPmState::Action::suspend);
    CHECK(pm.requestOn());
    CHECK(!pm.finishSuspend(false));
    CHECK(pm.nextAction() == HostPmState::Action::ackOnly);
    CHECK(pm.requestOff());
    CHECK(!pm.consumeAck());
    CHECK(pm.ackPending);
    CHECK(pm.nextAction() == HostPmState::Action::suspend);
    CHECK(pm.finishSuspend(false));
    CHECK(pm.nextAction() == HostPmState::Action::none);
  }
  // kOff arriving mid-resume must defer its ack until the subsequent suspend finishes; clock failure acks immediately.
  {
    HostPmState pm;
    pm.requestOff();
    CHECK(pm.nextAction() == HostPmState::Action::suspend);
    CHECK(pm.finishSuspend(true));
    CHECK(pm.requestOn());
    CHECK(pm.nextAction() == HostPmState::Action::resume);
    CHECK(pm.requestOff());
    CHECK(!pm.finishResume(true));
    CHECK(!pm.mmioAllowed());
    CHECK(pm.nextAction() == HostPmState::Action::suspend);
    CHECK(pm.finishSuspend(true));
    CHECK(pm.nextAction() == HostPmState::Action::none);
  }
  {
    HostPmState pm;
    pm.requestOff();
    pm.nextAction();
    pm.finishSuspend(true);
    pm.requestOn();
    CHECK(pm.nextAction() == HostPmState::Action::resume);
    CHECK(pm.requestOff());
    CHECK(pm.finishResume(false));
    CHECK(pm.failed && !pm.mmioAllowed());
    CHECK(pm.nextAction() == HostPmState::Action::none);
  }
}

void testPreResumeLifecycle()
{
  // Normal PostResume path: runs while asleep == true, clears suspended, keeps mmio blocked until kOn arrives,
  // and lets the subsequent kOn acknowledge immediately without re-running hostSleepOn().
  {
    HostPmState pm;
    CHECK(!pm.beginPreResume());  // not suspended yet
    CHECK(pm.requestOff());
    CHECK(pm.nextAction() == HostPmState::Action::suspend);
    CHECK(pm.finishSuspend(true));
    CHECK(pm.beginPreResume());
    CHECK(!pm.beginPreResume());  // never run twice concurrently
    CHECK(pm.nextAction() == HostPmState::Action::none);
    CHECK(!pm.finishPreResume(true));  // asleep is still true: no ack yet
    CHECK(!pm.suspended && !pm.preResuming && !pm.mmioAllowed());
    CHECK(!pm.requestOn());            // already restored: kAckNow
    CHECK(pm.mmioAllowed());
    CHECK(pm.nextAction() == HostPmState::Action::none);
  }

  // kOn arriving mid-PostResume waits (requestOn returns true) and is acknowledged by finishPreResume().
  {
    HostPmState pm;
    pm.requestOff();
    pm.nextAction();
    pm.finishSuspend(true);
    CHECK(pm.beginPreResume());
    CHECK(pm.requestOn());
    CHECK(pm.nextAction() == HostPmState::Action::none);  // preResuming blocks duplicate portThread resume
    CHECK(pm.finishPreResume(true));
    CHECK(!pm.ackPending && pm.mmioAllowed());
    CHECK(pm.nextAction() == HostPmState::Action::none);
  }

  // Clock restore failure during PostResume latches failed=true so MMIO stays permanently blocked, and kOn acks cleanly.
  {
    HostPmState pm;
    pm.requestOff();
    pm.nextAction();
    pm.finishSuspend(true);
    CHECK(pm.beginPreResume());
    CHECK(!pm.finishPreResume(false));
    CHECK(pm.failed && !pm.mmioAllowed());
    CHECK(pm.requestOn());
    CHECK(pm.nextAction() == HostPmState::Action::ackOnly);
    CHECK(pm.consumeAck());
    CHECK(pm.nextAction() == HostPmState::Action::none);
  }

  // PostResume followed by another kOff without an intervening kOn must run suspend again.
  {
    HostPmState pm;
    pm.requestOff();
    pm.nextAction();
    pm.finishSuspend(true);
    CHECK(pm.beginPreResume());
    CHECK(!pm.finishPreResume(true));
    CHECK(pm.requestOff());
    CHECK(pm.nextAction() == HostPmState::Action::suspend);
  }

  // kOff arriving mid-PostResume must not be acked prematurely while hostSleepOn() is running.
  {
    HostPmState pm;
    pm.requestOff();
    pm.nextAction();
    pm.finishSuspend(true);
    CHECK(pm.beginPreResume());
    CHECK(pm.requestOff());
    CHECK(pm.nextAction() == HostPmState::Action::none);
    CHECK(!pm.consumeAck());
    CHECK(!pm.finishPreResume(true));
    CHECK(pm.nextAction() == HostPmState::Action::suspend);
    CHECK(pm.finishSuspend(true));
    CHECK(!pm.ackPending);
  }
}

}  // namespace

int main()
{
  const Xhci x = makeXhci();
  testPmStateRaces();
  testPreResumeLifecycle();

  // Normal U3 (masking RW1CS, RW1S PR/WPR, and PED to 0 while keeping PP), CMD_CSS, no SW_COLLAPSE, CNR wait, clean CMD_CRS.
  {
    XhciModel xm;
    xm.port1 |= kPortRwcBits & ~(kPortCsc | kPortOcc);
    xm.port1 |= kPortPr | kPortWpr;
    PowerModel pm;
    const HostSleepOffResult off = hostSleepOff(xm, x, pm);
    CHECK(off.u3Ok && off.halted && off.saved && off.clocksGated && off.portsChecked == 1);
    CHECK(xm.port1Writes == 1 && (xm.port1LastWrite & kPortPp));
    CHECK((xm.cmd & (kUsbCmdRun | kUsbCmdInte | kUsbCmdHseie)) == 0);
    CHECK(xm.cssSeen && !pm.swCollapseSeen && pm.gatedBranches == sm8750usb::kSleepBranchCount);
    xm.sts |= kUsbStsCnr;
    xm.cnrReads = 2;
    const HostSleepOnResult on = hostSleepOn(xm, x, pm, off);
    CHECK(on.clocksOn && !on.usb30WasCollapsed && on.restored && on.retained && xm.crsSeen);
  }

  // Non-suspendable PLS (RxDetect = 5) or pending CSC must abort before touching PORTSC or CMD_CSS.
  {
    XhciModel xm;
    xm.port1 = kPortCcs | kPortPed | kPortPp | (5u << kPortPlsShift);
    PowerModel pm;
    const HostSleepOffResult off = hostSleepOff(xm, x, pm);
    CHECK(!off.u3Ok && xm.port1Writes == 0 && !xm.cssSeen && pm.gatedBranches == 0);
  }
  {
    XhciModel xm;
    xm.port1 |= kPortCsc;
    PowerModel pm;
    const HostSleepOffResult off = hostSleepOff(xm, x, pm);
    CHECK(!off.u3Ok && xm.port1Writes == 0 && !xm.cssSeen);
  }

  // Disconnected port with pending CSC or OCC must bail out before touching port 1 or CMD_CSS.
  {
    XhciModel xm;
    xm.port2 = kPortPp | kPortCsc;
    PowerModel pm;
    const auto off = hostSleepOff(xm, x, pm);
    CHECK(!off.u3Ok && xm.port1Writes == 0 && !xm.cssSeen && pm.gatedBranches == 0);
  }
  {
    XhciModel xm;
    xm.port2 = kPortPp | kPortOcc;
    PowerModel pm;
    const auto off = hostSleepOff(xm, x, pm);
    CHECK(!off.u3Ok && xm.port1Writes == 0 && !xm.cssSeen && pm.gatedBranches == 0);
  }
  // Port already in U3 skips PORTSC write; port 1 in U1 transitions cleanly.
  {
    XhciModel xm;
    xm.port1 = kPortCcs | kPortPed | kPortPp | (kPortPlsU3 << kPortPlsShift);
    PowerModel pm;
    const auto off = hostSleepOff(xm, x, pm);
    CHECK(off.u3Ok && off.saved && xm.port1Writes == 0);
  }
  {
    XhciModel xm;
    xm.port1 = kPortCcs | kPortPed | kPortPp | (1u << kPortPlsShift);
    PowerModel pm;
    const auto off = hostSleepOff(xm, x, pm);
    CHECK(off.u3Ok && off.saved && xm.port1Writes == 1);
  }
  // Pass 1 must reject port 2 CSC/OCC or non-suspendable PLS BEFORE writing U3 to port 1.
  {
    XhciModel xm;
    xm.port2 = kPortCcs | kPortPed | kPortPp | (5u << kPortPlsShift);
    PowerModel pm;
    const auto off = hostSleepOff(xm, x, pm);
    CHECK(!off.u3Ok && xm.port1Writes == 0 && !xm.cssSeen && pm.gatedBranches == 0);
  }
  {
    XhciModel xm;
    xm.port2 = kPortCcs | kPortPed | kPortPp;
    xm.refusePort2U3 = true;
    PowerModel pm;
    const auto off = hostSleepOff(xm, x, pm);
    CHECK(!off.u3Ok && !xm.cssSeen && pm.gatedBranches == 0);
    CHECK(xm.timeUs >= kU3Retries * kU3PollUs);
  }
  // 0xffffffff MMIO fault must fail immediately in Pass 1 and inside waitXhciBits() without waiting or writing CMD_CSS.
  {
    XhciModel xm;
    xm.faultAllOnes = true;
    PowerModel pm;
    const auto off = hostSleepOff(xm, x, pm);
    CHECK(!off.u3Ok && !off.halted && !xm.cssSeen && xm.timeUs == 0);
  }
  {
    XhciModel xm;
    xm.port1 = kPortCcs | kPortPed | kPortPp | (kPortPlsU3 << kPortPlsShift);
    xm.faultSts = true;
    PowerModel pm;
    const auto off = hostSleepOff(xm, x, pm);
    CHECK(off.u3Ok && !off.halted && !off.saved && !xm.cssSeen && pm.gatedBranches == 0 && xm.timeUs == 0);
    CHECK(!waitBits(xm, kXhci + 0x20 + kOpUsbSts, kUsbStsHalted, kUsbStsHalted, kHaltTimeoutUs, kShortPollUs, nullptr, true));
    CHECK(xm.timeUs == 0);
  }

  // Stuck U0, halt fail, STS_SSS busy, save timeout, save SRE, save HCE, clock-gate rollback (plus timeout bound checks).
  {
    XhciModel xm; xm.refuseU3 = true; PowerModel pm;
    const auto off = hostSleepOff(xm, x, pm);
    CHECK(!off.u3Ok && !off.saved && !xm.cssSeen && pm.gatedBranches == 0 && xm.timeUs == kU3Retries * kU3PollUs);
  }
  {
    XhciModel xm; xm.refuseHalt = true; PowerModel pm;
    const auto off = hostSleepOff(xm, x, pm);
    CHECK(off.u3Ok && !off.halted && !off.saved && !xm.cssSeen && pm.gatedBranches == 0 && xm.timeUs >= kHaltTimeoutUs);
    const unsigned beforeTcsr = pm.tcsrReads;
    const auto on = hostSleepOn(xm, x, pm, off);
    CHECK(on.clocksOn && !on.restored && !on.retained && !xm.crsSeen && pm.tcsrReads == beforeTcsr);
  }
  {
    XhciModel xm; xm.saveTimeout = true; PowerModel pm;
    const auto off = hostSleepOff(xm, x, pm);
    CHECK(off.halted && !off.saved && !off.clocksGated && pm.gatedBranches == 0 && xm.timeUs >= kSaveTimeoutUs);
  }
  {
    XhciModel xm; xm.saveSre = true; PowerModel pm;
    const auto off = hostSleepOff(xm, x, pm);
    CHECK(off.halted && !off.saved && pm.gatedBranches == 0);
  }
  {
    XhciModel xm; xm.hce = true; PowerModel pm;
    const auto off = hostSleepOff(xm, x, pm);
    CHECK(off.halted && !off.saved && pm.gatedBranches == 0);
  }
  {
    XhciModel xm; PowerModel pm; pm.failGate = true;
    const auto off = hostSleepOff(xm, x, pm);
    CHECK(off.saved && !off.clocksGated);
    const auto on = hostSleepOn(xm, x, pm, off);
    CHECK(on.clocksOn && on.retained && xm.crsSeen);
  }

  // Wake: failed clock restore, collapsed USB30 GDSC, stuck CNR, restore timeout, restore SRE, restore HCE.
  {
    XhciModel xm; PowerModel pm;
    const auto off = hostSleepOff(xm, x, pm);
    pm.failWake = true;
    const auto on = hostSleepOn(xm, x, pm, off);
    CHECK(!on.clocksOn && !on.retained && !xm.crsSeen);
  }
  {
    XhciModel xm; PowerModel pm;
    const auto off = hostSleepOff(xm, x, pm);
    pm.collapseOnWake = true;
    const auto on = hostSleepOn(xm, x, pm, off);
    CHECK(on.clocksOn && on.usb30WasCollapsed && !on.retained && !xm.crsSeen);
  }
  {
    XhciModel xm; PowerModel pm;
    const auto off = hostSleepOff(xm, x, pm);
    xm.sts |= kUsbStsCnr; xm.cnrStuck = true; xm.timeUs = 0;
    const auto on = hostSleepOn(xm, x, pm, off);
    CHECK(on.clocksOn && !on.retained && !xm.crsSeen && xm.timeUs >= kCnrTimeoutUs);
  }
  {
    XhciModel xm; PowerModel pm;
    const auto off = hostSleepOff(xm, x, pm);
    xm.restoreTimeout = true; xm.timeUs = 0;
    const auto on = hostSleepOn(xm, x, pm, off);
    CHECK(on.clocksOn && !on.retained && xm.crsSeen && xm.timeUs >= kRestoreTimeoutUs);
  }
  {
    XhciModel xm; PowerModel pm;
    const auto off = hostSleepOff(xm, x, pm);
    xm.restoreSre = true;
    const auto on = hostSleepOn(xm, x, pm, off);
    CHECK(on.clocksOn && !on.retained && xm.crsSeen);
  }
  {
    XhciModel xm; PowerModel pm;
    const auto off = hostSleepOff(xm, x, pm);
    xm.hce = true;
    const auto on = hostSleepOn(xm, x, pm, off);
    CHECK(on.clocksOn && !on.retained && xm.crsSeen);
  }

  // Pass 1 must reject active PORT_OC (1<<3) even when PORT_OCC is clear, with zero PORTSC writes.
  {
    XhciModel xm; PowerModel pm;
    xm.port1 |= kPortOc;
    const auto off = hostSleepOff(xm, x, pm);
    CHECK(!off.u3Ok && !off.saved && !off.clocksGated && xm.port1Writes == 0);
  }
  // Halt timeout matches xhci.c:955 (XHCI_MAX_HALT_USEC * 2 = 64000 us): 40 ms succeeds, stuck halt fails at >= 64 ms.
  {
    struct DelayedHaltModel : XhciModel {
      uint32_t rd(uint64_t pa) {
        if (pa == kXhci + 0x20 + kOpUsbSts && timeUs >= 40000) sts |= kUsbStsHalted;
        return XhciModel::rd(pa);
      }
    } xm;
    PowerModel pm;
    xm.refuseHalt = true;
    const auto off = hostSleepOff(xm, x, pm);
    CHECK(off.halted && off.saved && off.clocksGated);
  }
  {
    XhciModel xm; PowerModel pm;
    xm.refuseHalt = true;
    const auto off = hostSleepOff(xm, x, pm);
    CHECK(!off.halted && !off.saved && !off.clocksGated && xm.timeUs >= 64000u);
  }
  // Symmetric failure ack when kOn then kOff arrive mid-PostResume and clocks fail to restore.
  {
    HostPmState pm;
    pm.requestOff();
    pm.nextAction();
    pm.finishSuspend(true);
    CHECK(pm.beginPreResume());
    CHECK(pm.requestOn());
    CHECK(pm.requestOff());
    CHECK(pm.finishPreResume(false));
    CHECK(pm.failed && !pm.ackPending && !pm.mmioAllowed());
  }
  // Sm8750XhciHost slot 260 wake retention policy helper.
  {
    CHECK(shouldRetainOnWake(false, 1, false));
    CHECK(shouldRetainOnWake(true, 3, false));
    CHECK(!shouldRetainOnWake(true, 1, false));
    CHECK(shouldRetainOnWake(true, 1, true));
  }
  // Post-VBUS-cut liveUp() retry policy bounds.
  {
    CHECK(!vbusWakeRetryable(nullptr));
    CHECK(!vbusWakeRetryable(""));
    CHECK(!vbusWakeRetryable("VBUS restore failed"));
    CHECK(!vbusWakeRetryable("GCC/GDSC restore failed"));
    CHECK(vbusWakeRetryable("the controller does not run"));
    CHECK(vbusWakeRetryable("Apple's driver did not start"));
    CHECK(vbusWakeRetryable("a root port has no power"));
    CHECK(vbusWakeRetryable("previous xHCI still stopping"));
    CHECK(vbusWakeRetryable("the role switch"));
    CHECK(vbusWakeCanRetry(1, 0, kVbusWakeRetryBudgetMs, "the controller does not run"));
    CHECK(vbusWakeCanRetry(2, 13000, kVbusWakeRetryBudgetMs, "the controller does not run"));
    CHECK(!vbusWakeCanRetry(2, 14000, kVbusWakeRetryBudgetMs, "the controller does not run"));
    CHECK(!vbusWakeCanRetry(3, 0, kVbusWakeRetryBudgetMs, "the controller does not run"));
    CHECK(!vbusWakeCanRetry(1, 0, kVbusWakeRetryBudgetMs, "VBUS restore failed"));
    CHECK(vbusWakeBackoffMs(1) == 500u && vbusWakeBackoffMs(2) == 1000u);
    CHECK(vbusWakeTotalBudgetMs(0) == kVbusWakeRetryBudgetMs);
    CHECK(vbusWakeTotalBudgetMs(25) == 19000u);
    CHECK(vbusWakeTotalBudgetMs(45) == 39000u);
    CHECK(vbusWakeTotalBudgetMs(5) == 1000u);
    CHECK(vbusWakePmPreWaitMs(0) == 1500u);
    CHECK(vbusWakePmPreWaitMs(25) == kVbusWakePmSettleMs);
    CHECK(vbusWakePmPreWaitMs(45) == 1500u);
    CHECK(vbusWakePmHoldDeadline(1000, 40000, 45) == 34000u);
    CHECK(vbusWakePmHoldDeadline(1000, 20000, 25) == 14000u);
    CHECK(vbusWakePmHoldDeadline(35000, 38000, 45) == 35000u);
    CHECK(vbusWakeShouldHoldForPm(1, 0, 10000, 34000));
    CHECK(!vbusWakeShouldHoldForPm(2, 0, 10000, 34000));
    CHECK(!vbusWakeShouldHoldForPm(1, 3, 10000, 34000));
    CHECK(!vbusWakeShouldHoldForPm(1, 0, 34000, 34000));
    CHECK(keepXhciOnVbusSleep(false, 0));
    CHECK(keepXhciOnVbusSleep(true, 1));
    CHECK(!keepXhciOnVbusSleep(true, 0));
  }
  // haltXhciForVbusCut() masks interrupts and waits for STS_HALT without touching CSS/CRS.
  {
    XhciModel hal;
    Xhci x;
    x.sane = true;
    x.capLength = 0x20;
    x.maxPorts = 2;
    hal.cmd = kUsbCmdRun | kUsbCmdInte | kUsbCmdHseie | kUsbCmdCss | kUsbCmdCrs | (1u << 10);
    hal.sts = 0;
    const XhciHaltResult r = haltXhciForVbusCut(hal, x);
    CHECK(r.halted && r.usbcmd == (1u << 10) && (r.usbsts & kUsbStsHalted) && !hal.cssSeen && !hal.crsSeen);
    // Refuse to hang when the controller refuses to halt.
    XhciModel stuck;
    stuck.refuseHalt = true;
    CHECK(!haltXhciForVbusCut(stuck, x).halted);
    // All-ones MMIO read aborts immediately.
    XhciModel dead;
    dead.faultAllOnes = true;
    const XhciHaltResult rd = haltXhciForVbusCut(dead, x);
    CHECK(!rd.halted && rd.usbcmd == 0xffffffffu);
    // Invalid xHCI caps refuses to touch MMIO.
    Xhci bad;
    CHECK(!haltXhciForVbusCut(dead, bad).halted);
  }

  if (failures) {
    std::printf("host_sleep: %d FAIL\n", failures);
    return 1;
  }
  std::puts("host_sleep: ok");
  return 0;
}
