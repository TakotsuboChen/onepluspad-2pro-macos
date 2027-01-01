// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sm8750UsbHost: the one owner of the SM8750's USB-C port, and the port's USB host mode (the DWC3 at usb@a600000 as an xHCI), native at
// EL1. One thread follows the DSP's port notifications and connector status, sets the port's switch, runs the external display's pass
// (Sm8750UsbcPort.h), and borrows the controller from Sm8750Dwc3 while the partner is a peripheral, a hub or a dock: switched to host
// mode, our subclass of Apple's AppleUSBXHCI (Sm8750XhciHost) runs it on Sm8750UsbHostNub: usb-host0, the core's first 32 KiB,
// interrupt source 0 over SPI 133, with the SMMU stream 0x40 on Sm8750Dwc3's identity map.
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <LogLine.h>
#include <IOKit/IODeviceMemory.h>
#include <libkern/libkern.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <IOKit/IORegistryEntry.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include "CmdDbCopy.h"
#include "ComboPhy.h"
#include "HostTrace.h"
#include "NubInterrupt.h"
#include "PortNotification.h"
#include "PortRole.h"
#include "Sm8750Irq.h"
#include "Sm8750RpmhVote.h"
#include "Usbss.h"
#include "UsbDomain.h"
#include "UsbHandoff.h"           // Sm8750Dwc3's side of the hand-off
#include "UsbHostSleep.h"
#include "XhciHost.h"
#include <Sm8750PowerContract.h>
#include <Sm8750UsbcContract.h>   // ErhaiPower's connector status
#include <Sm8750UsbcPort.h>
#include <Sm8750AdspContract.h>   // and the DSP's port notifications

using namespace sm8750usbhost;

extern "C" {
// The kernel's serialized PMIC SDAM access (the boot stages and the sleep forensics use it too).
int sm8750_sdam_read8(uint16_t ppid, uint8_t reg, uint8_t *val);
int sm8750_sdam_write8(uint16_t ppid, uint8_t reg, uint8_t val);
// The same write for the panic flow: it gives up when the SPMI lock stays taken for 2 ms (a CPU the panic stopped holds it).
int sm8750_sdam_write8_now(uint16_t ppid, uint8_t reg, uint8_t val);
int erhai_power_sleep_vbus(bool cut, uint32_t timeoutMs);
int erhai_power_sleep_vbus_start(bool cut, uint32_t *seqOut);
int erhai_power_sleep_vbus_wait(uint32_t seq, uint32_t timeoutMs);
}

namespace {

// One log line, through the shared splitter (LogLine.h): a line longer than the console keeps goes out in pieces.
void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  erhai_log::vlogf("Sm8750UsbHost: ", fmt, ap);
  va_end(ap);
}

uint64_t nowMs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000;
}

// Explicit ldr/str (a store's value always in a register, never the zero register: Qualcomm's trapped MMIO).
inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]" ::"r"(v), "r"(a) : "memory"); }
inline void dsb() { __asm__ volatile("dsb sy" ::: "memory"); }

// ------------------------------------------------------------------------------------------------ MMIO pages, mapped on demand
struct Page {
  uint64_t pa;
  IOMemoryMap *map;
  uintptr_t va;
};
constexpr unsigned kMaxPages = 32;
Page gPages[kMaxPages];
unsigned gPageCount;
IOLock *gPageLock;
volatile bool gPanicking;

uintptr_t pageVa(uint64_t pa)
{
  const uint64_t base = pa & ~0xfffull;
  const unsigned seen = __atomic_load_n(&gPageCount, __ATOMIC_ACQUIRE);
  for (unsigned i = 0; i < seen; ++i)
    if (gPages[i].pa == base) return gPages[i].va;
  if (__atomic_load_n(&gPanicking, __ATOMIC_ACQUIRE) || !gPageLock) return 0;
  IOLockLock(gPageLock);
  const unsigned count = __atomic_load_n(&gPageCount, __ATOMIC_RELAXED);
  for (unsigned i = 0; i < count; ++i) {
    if (gPages[i].pa == base) {
      const uintptr_t va = gPages[i].va;
      IOLockUnlock(gPageLock);
      return va;
    }
  }
  if (count == kMaxPages) {
    IOLockUnlock(gPageLock);
    return 0;
  }
  IODeviceMemory *m = IODeviceMemory::withRange(base, 0x1000);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) {
    IOLockUnlock(gPageLock);
    return 0;
  }
  const uintptr_t va = uintptr_t(map->getVirtualAddress());
  gPages[count] = {base, map, va};
  __atomic_store_n(&gPageCount, count + 1, __ATOMIC_RELEASE);
  IOLockUnlock(gPageLock);
  return va;
}

bool gSleepPagesReady;

bool preMapSleepPages()
{
  // Map all fixed GCC/TCSR pages read or written by UsbSleep.h before PostResume can run.
  return pageVa(sm8750hw::kGcc + sm8750hw::kGccUsb30Gdsc) &&
         pageVa(sm8750hw::kGcc + sm8750hw::kGccUsb3PhyGdsc) &&
         pageVa(sm8750hw::kTcsrUsb2ClkRef) &&
         pageVa(sm8750hw::kTcsrUsb3ClkRef);
}

uint32_t load(uint64_t pa)
{
  const uintptr_t va = pageVa(pa);
  return va ? rd32(va + uintptr_t(pa & 0xfff)) : 0xffffffffu;
}
// Each store followed by a dsb.
void store(uint64_t pa, uint32_t v)
{
  const uintptr_t va = pageVa(pa);
  if (!va) return;
  wr32(va + uintptr_t(pa & 0xfff), v);
  dsb();
}

// XhciHost.h's Hal.
struct KernelHal {
  uint32_t rd(uint64_t pa) { return load(pa); }
  void wr(uint64_t pa, uint32_t v) { store(pa, v); }
  void delayUs(uint32_t us) { IODelay(us); }
  void sleepMs(uint32_t ms) { IOSleep(ms); }
  // The USB30 GDSC and the four branch clocks of the core and its glue, re-read now (the QSCRATCH store gate, K:7dffd78b342d).
  bool glueClocked()
  {
    using namespace sm8750hw;
    return gdscOn(load(kGcc + kGccUsb30Gdsc)) && branchOn(load(kGcc + kGccUsb30Master)) && branchOn(load(kGcc + kGccUsb30Sleep)) &&
           branchOn(load(kGcc + kGccCfgNocUsb3Axi)) && branchOn(load(kGcc + kGccAggreUsb3Axi));
  }
  // The combo PHY's supplies, Linux's vdda-pll and vdda-phy, voted once and for good: USB's high-speed PHY and others share them.
  bool rails()
  {
    static bool on = false;
    if (!on) on = voteRail("ldog3", 1200) && voteRail("ldod2", 880);
    return on;
  }

 private:
  static bool voteRail(const char *name, uint32_t mv);
};
KernelHal gHal;
ComboPhy<KernelHal> gPhy(gHal);
struct HostPowerHal {
  uint32_t gcc(uint32_t off) { return load(sm8750hw::kGcc + off); }
  void gccWrite(uint32_t off, uint32_t v) { store(sm8750hw::kGcc + off, v); }
  uint32_t tcsrUsb2() { return load(sm8750hw::kTcsrUsb2ClkRef); }
  void tcsrUsb2Write(uint32_t v) { store(sm8750hw::kTcsrUsb2ClkRef, v); }
  uint32_t tcsrUsb3() { return load(sm8750hw::kTcsrUsb3ClkRef); }
  void tcsrUsb3Write(uint32_t v) { store(sm8750hw::kTcsrUsb3ClkRef, v); }
  void udelay(unsigned us) { IODelay(us); }
};
HostPowerHal gPowerHal;

bool KernelHal::voteRail(const char *name, uint32_t mv)
{
  uint8_t *db = sm8750CmdDbCopy();
  Sm8750CmdDbEntry vrm;
  const bool found = !sm8750_cmd_db_find(db, name, Sm8750CmdDbSlaveVrm, &vrm);
  sm8750CmdDbFree(db);
  // qcom-rpmh-regulator.c: mode (7, high power), voltage, enable.
  const sm8750_rpmh_cmd c[] = {{vrm.addr + 8, 7, 1}, {vrm.addr, mv, 1}, {vrm.addr + 4, 1, 1}};
  return found && !sm8750_rpmh_write_batch(0, c, 3);
}

bool hostSwitchLogged(SwitchResult &sw, bool usb3)
{
  sw = hostSwitch(gHal, usb3, erhaiusb::forceGen1);
  const CoreWords &f = sw.found, &n = sw.now;
  note("host switch: GSNPSID %08x GVERSION %08x; found GCTL %08x (PRTCAPDIR %u) DCTL %08x (run/stop %u, halted %u in %u us) GEVNTSIZ "
       "%08x, override %u of 3, PIPE clock from %s; DCTL.CSFTRST %s in %u us, GCTL soft reset %s",
       sw.gsnpsid, sw.gversion, f.gctl, prtcap(f.gctl), f.dctl, sw.wasRunning, sw.devHalted, sw.haltUs, f.gevntsiz,
       unsigned((f.qsHs & sm8750hw::kQsUtmiOtgVbusValid) != 0) + unsigned((f.qsHs & sm8750hw::kQsSwSessvldSel) != 0) +
           unsigned((f.qsSs & sm8750hw::kQsLane0PwrPresent) != 0),
       utmiAsPipeBits(n.qsGeneral) ? "UTMI" : "the USB 3 PHY", sw.csftrst ? "cleared" : "-", sw.csftrstUs, sw.gctlReset ? "pulsed 100 ms" : "not needed");
  note("host switch: now GCTL %08x (PRTCAPDIR %u) GSTS %08x (CURMOD %u after %u us) GUSB2PHYCFG %08x GUSB3PIPECTL %08x; "
       "QSCRATCH general %08x hs %08x ss %08x; %u stores (%u QSCRATCH, each after the clocks read on): %s",
       n.gctl, prtcap(n.gctl), n.gsts, n.gsts & 3u, sw.curmodUs, n.gusb2, n.gusb3, n.qsGeneral, n.qsHs, n.qsSs, sw.stores,
       sw.glueStores, sw.ok ? "host mode" : sw.why);
  note("host switch: as Linux's host: GCTL clock gating %s%s, GUCTL1 %08x (RESUME_OPMODE_HS_HOST %u), GUSB2PHYCFG SUSPHY %u ENBLSLPM %u",
       (n.gctl & kGctlDsblClkGtng) ? "off" : "ON", sw.clockGatingOff ? " (turned off here)" : "", n.guctl1,
       (n.guctl1 & kGuctl1ResumeOpmodeHsHost) != 0, (n.gusb2 & kGusb2PhySusphy) != 0, (n.gusb2 & kGusb2PhyEnblslpm) != 0);
  if (needsForceGen1(sw.gsnpsid, erhaiusb::forceGen1))
    note("host switch: LLUCTL %08x->%08x (FORCE_GEN1 %u, %s)", f.lluctl, n.lluctl, (n.lluctl & kLluCtlForceGen1) != 0,
         sw.forceGen1 ? "set here" : "already set");
  return sw.ok;
}

// The core back in the device role, for Sm8750Dwc3's takeover.
void deviceRole(const SwitchResult &sw)
{
  const BackResult b = backToDevice(gHal, sw);
  note("back: GCTL %08x GUSB2PHYCFG %08x GUSB3PIPECTL %08x GUCTL1 %08x QSCRATCH hs %08x ss %08x; GCTL soft reset %u, "
       "override restored %u; %u stores: %s",
       b.now.gctl, b.now.gusb2, b.now.gusb3, b.now.guctl1, b.now.qsHs, b.now.qsSs, b.gctlReset, b.overrideRestored,
       b.stores, b.ok ? "device role (Sm8750Dwc3's takeover programs the rest)" : b.why);
  if (sw.forceGen1) note("back: LLUCTL %08x (FORCE_GEN1 cleared)", b.now.lluctl);
}

}  // namespace

// -------------------------------------------------------------------------------------------------------------- Sm8750UsbHostNub
// The provider the xHCI driver gets instead of a PCI device, after QcomDwc3's QcomDwc3Nub (BSD-2-Clause-Patent; facts and
// shape, written anew): the core's first 32 KiB as device memory 0, the name usb-host0, a 4-byte bus-number 0, and interrupt
// source 0 in the IOService terms an IOInterruptEventSource uses (type, register, enable, disable). The line is SPI 133, lent by
// Sm8750Dwc3 with the controller (UsbHandoff.h); enable/disable are the distributor's set-enable / clear-enable bits. After a storm
// (20000 entries in 100 ms: the line off for good), a thread calls the handler every millisecond while the source is enabled, with
// interrupts off as a primary handler would run, and is parked otherwise. The source itself (register, unregister, enable, disable,
// the deliveries in flight) is NubInterrupt.h.
class Sm8750UsbHostNub : public IOService {
  OSDeclareDefaultStructors(Sm8750UsbHostNub)

 public:
  IOReturn getInterruptType(int source, int *interruptType) override;
  IOReturn registerInterrupt(int source, OSObject *target, IOInterruptAction handler, void *refCon) override;
  IOReturn unregisterInterrupt(int source) override;
  IOReturn enableInterrupt(int source) override;
  IOReturn disableInterrupt(int source) override;
  void joinPMtree(IOService *driver) override;
};
OSDefineMetaClassAndStructors(Sm8750UsbHostNub, IOService)

namespace {

constexpr const char *kStackGate = "Sm8750UsbHostStack";   // the IOResources gate of the stack's resource personalities
struct NubIrq {
  sm8750usbhost::NubSource<IOInterruptAction, OSObject, IOService> src;
  volatile bool polled, pollThread;
  volatile bool lent, stormed;   // lent: the line's entries come here
  sm8750irq::StormGuard storm;
  sm8750irq::Waiter pollWake;
  volatile uint64_t entries, strays, polls;
  unsigned logged;   // registrations logged (the first few of a boot)
};
NubIrq gNubIrq;

constexpr uint32_t kLineId = sm8750irq::intid(sm8750hw::kDwc3Spi);
void lineMask()
{
  if (gNubIrq.lent) (void)armcpu_spi_set_enabled(kLineId, false);
}
void lineUnmask()
{
  if (gNubIrq.lent && !gNubIrq.stormed) (void)armcpu_spi_set_enabled(kLineId, true);
}
void nubSleep(unsigned ms) { IOSleep(ms); }
// The session closed (enables are refused until appleUp opens the next one), nothing in flight, the line masked and Sm8750Dwc3's
// again. Apple's own unregisterInterrupt never closes it: its work loop registers source 0 again within the same session.
bool nubClose()
{
  NubIrq &q = gNubIrq;
  const bool idle = q.src.close(nubSleep, 1000);
  lineMask();
  q.lent = false;
  return idle;
}

// Primary interrupt context (ArmCpu's handler, before the EOI): Apple's filter runs here and disables the source until its work
// loop has run (IOFilterInterruptEventSource's disableInterruptOccurred calls disableInterrupt below).
void nubPrimary(void *)
{
  NubIrq &q = gNubIrq;
  sm8750irq::bump(q.entries);
  if (q.storm.stray(mach_absolute_time())) {
    // A line that does not stop: off at the distributor for good (on every entry, in case an enable re-enabled it while the guard
    // tripped), and the poll thread takes the source over.
    const bool first = !q.stormed;
    q.stormed = true;
    lineMask();
    if (first) {
      q.polled = true;
      q.pollWake.kick();
    }
    return;
  }
  if (!q.src.deliver()) {
    sm8750irq::bump(q.strays);
    lineMask();
  }
}
void nubPoll(void *, wait_result_t)
{
  thread_set_thread_name(current_thread(), "sm8750-usbhost-poll");
  NubIrq &q = gNubIrq;
  for (;;) {
    const uint32_t seen = q.pollWake.now();
    if (!q.polled || !q.src.live()) {   // parked until an enable (or the storm fallback) kicks it
      q.pollWake.wait(seen, 60000);
      continue;
    }
    IOSleep(1);
    const boolean_t was = ml_set_interrupts_enabled(FALSE);
    const bool ran = q.src.deliver();
    ml_set_interrupts_enabled(was);
    if (ran) sm8750irq::bump(q.polls);
  }
}
void startPollThread()
{
  NubIrq &q = gNubIrq;
  if (q.pollThread) return;
  thread_t t = nullptr;
  if (kernel_thread_start(nubPoll, nullptr, &t) == KERN_SUCCESS) {
    thread_deallocate(t);
    q.pollThread = true;
  } else {
    note("nub: no poll thread: a polled source would never be delivered");
  }
}
const char *nubPath()
{
  const NubIrq &q = gNubIrq;
  return !q.polled ? "SPI 133" : q.stormed ? "polled (SPI 133 stormed)" : "polled (no SPI 133)";
}

IOService *gDwc3;   // Sm8750Dwc3, once dwc3Find() saw it
// The line's entries come here from now on, masked until enableInterrupt.
bool takeLine()
{
  static const sm8750usb::CoreLine line = {nubPrimary, nullptr};
  return gDwc3 && gDwc3->callPlatformFunction(sm8750usb::kLineFunction, false, const_cast<sm8750usb::CoreLine *>(&line), nullptr,
                                              nullptr, nullptr) == kIOReturnSuccess;
}

}  // namespace

IOReturn Sm8750UsbHostNub::getInterruptType(int source, int *interruptType)
{
  if (source != 0 || !interruptType) return kIOReturnNoInterrupt;
  *interruptType = kIOInterruptTypeLevel;
  return kIOReturnSuccess;
}

// IOInterruptController's rule: a source starts disabled; enableInterrupt delivers. Called at every IOInterruptEventSource creation
// and every time one is added to a work loop again.
IOReturn Sm8750UsbHostNub::registerInterrupt(int source, OSObject *target, IOInterruptAction handler, void *refCon)
{
  NubIrq &q = gNubIrq;
  if (source != 0 || !handler) return kIOReturnNoInterrupt;
  if (q.src.registered()) return kIOReturnNoResources;
  if (!q.lent) {
    uint64_t window = 0;
    nanoseconds_to_absolutetime(100 * 1000 * 1000ull, &window);
    q.storm = sm8750irq::stormGuard(window, 20000);
    q.lent = true;   // an entry may come before takeLine() returns
    q.lent = takeLine();
    if (!q.lent) note("nub: SPI %u not to be had: polled every 1 ms", sm8750hw::kDwc3Spi);
  }
  lineMask();   // registered disabled: until enableInterrupt
  q.polled = !q.lent || q.stormed;
  startPollThread();
  if (!q.src.install(target, handler, refCon, this)) return kIOReturnNoResources;
  if (q.logged < 8) {
    q.logged++;
    note("nub: interrupt 0 registered (%llu, %llu unregistered) by %s: %s", (unsigned long long)q.src.registers,
         (unsigned long long)q.src.unregisters, target ? target->getMetaClass()->getClassName() : "?", nubPath());
  }
  return kIOReturnSuccess;
}

IOReturn Sm8750UsbHostNub::unregisterInterrupt(int source)
{
  NubIrq &q = gNubIrq;
  if (source != 0) return kIOReturnNoInterrupt;
  if (q.src.foreign(this)) return kIOReturnSuccess;   // an earlier session's event source, freed late
  lineMask();
  return q.src.remove(this, nubSleep, 1000) ? kIOReturnSuccess : kIOReturnBusy;
}

IOReturn Sm8750UsbHostNub::enableInterrupt(int source)
{
  NubIrq &q = gNubIrq;
  if (source != 0) return kIOReturnNoInterrupt;
  if (!q.src.enable(this)) return q.src.registered() ? kIOReturnNotReady : kIOReturnNoInterrupt;
  if (q.polled) q.pollWake.kick();
  else lineUnmask();
  return kIOReturnSuccess;
}

IOReturn Sm8750UsbHostNub::disableInterrupt(int source)
{
  NubIrq &q = gNubIrq;
  if (source != 0) return kIOReturnNoInterrupt;
  if (q.src.foreign(this)) return kIOReturnSuccess;
  q.src.disable(this);
  lineMask();
  return kIOReturnSuccess;
}

namespace {

Sm8750UsbHostNub *gNub;
IOService *gAppleXhci;   // retained once seen

// The nub, attached to the platform expert as QcomDwc3 does (the provider chain Apple's family sees above a PCI controller ends
// at the platform too). Not registered yet.
Sm8750UsbHostNub *makeNub()
{
  Sm8750UsbHostNub *nub = OSTypeAlloc(Sm8750UsbHostNub);
  IODeviceMemory *range = IODeviceMemory::withRange(kXhci, kXhciBytes);
  const OSObject *object = range;
  OSArray *ranges = range ? OSArray::withObjects(&object, 1) : nullptr;
  OSData *zero = OSData::withBytes("\0\0\0\0", 4);
  bool ok = nub && nub->init() && ranges && zero;
  if (ok) {
    nub->setDeviceMemory(ranges);
    nub->setName("usb-host0");
    nub->setProperty("bus-number", zero);
    ok = nub->attach(IOService::getPlatform());
  }
  OSSafeReleaseNULL(ranges);
  OSSafeReleaseNULL(range);
  OSSafeReleaseNULL(zero);
  if (!ok) OSSafeReleaseNULL(nub);
  return nub;
}

IOService *copyClient(IOService *nub)
{
  IOService *found = nullptr;
  if (OSIterator *it = nub->getClientIterator()) {
    while (OSObject *o = it->getNextObject())
      if ((found = OSDynamicCast(IOService, o))) {
        found->retain();
        break;
      }
    it->release();
  }
  return found;
}

// What Apple's stack enumerated: how many IOUSBHostDevice services, the last one's vendor and product (QcomDwc3's hostStats).
unsigned usbDevices(uint32_t *vidPid)
{
  unsigned count = 0;
  OSDictionary *match = IOService::serviceMatching("IOUSBHostDevice");
  OSIterator *devices = match ? IOService::getMatchingServices(match) : nullptr;
  while (OSObject *o = devices ? devices->getNextObject() : nullptr) {
    IORegistryEntry *e = OSDynamicCast(IORegistryEntry, o);
    bool ours = false;
    for (IORegistryEntry *parent = e; parent; parent = parent->getParentEntry(gIOServicePlane))
      if (parent == gNub) { ours = true; break; }
    if (!ours) continue;
    ++count;
    OSNumber *vendor = e ? OSDynamicCast(OSNumber, e->getProperty("idVendor")) : nullptr;
    OSNumber *product = e ? OSDynamicCast(OSNumber, e->getProperty("idProduct")) : nullptr;
    if (vendor && product) *vidPid = vendor->unsigned32BitValue() << 16 | (product->unsigned32BitValue() & 0xffffu);
  }
  OSSafeReleaseNULL(devices);
  OSSafeReleaseNULL(match);
  return count;
}

// ---- the hand-off's trace across a reset (HostTrace.h): PMIC SDAM2, the next boot's report
constexpr const char *kPanicAction = "IOPlatformPanicAction", *kHaltRestartAction = "IOPlatformHaltRestartAction",
                     *kWakeAction = "IOPlatformWakeAction";
struct TraceStore {
  bool panicking = false;   // set by the panic action: from then on a write never waits on the SPMI lock past 2 ms
  void operator()(unsigned off, uint8_t v) const
  {
    if (!erhaiusb::traceSdamOffset) return;   // the board has no bytes for it
    const uint8_t reg = uint8_t(erhaiusb::traceSdamOffset + off);
    if (__atomic_load_n(&panicking, __ATOMIC_ACQUIRE)) (void)sm8750_sdam_write8_now(erhaiusb::traceSdamPpid, reg, v);
    else (void)sm8750_sdam_write8(erhaiusb::traceSdamPpid, reg, v);
  }
};
trace::Writer<TraceStore> gTrace;
thread_call_t gTraceTick;
uint64_t gTraceFastUntil;   // root ports sampled every 20 ms until a device enumerated or this time

void traceArm()
{
  uint64_t deadline = 0;
  clock_interval_to_deadline(trace::kTickMs, kMillisecondScale, &deadline);
  thread_call_enter_delayed(gTraceTick, deadline);
}
// The time byte every 500 ms while the hand-off runs, from a thread call: it keeps counting while the loan's thread is stuck.
void traceTick(thread_call_param_t, thread_call_param_t)
{
  const uint64_t now = nowMs();
  gTrace.tick(now);
  if (gTrace.running() && (gTrace.step & trace::kStepMask) < trace::kDevice && now - gTrace.beginMs < 25500) traceArm();
}
void traceBegin(int vbus)
{
  gTrace.begin(nowMs(), vbus);
  gTraceFastUntil = 0;
  if (gTraceTick) traceArm();
}
void traceStep(trace::Step s) { gTrace.advance(s, nowMs()); }
volatile uint8_t gLastHostStep = 0;
static void traceLiveStep(uint8_t s)
{
  __atomic_store_n(&gLastHostStep, s, __ATOMIC_RELAXED);
  const uint8_t keep = __atomic_load_n(&gTrace.step, __ATOMIC_ACQUIRE) & ~trace::kStepMask;
  const uint8_t v = uint8_t((s & trace::kStepMask) | keep);
  __atomic_store_n(&gTrace.step, v, __ATOMIC_RELEASE);
  gTrace.write(0, v);
}
// The loan just ended: its steps with their times, why it ended and how it came back, in the registry, where a reader finds them after
// the return (the log has lost the loan's first lines by then).
void publishLoan(IOService *self, const char *end, const char *result)
{
  char line[3 * trace::kLineMax];
  const size_t n = trace::loanLine(line, sizeof line, gTrace);
  snprintf(line + n, sizeof line - n, "; END %s; RETURN %s", end, result);
  self->setProperty("sm8750-usbhost-last-loan", line);
}
// What Apple's driver does with the attached device, from our side: the root ports' state and the enumerated devices (reads only).
void traceSample(const Xhci &x)
{
  using namespace trace;
  const uint64_t now = nowMs();
  for (unsigned i = 1; i <= x.maxPorts && i <= 16; ++i) {
    const uint32_t v = gHal.rd(portscAt(x, i));
    if (v & kPortCcs) gTrace.advance((v & kPortPr) ? kPortReset : (v & kPortPed) ? kPortEnabled : kPortConnect, now);
  }
  uint32_t vidPid = 0;
  if ((gTrace.step & kStepMask) >= kPortEnabled && usbDevices(&vidPid)) gTrace.advance(kDevice, now);
}

// At the start of the boot: the previous boot's trace reported (and published while it names a reset during a loan), then cleared.
void traceBoot(IOService *self)
{
  using namespace trace;
  Previous p;
  bool read = erhaiusb::traceSdamOffset != 0;
  for (unsigned i = 0; i < kBytes && read; ++i)
    read = !sm8750_sdam_read8(erhaiusb::traceSdamPpid, uint8_t(erhaiusb::traceSdamOffset + i), &p.bytes[i]);
  if (!read) {
    note("trace: SDAM2 %#x..%#x does not read: no trace this boot", erhaiusb::traceSdamOffset, erhaiusb::traceSdamOffset + kBytes - 1);
    return;
  }
  char line[kLineMax + 1];
  reportLine(line, sizeof line, p);
  note("%s", line);
  if (p.outstanding()) {
    char text[kLineMax];
    describe(text, sizeof text, p);
    self->setProperty("sm8750-usbhost-last-reset", text);
    self->setProperty("sm8750-usbhost-last-step", p.bytes[0], 8);
  }
  for (unsigned i = 0; i < kBytes; ++i) (void)sm8750_sdam_write8(erhaiusb::traceSdamPpid, uint8_t(erhaiusb::traceSdamOffset + i), 0);
  gTraceTick = thread_call_allocate(traceTick, nullptr);
}

// The driver on the nub, in the collection and loaded at boot. Whether its class is there: a missing one must not cost the gadget.
constexpr const char *kControllerClass = "Sm8750XhciHost", *kControllerKext = "org.erhai.driver.Sm8750XhciHost";
bool controllerClassPresent()
{
  const OSReturn loaded = OSKextLoadKextWithIdentifier(kControllerKext);
  const OSSymbol *name = OSSymbol::withCString(kControllerClass);
  const bool present = name && OSMetaClass::getMetaClassWithName(name);
  OSSafeReleaseNULL(name);
  if (!present) note("%s: kext load %#x, class NOT registered", kControllerClass, loaded);
  return present;
}

// The controller as Apple's stack runs it, from our side: registers, interrupt counts, the devices it enumerated (reads only).
void appleLine(const Xhci &x, const char *when)
{
  const NubIrq &q = gNubIrq;
  uint32_t vidPid = 0;
  const unsigned devices = usbDevices(&vidPid);
  note("Apple xHCI %s: USBCMD %08x USBSTS %08x PORTSC %08x %08x; power state %d; USB devices %u (last %04x:%04x); interrupt %s: %llu "
       "entries %llu strays %llu delivered, %llu registered",
       when, load(opAt(x) + kOpUsbCmd), load(opAt(x) + kOpUsbSts), load(portscAt(x, 1)), x.maxPorts > 1 ? load(portscAt(x, 2)) : 0,
       gAppleXhci ? int(gAppleXhci->getPowerState()) : -1, devices, vidPid >> 16, vidPid & 0xffff,
       q.src.registers ? nubPath() : "not registered", (unsigned long long)q.entries, (unsigned long long)q.strays,
       (unsigned long long)q.src.delivered, (unsigned long long)q.src.registers);
}

// The host stack's resource gate, the nub, and the driver on it.
bool appleUp()
{
  gNubIrq.src.open();
  IOService::publishResource(kStackGate);
  // AppleUSBHostResources and AppleUSBHostResourcesTypeC share one match category on IOResources: one of them starts.
  IOService *resources = nullptr;
  const char *const names[2] = {"AppleUSBHostResources", "AppleUSBHostResourcesTypeC"};
  for (unsigned i = 0; i < 2 && !resources; ++i) {
    OSDictionary *match = IOService::serviceMatching(names[i]);
    resources = match ? IOService::waitForMatchingService(match, (i ? 1ull : 10ull) * kSecondScale) : nullptr;
    OSSafeReleaseNULL(match);
  }
  if (!resources) {
    note("stack: AppleUSBHostResources not up within 11 s");
    return false;
  }
  OSSafeReleaseNULL(resources);
  gNub = makeNub();
  if (!gNub) {
    note("nub: could not be made or attached");
    return false;
  }
  // sm8750.dtsi snps,usb2-lpm-disable (XHCI_HW_LPM_DISABLE): keep AppleUSBXHCI off USB 2.0 hardware LPM.
  gNub->setProperty("UsbHostControllerUSB2LPMPolicy", uint64_t(0), 32);
  uint32_t forceBot = 0;
  if (PE_parse_boot_argn("erhai-usb-bot", &forceBot, sizeof(forceBot)) && forceBot != 0) {
    gNub->setProperty("UsbHostControllerStreamPolicy", uint64_t(0), 32);
    note("nub: erhai-usb-bot=1 -> UsbHostControllerStreamPolicy=0 (BOT forced on usb-host0)");
  }
  // Fail closed on wake unless hostSleepOn() proves U3 + CSS/CRS survived without power loss.
  gNub->setProperty(kRetainedProp, kOSBooleanFalse);
  gNub->registerService();
  for (unsigned i = 0; i < 100 && !gAppleXhci; ++i) {
    IOSleep(100);
    gAppleXhci = copyClient(gNub);
  }
  const char *client = gAppleXhci ? gAppleXhci->getMetaClass()->getClassName() : "none within 10 s";
  note("nub: client %s", client);
  return !strcmp(client, kControllerClass);
}

PortPins portSwitch();   // with the port, below: the two long waits of a session go on serving the firmware

volatile uint32_t gAppleStarted;
void appleStartThread(void *, wait_result_t)
{
  const bool ok = appleUp();
  __atomic_store_n(&gAppleStarted, ok ? 1u : 2u, __ATOMIC_RELEASE);
}
// appleUp() with the root ports traced meanwhile: Apple's driver resets and enumerates an attached device as soon as it runs. It is
// waited for to its own end (its two waits take 21 s at most): a start left behind would put Apple's driver on a returned controller.
bool appleUpTraced(const Xhci &x)
{
  __atomic_store_n(&gAppleStarted, 0u, __ATOMIC_RELEASE);
  thread_t t = nullptr;
  if (kernel_thread_start(appleStartThread, nullptr, &t) != KERN_SUCCESS) return false;
  thread_deallocate(t);
  while (!__atomic_load_n(&gAppleStarted, __ATOMIC_ACQUIRE)) {
    IOSleep(10);
    traceSample(x);
    portSwitch();
  }
  return __atomic_load_n(&gAppleStarted, __ATOMIC_ACQUIRE) == 1;
}

// The end of Apple's session: the nub terminated (Apple's family stops its devices and the controller), then halted and reset.
volatile uint32_t gAppleTerminated;
// How long Apple's stack gets to let its devices go; neither the gadget nor a display is served meanwhile. A choice: no stop took it.
constexpr uint32_t kAppleStopMs = 5000;
void appleTerminate(void *arg, wait_result_t)
{
  auto *nub = static_cast<Sm8750UsbHostNub *>(arg);
  const bool ok = nub->terminate(kIOServiceSynchronous);
  __atomic_store_n(&gAppleTerminated, ok ? 1u : 2u, __ATOMIC_RELEASE);
  nub->release();
}
// Whether Apple's stack let the last session's nub go; no session starts before it did.
bool appleGone()
{
  if (!gNub) return true;
  if (__atomic_load_n(&gAppleTerminated, __ATOMIC_ACQUIRE) != 1) return false;
  OSSafeReleaseNULL(gAppleXhci);
  OSSafeReleaseNULL(gNub);
  return true;
}
// Apple's driver is stopped with its interrupt still delivered (a device's slots and endpoints are torn down with commands whose
// completions are events), and the session's delivery is closed after it. The controller is halted and reset whatever Apple's stack
// answers: the port goes back to the device role in any case.
void appleDown(const Xhci &x)
{
  if (gNub) {
    __atomic_store_n(&gAppleTerminated, 0u, __ATOMIC_RELEASE);
    thread_t thread = nullptr;
    gNub->retain();
    if (kernel_thread_start(appleTerminate, gNub, &thread) == KERN_SUCCESS) {
      thread_deallocate(thread);
      const uint64_t end = nowMs() + kAppleStopMs;
      while (!__atomic_load_n(&gAppleTerminated, __ATOMIC_ACQUIRE) && nowMs() < end) {
        IOSleep(10);
        portSwitch();
      }
    } else {
      gNub->release();
    }
    note("usb-a2b Apple's stack %s", appleGone() ? "stopped" : "did NOT stop: the controller is taken from it");
  }
  if (!nubClose()) note("usb-a2b interrupt delivery drain unconfirmed");
  const StopResult st = xhciStop(gHal, x);
  note("xHCI stop: USBSTS %08x: %s", st.usbsts, st.ok ? "ok" : st.why);
}

// --------------------------------------------------------------------------------------------------------------- the port
struct Port {
  IOSimpleLock *lock;
  PortPins pins;               // under the lock, as the next two
  bool answer;                 // the firmware waits for the switches
  HostPmState pm;              // serialized sleep/wake state machine under lock
  volatile bool stale;         // the port changed since the pass began
  sm8750irq::Waiter wake;
  void (*display)(void *context, const Sm8750PortDisplay *port);
  void *displayContext;
};
Port gPort;

void portKick(bool stale)
{
  if (stale) __atomic_store_n(&gPort.stale, true, __ATOMIC_RELEASE);
  gPort.wake.kick();
}

extern "C" bool sm8750_usbc_wake_attach(void (*wake)(void *), void *ctx);
void usbcWake(void *) { portKick(false); }
// ErhaiPower's port notifications (Sm8750AdspContract.h), on its DSP thread. An interrupt alone moves no switch.
bool portEvent(void *, const uint8_t *data, uint32_t length)
{
  PortNotification n;
  if (!decodePort(data, length, n)) return false;
  IOSimpleLockLock(gPort.lock);
  const bool changed = gPort.pins.take(n);
  gPort.answer |= changed;
  IOSimpleLockUnlock(gPort.lock);
  portKick(changed);
  return changed;
}

// The port's facts, with the AUX switch set to them and the firmware answered: its port state machine stands until then.
PortPins portSwitch()
{
  using sm8750usbss::Aux;
  static bool routed;   // sbu is what the switch has
  static Aux sbu;
  IOSimpleLockLock(gPort.lock);
  const PortPins pins = gPort.pins;
  const bool answer = gPort.answer;
  gPort.answer = false;
  IOSimpleLockUnlock(gPort.lock);
  const Sm8750PortDisplay shown = pins.display(true);
  const Aux aux = !shown.lanes ? Aux::off : shown.orientation ? Aux::reverse : Aux::normal;
  if (!routed || aux != sbu) {
    const int e = routeSbu(aux);
    if (e) note("the SBU switch: error %d", e);
    routed = !e;
    sbu = aux;
  }
  if (answer) sm8750_port_done();
  return pins;
}

// Sleeps until woken or the deadline (ms since boot; 0: none), and ten minutes at most: nothing is lost by looking again.
void portWait(uint32_t seen, uint64_t deadline)
{
  constexpr uint64_t kMost = 600000;
  const uint64_t now = nowMs();
  gPort.wake.wait(seen, uint32_t(!deadline || deadline > now + kMost ? kMost : deadline > now ? deadline - now : 1));
}

// ---- Sm8750Dwc3 (UsbHandoff.h)
// The ask's answer: Sm8750Dwc3's state (kHoOff when it is not there or the switch is off on its side).
void dwc3Find()
{
  if (!gDwc3) {
    if (OSDictionary *match = IOService::serviceMatching("Sm8750Dwc3")) {
      gDwc3 = IOService::copyMatchingService(match);
      match->release();
    }
  }
}
uint32_t dwc3Ask(uint32_t ask, uint32_t waitMs)
{
  dwc3Find();
  if (!gDwc3) return sm8750usb::kHoOff;
  uint32_t state = sm8750usb::kHoOff;
  const IOReturn r = gDwc3->callPlatformFunction(sm8750usb::kHandoffFunction, false, reinterpret_cast<void *>(uintptr_t(ask)), &state,
                                                 reinterpret_cast<void *>(uintptr_t(waitMs)), nullptr);
  return r == kIOReturnSuccess ? state : uint32_t(sm8750usb::kHoOff);
}

bool sharedDomain()
{
  dwc3Find();
  sm8750usb::DomainInfo info;
  const bool ok = gDwc3 && gDwc3->callPlatformFunction(sm8750usb::kDomainFunction, false, &info, nullptr, nullptr, nullptr) == kIOReturnSuccess;
  if (!ok) note("the SMMU domain of Sm8750Dwc3 is not ready (bank %u ASID %u fault %08x)", info.bank, info.asid, info.fsr);
  return ok;
}

// ---- the live host session (the switch's "host")
struct LiveHost {
  bool active = false;
  bool usb3 = false;   // on the combo PHY's USB 3 half as well
  bool powerChildAdded = false;
  bool vbusCutSuspended = false;
  bool keepXhciSuspended = false;
  int savedOrientation = -1;
  SwitchResult sw;
  Xhci x;
  HostSleepOffResult sleepOff;
  uint64_t start = 0;
  unsigned sessions = 0;
  bool returned = true;   // the last one's controller runs the gadget again
};
LiveHost gLive;
IOService *gUsbHostSelf = nullptr;
IOService *gDiskProxy = nullptr;
bool (*gDiskProxyReady)(void) = nullptr;
void (*gDiskProxyPrepare)(void) = nullptr;
volatile bool gPreSyncFailed = false;
bool gVbusWakeFailed = false;
volatile bool gWakeVbusStarted = false;
volatile uint32_t gWakeVbusSeq = 0;
volatile uint64_t gWakeVbusStartMs = 0;
bool gPreWakeEnabled = true;
volatile uint8_t gProxyStep = 0;
using ProxyDiagFn = void (*)(uint32_t *state, uint32_t *inFlight, uint32_t *queued,
                             uint32_t *pmAsleep, uint32_t *pmCalls, uint32_t *backend,
                             int32_t *sleepSyncRc, uint32_t *pmLog,
                             uint32_t *rebinds, const char **rejWhy, uint32_t *extra);
ProxyDiagFn gProxyDiagFn = nullptr;
uint32_t gSleepWdSec = 0;
thread_call_t gSleepWdCall = nullptr;
IONotifier *gSleepWdNotifier = nullptr;
volatile uint8_t gLastDownOk = 0xff;
volatile int32_t gLastVbusCutRc = 0x7fffffff;
volatile uint8_t gWdPhase = 0;
volatile int32_t gLastWakeVrc = 0x7fffffff;
volatile uint8_t gLastWakeOk = 0xff;
volatile uint8_t gLastCollapsed = 0xff;
volatile uint8_t gLastUsb3 = 0xff;
volatile uint8_t gLastUsb3Pre = 0xff;
volatile int32_t gLastOri = -99;
const char *volatile gLastLiveFail = "";
const char *volatile gLastPhyFail = "";
const char *volatile gLastSwWhy = "";
volatile uint32_t gLastGctl = 0, gLastDctl = 0, gLastDsts = 0, gLastGsts = 0;
volatile uint32_t gLastUsbCmd = 0, gLastUsbSts = 0, gLastPortSc1 = 0, gLastXhciPwr = 0xff;
volatile uint8_t gPmStage = 2u;   // 0=WillSleep, 1=WillPowerOn, 2=HasPoweredOn
volatile uint8_t gLastWakeTries = 0, gLastKickPwr = 0;
volatile uint32_t gLastRootPwr = 0xffu;
char gPmBlockBuf[2][64];
volatile uint8_t gPmBlockIdx = 0u;
volatile uint64_t gSleepWdArmMs = 0;
void armSleepWd()
{
  if (!gSleepWdSec || !gSleepWdCall) return;
  __atomic_store_n(&gSleepWdArmMs, nowMs(), __ATOMIC_RELEASE);
  uint64_t deadline = 0;
  clock_interval_to_deadline(gSleepWdSec * 1000u, kMillisecondScale, &deadline);
  thread_call_enter_delayed(gSleepWdCall, deadline);
}
void cancelSleepWd()
{
  if (gSleepWdCall) thread_call_cancel(gSleepWdCall);
}

bool vbusSleepMode()
{
  uint32_t v = 0;
  return PE_parse_boot_argn("erhai-usb-vbus-sleep", &v, sizeof v) && v != 0;
}

bool keepXhciPmMode()
{
  uint32_t v = 1;
  const bool present = PE_parse_boot_argn("erhai-usb-keep-xhci-pm", &v, sizeof v);
  return keepXhciOnVbusSleep(present, v);
}

// Verify whether svc has a direct IOPowerPlane edge from IOPMrootDomain.
// IOService::setParentInfo() ORs parent power flags across all parents; a direct root edge
// would wake Sm8750XhciHost before Sm8750UsbHost restores GCC clocks and VBUS.
bool hasRootPowerParent(IOService *svc)
{
  IOPMrootDomain *root = IOService::getPMRootDomain();
  if (!svc || !root) return false;
  OSIterator *it = svc->getParentIterator(gIOPowerPlane);
  if (!it) return false;
  bool found = false;
  while (OSObject *o = it->getNextObject()) {
    IORegistryEntry *e = OSDynamicCast(IORegistryEntry, o);
    if (!e) continue;
    IORegistryEntry *parent = e->getParentEntry(gIOPowerPlane);
    if (e == root || parent == root) {
      found = true;
      break;
    }
  }
  it->release();
  return found;
}

// Snapshot direct IOPMrootDomain power children still below MaxPowerState (public IOKit only).
// Double-buffered so gSleepWdCall can embed the snapshot in wd2 with zero locks or allocations.
void snapshotRootPmBlockers(IOService *self, const char *tag, uint64_t pmAgeMs, bool publish)
{
  IOPMrootDomain *root = IOService::getPMRootDomain();
  const uint32_t rPwr = root ? uint32_t(root->getPowerState()) : 0xffu;
  __atomic_store_n(&gLastRootPwr, rPwr, __ATOMIC_RELEASE);
  char compact[64];
  char full[224];
  size_t cPos = 0, fPos = 0;
  compact[0] = '\0';
  full[0] = '\0';
  unsigned stuck = 0;
  if (root) {
    if (OSIterator *conns = root->getChildIterator(gIOPowerPlane)) {
      while (OSObject *co = conns->getNextObject()) {
        IORegistryEntry *conn = OSDynamicCast(IORegistryEntry, co);
        if (!conn) continue;
        if (OSIterator *kids = conn->getChildIterator(gIOPowerPlane)) {
          while (OSObject *ko = kids->getNextObject()) {
            IORegistryEntry *kid = OSDynamicCast(IORegistryEntry, ko);
            if (!kid) continue;
            OSObject *pmObj = kid->copyProperty("IOPowerManagement");
            OSDictionary *pm = OSDynamicCast(OSDictionary, pmObj);
            OSNumber *curN = pm ? OSDynamicCast(OSNumber, pm->getObject("CurrentPowerState")) : nullptr;
            OSNumber *maxN = pm ? OSDynamicCast(OSNumber, pm->getObject("MaxPowerState")) : nullptr;
            const uint32_t cur = curN ? curN->unsigned32BitValue() : 0u;
            const uint32_t max = maxN ? maxN->unsigned32BitValue() : 0u;
            if (max > 0u && cur < max) {
              ++stuck;
              const char *cls = kid->getMetaClass() ? kid->getMetaClass()->getClassName() : kid->getName();
              if (!cls) cls = "?";
              if (cPos < sizeof(compact) - 1) {
                const int n = snprintf(compact + cPos, sizeof(compact) - cPos, "%s%s:%u/%u", cPos ? "," : "", cls, cur, max);
                if (n > 0) cPos = (cPos + size_t(n) < sizeof(compact)) ? cPos + size_t(n) : sizeof(compact) - 1;
              }
              if (fPos < sizeof(full) - 1) {
                const int n = snprintf(full + fPos, sizeof(full) - fPos, "%s%s:%u/%u", fPos ? "," : "", cls, cur, max);
                if (n > 0) fPos = (fPos + size_t(n) < sizeof(full)) ? fPos + size_t(n) : sizeof(full) - 1;
              }
            }
            OSSafeReleaseNULL(pmObj);
          }
          kids->release();
        }
      }
      conns->release();
    }
  }
  if (!stuck) {
    strlcpy(compact, "none", sizeof(compact));
    strlcpy(full, "none", sizeof(full));
  }
  const uint8_t next = uint8_t((__atomic_load_n(&gPmBlockIdx, __ATOMIC_RELAXED) + 1u) & 1u);
  strlcpy(gPmBlockBuf[next], compact, sizeof(gPmBlockBuf[next]));
  __atomic_store_n(&gPmBlockIdx, next, __ATOMIC_RELEASE);
  note("pm-stall %s: age=%llu ms root=%u stuck=%u [%s]", tag, (unsigned long long)pmAgeMs, rPwr, stuck, full);
  if (publish && self) {
    char prop[288];
    snprintf(prop, sizeof(prop), "%s age=%llums root=%u stuck=%u [%s]", tag, (unsigned long long)pmAgeMs, rPwr, stuck, full);
    self->setProperty("sm8750-usbhost-last-pm-stall", prop);
  }
}


// The core in the device role on the UTMI clock, and then nothing needs the USB 3 PHY.
void liveBack(LiveHost &h)
{
  if (h.sw.stores) deviceRole(h.sw);
  gPhy.off(kPhyUsb3);
  h.usb3 = false;
}

// Host mode now: the PHY, the switch, then Apple's xHCI on the nub. Null, or what did not work; the controller is stopped then.
// orientation: the plug's when USB 3 may have two lanes; -1 without. High speed needs no PHY of ours, so it remains when that fails.
const char *liveUp(LiveHost &h, int orientation, uint32_t readyWaitMs = 5000, IOService *self = nullptr,
                   bool holdOnPm = false, uint64_t wakeDeadline = 0)
{
  h.sessions++;
  if (orientation >= 0) h.savedOrientation = orientation;
  h.usb3 = orientation >= 0 && gPhy.on(kPhyUsb3, false, orientation == 1);
  __atomic_store_n(&gLastUsb3Pre, h.usb3 ? 1u : 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&gLastPhyFail, (!h.usb3 && gPhy.failure) ? gPhy.failure : "", __ATOMIC_RELEASE);
  __atomic_store_n(&gLastSwWhy, "", __ATOMIC_RELEASE);
  note("host session %u: %s%s", h.sessions, h.usb3 ? orientation ? "USB 3, reverse" : "USB 3, normal" : "high speed: ",
       h.usb3 ? "" : orientation < 0 ? "no lanes for USB 3" : gPhy.failure);
  traceStep(trace::kSwitch);
  if (!hostSwitchLogged(h.sw, h.usb3)) {
    __atomic_store_n(&gLastSwWhy, h.sw.why ? h.sw.why : "", __ATOMIC_RELEASE);
    __atomic_store_n(&gLastGctl, h.sw.found.gctl, __ATOMIC_RELEASE);
    __atomic_store_n(&gLastDctl, h.sw.found.dctl, __ATOMIC_RELEASE);
    __atomic_store_n(&gLastDsts, h.sw.now.gsts, __ATOMIC_RELEASE);
    __atomic_store_n(&gLastGsts, h.sw.found.gsts, __ATOMIC_RELEASE);
    liveBack(h);
    return "the role switch";
  }
  __atomic_store_n(&gLastGctl, h.sw.now.gctl, __ATOMIC_RELEASE);
  __atomic_store_n(&gLastDctl, h.sw.now.dctl, __ATOMIC_RELEASE);
  __atomic_store_n(&gLastGsts, h.sw.now.gsts, __ATOMIC_RELEASE);
  const char *failure = nullptr;
  h.x = readCaps(gHal);
  if (!h.x.sane) {
    failure = "the capability words are not an xHCI's";
  } else {
    traceStep(trace::kApple);
    if (!appleUpTraced(h.x)) failure = "Apple's driver did not start";
    const uint64_t op = opAt(h.x), waitStart = nowMs();
    uint64_t readyEnd = waitStart + readyWaitMs;
    if (wakeDeadline && readyEnd > wakeDeadline) readyEnd = wakeDeadline;
    const uint64_t holdEnd = (holdOnPm && wakeDeadline) ? vbusWakePmHoldDeadline(waitStart, wakeDeadline, gSleepWdSec) : readyEnd;
    bool kickedPower = false, kickedAfterPm2 = false;
    bool sawPm1 = (__atomic_load_n(&gPmStage, __ATOMIC_ACQUIRE) == 1u);
    uint64_t pm1Start = sawPm1 ? waitStart : 0u;
    constexpr uint32_t kBlkMarks[] = {1000u, 5000u, 15000u, 28000u, 32000u};
    size_t nextBlk = 0;
    while (!failure && (gHal.rd(op + kOpUsbSts) & kUsbStsHalted)) {
      const uint64_t now = nowMs();
      const uint8_t pm = __atomic_load_n(&gPmStage, __ATOMIC_ACQUIRE);
      const uint32_t pwr = gAppleXhci ? uint32_t(gAppleXhci->getPowerState()) : 0xffu;
      if (pm == 1u && !sawPm1) {
        sawPm1 = true;
        pm1Start = now;
      }
      if (holdOnPm && sawPm1 && pm != 1u && !kickedAfterPm2) {
        kickedAfterPm2 = true;
        const uint64_t ext = now + readyWaitMs;
        const uint64_t capped = (wakeDeadline && ext > wakeDeadline) ? wakeDeadline : ext;
        if (capped > readyEnd) readyEnd = capped;
        snapshotRootPmBlockers(self, "pm1-cleared", now - pm1Start, true);
        if (gAppleXhci && pwr == 0u) {
          const IOReturn mr = gAppleXhci->makeUsable();
          const IOReturn cr = gAppleXhci->changePowerStateTo(3);
          note("Apple xHCI pm=1 cleared after %llu ms (pm=%u); re-kicked makeUsable=%#x changePowerStateTo(3)=%#x",
               (unsigned long long)(now - pm1Start), pm, mr, cr);
        }
      }
      if (!kickedPower && gAppleXhci && pwr == 0u && now >= waitStart + kVbusWakePowerKickMs) {
        kickedPower = true;
        __atomic_store_n(&gLastKickPwr, 1u, __ATOMIC_RELEASE);
        const IOReturn mr = gAppleXhci->makeUsable();
        const IOReturn cr = gAppleXhci->changePowerStateTo(3);
        note("Apple xHCI still at power state 0 after %llu ms (pm=%u); makeUsable=%#x changePowerStateTo(3)=%#x",
             (unsigned long long)(now - waitStart), pm, mr, cr);
        if (holdOnPm) snapshotRootPmBlockers(self, "kick-pwr0", sawPm1 ? (now - pm1Start) : 0u, pm == 1u);
      }
      if (holdOnPm && sawPm1 && pm == 1u && pwr == 0u &&
          nextBlk < sizeof(kBlkMarks) / sizeof(kBlkMarks[0]) && now >= pm1Start + kBlkMarks[nextBlk]) {
        snapshotRootPmBlockers(self, "pm1-hold", now - pm1Start, true);
        ++nextBlk;
      }
      if (now >= readyEnd && !(holdOnPm && vbusWakeShouldHoldForPm(pm, pwr, now, holdEnd))) break;
      IOSleep(10);
    }
    const uint32_t endCmd = gHal.rd(op + kOpUsbCmd);
    const uint32_t endSts = gHal.rd(op + kOpUsbSts);
    const uint32_t endP1 = h.x.maxPorts >= 1 ? gHal.rd(portscAt(h.x, 1)) : 0;
    const uint32_t endPwr = gAppleXhci ? uint32_t(gAppleXhci->getPowerState()) : 0xffu;
    __atomic_store_n(&gLastUsbCmd, endCmd, __ATOMIC_RELEASE);
    __atomic_store_n(&gLastUsbSts, endSts, __ATOMIC_RELEASE);
    __atomic_store_n(&gLastPortSc1, endP1, __ATOMIC_RELEASE);
    __atomic_store_n(&gLastXhciPwr, endPwr, __ATOMIC_RELEASE);
    bool powered = true;
    for (unsigned i = 1; i <= h.x.maxPorts && !failure; ++i) powered &= !h.x.ppc || (gHal.rd(portscAt(h.x, i)) & kPortPp);
    if (!failure && (endSts & kUsbStsHalted)) failure = "the controller does not run";
    if (!failure && !powered) failure = "a root port has no power";
    appleLine(h.x, failure ? "not ready" : "ready");
    if (failure) appleDown(h.x);
  }
  __atomic_store_n(&gLastUsb3, h.usb3 ? 1u : 0u, __ATOMIC_RELEASE);
  if (failure) {
    h.powerChildAdded = false;
    liveBack(h);
    return failure;
  }
  traceStep(trace::kAppleUp);
  gTraceFastUntil = nowMs() + 10000;
  h.active = true;
  h.start = nowMs();
  return nullptr;
}

void liveDown(LiveHost &h)
{
  if (!h.active) return;
  h.active = false;
  h.powerChildAdded = false;
  h.vbusCutSuspended = false;
  h.keepXhciSuspended = false;
  if (gNub) gNub->setProperty(kRetainedProp, kOSBooleanFalse);
  traceStep(trace::kReturn);
  note("host session %u ends after %llu s", h.sessions, (unsigned long long)((nowMs() - h.start) / 1000));
  appleLine(h.x, "at the end");
  appleDown(h.x);
  liveBack(h);
}

// The controller given back to Sm8750Dwc3. Whether the gadget runs again.
bool giveBack()
{
  gLive.returned = dwc3Ask(sm8750usb::kAskReclaim, 5000) == sm8750usb::kHoDevice;
  if (gLive.returned) gTrace.end();
  return gLive.returned;
}

// The controller borrowed from Sm8750Dwc3 and run as a host.
enum class Start : uint8_t { host, failed, busy };   // failed: not again on this connection; busy: ask again
Start hostStart(IOService *self, int vbus, int orientation)
{
  using namespace sm8750usb;
  if (!sharedDomain() || !appleGone()) return Start::busy;   // XNU ends a terminate after 15 s at most
  traceBegin(vbus);
  traceStep(trace::kRelease);
  uint32_t st = dwc3Ask(kAskRelease, 2000);
  // Not done in time: cancelled. A release the USB thread already took is waited out, and a released controller is lent (or reclaimed
  // below when the start fails), never left parked.
  if (st == kHoDevice || st == kHoReleasing) st = dwc3Ask(kAskCancel, 5000);
  if (st == kHoDevice || st == kHoStarting || st == kHoReclaiming) {
    gTrace.end();
    note("no host session yet: %s", handoffStateName(st));
    return Start::busy;
  }
  const bool lent = handoffCoreFree(true, st);
  const char *failure = lent ? nullptr : handoffStateName(st);
  if (!failure) {
    traceStep(trace::kReleased);
    failure = liveUp(gLive, orientation);
  }
  if (!failure) {
    const bool keepXhciPm = keepXhciPmMode();
    if (vbusSleepMode() && !keepXhciPm) {
      // Legacy opt-out (erhai-usb-keep-xhci-pm=0): liveDown() tears down AppleUSBXHCI before cutting 5 V.
      gLive.powerChildAdded = false;
    } else if (gAppleXhci) {
      if (!gLive.powerChildAdded) {
        const IOReturn pm = self->addPowerChild(gAppleXhci);
        gLive.powerChildAdded = pm == kIOReturnSuccess;
        if (gLive.powerChildAdded) note("power: addPowerChild(Sm8750XhciHost) ok (fallback, keep-xhci=%u)", keepXhciPm ? 1u : 0u);
        else note("power: addPowerChild(Sm8750XhciHost) failed (%#x); wake will cold-reset", pm);
      } else {
        note("power: Sm8750XhciHost joined Sm8750UsbHost via nub::joinPMtree (keep-xhci=%u)", keepXhciPm ? 1u : 0u);
      }
      if (vbusSleepMode() && keepXhciPm && gLive.powerChildAdded && hasRootPowerParent(gAppleXhci)) {
        note("power: Sm8750XhciHost STILL has direct IOPMrootDomain parent; disabling keep-xhci safely");
        gLive.powerChildAdded = false;
      }
    }
    return Start::host;
  }
  const char *role = giveBack() ? "device" : "no role";
  note("host session %u FAILED: %s; %s", gLive.sessions, failure, role);
  publishLoan(self, "failed", role);
  // Never lent: Sm8750Dwc3 itself had failed, which the return has just repaired.
  return !lent && gLive.returned ? Start::busy : Start::failed;
}

bool hostStop(IOService *self, const char *end)
{
  liveDown(gLive);
  const char *role = giveBack() ? "device" : "no role";
  note("host session %u: END %s, %s", gLive.sessions, end, role);
  publishLoan(self, end, role);
  return gLive.returned;
}

// The plug's side for USB 3's two lanes: 0, 1, or -1 when a display has all four or nobody knows. The firmware tells it with an
// alternate mode only; the PMIC's pin says it for any plug.
int usb3Orientation(const PortPins &pins)
{
  const uint8_t lanes = pins.displayLanes();
  if (lanes) return lanes == 4 ? -1 : pins.now.orientation;
  if (erhaiusb::orientationGpio < 0) return -1;
  return int(load(sm8750hw::kTlmm + 0x1000ull * unsigned(erhaiusb::orientationGpio) + 4) & 1);
}

// What the port's facts say, in the log and the registry when it changed.
void portLine(IOService *self, const sm8750ucsi::ConnectorStatus *s, const PortPins &pins, bool hosting)
{
  using namespace sm8750ucsi;
  static char last[240];
  if (!s && last[0]) return;   // the status is being read again after a notification: the next pass has it
  char line[sizeof last], partner[96] = "status not known", display[48] = "";
  if (s && !s->connected) strlcpy(partner, "empty", sizeof partner);
  else if (s)
    snprintf(partner, sizeof partner, "%s%s%s, %s, %s", partnerTypeName(s->partnerType), s->partnerFlags & kPartnerFlagUsb ? " (USB)" : "",
             s->partnerFlags & kPartnerFlagAltMode ? " (alt mode)" : "", s->provider ? "we source" : "we sink", powerModeName(s->powerMode));
  if (pins.now.pin) snprintf(display, sizeof display, ", DisplayPort pin %c%s", '@' + (pins.now.pin & 7), pins.hpd ? ", HPD" : "");
  snprintf(line, sizeof line, "%s; pins: %s%s%s; controller: %s", partner, muxName(pins.now.mux),
           pins.now.orientation == 0 ? ", normal" : pins.now.orientation == 1 ? ", reverse" : "", display,
           !hosting ? "device" : gLive.usb3 ? "USB 3 host" : "high-speed host");
  if (!strcmp(line, last)) return;
  strlcpy(last, line, sizeof last);
  note("port: %s", line);
  self->setProperty("sm8750-usbhost-port", line);
}

// Shared keep-xhci resume after VBUS cut. Returns true if completed (caller clears suspended state),
// false if VBUS wait failed/timed out in PostResume and should fall back to portThread.
bool finishVbusWakeKeepXhci(IOService *self, bool preResume, int vrc, uint64_t vbusWaitMs, uint64_t startMs)
{
  if (vrc == 0) traceLiveStep(62);
  else if (vrc == -19) traceStep(trace::kVbusWakeEnodev);
  else if (vrc == -60) traceStep(trace::kVbusWakeTimeout);
  else traceStep(trace::kVbusWakeIo);
  if (preResume && vrc != 0) {
    note("vbus-sleep pre-wake deferred to portThread (vrc=%d, waitMs=%llu)", vrc, (unsigned long long)vbusWaitMs);
    return false;
  }
  const sm8750usb::SleepWakeResult wake = sm8750usb::sleepPowerUp(gPowerHal);
  __atomic_store_n(&gLastWakeOk, wake.ok() ? 1u : 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&gLastCollapsed, wake.usb30WasCollapsed ? 1u : 0u, __ATOMIC_RELEASE);
  if (!wake.ok()) traceLiveStep(22);
  // Keep Sm8750XhciHost alive as our power child: restore VBUS, clocks, PHY, and DWC3 host mode
  // BEFORE acknowledging setPowerState(kOn), so IOPMrootDomain resets and starts xHCI inside
  // trace point 0x27 instead of waiting behind powerd/WindowServer in 0x28.
  gNub->setProperty(kRetainedProp, kOSBooleanFalse);
  bool phyOk = false, swOk = false;
  const char *failure = nullptr;
  uint32_t tries = 0;
  if (vrc == 0 && wake.ok()) {
    phyOk = gLive.savedOrientation >= 0 && gPhy.on(kPhyUsb3, false, gLive.savedOrientation == 1);
    gLive.usb3 = phyOk;
    __atomic_store_n(&gLastUsb3Pre, phyOk ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gLastUsb3, phyOk ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gLastPhyFail, (!phyOk && gPhy.failure) ? gPhy.failure : "", __ATOMIC_RELEASE);
    __atomic_store_n(&gLastSwWhy, "", __ATOMIC_RELEASE);
    if (!phyOk) {
      note("vbus-sleep wake (keep-xhci): high speed fallback (%s)",
           gLive.savedOrientation < 0 ? "no lanes for USB 3" : (gPhy.failure ? gPhy.failure : "phy failed"));
    }
    for (uint32_t attempt = 0; attempt < 2u; ++attempt) {
      tries = attempt + 1u;
      __atomic_store_n(&gLastWakeTries, uint8_t(tries), __ATOMIC_RELEASE);
      SwitchResult wakeSw;
      swOk = hostSwitchLogged(wakeSw, gLive.usb3);
      if (!gLive.sw.stores) gLive.sw = wakeSw;
      __atomic_store_n(&gLastGctl, wakeSw.now.gctl, __ATOMIC_RELEASE);
      __atomic_store_n(&gLastDctl, wakeSw.now.dctl, __ATOMIC_RELEASE);
      __atomic_store_n(&gLastGsts, wakeSw.now.gsts, __ATOMIC_RELEASE);
      if (swOk) break;
      __atomic_store_n(&gLastSwWhy, wakeSw.why ? wakeSw.why : "", __ATOMIC_RELEASE);
      note("vbus-sleep wake (keep-xhci): hostSwitch attempt %u failed (%s); retrying",
           tries, wakeSw.why ? wakeSw.why : "?");
      IOSleep(100);
    }
    if (!swOk) failure = "the role switch";
  } else {
    failure = vrc != 0 ? "VBUS restore failed" : "GCC/GDSC restore failed";
  }
  if (!failure && gLive.x.sane) {
    const uint64_t op = opAt(gLive.x);
    __atomic_store_n(&gLastUsbCmd, gHal.rd(op + kOpUsbCmd), __ATOMIC_RELEASE);
    __atomic_store_n(&gLastUsbSts, gHal.rd(op + kOpUsbSts), __ATOMIC_RELEASE);
    __atomic_store_n(&gLastPortSc1, gLive.x.maxPorts >= 1 ? gHal.rd(portscAt(gLive.x, 1)) : 0, __ATOMIC_RELEASE);
    __atomic_store_n(&gLastXhciPwr, uint32_t(gAppleXhci->getPowerState()), __ATOMIC_RELEASE);
  } else if (failure) {
    traceLiveStep(24);
  }
  __atomic_store_n(&gLastLiveFail, failure ? failure : "", __ATOMIC_RELEASE);
  gVbusWakeFailed = failure != nullptr;
  const uint64_t doneMs = nowMs();
  note("vbus-sleep wake (keep-xhci%s): vbusRc %d wait %llu ms total %llu ms clocks %u collapsed %u phy %u sw %u tries %u pwr %u pm %u%s%s",
       preResume ? ",pre" : "", vrc, (unsigned long long)vbusWaitMs, (unsigned long long)(doneMs - startMs),
       wake.ok(), wake.usb30WasCollapsed, phyOk, swOk, tries,
       gAppleXhci ? uint32_t(gAppleXhci->getPowerState()) : 0xffu,
       __atomic_load_n(&gPmStage, __ATOMIC_ACQUIRE),
       failure ? ": " : ": handing off to xHCI in 0x27", failure ? failure : "");
  traceLiveStep(26);
  gLive.keepXhciSuspended = false;
  gLive.vbusCutSuspended = false;
  IOSimpleLockLock(gPort.lock);
  const bool ack = preResume ? gPort.pm.finishPreResume(wake.ok()) : gPort.pm.finishResume(wake.ok());
  IOSimpleLockUnlock(gPort.lock);
  if (ack) self->acknowledgeSetPowerState();
  return true;
}

// Shared resume path for IOPlatformWakeAction (PostResume, before WillPowerOn/kOn) and portThread fallback.
void hostResumeAfterVbusCut(IOService *self)
{
  const uint64_t startMs = nowMs();
  const bool hadPre = __atomic_exchange_n(&gWakeVbusStarted, false, __ATOMIC_ACQ_REL);
  const uint32_t preSeq = __atomic_load_n(&gWakeVbusSeq, __ATOMIC_ACQUIRE);
  __atomic_store_n(&gWdPhase, 2u, __ATOMIC_RELEASE);
  __atomic_store_n(&gLastWakeVrc, 0x7fffffff, __ATOMIC_RELEASE);
  __atomic_store_n(&gLastWakeOk, 0xff, __ATOMIC_RELEASE);
  __atomic_store_n(&gLastCollapsed, 0xff, __ATOMIC_RELEASE);
  __atomic_store_n(&gLastUsb3, 0xff, __ATOMIC_RELEASE);
  __atomic_store_n(&gLastOri, int32_t(gLive.savedOrientation), __ATOMIC_RELEASE);
  __atomic_store_n(&gLastLiveFail, "", __ATOMIC_RELEASE);
  __atomic_store_n(&gProxyStep, 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&gLastWakeTries, 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&gLastKickPwr, 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&gLastRootPwr, 0xffu, __ATOMIC_RELEASE);
  gPmBlockBuf[0][0] = '\0';
  gPmBlockBuf[1][0] = '\0';
  __atomic_store_n(&gPmBlockIdx, 0u, __ATOMIC_RELEASE);
  armSleepWd();
  traceLiveStep(61);
  int vrc = -60;
  uint64_t vbusWaitMs = 0;
  const uint64_t waitT0 = nowMs();
  if (hadPre) {
    vrc = erhai_power_sleep_vbus_wait(preSeq, 3000);
    vbusWaitMs = nowMs() - waitT0;
  }
  if (!hadPre || vrc != 0) {
    for (int attempt = 0; attempt < 4; ++attempt) {
      if (hadPre && attempt == 0 && vrc == -5) break;
      vrc = erhai_power_sleep_vbus(false, 3000);
      if (vrc == 0) break;
      note("vbus-sleep wake: VBUS restore attempt %d returned %d", attempt + 1, vrc);
      if (vrc == -5) break;
      IOSleep(150);
    }
    vbusWaitMs = nowMs() - waitT0;
  }
  __atomic_store_n(&gLastWakeVrc, int32_t(vrc), __ATOMIC_RELEASE);
  if (gLive.keepXhciSuspended && gAppleXhci && gNub) {
    (void)finishVbusWakeKeepXhci(self, false, vrc, vbusWaitMs, startMs);
    return;
  }
  if (vrc == 0) traceLiveStep(62);
  else if (vrc == -19) traceStep(trace::kVbusWakeEnodev);
  else if (vrc == -60) traceStep(trace::kVbusWakeTimeout);
  else traceStep(trace::kVbusWakeIo);
  traceLiveStep(21);
  const sm8750usb::SleepWakeResult wake = sm8750usb::sleepPowerUp(gPowerHal);
  __atomic_store_n(&gLastWakeOk, wake.ok() ? 1u : 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&gLastCollapsed, wake.usb30WasCollapsed ? 1u : 0u, __ATOMIC_RELEASE);
  if (!wake.ok()) traceLiveStep(22);
  // Legacy fallback (erhai-usb-keep-xhci-pm=0 or addPowerChild failed):
  // Release IOPMrootDomain BEFORE starting Sm8750XhciHost so the new controller is allowed to
  // enter power state 3 and assert USBCMD.RS=1 immediately instead of staying halted during wake.
  gLive.keepXhciSuspended = false;
  gLive.vbusCutSuspended = false;
  IOSimpleLockLock(gPort.lock);
  const bool ack = gPort.pm.finishResume(wake.ok());
  IOSimpleLockUnlock(gPort.lock);
  if (ack) self->acknowledgeSetPowerState();
  const char *failure = nullptr;
  uint32_t tries = 0;
  if (vrc == 0 && wake.ok()) {
    // IOPMrootDomain usually finishes WillPowerOn -> HasPoweredOn within 25-50 ms of our ack.
    // Waiting on portThread (off PMWorkLoop) avoids starting Sm8750XhciHost mid-transition;
    // if pm=1 stalls past that, liveUp() holds the single controller alive past IOPM's 30 s ack timer.
    const uint64_t resumeStart = nowMs();
    const uint64_t retryDeadline = resumeStart + vbusWakeTotalBudgetMs(gSleepWdSec);
    const uint64_t pmEnd = resumeStart + vbusWakePmPreWaitMs(gSleepWdSec);
    bool loggedPre = false;
    while (__atomic_load_n(&gPmStage, __ATOMIC_ACQUIRE) == 1u && nowMs() < pmEnd) {
      if (!loggedPre && nowMs() >= resumeStart + 500u) {
        loggedPre = true;
        snapshotRootPmBlockers(self, "pre-wait", nowMs() - resumeStart, true);
      }
      IOSleep(10);
    }
    if (__atomic_load_n(&gPmStage, __ATOMIC_ACQUIRE) == 1u)
      snapshotRootPmBlockers(self, "pre-wait-end", nowMs() - resumeStart, true);
    for (uint32_t attempt = 0; attempt < kVbusWakeMaxTries; ++attempt) {
      tries = attempt + 1u;
      __atomic_store_n(&gLastWakeTries, uint8_t(tries), __ATOMIC_RELEASE);
      const uint64_t goneEnd = nowMs() + 1500u;
      while (!appleGone() && nowMs() < goneEnd && nowMs() < retryDeadline) IOSleep(20);
      if (!appleGone()) {
        failure = "previous xHCI still stopping";
      } else {
        traceLiveStep(23);
        failure = liveUp(gLive, gLive.savedOrientation, kVbusWakeReadyWaitMs, self, true, retryDeadline);
      }
      if (!failure) {
        traceLiveStep(25);
        break;
      }
      traceLiveStep(24);
      const uint64_t now = nowMs();
      if (!vbusWakeCanRetry(tries, now, retryDeadline, failure)) break;
      const uint32_t backoff = vbusWakeBackoffMs(tries);
      note("vbus-sleep wake: liveUp attempt %u failed (%s, pwr=%u pm=%u); retrying in %u ms",
           tries, failure, __atomic_load_n(&gLastXhciPwr, __ATOMIC_ACQUIRE),
           __atomic_load_n(&gPmStage, __ATOMIC_ACQUIRE), backoff);
      IOSleep(backoff);
    }
  } else {
    failure = vrc != 0 ? "VBUS restore failed" : "GCC/GDSC restore failed";
  }
  __atomic_store_n(&gLastLiveFail, failure ? failure : "", __ATOMIC_RELEASE);
  gVbusWakeFailed = failure != nullptr;
  note("vbus-sleep wake: vbusRc %d clocks %u collapsed %u tries %u pm %u kick %u%s%s",
       vrc, wake.ok(), wake.usb30WasCollapsed, tries,
       __atomic_load_n(&gPmStage, __ATOMIC_ACQUIRE), __atomic_load_n(&gLastKickPwr, __ATOMIC_ACQUIRE),
       failure ? ": " : ": re-enumerating", failure ? failure : "");
  traceLiveStep(26);
}

void hostResumeAfterSleep(IOService *self, bool preResume)
{
  if (gLive.vbusCutSuspended) {
    hostResumeAfterVbusCut(self);
    return;
  }
  const HostSleepOnResult on = hostSleepOn(gHal, gLive.x, gPowerHal, gLive.sleepOff);
  const bool retain = on.retained && gLive.powerChildAdded;
  if (gNub) gNub->setProperty(kRetainedProp, retain ? kOSBooleanTrue : kOSBooleanFalse);
  note("host sleep wake (%s): clocks %u collapsed %u restored %u retained %u USBSTS %08x%s%s",
       preResume ? "PostResume" : "kOn", on.clocksOn, on.usb30WasCollapsed, on.restored, retain,
       on.usbsts, on.why[0] ? ": " : "", on.why);
  IOSimpleLockLock(gPort.lock);
  const bool ack = preResume ? gPort.pm.finishPreResume(on.clocksOn) : gPort.pm.finishResume(on.clocksOn);
  IOSimpleLockUnlock(gPort.lock);
  if (ack) self->acknowledgeSetPowerState();
}

// Runs for the rest of the boot. A pass takes the facts, then sets the switch, then the display, then the USB session, whose start and
// stop take seconds: a display never waits for one that has not begun.
void portThread(IOService *self)
{
  sm8750_port_events(portEvent, nullptr);
  sm8750_usbc_wake_attach(usbcWake, nullptr);
  // Resolved while the gadget still runs: a missing class must never cost it.
  const bool hostable = controllerClassPresent();
  PortSession session;
  for (;;) {
    const uint32_t seen = gPort.wake.now();
    __atomic_store_n(&gPort.stale, false, __ATOMIC_RELEASE);
    IOSimpleLockLock(gPort.lock);
    const HostPmState::Action pmAction = gPort.pm.nextAction();
    const bool asleep = gPort.pm.asleep;
    const bool pmFailed = gPort.pm.failed;
    IOSimpleLockUnlock(gPort.lock);

    if (pmAction == HostPmState::Action::resume) {
      hostResumeAfterSleep(self, false);
      continue;
    }

    const PortPins pins = portSwitch();
    const Sm8750PortDisplay shown = pins.display(!asleep && !pmFailed);
    IOSimpleLockLock(gPort.lock);
    const bool mmioOk = gPort.pm.mmioAllowed();
    IOSimpleLockUnlock(gPort.lock);
    // A display on lanes a USB 3 session has, or on the other side of the plug: the session ends first, and begins again without them.
    if (mmioOk && gLive.usb3 && shown.awake && shown.lanes && !gPhy.fits(shown.lanes == 4, shown.orientation == 1)) {
      session.done(PortSession::Step::stop, hostStop(self, "the display's lanes"));
      session.later(nowMs());
    }
    if (!pmFailed) {
      if (const auto display = __atomic_load_n(&gPort.display, __ATOMIC_ACQUIRE)) display(gPort.displayContext, &shown);
    }
    if (pmAction == HostPmState::Action::suspend) {
      traceLiveStep(51);
      const bool vbusMode = gLive.active && vbusSleepMode() && gDiskProxyReady != nullptr;
      if (vbusMode) {
        bool hostSuspended = false;
        if (!gDiskProxyReady() && gDiskProxyPrepare) {
          if (keepXhciPmMode() && __atomic_exchange_n(&gPreSyncFailed, false, __ATOMIC_ACQ_REL)) {
            note("vbus-sleep off: skipping 10 s wait (0x13 pre-sync already failed)");
          } else {
            gDiskProxyPrepare();
            const uint64_t waitEnd = nowMs() + 10000;
            while (!gDiskProxyReady() && nowMs() < waitEnd) IOSleep(10);
          }
        }
        if (!gDiskProxyReady()) {
          traceLiveStep(52);
          note("vbus-sleep off: disk proxy not synced; cancelling sleep without cutting VBUS");
          sm8750power::cancelSystemSleep("Sm8750UsbHost", "USB disk proxy not synced");
        } else if (!gSleepPagesReady) {
          traceLiveStep(52);
          note("vbus-sleep off: sleep MMIO pages unavailable; cancelling sleep without cutting VBUS");
          sm8750power::cancelSystemSleep("Sm8750UsbHost", "USB sleep MMIO pages unavailable");
        } else {
          const int curOri = usb3Orientation(pins);
          if (curOri >= 0) gLive.savedOrientation = curOri;
          const bool keepXhci = keepXhciPmMode() && gLive.powerChildAdded && gAppleXhci && gNub && !hasRootPowerParent(gAppleXhci);
          gLive.vbusCutSuspended = true;
          gLive.keepXhciSuspended = keepXhci;
          if (keepXhci) {
            // Keep Sm8750XhciHost alive as our power child (kRetainedProp=false forces a clean
            // slot-260 reset 1->0->3 on wake inside 0x27, before 0x28 notifies userland).
            const uint32_t childPwr = uint32_t(gAppleXhci->getPowerState());
            gNub->setProperty(kRetainedProp, kOSBooleanFalse);
            traceLiveStep(53);
            const XhciHaltResult halt = haltXhciForVbusCut(gHal, gLive.x);
            traceLiveStep(54);
            gPhy.off(kPhyUsb3);
            gLive.usb3 = false;
            traceLiveStep(55);
            const sm8750usb::SleepPowerResult down = sm8750usb::sleepPowerDown(gPowerHal);
            uint32_t skipVbusCut = 0;
            PE_parse_boot_argn("erhai-usb-skip-vbus-cut", &skipVbusCut, sizeof skipVbusCut);
            traceLiveStep(56);
            __atomic_store_n(&gLastDownOk, (down.ok() && halt.halted) ? 1u : 0u, __ATOMIC_RELEASE);
            const int vrc = skipVbusCut ? 0 : erhai_power_sleep_vbus(true, 2000);
            __atomic_store_n(&gLastVbusCutRc, int32_t(vrc), __ATOMIC_RELEASE);
            if (vrc != 0) traceLiveStep(58);
            else if (!down.ok()) traceLiveStep(59);
            else traceLiveStep(57);
            hostSuspended = true;
            note("vbus-sleep off (keep-xhci): childPwr %u halted %u (USBSTS %08x%s%s) clocksGated %u (%u) vbusCutRc %d skipCut %u ori %d",
                 childPwr, halt.halted, halt.usbsts, halt.why[0] ? ": " : "", halt.why,
                 down.ok(), down.branchesGated, vrc, skipVbusCut, gLive.savedOrientation);
          } else {
            // Legacy path: tear down xHCI + PHY cleanly while keeping the DWC3 loan held across sleep so
            // Sm8750Dwc3 skips gadget takeover and wakes straight back to host mode.
            traceLiveStep(53);
            liveDown(gLive);
            traceLiveStep(54);
            traceLiveStep(55);
            const sm8750usb::SleepPowerResult down = sm8750usb::sleepPowerDown(gPowerHal);
            uint32_t skipVbusCut = 0;
            PE_parse_boot_argn("erhai-usb-skip-vbus-cut", &skipVbusCut, sizeof skipVbusCut);
            traceLiveStep(56);
            __atomic_store_n(&gLastDownOk, down.ok() ? 1u : 0u, __ATOMIC_RELEASE);
            const int vrc = skipVbusCut ? 0 : erhai_power_sleep_vbus(true, 2000);
            __atomic_store_n(&gLastVbusCutRc, int32_t(vrc), __ATOMIC_RELEASE);
            if (vrc != 0) traceLiveStep(58);
            else if (!down.ok()) traceLiveStep(59);
            else traceLiveStep(57);
            // liveDown() already tore down xHCI regardless of down.ok() or vrc;
            // wake MUST always run hostResumeAfterVbusCut() to restore VBUS, clocks, and host mode.
            hostSuspended = true;
            note("vbus-sleep off: clocksGated %u (%u) vbusCutRc %d skipCut %u ori %d",
                 down.ok(), down.branchesGated, vrc, skipVbusCut, gLive.savedOrientation);
          }
        }
        session.barred = false;
        IOSimpleLockLock(gPort.lock);
        const bool ack = gPort.pm.finishSuspend(hostSuspended);
        IOSimpleLockUnlock(gPort.lock);
        traceLiveStep(60);
        if (ack) self->acknowledgeSetPowerState();
        continue;
      }
      const bool suspendHost = gLive.active && gLive.powerChildAdded && gSleepPagesReady;
      bool hostSuspended = false;
      if (suspendHost) {
        if (gNub) gNub->setProperty(kRetainedProp, kOSBooleanFalse);
        gLive.sleepOff = hostSleepOff(gHal, gLive.x, gPowerHal);
        hostSuspended = gLive.sleepOff.clocksGated || gLive.sleepOff.saved;
        note("host sleep off: u3 %u (%u ports) halted %u saved %u clocksGated %u USBSTS %08x%s%s",
             gLive.sleepOff.u3Ok, gLive.sleepOff.portsChecked, gLive.sleepOff.halted, gLive.sleepOff.saved,
             gLive.sleepOff.clocksGated, gLive.sleepOff.usbsts, gLive.sleepOff.why[0] ? ": " : "", gLive.sleepOff.why);
      } else if (gLive.active) {
        if (gNub) gNub->setProperty(kRetainedProp, kOSBooleanFalse);
        note("host sleep off: skipped (%s); wake will cold-reset",
             !gSleepPagesReady ? "sleep MMIO pages unavailable" : "addPowerChild failed");
      }
      session.barred = false;   // a start that failed on the way to sleep says nothing about the connection
      IOSimpleLockLock(gPort.lock);
      const bool ack = gPort.pm.finishSuspend(hostSuspended);
      IOSimpleLockUnlock(gPort.lock);
      if (ack) self->acknowledgeSetPowerState();
      continue;
    }
    if (pmAction == HostPmState::Action::ackOnly) {
      IOSimpleLockLock(gPort.lock);
      const bool ack = gPort.pm.consumeAck();
      IOSimpleLockUnlock(gPort.lock);
      if (ack) self->acknowledgeSetPowerState();
    }

    if (mmioOk && !sm8750_port_stale() && !(gDiskProxy && !gLive.active && !gVbusWakeFailed && session.hosting)) {
      const uint64_t now = nowMs();
      Sm8750UsbcObservation observed = {};
      sm8750_usbc_observation(&observed);
      const sm8750ucsi::ConnectorStatus read = sm8750ucsi::decodeStatus(observed.status, observed.status_bytes);
      const sm8750ucsi::ConnectorStatus *status = sm8750_usbc_observation_fresh(&observed, now) ? &read : nullptr;
      const erhaipower::UsbcPort *usbc = erhaipower::UsbcPort::find();
      const uint32_t presence = usbc ? usbc->read() : 0;
      const PortSession::Step step = hostable ? session.step(status, usbc ? &presence : nullptr, now) : PortSession::Step::none;
      if (step == PortSession::Step::start) {
        const Start started = hostStart(self, status ? int(status->provider) : -1, usb3Orientation(pins));
        if (started == Start::busy) session.later(nowMs() + 2000);
        else session.done(step, started == Start::host);
      } else if (step == PortSession::Step::stop) {
        session.done(step, hostStop(self, session.ended ? "unplug" : "role"));
      } else if (session.ended && !gLive.returned) {
        note("the controller asked back again: %s", giveBack() ? "device" : "no role");
      }
      portLine(self, status, pins, session.hosting);
    }

    // The start of an attached device, sampled for the trace only while clocks are guaranteed on.
    while (mmioOk && gLive.active && gPort.wake.now() == seen && nowMs() < gTraceFastUntil && (gTrace.step & trace::kStepMask) < trace::kDevice) {
      traceSample(gLive.x);
      gPort.wake.wait(seen, 20);
    }
    IOSimpleLockLock(gPort.lock);
    const bool waitAsleep = gPort.pm.asleep || gPort.pm.failed;
    IOSimpleLockUnlock(gPort.lock);
    portWait(seen, waitAsleep ? 0 : session.deadline());
  }
}

}  // namespace

// ------------------------------------------------------------------------------------------------------------ the service
void Sm8750UsbHostNub::joinPMtree(IOService *driver)
{
  if (driver && gUsbHostSelf && keepXhciPmMode()) {
    const IOReturn rc = gUsbHostSelf->addPowerChild(driver);
    note("nub: joinPMtree(%s) -> Sm8750UsbHost (addPowerChild %#x)",
         driver->getMetaClass()->getClassName(), rc);
    if (rc == kIOReturnSuccess) {
      gLive.powerChildAdded = true;
      return;
    }
  }
  note("nub: joinPMtree(%s) -> default platform tree",
       driver ? driver->getMetaClass()->getClassName() : "?");
  IOService::joinPMtree(driver);
}

// Lightweight wake action registered at kVbusPreWakePriority (75000): starts VBUS restore
// asynchronously right after ErhaiAdsp (80000) so the 7 ms boost ramp and SSD cold boot overlap
// with Sm8750Dpu (50000) without blocking the display wake thread.
class ErhaiUsbVbusPreWake : public IOService {
  OSDeclareDefaultStructors(ErhaiUsbVbusPreWake)
 public:
  IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2,
                                void *param3, void *param4) override;
};
OSDefineMetaClassAndStructors(ErhaiUsbVbusPreWake, IOService)

IOReturn ErhaiUsbVbusPreWake::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1,
                                                   void *param2, void *param3, void *param4)
{
  if (functionName && functionName->isEqualTo(kWakeAction)) {
    if (gPreWakeEnabled && gLive.vbusCutSuspended && gLive.keepXhciSuspended) {
      uint32_t seq = 0;
      const int rc = erhai_power_sleep_vbus_start(false, &seq);
      __atomic_store_n(&gWakeVbusSeq, seq, __ATOMIC_RELEASE);
      __atomic_store_n(&gWakeVbusStartMs, nowMs(), __ATOMIC_RELEASE);
      __atomic_store_n(&gWakeVbusStarted, rc == 0, __ATOMIC_RELEASE);
      if (rc == 0) {
        __atomic_store_n(&gProxyStep, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gWdPhase, 2u, __ATOMIC_RELEASE);
        armSleepWd();
      }
    }
    return kIOReturnSuccess;
  }
  return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

static ErhaiUsbVbusPreWake *gVbusPreWake = nullptr;

class Sm8750UsbHost : public IOService {
  OSDeclareDefaultStructors(Sm8750UsbHost)
  static void thread(void *self, wait_result_t);
  static bool usbPublished(void *self, void *, IOService *usb, IONotifier *);

 public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  IOReturn powerStateWillChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice) override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;
  IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2, void *param3,
                                void *param4) override;
};

OSDefineMetaClassAndStructors(Sm8750UsbHost, IOService)

void sm8750_port_display(void (*pass)(void *context, const Sm8750PortDisplay *port), void *context)
{
  gPort.displayContext = context;
  __atomic_store_n(&gPort.display, pass, __ATOMIC_RELEASE);
  portKick(false);
}
void sm8750_port_kick() { portKick(false); }
extern "C" void sm8750_usbhost_set_proxy_step(uint8_t step)
{
  __atomic_store_n(&gProxyStep, step, __ATOMIC_RELEASE);
  const uint8_t hs = __atomic_load_n(&gLastHostStep, __ATOMIC_ACQUIRE);
  if (step >= 1 && step <= 9 && !((hs >= 21 && hs <= 34) || (hs >= 50 && hs <= 62)))
    traceLiveStep(uint8_t(40 + step));
}
extern "C" void sm8750_usbhost_set_wake_step(uint8_t step)
{
  if (step >= 21 && step <= 39) traceLiveStep(step);
}
extern "C" void sm8750_usbhost_wake_done(void)
{
  __atomic_store_n(&gWdPhase, 0u, __ATOMIC_RELEASE);
  cancelSleepWd();
}
extern "C" void sm8750_usbhost_reset_live_step(void)
{
  __atomic_store_n(&gProxyStep, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&gLastDownOk, 0xff, __ATOMIC_RELEASE);
  __atomic_store_n(&gLastVbusCutRc, 0x7fffffff, __ATOMIC_RELEASE);
  traceLiveStep(trace::kDevice);
}
extern "C" void sm8750_usbhost_set_proxy_diag_fn(ProxyDiagFn fn)
{
  __atomic_store_n(&gProxyDiagFn, fn, __ATOMIC_RELEASE);
}
extern "C" IOService *sm8750_usbhost_register_disk_proxy(IOService *proxy, bool (*readyForVbusCut)(void),
                                                         void (*prepareForVbusCut)(void), bool attachPowerChild)
{
  gDiskProxy = proxy;
  gDiskProxyReady = readyForVbusCut;
  gDiskProxyPrepare = prepareForVbusCut;
  if (attachPowerChild && gUsbHostSelf && proxy) (void)gUsbHostSelf->addPowerChild(proxy);
  return gUsbHostSelf;
}
bool sm8750_port_stale() { return __atomic_load_n(&gPort.stale, __ATOMIC_ACQUIRE); }
bool sm8750_port_phy(bool on, uint8_t lanes, uint8_t orientation)
{
  if (!on) gPhy.off(kPhyDisplay);
  else if (!gPhy.on(kPhyDisplay, lanes == 4, orientation == 1)) note("the display's PHY: %s", gPhy.failure);
  else return true;
  return !on;
}

// The platform's halt/restart and panic actions (IOPlatformActions.cpp; the property's number is the priority): an orderly halt or
// restart, or a panic, during a loan is marked in the trace before the reset, so the next boot tells them from a reset of its own.
// macOS runs the halt/restart actions at the shutdown's paging-off stage and again at the restart (IOPMrootDomain.cpp,
// handlePlatformHaltRestart); the panic actions only from the panic flow (IOPlatformExpert.cpp, PEHaltRestartInternal's panic
// types), and a restart that a panic began skips the halt actions, so both bits set is a panic after an orderly restart began.
IOReturn Sm8750UsbHost::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2,
                                            void *param3, void *param4)
{
  if (functionName && functionName->isEqualTo(kPanicAction)) {
    __atomic_store_n(&gPanicking, true, __ATOMIC_RELEASE);
    __atomic_store_n(&gTrace.write.panicking, true, __ATOMIC_RELEASE);
    const uint8_t ps = __atomic_load_n(&gProxyStep, __ATOMIC_ACQUIRE);
    if (ps >= 1 && ps <= 9) {
      const uint8_t v = uint8_t((40 + ps) | trace::kPanicked);
      __atomic_store_n(&gTrace.step, v, __ATOMIC_RELEASE);
      gTrace.write(0, v);
    } else {
      gTrace.mark(trace::kPanicked);
    }
    return kIOReturnSuccess;
  }
  if (functionName && functionName->isEqualTo(kHaltRestartAction)) {
    gTrace.mark(trace::kHalted);
    return kIOReturnSuccess;
  }
  if (functionName && functionName->isEqualTo(kWakeAction)) {
    if (gLive.vbusCutSuspended) {
      // Re-arm watchdog for the VBUS-cut wake + rebind phase; cancelled once proxy finishes replay.
      __atomic_store_n(&gProxyStep, 0u, __ATOMIC_RELEASE);
      __atomic_store_n(&gWdPhase, 2u, __ATOMIC_RELEASE);
      armSleepWd();
      if (gPreWakeEnabled && gLive.keepXhciSuspended && gAppleXhci && gNub && gPort.lock) {
        IOSimpleLockLock(gPort.lock);
        const bool runPre = gPort.pm.beginPreResume();
        IOSimpleLockUnlock(gPort.lock);
        if (runPre) {
          const uint64_t t0 = nowMs();
          const bool hadPre = __atomic_exchange_n(&gWakeVbusStarted, false, __ATOMIC_ACQ_REL);
          uint32_t seq = __atomic_load_n(&gWakeVbusSeq, __ATOMIC_ACQUIRE);
          int vrc = -19;
          if (hadPre) {
            vrc = erhai_power_sleep_vbus_wait(seq, 250);
          } else if (erhai_power_sleep_vbus_start(false, &seq) == 0) {
            vrc = erhai_power_sleep_vbus_wait(seq, 250);
          }
          const uint64_t waitMs = nowMs() - t0;
          __atomic_store_n(&gLastWakeVrc, int32_t(vrc), __ATOMIC_RELEASE);
          __atomic_store_n(&gLastOri, int32_t(gLive.savedOrientation), __ATOMIC_RELEASE);
          const uint64_t preOrigin = hadPre ? __atomic_load_n(&gWakeVbusStartMs, __ATOMIC_ACQUIRE) : t0;
          if (finishVbusWakeKeepXhci(this, true, vrc, waitMs, preOrigin ? preOrigin : t0)) {
            portKick(false);
            return kIOReturnSuccess;
          }
          IOSimpleLockLock(gPort.lock);
          gPort.pm.abortPreResume();
          IOSimpleLockUnlock(gPort.lock);
        }
      }
      if (gPort.lock) portKick(false);
      return kIOReturnSuccess;
    }
    cancelSleepWd();
    if (!gPort.lock) return kIOReturnSuccess;
    IOSimpleLockLock(gPort.lock);
    const bool run = gPort.pm.beginPreResume();
    IOSimpleLockUnlock(gPort.lock);
    if (run) {
      hostResumeAfterSleep(this, true);
      portKick(false);
    }
    return kIOReturnSuccess;
  }
  return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

IOService *Sm8750UsbHost::probe(IOService *provider, SInt32 *score)
{
  uint32_t on = 0;
  if (!PE_parse_boot_argn("sm8750-usbhost", &on, sizeof on) || !on || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool Sm8750UsbHost::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  IOLock *pageLock = IOLockAlloc();
  if (!pageLock) return false;
  gPageLock = pageLock;
  IOSimpleLock *lock = IOSimpleLockAlloc();
  if (!lock) {
    IOLockFree(pageLock);
    gPageLock = nullptr;
    return false;
  }
  gPort.lock = lock;
  gUsbHostSelf = this;
  gSleepPagesReady = preMapSleepPages();
  if (!gSleepPagesReady) note("power: failed to pre-map GCC/TCSR sleep pages; s2idle host retain disabled");
  setProperty(kPanicAction, 1000, 32);
  setProperty(kHaltRestartAction, 1000, 32);
  setProperty(kWakeAction, kWakeActionPriority, 32);
  uint32_t preWakeArg = 1;
  PE_parse_boot_argn("erhai-usb-prewake", &preWakeArg, sizeof(preWakeArg));
  gPreWakeEnabled = preWakeArg != 0;
  if (gPreWakeEnabled) {
    gVbusPreWake = OSTypeAlloc(ErhaiUsbVbusPreWake);
    if (gVbusPreWake && gVbusPreWake->init() && gVbusPreWake->attach(provider)) {
      gVbusPreWake->setName("erhai-usb-vbus-prewake");
      gVbusPreWake->setProperty(kWakeAction, kVbusPreWakePriority, 32);
      gVbusPreWake->registerService();
      note("power: registered early VBUS pre-wake hook (priority %u)", kVbusPreWakePriority);
    } else {
      OSSafeReleaseNULL(gVbusPreWake);
    }
  }
  thread_t t = nullptr;
  if (kernel_thread_start(&Sm8750UsbHost::thread, this, &t) != KERN_SUCCESS) {
    IOSimpleLockFree(lock);
    gPort.lock = nullptr;
    IOLockFree(pageLock);
    gPageLock = nullptr;
    return false;
  }
  thread_deallocate(t);
  sm8750power::join(this);
  if (IOPMrootDomain *root = IOService::getPMRootDomain()) {
    const IOReturn irc = root->registerInterestedDriver(this);
    note("power: registerInterestedDriver(IOPMrootDomain) = %#x (for 0x13 pre-sync)", irc);
  }
  uint32_t wdSec = 0;
  if (PE_parse_boot_argn("erhai-usb-sleep-wd", &wdSec, sizeof wdSec) && wdSec >= 5 && wdSec <= 120) {
    gSleepWdSec = wdSec;
    gSleepWdCall = thread_call_allocate(
        [](thread_call_param_t, thread_call_param_t) {
          __atomic_store_n(&gPanicking, true, __ATOMIC_RELEASE);
          __atomic_store_n(&gTrace.write.panicking, true, __ATOMIC_RELEASE);
          const uint8_t ps = __atomic_load_n(&gProxyStep, __ATOMIC_ACQUIRE);
          const uint8_t hs = __atomic_load_n(&gLastHostStep, __ATOMIC_ACQUIRE);
          if (hs >= 21 && hs <= 62) gTrace.write(0, uint8_t(hs | trace::kPanicked));
          else if (ps >= 1 && ps <= 9) gTrace.write(0, uint8_t((40 + ps) | trace::kPanicked));
          else gTrace.mark(trace::kPanicked);
          uint32_t pSt = 0xfe, pInf = 0, pQ = 0, pAsl = 0, pPm = 0, pBack = 0, pLog = 0, pReb = 0, pExtra = 0;
          int32_t sRc = 0x7ffffffe;
          const char *rej = "";
          if (ProxyDiagFn fn = __atomic_load_n(&gProxyDiagFn, __ATOMIC_ACQUIRE))
            fn(&pSt, &pInf, &pQ, &pAsl, &pPm, &pBack, &sRc, &pLog, &pReb, &rej, &pExtra);
          const uint8_t ph = __atomic_load_n(&gWdPhase, __ATOMIC_ACQUIRE);
          const char *lf = __atomic_load_n(&gLastLiveFail, __ATOMIC_ACQUIRE);
          if (ph == 2u) {
            const char *pf = __atomic_load_n(&gLastPhyFail, __ATOMIC_ACQUIRE);
            const char *sw = __atomic_load_n(&gLastSwWhy, __ATOMIC_ACQUIRE);
            const char *blk = gPmBlockBuf[__atomic_load_n(&gPmBlockIdx, __ATOMIC_ACQUIRE) & 1u];
            panic("wd2 s=%u p=%u u3=%u/%u r=%u/%u/%#x x=%u/%x/%x/%x pm=%u/%u/%u rd=%u lf='%s' rej='%s' pf='%s' sw='%s' b='%s'",
                  hs, ps, __atomic_load_n(&gLastUsb3Pre, __ATOMIC_ACQUIRE),
                  __atomic_load_n(&gLastUsb3, __ATOMIC_ACQUIRE),
                  pSt, pReb, pLog,
                  __atomic_load_n(&gLastXhciPwr, __ATOMIC_ACQUIRE),
                  __atomic_load_n(&gLastUsbCmd, __ATOMIC_ACQUIRE),
                  __atomic_load_n(&gLastUsbSts, __ATOMIC_ACQUIRE),
                  __atomic_load_n(&gLastPortSc1, __ATOMIC_ACQUIRE),
                  __atomic_load_n(&gPmStage, __ATOMIC_ACQUIRE),
                  __atomic_load_n(&gLastWakeTries, __ATOMIC_ACQUIRE),
                  __atomic_load_n(&gLastKickPwr, __ATOMIC_ACQUIRE),
                  __atomic_load_n(&gLastRootPwr, __ATOMIC_ACQUIRE),
                  lf ? lf : "", rej ? rej : "", pf ? pf : "", sw ? sw : "", blk);
          }
          panic("wd1 s=%u p=%u h=%u/%u/%u/%u v=%d/%u pSt=%u/%u/%u/%u/%u/%u sRc=%#x log=%#x e=%#x",
                hs, ps, gPort.pm.asleep ? 1u : 0u, gPort.pm.suspending ? 1u : 0u,
                gPort.pm.suspended ? 1u : 0u, gPort.pm.ackPending ? 1u : 0u,
                __atomic_load_n(&gLastVbusCutRc, __ATOMIC_ACQUIRE),
                __atomic_load_n(&gLastDownOk, __ATOMIC_ACQUIRE),
                pSt, pInf, pQ, pAsl, pPm, pReb, sRc, pLog, pExtra);
        },
        nullptr);
    gSleepWdNotifier = registerSleepWakeInterest(
        [](void *, void *, UInt32 type, IOService *, void *, vm_size_t) -> IOReturn {
          if (type == kIOMessageSystemWillSleep) {
            __atomic_store_n(&gPreSyncFailed, false, __ATOMIC_RELEASE);
            __atomic_store_n(&gPmStage, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&gWdPhase, 1u, __ATOMIC_RELEASE);
            armSleepWd();
          } else {
            if (type == kIOMessageSystemWillPowerOn) __atomic_store_n(&gPmStage, 1u, __ATOMIC_RELEASE);
            else if (type == kIOMessageSystemHasPoweredOn || type == kIOMessageSystemWillNotSleep)
              __atomic_store_n(&gPmStage, 2u, __ATOMIC_RELEASE);
            if (type == kIOMessageSystemWillNotSleep ||
                ((type == kIOMessageSystemWillPowerOn || type == kIOMessageSystemHasPoweredOn) &&
                 __atomic_load_n(&gWdPhase, __ATOMIC_ACQUIRE) != 2u)) {
              cancelSleepWd();
            }
          }
          return kIOReturnSuccess;
        },
        this);
    note("vbus-sleep watchdog armed: %us (notifier=%d)", gSleepWdSec, gSleepWdNotifier != nullptr);
  }
  if (OSDictionary *usb = serviceMatching("Sm8750Dwc3")) {
    addMatchingNotification(gIOPublishNotification, usb, usbPublished, this);
    usb->release();
  }
  registerService();   // installs the panic, halt/restart, and wake actions
  return true;
}

// Sm8750Dwc3 gates the PHY's clocks when the system sleeps: a power child has acknowledged its own way down before that.
bool Sm8750UsbHost::usbPublished(void *self, void *, IOService *usb, IONotifier *)
{
  usb->addPowerChild(static_cast<Sm8750UsbHost *>(self));
  return true;
}

// The display lets go of the port's PHY before the system sleeps; an active host session suspends in U3 via CSS/CRS.
// Runs at trace point 0x13 (OurChangeNotifyInterestedDriversWillChange): after 0x12's
// disk_sync_callout finishes, and strictly BEFORE 0x14 powers off AppleUSB30XHCIPort.
// Keeps ErhaiUsbDiskProxy single-parented on IOSCSIPeripheralDeviceType00 while ensuring
// SYNCHRONIZE CACHE + identity snapshot + freeze complete before the USB port disconnects.
IOReturn Sm8750UsbHost::powerStateWillChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice)
{
  IOPMrootDomain *root = IOService::getPMRootDomain();
  if (!root || whatDevice != root) return kIOPMAckImplied;
  if ((capabilities & kIOPMSleepCapability) == 0 || (capabilities & kIOPMPowerOn) != 0) return kIOPMAckImplied;
  if (!gLive.active || !vbusSleepMode() || !keepXhciPmMode() || !gDiskProxyReady || !gDiskProxyPrepare) return kIOPMAckImplied;
  if (gAppleXhci && hasRootPowerParent(gAppleXhci)) return kIOPMAckImplied;
  __atomic_store_n(&gPreSyncFailed, false, __ATOMIC_RELEASE);
  if (gDiskProxyReady()) {
    note("vbus-sleep pre-sync (0x13): disk proxy already synced (state=%lu)", stateNumber);
    return kIOPMAckImplied;
  }
  const uint64_t t0 = nowMs();
  const uint64_t waitEnd = t0 + 6000u;
  bool sawBusy = false;
  gDiskProxyPrepare();
  while (!gDiskProxyReady() && nowMs() < waitEnd) {
    if (gProxyDiagFn) {
      uint32_t pSt = 0xfe, pInf = 0, pQ = 0, pAsl = 0, pPm = 0, pBack = 0, pLog = 0, pReb = 0, pExtra = 0;
      int32_t sRc = 0x7fffffff;
      const char *rej = nullptr;
      gProxyDiagFn(&pSt, &pInf, &pQ, &pAsl, &pPm, &pBack, &sRc, &pLog, &pReb, &rej, &pExtra);
      const uint8_t ps = __atomic_load_n(&gProxyStep, __ATOMIC_ACQUIRE);
      if (pSt != 0u || ps >= 2u || sRc == 0x7fffffff) sawBusy = true;
      else if (sawBusy && pSt == 0u && sRc != 0 && sRc != 0x7fffffff) {
        note("vbus-sleep pre-sync (0x13): proxy rolled back to Online (sRc=%#x) after %llu ms",
             sRc, (unsigned long long)(nowMs() - t0));
        break;
      }
    }
    IOSleep(2);
  }
  if (gDiskProxyReady()) {
    note("vbus-sleep pre-sync (0x13): disk proxy synced in %llu ms (state=%lu)",
         (unsigned long long)(nowMs() - t0), stateNumber);
    __atomic_store_n(&gPreSyncFailed, false, __ATOMIC_RELEASE);
  } else {
    __atomic_store_n(&gPreSyncFailed, true, __ATOMIC_RELEASE);
    note("vbus-sleep pre-sync (0x13): disk proxy NOT synced after %llu ms; cancelling sleep",
         (unsigned long long)(nowMs() - t0));
    sm8750power::cancelSystemSleep("Sm8750UsbHost", "0x13 pre-sync disk proxy failed");
  }
  return kIOPMAckImplied;
}

IOReturn Sm8750UsbHost::setPowerState(unsigned long state, IOService *)
{
  constexpr IOReturn kWorstUs = 30000000;
  const bool asleep = state == sm8750power::kOff;
  if (asleep) {
    traceLiveStep(50);
    __atomic_store_n(&gWdPhase, 1u, __ATOMIC_RELEASE);
    armSleepWd();
  } else if (__atomic_load_n(&gWdPhase, __ATOMIC_ACQUIRE) != 2u) {
    cancelSleepWd();
  }
  bool wait = false;
  IOSimpleLockLock(gPort.lock);
  const bool changed = asleep != gPort.pm.asleep;
  if (changed) wait = asleep ? gPort.pm.requestOff() : gPort.pm.requestOn();
  IOSimpleLockUnlock(gPort.lock);
  if (changed) portKick(true);
  return wait ? kWorstUs : sm8750power::kAckNow;
}

void Sm8750UsbHost::thread(void *self, wait_result_t)
{
  thread_set_thread_name(current_thread(), "sm8750-usbhost");
  traceBoot(static_cast<Sm8750UsbHost *>(self));
  portThread(static_cast<Sm8750UsbHost *>(self));
}
