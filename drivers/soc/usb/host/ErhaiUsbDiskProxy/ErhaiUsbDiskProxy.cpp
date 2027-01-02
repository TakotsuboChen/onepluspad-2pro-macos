// SPDX-License-Identifier: BSD-2-Clause-Patent
// Persistent IOBlockStorageDevice proxy for external USB-C APFS root disks across VBUS-cut s2idle.
// ErhaiUsbDiskBackend outscores IOBlockStorageDriver (10000 vs 0) on IOBlockStorageServices under
// Sm8750UsbHostNub only when erhai-usb-vbus-sleep=1 is set, keeping the raw IOMedia hidden from APFS.
// ErhaiUsbDiskProxy attaches to IOPlatformExpertDevice (outside the USB subtree), freezes and syncs
// before VBUS is cut, detaches the dying backend without terminating its own IOMedia, and rebinds on
// wake only after read-only GPT CRC32 + APFS NXSB Fletcher-64 + inquiry identity verification succeeds.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOStorage.h>
#include <LogLine.h>
#include <Sm8750PowerContract.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/libkern.h>
#include <mach/vm_param.h>  // max_mem
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <sys/kauth.h>
#include "UsbDiskProxyCore.h"
#include "WakeReadCache.h"

extern "C" {
IOService *sm8750_usbhost_register_disk_proxy(IOService *proxy, bool (*readyForVbusCut)(void),
                                              void (*prepareForVbusCut)(void), bool attachPowerChild);
void sm8750_usbhost_set_proxy_step(uint8_t step);
void sm8750_usbhost_set_wake_step(uint8_t step);
void sm8750_usbhost_wake_done(void);
void sm8750_usbhost_reset_live_step(void);
void sm8750_usbhost_set_proxy_diag_fn(void (*fn)(uint32_t *state, uint32_t *inFlight, uint32_t *queued,
                                                 uint32_t *pmAsleep, uint32_t *pmCalls, uint32_t *backend,
                                                 int32_t *sleepSyncRc, uint32_t *pmLog,
                                                 uint32_t *rebinds, const char **rejWhy, uint32_t *extra));
}

namespace {

using namespace erhaiusbproxy;

constexpr uint32_t kScratchBytes = 262144;
constexpr unsigned kQueueCap = 1024;
constexpr unsigned kWrapCap = 512;
constexpr unsigned kDefaultMaxQd = 16;
constexpr unsigned kOpRingCap = 32;

uint64_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000;
}

uint32_t parseMaxQd() {
    uint32_t v = 0;
    if (PE_parse_boot_argn("erhai-usb-max-qd", &v, sizeof(v)) && v >= 1 && v <= kWrapCap)
        return v;
    return kDefaultMaxQd;
}
bool parseFlagArg(const char *name) {
    uint32_t v = 0;
    return PE_parse_boot_argn(name, &v, sizeof(v)) && v != 0;
}
constexpr uint32_t kDrainTimeoutMs = 10000;
constexpr uint32_t kProbeTimeoutMs = 5000;
constexpr uint32_t kQueueWaitMs = 30000;
constexpr IOReturn kPmWorstUs = 30000000;

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    erhai_log::vlogf("ErhaiUsbDiskProxy: ", fmt, ap);
    va_end(ap);
}

IOService *findUsbPmParent(IOService *dev) {
    for (IORegistryEntry *e = dev; e; e = e->getParentEntry(gIOServicePlane)) {
        if (e->metaCast("Sm8750UsbHostNub")) break;
        if (OSObject *pm = e->copyProperty("IOPowerManagement")) {
            pm->release();
            if (IOService *svc = OSDynamicCast(IOService, e)) return svc;
        }
    }
    return nullptr;
}

bool bootArgEnabled() {
    uint32_t v = 0;
    if (!PE_parse_boot_argn("erhai-usb-vbus-sleep", &v, sizeof(v)) || v == 0) return false;
    uint32_t off = 0;
    if (PE_parse_boot_argn("erhai-usb-proxy-off", &off, sizeof(off)) && off != 0) return false;
    return true;
}

bool parseSyncBarrier() {
    uint32_t v = 1;
    PE_parse_boot_argn("erhai-usb-sync-barrier", &v, sizeof(v));
    return v != 0;
}

bool putStr(OSDictionary *d, const char *k, const char *v) {
    OSString *s = OSString::withCString(v);
    const bool ok = s && d->setObject(k, s);
    OSSafeReleaseNULL(s);
    return ok;
}

bool putNum64(OSDictionary *d, const char *k, uint64_t v) {
    OSNumber *n = OSNumber::withNumber(v, 64);
    const bool ok = n && d->setObject(k, n);
    OSSafeReleaseNULL(n);
    return ok;
}

bool copyProp(IOService *dst, IOService *src, const char *key) {
    OSObject *obj = src ? src->copyProperty(key) : nullptr;
    if (!obj) return false;
    dst->setProperty(key, obj);
    obj->release();
    return true;
}

bool copyAncestorProp(IOService *dst, IOService *startDev, const char *key) {
    for (IORegistryEntry *e = startDev; e; e = e->getParentEntry(gIOServicePlane)) {
        if (e->metaCast("Sm8750UsbHostNub")) break;
        if (OSObject *obj = e->copyProperty(key)) {
            dst->setProperty(key, obj);
            obj->release();
            return true;
        }
    }
    return false;
}

struct SyncWait {
    int32_t refs = 2;
    IOLock *lock = nullptr;
    IOBufferMemoryDescriptor *md = nullptr;
    bool done = false;
    IOReturn status = kIOReturnSuccess;
    UInt64 bytes = 0;
};

void syncWaitRelease(SyncWait *w) {
    if (__atomic_sub_fetch(&w->refs, 1, __ATOMIC_ACQ_REL) == 0) {
        if (w->md) {
            w->md->complete(kIODirectionIn);
            w->md->release();
        }
        if (w->lock) IOLockFree(w->lock);
        IOFree(w, sizeof(SyncWait));
    }
}

void syncDone(void *target, void *, IOReturn status, UInt64 actualByteCount) {
    auto *w = static_cast<SyncWait *>(target);
    IOLockLock(w->lock);
    w->status = status;
    w->bytes = actualByteCount;
    w->done = true;
    IOLockWakeup(w->lock, &w->done, true);
    IOLockUnlock(w->lock);
    syncWaitRelease(w);
}

// Reusable pre-prepared DMA read buffer (zero memcpy on normal completion; orphaned to late completion on timeout).
struct SyncBuf {
    IOBufferMemoryDescriptor *md = nullptr;
    SyncWait *w = nullptr;
    IOLock *lk = nullptr;
    size_t cap = 0;

    bool ensure(size_t bytes) {
        if (bytes == 0 || bytes > kScratchBytes) return false;
        if (md && w && lk && cap >= bytes) return true;
        release();
        md = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionIn, kScratchBytes, 4096);
        w = static_cast<SyncWait *>(IOMallocZero(sizeof(SyncWait)));
        lk = IOLockAlloc();
        if (!md || !w || !lk) {
            if (lk) IOLockFree(lk);
            if (w) IOFree(w, sizeof(SyncWait));
            OSSafeReleaseNULL(md);
            lk = nullptr; w = nullptr; md = nullptr; cap = 0;
            return false;
        }
        if (md->prepare(kIODirectionIn) != kIOReturnSuccess) {
            IOLockFree(lk);
            IOFree(w, sizeof(SyncWait));
            md->release();
            lk = nullptr; w = nullptr; md = nullptr; cap = 0;
            return false;
        }
        w->refs = 1;
        w->lock = lk;
        w->md = md;
        cap = kScratchBytes;
        return true;
    }

    void release() {
        if (w) {
            syncWaitRelease(w);
        } else {
            if (lk) IOLockFree(lk);
            if (md) md->release();
        }
        md = nullptr; w = nullptr; lk = nullptr; cap = 0;
    }

    IOReturn read(IOBlockStorageDevice *dev, UInt64 blockSize, UInt64 block, UInt64 count,
                  uint32_t timeoutMs, const uint8_t **outPtr) {
        if (!dev || blockSize == 0 || count == 0) return kIOReturnNotReady;
        const UInt64 bytes = count * blockSize;
        if (bytes / blockSize != count || bytes > kScratchBytes) return kIOReturnBadArgument;
        if (!ensure(size_t(bytes))) return kIOReturnNoMemory;
        IOLockLock(lk);
        w->status = kIOReturnSuccess;
        w->bytes = 0;
        w->done = false;
        IOLockUnlock(lk);
        __atomic_store_n(&w->refs, 2, __ATOMIC_RELEASE);
        IOStorageCompletion comp = {w, syncDone, nullptr};
        IOStorageAttributes attr = {};
        IOReturn r = dev->doAsyncReadWrite(md, block, count, &attr, &comp);
        if (r != kIOReturnSuccess) {
            __atomic_store_n(&w->refs, 1, __ATOMIC_RELEASE);
            return r;
        }
        uint64_t deadline = 0;
        clock_interval_to_deadline(timeoutMs, kMillisecondScale, &deadline);
        IOLockLock(lk);
        while (!w->done &&
               IOLockSleepDeadline(lk, &w->done, deadline, THREAD_UNINT) != THREAD_TIMED_OUT) {
        }
        const bool done = w->done;
        r = done ? w->status : kIOReturnTimeout;
        IOLockUnlock(lk);
        if (!done) {
            // Timed out: orphan buffer/lock/SyncWait to the late completion callback.
            SyncWait *orphan = w;
            md = nullptr; w = nullptr; lk = nullptr; cap = 0;
            syncWaitRelease(orphan);
            return r;
        }
        __atomic_store_n(&w->refs, 1, __ATOMIC_RELEASE);
        if (r == kIOReturnSuccess && outPtr) {
            *outPtr = static_cast<const uint8_t *>(md->getBytesNoCopy());
            if (!*outPtr) return kIOReturnNoMemory;
        }
        return r;
    }
};

uint32_t maxReadChunkBytes(IOService *dev) {
    for (IORegistryEntry *e = dev; e; e = e->getParentEntry(gIOServicePlane)) {
        if (e->metaCast("Sm8750UsbHostNub")) break;
        if (OSNumber *n = OSDynamicCast(OSNumber, e->getProperty("IOMaximumByteCountRead"))) {
            const uint64_t v = n->unsigned64BitValue();
            if (v >= kApfsDefaultBlock && v < kScratchBytes) return uint32_t(v & ~(uint64_t(kApfsDefaultBlock - 1)));
            if (v > 0 && v < kApfsDefaultBlock) return kApfsDefaultBlock;
            break;
        }
    }
    return kScratchBytes;
}

void readSerialString(IOService *dev, char *out, size_t cap) {
    out[0] = '\0';
    for (IORegistryEntry *e = dev; e; e = e->getParentEntry(gIOServicePlane)) {
        if (OSString *s = OSDynamicCast(OSString, e->getProperty("USB Serial Number"))) {
            copyStr(out, cap, s->getCStringNoCopy());
            return;
        }
        if (OSString *s = OSDynamicCast(OSString, e->getProperty("kUSBSerialNumberString"))) {
            copyStr(out, cap, s->getCStringNoCopy());
            return;
        }
    }
}

bool readIdentity(IOBlockStorageDevice *dev, SyncBuf &syncBuf, DiskIdentity &out,
                  const char **why, uint64_t *probeMsOut = nullptr) {
    out = {};
    UInt64 bs = 0, last = 0;
    bool present = false, changed = false;
    IOReturn mediaRc = kIOReturnNotReady, bsRc = kIOReturnNotReady, lastRc = kIOReturnNotReady;
    static constexpr uint32_t kPollStepsMs[] = {5, 5, 10, 10, 15, 20, 25};
    const uint64_t t0 = nowMs();
    const uint64_t deadlineMs = t0 + kProbeTimeoutMs;
    bool bsOk = false, lastOk = false;
    // IOBlockStorageServices initializes block size/capacity lazily on reportMediaState()
    // (or shortly after UAS enumeration); poll adaptively (5 -> 25 ms) up to 5 s.
    for (int attempt = 0;; ++attempt) {
        present = false;
        changed = false;
        mediaRc = dev->reportMediaState(&present, &changed);
        if ((mediaRc == kIOReturnSuccess && present) || (attempt % 10 == 0)) {
            bs = 0;
            last = 0;
            bsRc = dev->reportBlockSize(&bs);
            lastRc = dev->reportMaxValidBlock(&last);
            bsOk = (bsRc == kIOReturnSuccess && bs >= 512 && bs <= 4096 && (bs & (bs - 1u)) == 0);
            lastOk = (lastRc == kIOReturnSuccess && last >= 64);
        }
        const uint64_t elapsed = nowMs() - t0;
        const bool timedOut = nowMs() >= deadlineMs;
        if (attempt == 0 || (bsOk && lastOk) || timedOut) {
            note("media probe #%d (+%llu ms): mediaRc=%#x present=%d changed=%d bsRc=%#x bs=%llu lastRc=%#x last=%llu",
                 attempt, (unsigned long long)elapsed, mediaRc, present, changed, bsRc,
                 (unsigned long long)bs, lastRc, (unsigned long long)last);
        }
        if (bsOk && lastOk) break;
        if (timedOut) break;
        const uint32_t stepIdx = attempt < int(sizeof(kPollStepsMs) / sizeof(kPollStepsMs[0]))
            ? uint32_t(attempt) : uint32_t(sizeof(kPollStepsMs) / sizeof(kPollStepsMs[0]) - 1);
        IOSleep(kPollStepsMs[stepIdx]);
    }
    if (probeMsOut) *probeMsOut = nowMs() - t0;
    if (bsRc != kIOReturnSuccess || bs < 512 || bs > 4096 || (bs & (bs - 1u)) != 0) {
        if (why) *why = "invalid block size";
        return false;
    }
    if (lastRc != kIOReturnSuccess || last < 64) {
        if (why) *why = "invalid max block";
        return false;
    }
    const uint64_t total = last + 1;
    copyStr(out.vendor, sizeof(out.vendor), dev->getVendorString());
    copyStr(out.product, sizeof(out.product), dev->getProductString());
    copyStr(out.revision, sizeof(out.revision), dev->getRevisionString());
    readSerialString(dev, out.serial, sizeof(out.serial));

    const uint8_t *buf = nullptr;
    if (syncBuf.read(dev, bs, 1, 1, kProbeTimeoutMs, &buf) != kIOReturnSuccess || !buf) {
        if (why) *why = "GPT header read failed";
        return false;
    }
    GptLayout layout;
    if (!parseGptHeader(buf, size_t(bs), total, layout)) {
        if (why) *why = "GPT header invalid";
        return false;
    }
    const size_t entBytes = size_t(layout.entryCount) * size_t(layout.entrySize);
    const uint64_t entBlocks = (entBytes + bs - 1) / bs;
    if (entBlocks == 0 || entBlocks * bs > kScratchBytes) {
        if (why) *why = "GPT entries exceed scratch";
        return false;
    }
    if (syncBuf.read(dev, bs, layout.entryLba, entBlocks, kProbeTimeoutMs, &buf) != kIOReturnSuccess || !buf) {
        if (why) *why = "GPT entries read failed";
        return false;
    }
    if (!parseGptEntries(layout, buf, size_t(entBlocks * bs), uint32_t(bs), total, out)) {
        if (why) *why = "GPT entries invalid";
        return false;
    }
    const uint32_t chunkBytes = maxReadChunkBytes(dev);
    out.apfsCount = 0;
    for (uint8_t i = 0; i < out.partCount; ++i) {
        if (!isApfsPartition(out.parts[i])) continue;
        if (out.apfsCount >= kMaxApfsContainers) { if (why) *why = "too many APFS containers"; return false; }
        const uint64_t baseLba = out.parts[i].firstLba;
        const uint64_t blk4k = kApfsDefaultBlock / bs;
        if (syncBuf.read(dev, bs, baseLba, blk4k, kProbeTimeoutMs, &buf) != kIOReturnSuccess || !buf) {
            if (why) *why = "APFS NXSB read failed";
            return false;
        }
        ApfsInfo info = {};
        uint32_t descBlocks = 0;
        uint64_t descBase = 0;
        if (!parseApfsNxsb(buf, size_t(blk4k * bs), i, info, &descBlocks, &descBase)) {
            if (why) *why = "APFS NXSB invalid";
            return false;
        }
        if (!(descBlocks & 0x80000000u) && descBlocks > 0 && descBlocks <= kApfsMaxDescScan) {
            const uint64_t apfsBlksPerBuf = chunkBytes / info.blockSize;
            const uint64_t secPerApfs = info.blockSize / bs;
            if (apfsBlksPerBuf > 0) {
                for (uint64_t off = 0; off < descBlocks; off += apfsBlksPerBuf) {
                    uint64_t n = descBlocks - off;
                    if (n > apfsBlksPerBuf) n = apfsBlksPerBuf;
                    const uint64_t lba = baseLba + (descBase + off) * secPerApfs;
                    if (lba + n * secPerApfs - 1 > out.parts[i].lastLba) break;
                    if (syncBuf.read(dev, bs, lba, n * secPerApfs, kProbeTimeoutMs, &buf) != kIOReturnSuccess || !buf)
                        break;
                    for (uint64_t k = 0; k < n; ++k)
                        updateLatestApfs(info, buf + k * info.blockSize, info.blockSize);
                }
            }
        }
        out.apfs[out.apfsCount++] = info;
    }
    if (out.apfsCount == 0) {
        if (why) *why = "no APFS container";
        return false;
    }
    if (why) *why = "";
    return true;
}

}  // namespace

class ErhaiUsbDiskProxy : public IOBlockStorageDevice {
    OSDeclareDefaultStructors(ErhaiUsbDiskProxy)

public:
    IOLock *fLock = nullptr;
    IOSimpleLock *fSlotLock = nullptr;  // leaf lock (order: fLock -> fSlotLock); safe in completion context
    IOSimpleLock *fCacheLock = nullptr;  // leaf lock for WakeReadCacheMeta (never held across readBytes/writeBytes or fSlotLock)
    IOLock *fProbeLock = nullptr;
    thread_call_t fWakeCall = nullptr;
    thread_call_t fStatsCall = nullptr;
    volatile uint32_t fWakeMask = 0;  // bit 0: drain, bit 1: worker, bit 2: queueSpace

    volatile uint64_t fStatDirect = 0;
    volatile uint64_t fStatEnqueued = 0;
    volatile uint64_t fStatReplayed = 0;
    volatile uint64_t fStatCompleted = 0;
    volatile uint64_t fStatSubmitErr = 0;
    volatile uint64_t fStatReplayErr = 0;
    volatile uint64_t fStatCompleteErr = 0;
    volatile uint64_t fStatWrapFull = 0;
    volatile uint64_t fStatSyncs = 0;
    volatile uint64_t fStatUnmaps = 0;
    volatile uint64_t fStatPmCalls = 0;
    volatile uint64_t fStatWakeCalls = 0;
    volatile uint64_t fStatTicks = 0;
    uint32_t fMaxQd = kDefaultMaxQd;
    bool fSyncBarrier = true;
    bool fSyncBusy = false;  // protected by fLock -> fSlotLock
    char fRejectWhy[96] = {};
    volatile uint64_t fStatSyncWaits = 0;
    volatile uint64_t fStatSyncTimeouts = 0;
    volatile uint32_t fStatLastSyncInf = 0;
    volatile int32_t fStatLastSyncRc = 0;

    struct OpRec {
        uint64_t seq = 0;
        uint64_t block = 0;
        uint64_t count = 0;
        uint64_t bytes = 0;
        uint32_t dir = 0;
        uint32_t hasAttr = 0;
        uint32_t inFlight = 0;
        int32_t rc = 0;
        uint8_t done = 0;
        int32_t doneRc = 0;
    };
    OpRec fOpRing[kOpRingCap] = {};
    OpRec fOpSnap[kOpRingCap] = {};  // accessed only on serialized fStatsCall thread
    uint64_t fOpSeq = 0;

    uint32_t fCopiedLimits = 0;
    volatile uint64_t fStatMaxBytes = 0;
    volatile uint64_t fStatMaxCount = 0;
    volatile uint32_t fStatMaxInFlight = 0;
    volatile uint32_t fStatTickPeak = 0;
    volatile uint32_t fStatMaxQueued = 0;
    volatile int32_t fStatLastSubmitErr = 0;
    volatile int32_t fStatLastCompleteErr = 0;
    volatile uint32_t fStatLastPmState = 0;
    volatile int32_t fStatSleepSyncRc = 0x7fffffff;
    volatile uint32_t fStatPmLog = 0;
    SyncBuf fSyncBuf = {};
    DiskIdentity *fSaved = nullptr;
    DiskIdentity *fCand = nullptr;

    IOBlockStorageDevice *fBackend = nullptr;
    IOService *fBackendOwner = nullptr;
    IOBlockStorageDevice *fPendingBackend = nullptr;
    IOService *fPendingOwner = nullptr;

    ProxyStateMachine fPm;
    bool fPmSleepReq = false;
    bool fPmAckPending = false;
    bool fPmAsleep = false;
    bool fWriteProtected = false;
    bool fWorkerStop = false;
    thread_t fWorker = nullptr;

    int fDrainWait = 0;
    int fQueueSpaceWait = 0;
    int fWorkerWait = 0;
    int fOnlineWait = 0;

    struct QueuedIo {
        IOMemoryDescriptor *buffer = nullptr;
        UInt64 block = 0;
        UInt64 count = 0;
        IOStorageAttributes attr = {};
        IOStorageCompletion comp = {};
        bool hasAttr = false;
    };
    QueuedIo *fQueue = nullptr;
    unsigned fQHead = 0, fQTail = 0;

    bool fCacheReady = false;
    bool fCacheLruReady = false;
    bool fCacheWriteReady = false;
    CacheSlot *fCacheSlots = nullptr;
    uint32_t fCacheSlotsCap = 0;
    uint32_t fCacheChunksTotal = 0;
    uint64_t *fHotSet = nullptr;
    int32_t *fPinIndex = nullptr;
    uint8_t **fCacheChunks = nullptr;
    uint64_t *fHotPagesScratch = nullptr;
    WakeHotRange *fHotRangesScratch = nullptr;
    uint32_t fRefillCursor = 0;
    WakeReadCacheMeta fCache = {};
    WakeHotRange *fWarmQueue = nullptr;
    uint32_t fWarmHead = 0, fWarmTail = 0, fWarmCount = 0;
    bool fWarmBusy = false;
    IOBufferMemoryDescriptor *fWarmMd = nullptr;

    uint8_t *cacheSlotPtr(uint32_t slotIdx) const {
        return fCacheChunks[slotIdx / kCacheChunkPages] + size_t(slotIdx % kCacheChunkPages) * kCachePageBytes;
    }

    static void warmDone(void *target, void *, IOReturn, UInt64) {
        auto *self = static_cast<ErhaiUsbDiskProxy *>(target);
        __atomic_store_n(&self->fWarmBusy, false, __ATOMIC_RELEASE);
        __atomic_fetch_or(&self->fWakeMask, 2u, __ATOMIC_RELEASE);
        if (self->fWakeCall) thread_call_enter(self->fWakeCall);
    }

    void refillMissingHotPages(IOBlockStorageDevice *dev) {
        if (!fCacheReady || !fCacheLock || !fHotSet || !fHotPagesScratch || !fHotRangesScratch ||
            !dev || !fSaved || fSaved->blockSize != 512u) return;
        IOSimpleLockLock(fCacheLock);
        const uint32_t hCount = fCache.hotCount;
        IOSimpleLockUnlock(fCacheLock);
        if (hCount == 0) return;
        uint64_t *pages = fHotPagesScratch;
        WakeHotRange *ranges = fHotRangesScratch;
        IOSimpleLockLock(fCacheLock);
        const uint32_t missN = fCache.snapshotMissingHotPages(pages, kWakeHotMaxEntries);
        IOSimpleLockUnlock(fCacheLock);
        const uint32_t nRanges = coalesceHotPages(pages, missN, ranges, kWakeHotMaxRanges);
        if (nRanges > 0) {
            const uint64_t t0 = nowMs();
            uint64_t dl = 0;
            clock_interval_to_deadline(250, kMillisecondScale, &dl);
            uint32_t doneRanges = 0, donePages = 0, skipRead = 0, skipFill = 0, step = 0;
            const uint32_t startCur = fRefillCursor % nRanges;
            for (; step < nRanges && mach_absolute_time() < dl; ++step) {
                const WakeHotRange &r = ranges[(startCur + step) % nRanges];
                if (!isValidWarmRange(fSaved->blockSize, fSaved->totalBlocks, r.block, r.count)) continue;
                IOSimpleLockLock(fCacheLock);
                const uint64_t startEp = fCache.writeEpoch;
                IOSimpleLockUnlock(fCacheLock);
                const uint8_t *ptr = nullptr;
                if (fSyncBuf.read(dev, 512u, r.block, r.count, 100, &ptr) != kIOReturnSuccess || !ptr) {
                    ++skipRead;
                    continue;
                }
                const uint32_t rPages = r.count / kCacheSectorsPerPage;
                const uint64_t firstPage = r.block / kCacheSectorsPerPage;
                for (uint32_t j = 0; j < rPages; ++j) {
                    const uint64_t p = firstPage + j;
                    IOSimpleLockLock(fCacheLock);
                    const bool stale = (fCache.writeEpoch != startEp);
                    const int32_t slot = stale ? -1 : fCache.beginFill(p, r.count, startEp, true);
                    IOSimpleLockUnlock(fCacheLock);
                    if (stale) break;
                    if (slot < 0) { ++skipFill; continue; }
                    memcpy(cacheSlotPtr(uint32_t(slot)), ptr + size_t(j) * kCachePageBytes, kCachePageBytes);
                    IOSimpleLockLock(fCacheLock);
                    if (fCache.finishFill(slot, p, startEp, true)) ++donePages;
                    IOSimpleLockUnlock(fCacheLock);
                }
                ++doneRanges;
            }
            fRefillCursor = (startCur + step) % nRanges;
            IOSimpleLockLock(fCacheLock);
            fCache.preRefills += doneRanges;
            fCache.preRefillPages += donePages;
            const uint64_t pEv = fCache.pinEvicts, pWrInv = fCache.pinWriteInvals, pLgInv = fCache.pinLargeWrInvals;
            IOSimpleLockUnlock(fCacheLock);
            note("pre-sleep hot-refill: %u/%u range(s) (%u/%u pages) cur=%u skR=%u skF=%u ev=%llu wrInv=%llu lgInv=%llu in %llu ms",
                 doneRanges, nRanges, donePages, missN, fRefillCursor, skipRead, skipFill,
                 (unsigned long long)pEv, (unsigned long long)pWrInv, (unsigned long long)pLgInv,
                 (unsigned long long)(nowMs() - t0));
        }
    }

    void publishWakeHotRanges() {
        if (!fCacheReady || !fCacheLock || !fHotSet || !fHotPagesScratch || !fHotRangesScratch) return;
        IOSimpleLockLock(fCacheLock);
        const bool dirty = fCache.hotDirty;
        const uint32_t hCount = fCache.hotCount;
        const uint32_t snapGen = fCache.hotGen;
        IOSimpleLockUnlock(fCacheLock);
        if (!dirty || hCount == 0) return;
        uint64_t *pages = fHotPagesScratch;
        WakeHotRange *ranges = fHotRangesScratch;
        IOSimpleLockLock(fCacheLock);
        const uint32_t snapN = fCache.snapshotHotPages(pages, kWakeHotMaxEntries);
        IOSimpleLockUnlock(fCacheLock);
        const uint32_t nRanges = coalesceHotPages(pages, snapN, ranges, kWakeHotMaxRanges);
        if (nRanges > 0) {
            if (OSData *data = OSData::withBytes(ranges, nRanges * sizeof(WakeHotRange))) {
                setProperty("WakeHotRanges", data);
                data->release();
                IOSimpleLockLock(fCacheLock);
                if (fCache.hotGen == snapGen) fCache.hotDirty = false;
                IOSimpleLockUnlock(fCacheLock);
            }
        }
    }

    void promoteSlotToPin(int32_t srcIdx) {
        if (!fCacheReady || !fCacheLock || fCache.isPinSlot(srcIdx)) return;
        IOSimpleLockLock(fCacheLock);
        const CacheSlot &srcSlot = fCache.slots[srcIdx];
        if (srcSlot.state != CacheSlotState::Valid || srcSlot.pin == 0) {
            IOSimpleLockUnlock(fCacheLock);
            return;
        }
        const uint64_t p = srcSlot.pageIdx;
        const uint64_t ep = fCache.writeEpoch;
        (void)fCache.markHot(p);
        const int32_t pinSlot = fCache.beginFill(p, kCacheSectorsPerPage, ep, true);
        IOSimpleLockUnlock(fCacheLock);
        if (pinSlot < 0) return;
        memcpy(cacheSlotPtr(uint32_t(pinSlot)), cacheSlotPtr(uint32_t(srcIdx)), kCachePageBytes);
        IOSimpleLockLock(fCacheLock);
        if (fCache.finishFill(pinSlot, p, ep, true)) ++fCache.promoted;
        IOSimpleLockUnlock(fCacheLock);
    }

    bool hasQueuedWriteOverlapLocked(uint64_t block, uint64_t count) const {
        IOSimpleLockLock(fSlotLock);
        const uint32_t n = fPm.queued;
        unsigned idx = fQHead;
        bool overlap = false;
        for (uint32_t i = 0; i < n; ++i) {
            const QueuedIo &q = fQueue[idx];
            if (q.buffer && (q.buffer->getDirection() & kIODirectionOut) != 0 &&
                rangesOverlap(block, count, q.block, q.count)) {
                overlap = true;
                break;
            }
            idx = (idx + 1) % kQueueCap;
        }
        IOSimpleLockUnlock(fSlotLock);
        return overlap;
    }

    void fillCacheFromRead(IOMemoryDescriptor *readBuf, uint64_t block, uint64_t count, uint64_t startEpoch) {
        if (!fCacheReady || !fCacheLock || !readBuf) return;
        const uint32_t pages = uint32_t(count / kCacheSectorsPerPage);
        const uint64_t firstPage = block / kCacheSectorsPerPage;
        bool countedBulk = false;
        for (uint32_t i = 0; i < pages; ++i) {
            const uint64_t p = firstPage + i;
            bool pageBulkSkip = false;
            IOSimpleLockLock(fCacheLock);
            const bool stale = (fCache.writeEpoch != startEpoch);
            const int32_t slot = stale ? -1 : fCache.beginFill(p, count, startEpoch, false, &pageBulkSkip);
            if (pageBulkSkip && !countedBulk) {
                ++fCache.bulkSkipReads;
                countedBulk = true;
            }
            IOSimpleLockUnlock(fCacheLock);
            if (stale) break;
            if (slot < 0) continue;
            uint8_t *dst = cacheSlotPtr(uint32_t(slot));
            const IOByteCount got = readBuf->readBytes(size_t(i) * kCachePageBytes, dst, kCachePageBytes);
            IOSimpleLockLock(fCacheLock);
            (void)fCache.finishFill(slot, p, startEpoch, got == kCachePageBytes);
            IOSimpleLockUnlock(fCacheLock);
        }
    }

    struct WrapSlot {
        ErhaiUsbDiskProxy *self = nullptr;
        IOStorageCompletion orig = {};
        IOMemoryDescriptor *readBuf = nullptr;
        uint64_t readBlock = 0;
        uint64_t readCount = 0;
        uint64_t readEpoch = 0;
        uint64_t writeToken = 0;
        uint64_t writeBlock = 0;
        uint32_t writePages = 0;
        int32_t writeSlots[kCacheMaxReadPages] = {};
        uint64_t opSeq = 0;
        bool used = false;
        WrapSlot *next = nullptr;
    };
    WrapSlot *fWraps = nullptr;
    WrapSlot *fWrapFree = nullptr;

    static void updateMax(volatile uint32_t *slot, uint32_t val) {
        uint32_t cur = __atomic_load_n(slot, __ATOMIC_RELAXED);
        while (val > cur && !__atomic_compare_exchange_n(slot, &cur, val, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        }
    }

    static void updateMax64(volatile uint64_t *slot, uint64_t val) {
        uint64_t cur = __atomic_load_n(slot, __ATOMIC_RELAXED);
        while (val > cur && !__atomic_compare_exchange_n(slot, &cur, val, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        }
    }

    static void wakeCallFn(thread_call_param_t param0, thread_call_param_t) {
        auto *self = static_cast<ErhaiUsbDiskProxy *>(param0);
        if (!self || !self->fLock) return;
        __atomic_fetch_add(&self->fStatWakeCalls, 1ULL, __ATOMIC_RELAXED);
        IOLockLock(self->fLock);
        // Exchange inside fLock so no waiter between fSlotLock unlock and IOLockSleep loses a wakeup.
        const uint32_t bits = __atomic_exchange_n(&self->fWakeMask, 0u, __ATOMIC_ACQ_REL);
        if (bits & 1u) IOLockWakeup(self->fLock, &self->fDrainWait, true);
        if (bits & 2u) IOLockWakeup(self->fLock, &self->fWorkerWait, true);
        if (bits & 4u) IOLockWakeup(self->fLock, &self->fQueueSpaceWait, true);
        IOLockUnlock(self->fLock);
    }

    void publishStats() {
        uint32_t st = 0, inf = 0, q = 0, rebinds = 0;
        bool hasBe = false, ackPend = false, asleep = false, sleepReq = false;
        IOLockLock(fLock);
        st = uint32_t(fPm.state);
        hasBe = fBackend != nullptr;
        ackPend = fPmAckPending;
        asleep = fPmAsleep;
        sleepReq = fPmSleepReq;
        rebinds = fPm.rebinds;
        char rejectBuf[sizeof(fRejectWhy)] = {};
        copyStr(rejectBuf, sizeof(rejectBuf), fRejectWhy);
        uint64_t seqNow = 0;
        IOSimpleLockLock(fSlotLock);
        inf = fPm.inFlight;
        q = fPm.queued;
        seqNow = fOpSeq;
        for (unsigned i = 0; i < kOpRingCap; ++i) fOpSnap[i] = fOpRing[i];
        IOSimpleLockUnlock(fSlotLock);
        IOLockUnlock(fLock);
        const uint32_t tickPeak = __atomic_exchange_n(&fStatTickPeak, inf, __ATOMIC_RELAXED);

        OSDictionary *d = OSDictionary::withCapacity(56);
        if (!d) return;
        putNum64(d, "tick", __atomic_fetch_add(&fStatTicks, 1ULL, __ATOMIC_RELAXED) + 1);
        putNum64(d, "state", st);
        putNum64(d, "backend", hasBe ? 1 : 0);
        putNum64(d, "inFlight", inf);
        putNum64(d, "maxInFlight", __atomic_load_n(&fStatMaxInFlight, __ATOMIC_RELAXED));
        putNum64(d, "tickPeak", tickPeak);
        putNum64(d, "maxQd", fMaxQd);
        putNum64(d, "copiedLimits", fCopiedLimits);
        putNum64(d, "maxBytes", __atomic_load_n(&fStatMaxBytes, __ATOMIC_RELAXED));
        putNum64(d, "maxCount", __atomic_load_n(&fStatMaxCount, __ATOMIC_RELAXED));
        putNum64(d, "syncBarrier", fSyncBarrier ? 1 : 0);
        putNum64(d, "syncWaits", __atomic_load_n(&fStatSyncWaits, __ATOMIC_RELAXED));
        putNum64(d, "syncTimeouts", __atomic_load_n(&fStatSyncTimeouts, __ATOMIC_RELAXED));
        putNum64(d, "lastSyncInf", __atomic_load_n(&fStatLastSyncInf, __ATOMIC_RELAXED));
        putNum64(d, "lastSyncRc", uint64_t(uint32_t(__atomic_load_n(&fStatLastSyncRc, __ATOMIC_RELAXED))));
        if (rejectBuf[0]) putStr(d, "rejectWhy", rejectBuf);
        {
            char ops[384];
            size_t pos = 0;
            ops[0] = '\0';
            uint64_t start = seqNow > kOpRingCap ? seqNow - kOpRingCap : 0;
            for (uint64_t s = start; s < seqNow && pos + 52 < sizeof(ops); ++s) {
                const OpRec &r = fOpSnap[s % kOpRingCap];
                if (r.seq != s + 1 || r.done != 0) continue;
                const int n = snprintf(ops + pos, sizeof(ops) - pos, "%s#%llu:%c%llu+%llu(%uB)",
                                       pos ? " " : "",
                                       (unsigned long long)r.seq,
                                       (r.dir & kIODirectionOut) ? 'W' : 'R',
                                       (unsigned long long)r.block,
                                       (unsigned long long)r.count,
                                       (unsigned)r.bytes);
                if (n > 0) pos += size_t(n) < sizeof(ops) - pos ? size_t(n) : sizeof(ops) - pos - 1;
            }
            putStr(d, "stuckOps", ops);
        }
        putNum64(d, "queued", q);
        putNum64(d, "maxQueued", __atomic_load_n(&fStatMaxQueued, __ATOMIC_RELAXED));
        putNum64(d, "direct", __atomic_load_n(&fStatDirect, __ATOMIC_RELAXED));
        putNum64(d, "enqueued", __atomic_load_n(&fStatEnqueued, __ATOMIC_RELAXED));
        putNum64(d, "replayed", __atomic_load_n(&fStatReplayed, __ATOMIC_RELAXED));
        putNum64(d, "completed", __atomic_load_n(&fStatCompleted, __ATOMIC_RELAXED));
        putNum64(d, "submitErr", __atomic_load_n(&fStatSubmitErr, __ATOMIC_RELAXED));
        putNum64(d, "replayErr", __atomic_load_n(&fStatReplayErr, __ATOMIC_RELAXED));
        putNum64(d, "completeErr", __atomic_load_n(&fStatCompleteErr, __ATOMIC_RELAXED));
        putNum64(d, "lastSubmitErr", uint64_t(uint32_t(__atomic_load_n(&fStatLastSubmitErr, __ATOMIC_RELAXED))));
        putNum64(d, "lastCompleteErr", uint64_t(uint32_t(__atomic_load_n(&fStatLastCompleteErr, __ATOMIC_RELAXED))));
        putNum64(d, "wrapFull", __atomic_load_n(&fStatWrapFull, __ATOMIC_RELAXED));
        putNum64(d, "syncs", __atomic_load_n(&fStatSyncs, __ATOMIC_RELAXED));
        putNum64(d, "unmaps", __atomic_load_n(&fStatUnmaps, __ATOMIC_RELAXED));
        putNum64(d, "pmCalls", __atomic_load_n(&fStatPmCalls, __ATOMIC_RELAXED));
        putNum64(d, "lastPmState", __atomic_load_n(&fStatLastPmState, __ATOMIC_RELAXED));
        putNum64(d, "wakeCalls", __atomic_load_n(&fStatWakeCalls, __ATOMIC_RELAXED));
        putNum64(d, "rebinds", rebinds);
        putNum64(d, "flags", (hasBe ? 1u : 0u) | (asleep ? 2u : 0u) | (ackPend ? 4u : 0u) | (sleepReq ? 8u : 0u));
        if (fCacheLock) {
            IOSimpleLockLock(fCacheLock);
            const uint64_t cPinVal = fCache.pinValid, cPinUsed = fCache.pinUsed, cLruVal = fCache.lruValid, cWrVal = fCache.writeValid;
            const uint64_t cHot = fCache.hotCount, cHotGen = fCache.hotGen;
            const uint64_t cFills = fCache.fills, cPinFills = fCache.pinFills, cWrFills = fCache.writeFills;
            const uint64_t cPinEv = fCache.pinEvicts, cPinWrInv = fCache.pinWriteInvals, cPinLgInv = fCache.pinLargeWrInvals;
            const uint64_t cBulk = fCache.bulkSkips, cBulkReads = fCache.bulkSkipReads;
            const uint64_t cOver256k = fCache.over256kReads, cWrSkips = fCache.writeSkips;
            const uint64_t cInvals = fCache.invals, cSkips = fCache.epochSkips;
            const uint64_t cHits = fCache.hits, cPinHits = fCache.pinHits, cLruHits = fCache.lruHits, cWrHits = fCache.writeHits;
            const uint64_t cProm = fCache.promoted, cMisses = fCache.misses;
            const uint64_t cHitBytes = fCache.wakeHitBytes, cWrites = fCache.wakeWrites, cUnc = fCache.wakeUncached;
            const uint64_t cWarmQ = fCache.warmQueued, cWarmD = fCache.warmDone;
            const uint64_t cRefR = fCache.preRefills, cRefP = fCache.preRefillPages;
            IOSimpleLockUnlock(fCacheLock);
            putNum64(d, "cacheReady", fCacheReady ? 1 : 0);
            putNum64(d, "pinValid", cPinVal);
            putNum64(d, "pinUsed", cPinUsed);
            putNum64(d, "pinEvicts", cPinEv);
            putNum64(d, "pinWriteInvals", cPinWrInv);
            putNum64(d, "pinLargeWrInvals", cPinLgInv);
            putNum64(d, "lruValid", cLruVal);
            putNum64(d, "writeValid", cWrVal);
            putNum64(d, "hotPages", cHot);
            putNum64(d, "hotGen", cHotGen);
            putNum64(d, "cacheFills", cFills);
            putNum64(d, "pinFills", cPinFills);
            putNum64(d, "writeFills", cWrFills);
            putNum64(d, "bulkSkips", cBulk);
            putNum64(d, "bulkSkipReads", cBulkReads);
            putNum64(d, "over256kReads", cOver256k);
            putNum64(d, "writeSkips", cWrSkips);
            putNum64(d, "cacheInvals", cInvals);
            putNum64(d, "cacheEpochSkips", cSkips);
            putNum64(d, "cacheHits", cHits);
            putNum64(d, "pinHits", cPinHits);
            putNum64(d, "lruHits", cLruHits);
            putNum64(d, "writeHits", cWrHits);
            putNum64(d, "promoted", cProm);
            putNum64(d, "cacheMisses", cMisses);
            putNum64(d, "cacheHitBytes", cHitBytes);
            putNum64(d, "cacheWrites", cWrites);
            putNum64(d, "cacheUncached", cUnc);
            putNum64(d, "warmQueued", cWarmQ);
            putNum64(d, "warmDone", cWarmD);
            putNum64(d, "preRefills", cRefR);
            putNum64(d, "preRefillPages", cRefP);
        }
        setProperty("ProxyStats", d);
        d->release();
    }

    static void statsCallFn(thread_call_param_t param0, thread_call_param_t) {
        auto *self = static_cast<ErhaiUsbDiskProxy *>(param0);
        if (!self || !self->fLock || !self->fSlotLock) return;
        IOLockLock(self->fLock);
        const bool stop = self->fWorkerStop;
        const ProxyStateMachine::State st = self->fPm.state;
        IOLockUnlock(self->fLock);
        if (stop) return;
        if (st != ProxyStateMachine::State::Verifying && st != ProxyStateMachine::State::Suspended) {
            self->publishStats();
        }
        uint64_t dl = 0;
        clock_interval_to_deadline(500, kMillisecondScale, &dl);
        if (self->fStatsCall) thread_call_enter_delayed(self->fStatsCall, dl);
    }

    uint32_t getInFlightLocked() const {
        IOSimpleLockLock(fSlotLock);
        const uint32_t n = fPm.inFlight;
        IOSimpleLockUnlock(fSlotLock);
        return n;
    }

    static void wrapComplete(void *target, void *, IOReturn status, UInt64 actualByteCount) {
        auto *w = static_cast<WrapSlot *>(target);
        ErhaiUsbDiskProxy *self = w->self;
        IOStorageCompletion orig = w->orig;
        IOMemoryDescriptor *readBuf = w->readBuf;
        const uint64_t readBlock = w->readBlock;
        const uint64_t readCount = w->readCount;
        const uint64_t readEpoch = w->readEpoch;
        const uint64_t writeToken = w->writeToken;
        const uint64_t writeBlock = w->writeBlock;
        const uint32_t writePages = w->writePages;
        int32_t writeSlots[kCacheMaxReadPages] = {};
        if (writeToken != 0) {
            for (uint32_t i = 0; i < writePages && i < kCacheMaxReadPages; ++i) writeSlots[i] = w->writeSlots[i];
        }
        const uint64_t doneSeq = w->opSeq;
        uint32_t wakeBits = 0;
        // Never take sleeping IOLock in IOStorageCompletion context: use leaf IOSimpleLock + thread_call.
        IOSimpleLockLock(self->fSlotLock);
        if (doneSeq > 0) {
            OpRec &rec = self->fOpRing[(doneSeq - 1) % kOpRingCap];
            if (rec.seq == doneSeq) {
                rec.done = 1;
                rec.doneRc = int32_t(status);
            }
        }
        w->readBuf = nullptr;
        w->readBlock = 0;
        w->readCount = 0;
        w->readEpoch = 0;
        w->writeToken = 0;
        w->writeBlock = 0;
        w->writePages = 0;
        w->used = false;
        w->opSeq = 0;
        w->next = self->fWrapFree;
        self->fWrapFree = w;
        if (self->fPm.inFlight > 0) --self->fPm.inFlight;
        if (self->fPm.inFlight == 0) wakeBits |= 1u;
        if (self->fPm.queued > 0 && self->fWrapFree && !self->fSyncBusy && self->fPm.inFlight < self->fMaxQd) wakeBits |= 2u;
        IOSimpleLockUnlock(self->fSlotLock);
        if (writeToken != 0 && self->fCacheReady && self->fCacheLock) {
            const bool writeOk = (status == kIOReturnSuccess && actualByteCount == uint64_t(writePages) * kCachePageBytes);
            const uint64_t firstPage = writeBlock / kCacheSectorsPerPage;
            IOSimpleLockLock(self->fCacheLock);
            for (uint32_t i = 0; i < writePages && i < kCacheMaxReadPages; ++i) {
                if (writeSlots[i] >= 0) {
                    (void)self->fCache.finishWriteThrough(writeSlots[i], firstPage + i, writeToken, writeOk);
                }
            }
            IOSimpleLockUnlock(self->fCacheLock);
        }
        if (readBuf) {
            if (status == kIOReturnSuccess && actualByteCount == readCount * 512ull) {
                self->fillCacheFromRead(readBuf, readBlock, readCount, readEpoch);
            }
            readBuf->release();
        }
        __atomic_fetch_add(&self->fStatCompleted, 1ULL, __ATOMIC_RELAXED);
        if (status != kIOReturnSuccess) {
            __atomic_fetch_add(&self->fStatCompleteErr, 1ULL, __ATOMIC_RELAXED);
            __atomic_store_n(&self->fStatLastCompleteErr, int32_t(status), __ATOMIC_RELAXED);
        }
        if (wakeBits) {
            __atomic_fetch_or(&self->fWakeMask, wakeBits, __ATOMIC_RELEASE);
            if (self->fWakeCall) thread_call_enter(self->fWakeCall);
        }
        if (orig.action) IOStorage::complete(&orig, status, actualByteCount);
    }

    static bool readyForVbusCut();
    static void prepareForVbusCut();
    static void fillDiag(uint32_t *state, uint32_t *inFlight, uint32_t *queued,
                         uint32_t *pmAsleep, uint32_t *pmCalls, uint32_t *backend,
                         int32_t *sleepSyncRc, uint32_t *pmLog,
                         uint32_t *rebinds, const char **rejWhy, uint32_t *extra);
    static void workerMain(void *arg, wait_result_t);

    bool initWithFirstBackend(IOBlockStorageDevice *dev, IOService *owner);
    void submitCandidate(IOBlockStorageDevice *dev, IOService *owner);
    void onBackendTerminated(IOService *owner);

    bool start(IOService *provider) override;
    void free() override;
    IOReturn setPowerState(unsigned long state, IOService *device) override;
    IOReturn setProperties(OSObject *properties) override;

    IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
    IOReturn doFormatMedia(UInt64) override { return kIOReturnUnsupported; }
    UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
    char *getVendorString() override { return fSaved ? fSaved->vendor : const_cast<char *>("USB"); }
    char *getProductString() override { return fSaved ? fSaved->product : const_cast<char *>("External SSD"); }
    char *getRevisionString() override { return fSaved ? fSaved->revision : const_cast<char *>("1.0"); }
    char *getAdditionalDeviceInfoString() override {
        return const_cast<char *>("VBUS-cut sleep proxy (GPT+APFS identity checked)");
    }
    IOReturn reportBlockSize(UInt64 *value) override {
        if (!fSaved || !fSaved->blockSize) return kIOReturnNotReady;
        *value = fSaved->blockSize;
        return kIOReturnSuccess;
    }
    IOReturn reportEjectability(bool *value) override { *value = false; return kIOReturnSuccess; }
    IOReturn reportMaxValidBlock(UInt64 *value) override {
        if (!fSaved || !fSaved->totalBlocks) return kIOReturnNotReady;
        *value = fSaved->totalBlocks - 1;
        return kIOReturnSuccess;
    }
    IOReturn reportMediaState(bool *present, bool *changed) override {
        *present = true;
        if (changed) *changed = false;
        return kIOReturnSuccess;
    }
    IOReturn reportRemovability(bool *value) override { *value = false; return kIOReturnSuccess; }
    IOReturn reportWriteProtection(bool *value) override { *value = fWriteProtected; return kIOReturnSuccess; }
    IOReturn getWriteCacheState(bool *value) override { *value = true; return kIOReturnSuccess; }
    IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }
    // IOBlockStorageDevice.h: count=0 flushes to end-of-media.
    IOReturn doSynchronizeCache() override { return doSynchronize(0, 0, 0); }
    IOReturn doSynchronize(UInt64 block, UInt64 count, IOOptionBits options) override;
    IOReturn doUnmap(IOBlockStorageDeviceExtent *extents, UInt32 count, IOStorageUnmapOptions options) override;
    IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                              IOStorageAttributes *attributes, IOStorageCompletion *completion) override;

private:
    IOReturn dispatchDirectLocked(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                                  IOStorageAttributes *attributes, const IOStorageCompletion &comp,
                                  uint64_t preWriteToken = 0);
    void runSleepOff();
    void runCandidateVerify();
    volatile uint8_t fSleepSub = 0;
    uint32_t runReplay(uint32_t maxItems = 0);
};

OSDefineMetaClassAndStructors(ErhaiUsbDiskProxy, IOBlockStorageDevice)

static ErhaiUsbDiskProxy *gProxy = nullptr;
static IOLock *gGlobalLock = nullptr;

void ErhaiUsbDiskProxy::prepareForVbusCut() {
    ErhaiUsbDiskProxy *p = __atomic_load_n(&gProxy, __ATOMIC_ACQUIRE);
    if (!p || !p->fLock) return;
    IOLockLock(p->fLock);
    if (p->fPm.state == ProxyStateMachine::State::Online && !p->fPmSleepReq) {
        p->fPmSleepReq = true;
        IOLockWakeup(p->fLock, &p->fWorkerWait, true);
    }
    IOLockUnlock(p->fLock);
}

void ErhaiUsbDiskProxy::fillDiag(uint32_t *state, uint32_t *inFlight, uint32_t *queued,
                                 uint32_t *pmAsleep, uint32_t *pmCalls, uint32_t *backend,
                                 int32_t *sleepSyncRc, uint32_t *pmLog,
                                 uint32_t *rebinds, const char **rejWhy, uint32_t *extra) {
    ErhaiUsbDiskProxy *p = __atomic_load_n(&gProxy, __ATOMIC_ACQUIRE);
    if (!p) {
        if (state) *state = 0xff;
        return;
    }
    if (state) *state = static_cast<uint32_t>(__atomic_load_n(reinterpret_cast<const uint8_t *>(&p->fPm.state), __ATOMIC_RELAXED));
    if (inFlight) *inFlight = __atomic_load_n(&p->fPm.inFlight, __ATOMIC_RELAXED);
    if (queued) *queued = __atomic_load_n(&p->fPm.queued, __ATOMIC_RELAXED);
    if (pmAsleep) *pmAsleep = __atomic_load_n(&p->fPmAsleep, __ATOMIC_RELAXED) ? 1u : 0u;
    if (pmCalls) *pmCalls = static_cast<uint32_t>(__atomic_load_n(&p->fStatPmCalls, __ATOMIC_RELAXED));
    if (backend) *backend = __atomic_load_n(&p->fBackend, __ATOMIC_RELAXED) ? 1u : 0u;
    if (sleepSyncRc) *sleepSyncRc = __atomic_load_n(&p->fStatSleepSyncRc, __ATOMIC_RELAXED);
    if (pmLog) *pmLog = __atomic_load_n(&p->fStatPmLog, __ATOMIC_RELAXED);
    if (rebinds) *rebinds = __atomic_load_n(&p->fPm.rebinds, __ATOMIC_RELAXED);
    if (rejWhy) *rejWhy = p->fRejectWhy;
    if (extra) {
        const uint32_t sub = __atomic_load_n(&p->fSleepSub, __ATOMIC_RELAXED);
        const uint32_t sb = __atomic_load_n(&p->fSyncBusy, __ATOMIC_RELAXED) ? 1u : 0u;
        const uint32_t nw = __atomic_load_n(&p->fWrapFree, __ATOMIC_RELAXED) ? 0u : 1u;
        const uint32_t sr = __atomic_load_n(&p->fPmSleepReq, __ATOMIC_RELAXED) ? 1u : 0u;
        const uint32_t ap = __atomic_load_n(&p->fPmAckPending, __ATOMIC_RELAXED) ? 1u : 0u;
        *extra = (sub & 0xffu) | (sb << 8) | (nw << 9) | (sr << 10) | (ap << 11);
    }
}

bool ErhaiUsbDiskProxy::readyForVbusCut() {
    if (!gProxy || !gProxy->fLock || !gProxy->fSlotLock) return false;
    IOLockLock(gProxy->fLock);
    IOSimpleLockLock(gProxy->fSlotLock);
    const bool ok = gProxy->fPm.isReadyForVbusCut();
    IOSimpleLockUnlock(gProxy->fSlotLock);
    IOLockUnlock(gProxy->fLock);
    return ok;
}

bool ErhaiUsbDiskProxy::initWithFirstBackend(IOBlockStorageDevice *dev, IOService *owner) {
    if (!IOBlockStorageDevice::init(nullptr)) return false;
    fMaxQd = parseMaxQd();
    fSyncBarrier = parseSyncBarrier();
    fLock = IOLockAlloc();
    fSlotLock = IOSimpleLockAlloc();
    fCacheLock = IOSimpleLockAlloc();
    fProbeLock = IOLockAlloc();
    fWakeCall = thread_call_allocate_with_options(
        &ErhaiUsbDiskProxy::wakeCallFn, this, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
    fStatsCall = thread_call_allocate_with_options(
        &ErhaiUsbDiskProxy::statsCallFn, this, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
    fSaved = static_cast<DiskIdentity *>(IOMallocZero(sizeof(DiskIdentity)));
    fCand = static_cast<DiskIdentity *>(IOMallocZero(sizeof(DiskIdentity)));
    fQueue = static_cast<QueuedIo *>(IOMallocZero(kQueueCap * sizeof(QueuedIo)));
    fWraps = static_cast<WrapSlot *>(IOMallocZero(kWrapCap * sizeof(WrapSlot)));
    if (!fLock || !fSlotLock || !fCacheLock || !fProbeLock || !fWakeCall || !fStatsCall ||
        !fSyncBuf.ensure(kScratchBytes) || !fSaved || !fCand || !fQueue || !fWraps) return false;
    {
        uint32_t cacheEn = 1;
        PE_parse_boot_argn("erhai-usb-wake-cache", &cacheEn, sizeof(cacheEn));
        if (cacheEn != 0) {
            const bool largeRam = (max_mem >= (10ull << 30));
            const uint32_t targetPin = largeRam ? kLgPinNumChunks : kStdPinNumChunks;
            const uint32_t targetLru = largeRam ? kLgLruNumChunks : kStdLruNumChunks;
            const uint32_t targetWrite = largeRam ? kLgWriteNumChunks : kStdWriteNumChunks;
            const uint32_t slotCap = (targetPin + targetLru + targetWrite) * kCacheChunkPages;
            fCacheSlots = static_cast<CacheSlot *>(IOMallocZero(size_t(slotCap) * sizeof(CacheSlot)));
            fCacheSlotsCap = fCacheSlots ? slotCap : 0u;
            fHotSet = static_cast<uint64_t *>(IOMallocZero(size_t(kWakeHotCap) * sizeof(uint64_t)));
            fPinIndex = static_cast<int32_t *>(IOMallocZero(size_t(kPinIndexCap) * sizeof(int32_t)));
            fWarmQueue = static_cast<WakeHotRange *>(IOMallocZero(size_t(kWakeHotMaxRanges) * sizeof(WakeHotRange)));
            fCacheChunks = static_cast<uint8_t **>(IOMallocZero(size_t(kMaxCacheNumChunks) * sizeof(uint8_t *)));
            fHotPagesScratch = static_cast<uint64_t *>(IOMallocZero(size_t(kWakeHotMaxEntries) * sizeof(uint64_t)));
            fHotRangesScratch = static_cast<WakeHotRange *>(IOMallocZero(size_t(kWakeHotMaxRanges) * sizeof(WakeHotRange)));
            bool baseOk = (fCacheSlots != nullptr && fHotSet != nullptr && fPinIndex != nullptr &&
                           fWarmQueue != nullptr && fCacheChunks != nullptr &&
                           fHotPagesScratch != nullptr && fHotRangesScratch != nullptr);
            uint32_t gotPin = 0, gotLru = 0, gotWrite = 0;
            for (uint32_t i = 0; baseOk && i < targetPin; ++i) {
                uint8_t *chunk = static_cast<uint8_t *>(IOMallocZero(size_t(kCacheChunkPages) * kCachePageBytes));
                if (!chunk) break;
                fCacheChunks[gotPin++] = chunk;
            }
            const uint32_t pinChunks = (gotPin >= kStdPinNumChunks) ? floorPow2(gotPin) : 0u;
            for (uint32_t i = pinChunks; i < gotPin; ++i) {
                IOFree(fCacheChunks[i], size_t(kCacheChunkPages) * kCachePageBytes);
                fCacheChunks[i] = nullptr;
            }
            if (pinChunks > 0) {
                for (uint32_t i = 0; i < targetLru; ++i) {
                    uint8_t *chunk = static_cast<uint8_t *>(IOMallocZero(size_t(kCacheChunkPages) * kCachePageBytes));
                    if (!chunk) break;
                    fCacheChunks[pinChunks + gotLru++] = chunk;
                }
            }
            const uint32_t lruChunks = floorPow2(gotLru);
            for (uint32_t i = lruChunks; i < gotLru; ++i) {
                IOFree(fCacheChunks[pinChunks + i], size_t(kCacheChunkPages) * kCachePageBytes);
                fCacheChunks[pinChunks + i] = nullptr;
            }
            if (pinChunks > 0) {
                for (uint32_t i = 0; i < targetWrite; ++i) {
                    uint8_t *chunk = static_cast<uint8_t *>(IOMallocZero(size_t(kCacheChunkPages) * kCachePageBytes));
                    if (!chunk) break;
                    fCacheChunks[pinChunks + lruChunks + gotWrite++] = chunk;
                }
            }
            const uint32_t writeChunks = floorPow2(gotWrite);
            for (uint32_t i = writeChunks; i < gotWrite; ++i) {
                IOFree(fCacheChunks[pinChunks + lruChunks + i], size_t(kCacheChunkPages) * kCachePageBytes);
                fCacheChunks[pinChunks + lruChunks + i] = nullptr;
            }
            if (pinChunks > 0) {
                fCacheChunksTotal = pinChunks + lruChunks + writeChunks;
                fCache.attach(fCacheSlots, fHotSet, fPinIndex, pinChunks, lruChunks, writeChunks);
                fCacheReady = true;
                fCacheLruReady = (lruChunks > 0);
                fCacheWriteReady = (writeChunks > 0);
                note("wake-cache v7: pin=%u MiB (full-assoc) lru=%u MiB write=%u MiB maxMem=%llu MiB",
                     pinChunks, lruChunks, writeChunks, (unsigned long long)(max_mem >> 20));
            } else {
                note("wake-cache: PinPool alloc failed (%u/%u); disabled", gotPin, targetPin);
                if (fHotRangesScratch) { IOFree(fHotRangesScratch, size_t(kWakeHotMaxRanges) * sizeof(WakeHotRange)); fHotRangesScratch = nullptr; }
                if (fHotPagesScratch) { IOFree(fHotPagesScratch, size_t(kWakeHotMaxEntries) * sizeof(uint64_t)); fHotPagesScratch = nullptr; }
                if (fCacheChunks) { IOFree(fCacheChunks, size_t(kMaxCacheNumChunks) * sizeof(uint8_t *)); fCacheChunks = nullptr; }
                if (fWarmQueue) { IOFree(fWarmQueue, size_t(kWakeHotMaxRanges) * sizeof(WakeHotRange)); fWarmQueue = nullptr; }
                if (fPinIndex) { IOFree(fPinIndex, size_t(kPinIndexCap) * sizeof(int32_t)); fPinIndex = nullptr; }
                if (fHotSet) { IOFree(fHotSet, size_t(kWakeHotCap) * sizeof(uint64_t)); fHotSet = nullptr; }
                if (fCacheSlots) { IOFree(fCacheSlots, size_t(fCacheSlotsCap) * sizeof(CacheSlot)); fCacheSlots = nullptr; fCacheSlotsCap = 0u; }
            }
        } else {
            note("wake-cache: disabled (erhai-usb-wake-cache=0)");
        }
    }
    for (unsigned i = 0; i < kWrapCap; ++i) {
        fWraps[i].self = this;
        fWraps[i].next = fWrapFree;
        fWrapFree = &fWraps[i];
    }
    const char *why = "";
    if (!readIdentity(dev, fSyncBuf, *fSaved, &why)) {
        note("initial backend rejected: %s", why);
        return false;
    }
    dev->reportWriteProtection(&fWriteProtected);
    dev->retain();
    owner->retain();
    fBackend = dev;
    fBackendOwner = owner;

    if (!copyProp(this, dev, "device-type")) setProperty("device-type", "Generic");
    // Proxy sits under IOPlatformExpertDevice, severing IOBlockStorageDriver from
    // IOSCSIPeripheralDeviceType00 and IOUSBMassStorageUASDriver in gIOServicePlane.
    // Mirror every transfer/DMA/segment limit directly onto the proxy (skip IOStorageFeatures/Unmap for now).
    static const char *const kLimitKeys[] = {
        "IOMinimumSegmentAlignmentByteCount",
        "IOMaximumByteCountRead",
        "IOMaximumByteCountWrite",
        "IOMaximumBlockCountRead",
        "IOMaximumBlockCountWrite",
        "IOMaximumSegmentByteCountRead",
        "IOMaximumSegmentByteCountWrite",
        "IOMaximumSegmentCountRead",
        "IOMaximumSegmentCountWrite",
        "High Throughput Options",
        "Queue Depth",
    };
    fCopiedLimits = 0;
    for (unsigned i = 0; i < sizeof(kLimitKeys) / sizeof(kLimitKeys[0]); ++i) {
        if (copyAncestorProp(this, dev, kLimitKeys[i])) fCopiedLimits |= (1u << i);
    }
    note("copied limit mask %#x from USB storage ancestors", fCopiedLimits);
    if (!copyProp(this, dev, "Protocol Characteristics")) {
        OSDictionary *proto = OSDictionary::withCapacity(2);
        if (proto &&
            putStr(proto, "Physical Interconnect", "USB") &&
            putStr(proto, "Physical Interconnect Location", "External")) {
            setProperty("Protocol Characteristics", proto);
        }
        OSSafeReleaseNULL(proto);
    }
    if (!copyProp(this, dev, "Device Characteristics")) {
        OSDictionary *dc = OSDictionary::withCapacity(1);
        if (dc && putStr(dc, "Medium Type", "Solid State")) {
            setProperty("Device Characteristics", dc);
        }
        OSSafeReleaseNULL(dc);
    }

    note("bound root disk: %u B x %llu sectors, %u parts, %u APFS, serial '%s', xid %llu",
         fSaved->blockSize, (unsigned long long)fSaved->totalBlocks,
         fSaved->partCount, fSaved->apfsCount, fSaved->serial,
         (unsigned long long)fSaved->apfs[0].xid);
    return true;
}

bool ErhaiUsbDiskProxy::start(IOService *provider) {
    if (!IOBlockStorageDevice::start(provider)) return false;
    if (kernel_thread_start(&ErhaiUsbDiskProxy::workerMain, this, &fWorker) != KERN_SUCCESS) return false;
    thread_set_thread_name(fWorker, "erhai-usb-proxy");
    // Bottom-up kOff ordering: attach as a power child of fBackend's nearest power-managed
    // USB ancestor (e.g. IOSCSIPeripheralDevice / IOUSBMassStorageUASDriver) so our kOff ALWAYS
    // finishes BEFORE the USB storage stack or AppleUSBXHCI suspends, AND as Sm8750UsbHost's
    // power child so VBUS cut waits for sync/close. Wake (kOn) returns kAckNow immediately.
    const bool noUsbPm = parseFlagArg("erhai-usb-no-usb-pm");
    const bool joinRoot = parseFlagArg("erhai-usb-join-root");
    // Default single IOPower parent = IOSCSIPeripheralDeviceType00 to prevent dual-parent
    // kOff->kOn bounce while Sm8750UsbHost is still ON (R15_DUAL proved pPm=3 deadlock).
    const bool hostPm = parseFlagArg("erhai-usb-host-pm");
    PMinit();
    if (joinRoot) {
        IOService::getPlatform()->PMRegisterDevice(getProvider(), this);
        note("PM root parent: IOPlatformExpertDevice (Depth 1 joinRoot=1)");
    }
    IOService *hostParent = sm8750_usbhost_register_disk_proxy(
        this, &ErhaiUsbDiskProxy::readyForVbusCut, &ErhaiUsbDiskProxy::prepareForVbusCut, hostPm);
    sm8750_usbhost_set_proxy_diag_fn(&ErhaiUsbDiskProxy::fillDiag);
    IOService *usbPmParent = noUsbPm ? nullptr : findUsbPmParent(fBackend);
    if (usbPmParent || hostParent || joinRoot) {
        if (usbPmParent) {
            const IOReturn rc = usbPmParent->addPowerChild(this);
            note("PM leaf parent: %s (addPowerChild %#x)", usbPmParent->getMetaClass()->getClassName(), rc);
        } else {
            note("PM leaf parent: %s", noUsbPm ? "skipped (noUsbPm=1)" : "none under Sm8750UsbHostNub");
        }
        note("PM host parent: %s (hostPm=%u), joinRoot=%u, noUsbPm=%u, maxQd=%u, syncBarrier=%u",
             (hostPm && hostParent) ? "Sm8750UsbHost" : "none", hostPm ? 1 : 0,
             joinRoot ? 1 : 0, noUsbPm ? 1 : 0, fMaxQd, fSyncBarrier ? 1 : 0);
        if (registerPowerDriver(this, sm8750power::powerStates(), sm8750power::kStateCount) == kIOReturnSuccess)
            changePowerStateTo(sm8750power::kOn);
    } else {
        IOService::getPlatform()->PMRegisterDevice(getProvider(), this);
        if (registerPowerDriver(this, sm8750power::powerStates(), sm8750power::kStateCount) == kIOReturnSuccess)
            changePowerStateTo(sm8750power::kOn);
    }
    registerService();
    publishStats();
    uint64_t dl = 0;
    clock_interval_to_deadline(500, kMillisecondScale, &dl);
    if (fStatsCall) thread_call_enter_delayed(fStatsCall, dl);
    return true;
}

void ErhaiUsbDiskProxy::free() {
    if (fLock) {
        IOLockLock(fLock);
        fWorkerStop = true;
        IOLockWakeup(fLock, &fWorkerWait, true);
        IOLockUnlock(fLock);
    }
    if (fStatsCall) { thread_call_cancel_wait(fStatsCall); thread_call_free(fStatsCall); fStatsCall = nullptr; }
    if (fWakeCall) { thread_call_cancel_wait(fWakeCall); thread_call_free(fWakeCall); fWakeCall = nullptr; }
    if (fWorker) thread_deallocate(fWorker);
    OSSafeReleaseNULL(fBackend);
    OSSafeReleaseNULL(fBackendOwner);
    OSSafeReleaseNULL(fPendingBackend);
    OSSafeReleaseNULL(fPendingOwner);
    fSyncBuf.release();
    if (fSaved) IOFree(fSaved, sizeof(DiskIdentity));
    if (fCand) IOFree(fCand, sizeof(DiskIdentity));
    if (fQueue) IOFree(fQueue, kQueueCap * sizeof(QueuedIo));
    if (fWraps) IOFree(fWraps, kWrapCap * sizeof(WrapSlot));
    if (fWarmMd) { fWarmMd->complete(); fWarmMd->release(); fWarmMd = nullptr; }
    if (fCacheChunks) {
        for (uint32_t i = 0; i < fCacheChunksTotal; ++i) {
            if (fCacheChunks[i]) { IOFree(fCacheChunks[i], size_t(kCacheChunkPages) * kCachePageBytes); fCacheChunks[i] = nullptr; }
        }
        IOFree(fCacheChunks, size_t(kMaxCacheNumChunks) * sizeof(uint8_t *));
        fCacheChunks = nullptr;
    }
    fCacheChunksTotal = 0;
    if (fHotRangesScratch) { IOFree(fHotRangesScratch, size_t(kWakeHotMaxRanges) * sizeof(WakeHotRange)); fHotRangesScratch = nullptr; }
    if (fHotPagesScratch) { IOFree(fHotPagesScratch, size_t(kWakeHotMaxEntries) * sizeof(uint64_t)); fHotPagesScratch = nullptr; }
    if (fWarmQueue) { IOFree(fWarmQueue, size_t(kWakeHotMaxRanges) * sizeof(WakeHotRange)); fWarmQueue = nullptr; }
    if (fPinIndex) { IOFree(fPinIndex, size_t(kPinIndexCap) * sizeof(int32_t)); fPinIndex = nullptr; }
    if (fHotSet) { IOFree(fHotSet, size_t(kWakeHotCap) * sizeof(uint64_t)); fHotSet = nullptr; }
    if (fCacheSlots) { IOFree(fCacheSlots, size_t(fCacheSlotsCap) * sizeof(CacheSlot)); fCacheSlots = nullptr; fCacheSlotsCap = 0; }
    if (fCacheLock) IOSimpleLockFree(fCacheLock);
    if (fSlotLock) IOSimpleLockFree(fSlotLock);
    if (fLock) IOLockFree(fLock);
    if (fProbeLock) IOLockFree(fProbeLock);
    IOBlockStorageDevice::free();
}

IOReturn ErhaiUsbDiskProxy::setPowerState(unsigned long state, IOService *) {
    __atomic_fetch_add(&fStatPmCalls, 1ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&fStatLastPmState, uint32_t(state), __ATOMIC_RELAXED);
    const uint32_t prevLog = __atomic_load_n(&fStatPmLog, __ATOMIC_RELAXED);
    __atomic_store_n(&fStatPmLog, (prevLog << 4) | (uint32_t(state) & 0xfu), __ATOMIC_RELAXED);
    const bool asleep = state == sm8750power::kOff;
    IOLockLock(fLock);
    if (asleep == fPmAsleep) {
        IOLockUnlock(fLock);
        return sm8750power::kAckNow;
    }
    fPmAsleep = asleep;
    if (asleep) {
        sm8750_usbhost_set_proxy_step(1);  // proxy kOff enter
        fPmAckPending = true;
        fPmSleepReq = true;
        IOLockWakeup(fLock, &fWorkerWait, true);
        IOLockUnlock(fLock);
        return kPmWorstUs;
    }
    // Wake: acknowledge IOServicePM immediately instead of blocking 30 s on cold USB
    // SSD re-enumeration. ProxyStateMachine remains Suspended (queueing I/O safely in RAM
    // with zero bytes sent to disk) until Sm8750UsbHost restores VBUS and identity verifies.
    fPmSleepReq = false;
    fPmAckPending = false;
    IOLockUnlock(fLock);
    return sm8750power::kAckNow;
}

IOReturn ErhaiUsbDiskProxy::dispatchDirectLocked(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                                                 IOStorageAttributes *attributes,
                                                 const IOStorageCompletion &comp,
                                                 uint64_t preWriteToken) {
    IOBlockStorageDevice *dev = fBackend;
    if (!dev) return kIOReturnBusy;
    IOSimpleLockLock(fSlotLock);
    WrapSlot *w = fWrapFree;
    if (!w || fPm.inFlight >= fMaxQd || fPm.inFlight >= kWrapCap) {
        IOSimpleLockUnlock(fSlotLock);
        return kIOReturnBusy;
    }
    fWrapFree = w->next;
    const uint64_t seq = ++fOpSeq;
    w->used = true;
    w->opSeq = seq;
    w->orig = comp;
    const uint32_t inf = ++fPm.inFlight;
    OpRec &rec = fOpRing[(seq - 1) % kOpRingCap];
    rec.seq = seq;
    rec.block = block;
    rec.count = count;
    rec.bytes = buffer ? buffer->getLength() : 0;
    rec.dir = buffer ? uint32_t(buffer->getDirection()) : 0;
    rec.hasAttr = attributes ? 1u : 0u;
    rec.inFlight = inf;
    rec.rc = 0;
    rec.done = 0;
    rec.doneRc = 0;
    IOSimpleLockUnlock(fSlotLock);
    // Perform cache reservation and write-through byte copies outside fSlotLock so
    // completion interrupt handlers never spin waiting on memcpy.
    const bool cacheRead = fCacheReady && fCacheLock && fSaved &&
                           isCacheableRange(fSaved->blockSize, block, count) &&
                           buffer && buffer->getDirection() == kIODirectionIn &&
                           buffer->getLength() == count * 512ull;
    const bool cacheWrite = fCacheReady && fCacheLock && fSaved &&
                            isCacheableRange(fSaved->blockSize, block, count) &&
                            buffer && buffer->getDirection() == kIODirectionOut &&
                            buffer->getLength() == count * 512ull;
    if (fCacheReady && fCacheLock && fSaved && buffer) {
        if (!cacheRead && buffer->getDirection() == kIODirectionIn && count > kCacheMaxReadSectors) {
            IOSimpleLockLock(fCacheLock);
            ++fCache.over256kReads;
            IOSimpleLockUnlock(fCacheLock);
        } else if (!cacheWrite && (buffer->getDirection() & kIODirectionOut) != 0) {
            IOSimpleLockLock(fCacheLock);
            ++fCache.writeSkips;
            IOSimpleLockUnlock(fCacheLock);
        }
    }
    uint64_t readEpoch = 0;
    uint64_t writeToken = 0;
    uint32_t writePages = 0;
    int32_t writeSlots[kCacheMaxReadPages] = {};
    if (cacheRead) {
        IOSimpleLockLock(fCacheLock);
        readEpoch = fCache.writeEpoch;
        IOSimpleLockUnlock(fCacheLock);
        buffer->retain();
    } else if (cacheWrite) {
        writePages = uint32_t(count / kCacheSectorsPerPage);
        const uint64_t firstPage = block / kCacheSectorsPerPage;
        IOSimpleLockLock(fCacheLock);
        if (preWriteToken != 0 && fCache.writeEpoch == preWriteToken) {
            writeToken = preWriteToken;
        } else {
            fCache.invalidateRange(block, count, !cacheWrite);
            writeToken = fCache.writeEpoch;
        }
        for (uint32_t i = 0; i < writePages; ++i) {
            writeSlots[i] = fCache.beginWriteThrough(firstPage + i, writeToken);
        }
        IOSimpleLockUnlock(fCacheLock);
        for (uint32_t i = 0; i < writePages; ++i) {
            if (writeSlots[i] < 0) continue;
            uint8_t *dst = cacheSlotPtr(uint32_t(writeSlots[i]));
            const IOByteCount got = buffer->readBytes(size_t(i) * kCachePageBytes, dst, kCachePageBytes);
            if (got != kCachePageBytes) {
                IOSimpleLockLock(fCacheLock);
                (void)fCache.finishWriteThrough(writeSlots[i], firstPage + i, writeToken, false);
                IOSimpleLockUnlock(fCacheLock);
                writeSlots[i] = -1;
            }
        }
    }
    w->readBuf = cacheRead ? buffer : nullptr;
    w->readBlock = cacheRead ? block : 0;
    w->readCount = cacheRead ? count : 0;
    w->readEpoch = cacheRead ? readEpoch : 0;
    w->writeToken = cacheWrite ? writeToken : 0;
    w->writeBlock = cacheWrite ? block : 0;
    w->writePages = cacheWrite ? writePages : 0;
    if (cacheWrite) {
        for (uint32_t i = 0; i < writePages; ++i) w->writeSlots[i] = writeSlots[i];
    }
    updateMax(&fStatMaxInFlight, inf);
    updateMax(&fStatTickPeak, inf);
    updateMax64(&fStatMaxBytes, rec.bytes);
    updateMax64(&fStatMaxCount, count);
    dev->retain();
    IOLockUnlock(fLock);
    IOStorageCompletion wrapped = {w, wrapComplete, nullptr};
    IOReturn r = dev->doAsyncReadWrite(buffer, block, count, attributes, &wrapped);
    dev->release();
    IOLockLock(fLock);
    if (r != kIOReturnSuccess) {
        __atomic_fetch_add(&fStatSubmitErr, 1ULL, __ATOMIC_RELAXED);
        __atomic_store_n(&fStatLastSubmitErr, int32_t(r), __ATOMIC_RELAXED);
        uint32_t wakeBits = 0;
        IOSimpleLockLock(fSlotLock);
        if (w->opSeq > 0) {
            OpRec &rec = fOpRing[(w->opSeq - 1) % kOpRingCap];
            if (rec.seq == w->opSeq) { rec.rc = int32_t(r); rec.done = 2; }
        }
        IOMemoryDescriptor *dropBuf = w->readBuf;
        const uint64_t dropWrTok = w->writeToken;
        const uint64_t dropWrBlk = w->writeBlock;
        const uint32_t dropWrPages = w->writePages;
        int32_t dropWrSlots[kCacheMaxReadPages] = {};
        if (dropWrTok != 0) {
            for (uint32_t i = 0; i < dropWrPages && i < kCacheMaxReadPages; ++i) dropWrSlots[i] = w->writeSlots[i];
        }
        w->readBuf = nullptr;
        w->readBlock = 0;
        w->readCount = 0;
        w->readEpoch = 0;
        w->writeToken = 0;
        w->writeBlock = 0;
        w->writePages = 0;
        w->used = false;
        w->opSeq = 0;
        w->next = fWrapFree;
        fWrapFree = w;
        if (fPm.inFlight > 0) --fPm.inFlight;
        if (fPm.inFlight == 0) wakeBits |= 1u;
        if (fPm.queued > 0 && fWrapFree && !fSyncBusy && fPm.inFlight < fMaxQd) wakeBits |= 2u;
        IOSimpleLockUnlock(fSlotLock);
        if (dropWrTok != 0 && fCacheReady && fCacheLock) {
            const uint64_t firstPage = dropWrBlk / kCacheSectorsPerPage;
            IOSimpleLockLock(fCacheLock);
            for (uint32_t i = 0; i < dropWrPages && i < kCacheMaxReadPages; ++i) {
                if (dropWrSlots[i] >= 0) (void)fCache.finishWriteThrough(dropWrSlots[i], firstPage + i, dropWrTok, false);
            }
            IOSimpleLockUnlock(fCacheLock);
        }
        if (dropBuf) dropBuf->release();
        if (wakeBits & 1u) IOLockWakeup(fLock, &fDrainWait, true);
        if ((wakeBits & 2u) &&
            (fPm.state == ProxyStateMachine::State::Replaying ||
             fPm.state == ProxyStateMachine::State::Online) &&
            fBackend)
            IOLockWakeup(fLock, &fWorkerWait, true);
    }
    return r;
}

IOReturn ErhaiUsbDiskProxy::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                                             IOStorageAttributes *attributes, IOStorageCompletion *completion) {
    if (!buffer || !completion || !completion->action) return kIOReturnBadArgument;
    const bool isWrite = (buffer->getDirection() & kIODirectionOut) != 0;
    uint64_t preWriteToken = 0;
    bool writeInvalidated = false;
    IOLockLock(fLock);
    for (;;) {
        if (fPm.isBlocked()) {
            IOLockUnlock(fLock);
            return isWrite ? kIOReturnNotWritable : kIOReturnNoMedia;
        }
        if (isWrite && !writeInvalidated && fCacheReady && fCacheLock) {
            const bool largeOrUnaligned = !fSaved || !isCacheableRange(fSaved->blockSize, block, count) ||
                                          buffer->getLength() != count * 512ull;
            IOSimpleLockLock(fCacheLock);
            fCache.invalidateRange(block, count, largeOrUnaligned);
            preWriteToken = fCache.writeEpoch;
            IOSimpleLockUnlock(fCacheLock);
            writeInvalidated = true;
        }
        // Serve clean read-only wake cache hits immediately while disk is detached (inFlight==0).
        const bool wakeState = (fPm.state == ProxyStateMachine::State::Suspended ||
                                fPm.state == ProxyStateMachine::State::Verifying);
        if (fCacheReady && fCacheLock && wakeState && fBackend == nullptr && getInFlightLocked() == 0) {
            if (isWrite) {
                IOSimpleLockLock(fCacheLock);
                fCache.recordWakeOp('W', block, count);
                IOSimpleLockUnlock(fCacheLock);
            } else if (!fSaved || !isCacheableRange(fSaved->blockSize, block, count) ||
                       buffer->getDirection() != kIODirectionIn || buffer->getLength() != count * 512ull) {
                IOSimpleLockLock(fCacheLock);
                fCache.recordWakeOp('U', block, count);
                IOSimpleLockUnlock(fCacheLock);
            } else if (hasQueuedWriteOverlapLocked(block, count)) {
                IOSimpleLockLock(fCacheLock);
                fCache.markHotRange(block, count);
                fCache.recordWakeOp('M', block, count);
                IOSimpleLockUnlock(fCacheLock);
            } else {
                int32_t hitSlots[kCacheMaxReadPages];
                uint32_t hitPages = 0;
                IOSimpleLockLock(fCacheLock);
                const bool hit = fCache.lookupAll(block, count, hitSlots, hitPages);
                if (!hit) fCache.markHotRange(block, count);
                IOSimpleLockUnlock(fCacheLock);
                if (hit) {
                    bool copiedAll = true;
                    for (uint32_t i = 0; i < hitPages; ++i) {
                        const uint8_t *src = cacheSlotPtr(uint32_t(hitSlots[i]));
                        if (buffer->writeBytes(size_t(i) * kCachePageBytes, src, kCachePageBytes) != kCachePageBytes) {
                            copiedAll = false;
                            break;
                        }
                    }
                    uint32_t nLru = 0, nWrite = 0;
                    for (uint32_t i = 0; i < hitPages; ++i) {
                        if (!fCache.isPinSlot(hitSlots[i])) {
                            if (fCache.isWriteSlot(hitSlots[i])) ++nWrite;
                            else ++nLru;
                            promoteSlotToPin(hitSlots[i]);
                        }
                    }
                    IOSimpleLockLock(fCacheLock);
                    fCache.unpinSlots(hitSlots, hitPages);
                    if (copiedAll) {
                        fCache.recordWakeOp('H', block, count);
                        if (nLru == 0 && nWrite == 0) ++fCache.pinHits;
                        else if (nWrite > 0 && nLru == 0) ++fCache.writeHits;
                        else ++fCache.lruHits;
                    } else {
                        fCache.markHotRange(block, count);
                    }
                    IOSimpleLockUnlock(fCacheLock);
                    if (copiedAll) {
                        IOStorageCompletion done = *completion;
                        IOLockUnlock(fLock);
                        IOStorage::complete(&done, kIOReturnSuccess, count * 512ull);
                        return kIOReturnSuccess;
                    }
                }
                IOSimpleLockLock(fCacheLock);
                fCache.recordWakeOp('M', block, count);
                IOSimpleLockUnlock(fCacheLock);
            }
        }
        // Preserve FIFO: only bypass fQueue when no older requests are waiting.
        IOSimpleLockLock(fSlotLock);
        const bool canDirect = fPm.maySubmitDirect() && fBackend && fWrapFree && !fSyncBusy && fPm.inFlight < fMaxQd && fPm.queued == 0;
        if (canDirect) {
            IOSimpleLockUnlock(fSlotLock);
            const IOReturn r = dispatchDirectLocked(buffer, block, count, attributes, *completion, preWriteToken);
            IOLockUnlock(fLock);
            if (r == kIOReturnSuccess) __atomic_fetch_add(&fStatDirect, 1ULL, __ATOMIC_RELAXED);
            return r;
        }
        if (fPm.queued < kQueueCap) {
            buffer->retain();
            QueuedIo &q = fQueue[fQTail];
            q.buffer = buffer;
            q.block = block;
            q.count = count;
            if (attributes) { q.attr = *attributes; q.hasAttr = true; }
            else { q.attr = {}; q.hasAttr = false; }
            q.comp = *completion;
            fQTail = (fQTail + 1) % kQueueCap;
            const uint32_t qn = ++fPm.queued;
            const bool wakeWorker = (fPm.state == ProxyStateMachine::State::Online ||
                                     fPm.state == ProxyStateMachine::State::Replaying) &&
                                    fBackend && fWrapFree && !fSyncBusy && fPm.inFlight < fMaxQd;
            IOSimpleLockUnlock(fSlotLock);
            updateMax(&fStatMaxQueued, qn);
            __atomic_fetch_add(&fStatEnqueued, 1ULL, __ATOMIC_RELAXED);
            if (wakeWorker) IOLockWakeup(fLock, &fWorkerWait, true);
            IOLockUnlock(fLock);
            return kIOReturnSuccess;
        }
        IOSimpleLockUnlock(fSlotLock);
        __atomic_fetch_add(&fStatWrapFull, 1ULL, __ATOMIC_RELAXED);
        uint64_t deadline = 0;
        clock_interval_to_deadline(kQueueWaitMs, kMillisecondScale, &deadline);
        if (IOLockSleepDeadline(fLock, &fQueueSpaceWait, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) {
            IOLockUnlock(fLock);
            return kIOReturnNotReady;
        }
        writeInvalidated = false;
        preWriteToken = 0;
    }
}

IOReturn ErhaiUsbDiskProxy::doSynchronize(UInt64 block, UInt64 count, IOOptionBits options) {
    __atomic_fetch_add(&fStatSyncs, 1ULL, __ATOMIC_RELAXED);
    IOLockLock(fLock);
    uint64_t deadline = 0;
    clock_interval_to_deadline(kQueueWaitMs, kMillisecondScale, &deadline);
    bool tookBarrier = false;
    for (;;) {
        if (fPm.isBlocked()) { IOLockUnlock(fLock); return kIOReturnNotWritable; }
        if (fPm.state == ProxyStateMachine::State::Suspended && fPm.syncOk) {
            IOLockUnlock(fLock);
            return kIOReturnSuccess;
        }
        IOSimpleLockLock(fSlotLock);
        const bool canStart = fPm.maySubmitDirect() && fBackend && (!fSyncBarrier || !fSyncBusy);
        if (canStart) {
            if (fSyncBarrier) {
                fSyncBusy = true;
                tookBarrier = true;
                const uint32_t preInf = fPm.inFlight;
                IOSimpleLockUnlock(fSlotLock);
                __atomic_store_n(&fStatLastSyncInf, preInf, __ATOMIC_RELAXED);
                if (preInf > 0) __atomic_fetch_add(&fStatSyncWaits, 1ULL, __ATOMIC_RELAXED);
                break;
            }
            const uint32_t inf = ++fPm.inFlight;
            IOSimpleLockUnlock(fSlotLock);
            __atomic_store_n(&fStatLastSyncInf, inf - 1, __ATOMIC_RELAXED);
            updateMax(&fStatMaxInFlight, inf);
            break;
        }
        IOSimpleLockUnlock(fSlotLock);
        if (IOLockSleepDeadline(fLock, &fOnlineWait, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) {
            __atomic_fetch_add(&fStatSyncTimeouts, 1ULL, __ATOMIC_RELAXED);
            IOLockUnlock(fLock);
            return kIOReturnTimeout;
        }
    }
    if (tookBarrier) {
        uint64_t drainDeadline = 0;
        clock_interval_to_deadline(kDrainTimeoutMs, kMillisecondScale, &drainDeadline);
        while (fBackend && getInFlightLocked() > 0) {
            if (IOLockSleepDeadline(fLock, &fDrainWait, drainDeadline, THREAD_UNINT) == THREAD_TIMED_OUT)
                break;
        }
        IOSimpleLockLock(fSlotLock);
        if (!fBackend || fPm.inFlight > 0 || !fPm.maySubmitDirect()) {
            fSyncBusy = false;
            IOSimpleLockUnlock(fSlotLock);
            __atomic_fetch_add(&fStatSyncTimeouts, 1ULL, __ATOMIC_RELAXED);
            IOLockWakeup(fLock, &fOnlineWait, true);
            IOLockWakeup(fLock, &fWorkerWait, true);
            IOLockUnlock(fLock);
            return kIOReturnTimeout;
        }
        const uint32_t inf = ++fPm.inFlight;
        IOSimpleLockUnlock(fSlotLock);
        updateMax(&fStatMaxInFlight, inf);
    }
    IOBlockStorageDevice *dev = fBackend;
    dev->retain();
    IOLockUnlock(fLock);
    IOReturn r = dev->doSynchronize(block, count, options);
    __atomic_store_n(&fStatLastSyncRc, int32_t(r), __ATOMIC_RELAXED);
    dev->release();
    IOLockLock(fLock);
    IOSimpleLockLock(fSlotLock);
    if (fPm.inFlight > 0) --fPm.inFlight;
    const bool zero = fPm.inFlight == 0;
    const bool wakeWorker = tookBarrier && fPm.queued > 0 && fBackend && fWrapFree;
    if (tookBarrier) fSyncBusy = false;
    IOSimpleLockUnlock(fSlotLock);
    if (zero) IOLockWakeup(fLock, &fDrainWait, true);
    if (tookBarrier) IOLockWakeup(fLock, &fOnlineWait, true);
    if (wakeWorker) IOLockWakeup(fLock, &fWorkerWait, true);
    IOLockUnlock(fLock);
    return r;
}

IOReturn ErhaiUsbDiskProxy::doUnmap(IOBlockStorageDeviceExtent *extents, UInt32 count,
                                    IOStorageUnmapOptions options) {
    __atomic_fetch_add(&fStatUnmaps, 1ULL, __ATOMIC_RELAXED);
    IOLockLock(fLock);
    if (fCacheReady && fCacheLock && extents) {
        IOSimpleLockLock(fCacheLock);
        for (UInt32 i = 0; i < count; ++i) {
            fCache.invalidateRange(extents[i].blockStart, extents[i].blockCount);
        }
        IOSimpleLockUnlock(fCacheLock);
    }
    IOSimpleLockLock(fSlotLock);
    const bool canDirect = fPm.maySubmitDirect() && fBackend;
    if (!canDirect) {
        IOSimpleLockUnlock(fSlotLock);
        IOLockUnlock(fLock);
        return kIOReturnBusy;
    }
    const uint32_t inf = ++fPm.inFlight;
    IOSimpleLockUnlock(fSlotLock);
    updateMax(&fStatMaxInFlight, inf);
    IOBlockStorageDevice *dev = fBackend;
    dev->retain();
    IOLockUnlock(fLock);
    IOReturn r = dev->doUnmap(extents, count, options);
    dev->release();
    IOLockLock(fLock);
    if (fCacheReady && fCacheLock && extents) {
        IOSimpleLockLock(fCacheLock);
        for (UInt32 i = 0; i < count; ++i) {
            fCache.invalidateRange(extents[i].blockStart, extents[i].blockCount);
        }
        IOSimpleLockUnlock(fCacheLock);
    }
    IOSimpleLockLock(fSlotLock);
    if (fPm.inFlight > 0) --fPm.inFlight;
    const bool zero = fPm.inFlight == 0;
    IOSimpleLockUnlock(fSlotLock);
    if (zero) IOLockWakeup(fLock, &fDrainWait, true);
    IOLockUnlock(fLock);
    return r;
}

void ErhaiUsbDiskProxy::submitCandidate(IOBlockStorageDevice *dev, IOService *owner) {
    dev->retain();
    owner->retain();
    IOLockLock(fLock);
    if (fPendingBackend) fPendingBackend->release();
    if (fPendingOwner) fPendingOwner->release();
    fPendingBackend = dev;
    fPendingOwner = owner;
    IOLockWakeup(fLock, &fWorkerWait, true);
    IOLockUnlock(fLock);
}

void ErhaiUsbDiskProxy::onBackendTerminated(IOService *owner) {
    IOLockLock(fLock);
    if (fBackendOwner != owner) {
        IOLockUnlock(fLock);
        return;
    }
    const bool expected = fPm.onUnexpectedDisconnect();
    uint64_t deadline = 0;
    clock_interval_to_deadline(kDrainTimeoutMs, kMillisecondScale, &deadline);
    while (getInFlightLocked() > 0 &&
           IOLockSleepDeadline(fLock, &fDrainWait, deadline, THREAD_UNINT) != THREAD_TIMED_OUT) {
    }
    IOBlockStorageDevice *oldDev = fBackend;
    IOService *oldOwner = fBackendOwner;
    fBackend = nullptr;
    fBackendOwner = nullptr;
    IOLockUnlock(fLock);
    if (oldDev) {
        oldDev->close(oldOwner);
        oldDev->release();
    }
    if (oldOwner) oldOwner->release();
    if (!expected) note("unexpected backend disconnect; I/O held until matching disk returns");
}

void ErhaiUsbDiskProxy::runSleepOff() {
    sm8750_usbhost_set_proxy_step(2);  // proxy runSleepOff
    __atomic_store_n(&fSleepSub, 1u, __ATOMIC_RELAXED);
    // Bound pre-freeze Online drain by time (2 s) and initial queue snapshot so post-wake
    // background write bursts can never starve sleep entry or spin forever at step 42.
    uint64_t qDeadline = 0;
    clock_interval_to_deadline(2000, kMillisecondScale, &qDeadline);
    IOLockLock(fLock);
    IOSimpleLockLock(fSlotLock);
    uint32_t budget = (fPm.state == ProxyStateMachine::State::Online) ? fPm.queued : 0u;
    IOSimpleLockUnlock(fSlotLock);
    IOLockUnlock(fLock);
    while (budget > 0 && mach_absolute_time() < qDeadline) {
        __atomic_store_n(&fSleepSub, 1u, __ATOMIC_RELAXED);
        IOLockLock(fLock);
        IOSimpleLockLock(fSlotLock);
        const bool needDrain = fPm.state == ProxyStateMachine::State::Online && fPm.queued > 0 && fBackend;
        const bool canSend = (fWrapFree != nullptr && !fSyncBusy && fPm.inFlight < fMaxQd);
        const uint32_t step = needDrain ? (fPm.queued < budget ? fPm.queued : budget) : 0u;
        IOSimpleLockUnlock(fSlotLock);
        IOLockUnlock(fLock);
        if (!needDrain) break;
        if (canSend) {
            __atomic_store_n(&fSleepSub, 2u, __ATOMIC_RELAXED);
            const uint32_t sent = runReplay(step);
            if (sent == 0) {
                uint64_t nap = 0;
                clock_interval_to_deadline(10, kMillisecondScale, &nap);
                if (nap > qDeadline) nap = qDeadline;
                IOLockLock(fLock);
                (void)IOLockSleepDeadline(fLock, &fDrainWait, nap, THREAD_UNINT);
                IOLockUnlock(fLock);
            } else {
                budget = (sent < budget) ? (budget - sent) : 0u;
            }
        } else {
            __atomic_store_n(&fSleepSub, 3u, __ATOMIC_RELAXED);
            uint64_t nap = 0;
            clock_interval_to_deadline(10, kMillisecondScale, &nap);
            if (nap > qDeadline) nap = qDeadline;
            IOLockLock(fLock);
            (void)IOLockSleepDeadline(fLock, &fDrainWait, nap, THREAD_UNINT);
            IOLockUnlock(fLock);
        }
    }
    __atomic_store_n(&fSleepSub, 4u, __ATOMIC_RELAXED);
    IOLockLock(fLock);
    if (!fPm.beginFreeze()) {
        __atomic_store_n(&fSleepSub, 5u, __ATOMIC_RELAXED);
        const bool keepStep = (fPm.state == ProxyStateMachine::State::Suspended && fPm.syncOk);
        const bool ack = fPmAckPending;
        fPmAckPending = false;
        IOLockUnlock(fLock);
        if (ack) {
            sm8750_usbhost_set_proxy_step(9);
            acknowledgeSetPowerState();
        }
        if (!keepStep) sm8750_usbhost_set_proxy_step(0);
        return;
    }
    sm8750_usbhost_set_proxy_step(3);  // proxy drain wait
    uint64_t deadline = 0;
    clock_interval_to_deadline(kDrainTimeoutMs, kMillisecondScale, &deadline);
    while (getInFlightLocked() > 0 &&
           IOLockSleepDeadline(fLock, &fDrainWait, deadline, THREAD_UNINT) != THREAD_TIMED_OUT) {
    }
    IOSimpleLockLock(fSlotLock);
    const uint32_t curInf = fPm.inFlight;
    const bool syncStarted = (curInf == 0 && fBackend && fPm.startSync());
    IOSimpleLockUnlock(fSlotLock);
    if (!syncStarted) {
        sm8750_usbhost_set_proxy_step(4);  // proxy drain abort
        fPm.abortFreeze();
        const bool ack = fPmAckPending;
        fPmAckPending = false;
        IOLockUnlock(fLock);
        note("sleep freeze aborted (inFlight=%u backend=%d); cancelling sleep", curInf, fBackend != nullptr);
        sm8750power::cancelSystemSleep("ErhaiUsbDiskProxy", "in-flight I/O did not drain");
        runReplay();
        if (ack) {
            sm8750_usbhost_set_proxy_step(9);
            acknowledgeSetPowerState();
        }
        sm8750_usbhost_set_proxy_step(0);
        return;
    }
    IOBlockStorageDevice *dev = fBackend;
    dev->retain();
    IOLockUnlock(fLock);

    sm8750_usbhost_set_proxy_step(5);  // proxy doSync call
    const bool skipSync = parseFlagArg("erhai-usb-skip-sync");
    IOReturn syncRc = kIOReturnSuccess;
    if (skipSync) {
        __atomic_store_n(&fStatSleepSyncRc, 0, __ATOMIC_RELAXED);
        note("pre-sleep: skipSync=1, skipping doSynchronize");
    } else {
        __atomic_store_n(&fStatSleepSyncRc, 0x7fffffff, __ATOMIC_RELAXED);
        note("pre-sleep: drained; calling doSynchronize(0, 0, 0)");
        syncRc = dev->doSynchronize(0, 0, 0);
        __atomic_store_n(&fStatSleepSyncRc, int32_t(syncRc), __ATOMIC_RELAXED);
    }
    bool ok = syncRc == kIOReturnSuccess;
    const char *why = "";
    if (ok) {
        sm8750_usbhost_set_proxy_step(6);  // proxy readId call
        note("pre-sleep: doSynchronize ok; reading identity");
        ok = readIdentity(dev, fSyncBuf, *fCand, &why);
        if (ok) {
            *fSaved = *fCand;
            refillMissingHotPages(dev);
        } else {
            note("pre-sleep identity snapshot failed: %s", why);
        }
    } else {
        note("pre-sleep SYNCHRONIZE CACHE failed (%#x); VBUS cut refused", syncRc);
    }
    dev->release();

    sm8750_usbhost_set_proxy_step(7);  // proxy finishSync
    IOLockLock(fLock);
    const bool suspended = fPm.finishSync(ok);
    IOBlockStorageDevice *closeDev = nullptr;
    IOService *closeOwner = nullptr;
    if (suspended) {
        closeDev = fBackend;
        closeOwner = fBackendOwner;
        fBackend = nullptr;
        fBackendOwner = nullptr;
        if (fCacheReady && fCacheLock) {
            IOSimpleLockLock(fCacheLock);
            fCache.beginWakeWindow();
            IOSimpleLockUnlock(fCacheLock);
        }
        note("synced & frozen for VBUS cut (xid %llu, queued %u)",
             (unsigned long long)fSaved->apfs[0].xid, fPm.queued);
    }
    const bool ack = fPmAckPending;
    fPmAckPending = false;
    IOLockUnlock(fLock);

    const bool skipClose = parseFlagArg("erhai-usb-skip-close");
    if (suspended) {
        if (closeDev) {
            if (!skipClose) {
                sm8750_usbhost_set_proxy_step(8);  // proxy close call
                closeDev->close(closeOwner);
            } else {
                note("pre-sleep: skipClose=1, leaving backend open across sleep");
            }
            closeDev->release();
        }
        if (closeOwner) closeOwner->release();
    } else {
        sm8750power::cancelSystemSleep("ErhaiUsbDiskProxy", "pre-sleep sync or identity snapshot failed");
        runReplay();
    }
    if (ack) {
        sm8750_usbhost_set_proxy_step(9);  // proxy ack call
        acknowledgeSetPowerState();
    }
    // Keep SDAM2 at 49 (proxy ack call) until Sm8750UsbHost advances to 50..62 or wake resets to 10.
}

void ErhaiUsbDiskProxy::runCandidateVerify() {
    sm8750_usbhost_set_wake_step(28);
    IOLockLock(fLock);
    IOBlockStorageDevice *candDev = fPendingBackend;
    IOService *candOwner = fPendingOwner;
    fPendingBackend = nullptr;
    fPendingOwner = nullptr;
    if (!candDev || !fPm.beginVerify()) {
        IOLockUnlock(fLock);
        if (candDev) { candDev->close(candOwner); candDev->release(); }
        if (candOwner) candOwner->release();
        return;
    }
    IOLockUnlock(fLock);

    const uint64_t verifyT0 = nowMs();
    uint64_t probeMs = 0;
    const char *why = "";
    const bool readOk = readIdentity(candDev, fSyncBuf, *fCand, &why, &probeMs);
    if (readOk) sm8750_usbhost_set_wake_step(29);
    const bool matched = readOk && matchesIdentity(*fSaved, *fCand, &why);
    if (matched) sm8750_usbhost_set_wake_step(30);
    else sm8750_usbhost_set_wake_step(31);
    const uint64_t verifyMs = nowMs() - verifyT0;

    IOLockLock(fLock);
    fPm.finishVerify(matched);
    if (matched) {
        fRejectWhy[0] = '\0';
        fBackend = candDev;
        fBackendOwner = candOwner;
        IOLockWakeup(fLock, &fOnlineWait, true);
        IOLockUnlock(fLock);
        sm8750_usbhost_set_wake_step(32);
        const uint64_t replayT0 = nowMs();
        const uint32_t sent = runReplay();
        note("wake disk identity VERIFIED (rebind #%u, xid %llu, probe %llu ms, verify %llu ms, replay %u in %llu ms)",
             fPm.rebinds, (unsigned long long)fSaved->apfs[0].xid,
             (unsigned long long)probeMs, (unsigned long long)verifyMs,
             sent, (unsigned long long)(nowMs() - replayT0));
        if (fCacheReady && fCacheLock) {
            WakeOpRec missSnap[kWakeMissLogCap] = {};
            IOSimpleLockLock(fCacheLock);
            const uint32_t wHits = fCache.wakeHits, wMiss = fCache.wakeMisses;
            const uint32_t wWr = fCache.wakeWritesCur, wUnc = fCache.wakeUncachedCur;
            const uint32_t mN = fCache.missLogCount, pVal = fCache.pinValid, lVal = fCache.lruValid;
            const uint32_t wrVal = fCache.writeValid;
            const uint32_t hCnt = fCache.hotCount;
            const uint64_t cFills = fCache.fills, cBulk = fCache.bulkSkips, cProm = fCache.promoted;
            const uint64_t cBulkR = fCache.bulkSkipReads, cOver256k = fCache.over256kReads, cWrSkip = fCache.writeSkips;
            const uint64_t cWrHits = fCache.writeHits, cWrFills = fCache.writeFills;
            const uint64_t pEv = fCache.pinEvicts, pWrInv = fCache.pinWriteInvals, pLgInv = fCache.pinLargeWrInvals;
            for (uint32_t i = 0; i < mN; ++i) missSnap[i] = fCache.missLog[i];
            IOSimpleLockUnlock(fCacheLock);
            note("wake-cache v7: h=%u m=%u w=%u u=%u pin=%u/%u ev=%llu wrInv=%llu lgInv=%llu lru=%u wp=%u wf=%llu wh=%llu hot=%u prom=%llu fills=%llu bulk=%llu bulkR=%llu o256k=%llu wrSkip=%llu",
                 wHits, wMiss, wWr, wUnc, pVal, fCache.pinSlots,
                 (unsigned long long)pEv, (unsigned long long)pWrInv, (unsigned long long)pLgInv,
                 lVal, wrVal,
                 (unsigned long long)cWrFills, (unsigned long long)cWrHits,
                 hCnt, (unsigned long long)cProm, (unsigned long long)cFills,
                 (unsigned long long)cBulk, (unsigned long long)cBulkR,
                 (unsigned long long)cOver256k, (unsigned long long)cWrSkip);
            char missStr[180];
            size_t pos = 0;
            missStr[0] = '\0';
            uint32_t chunkIdx = 0;
            for (uint32_t i = 0; i < mN; ++i) {
                if (pos + 28 >= sizeof(missStr)) {
                    note("wake-miss[%u]: [%s]", chunkIdx++, missStr);
                    pos = 0;
                    missStr[0] = '\0';
                }
                const int n = snprintf(missStr + pos, sizeof(missStr) - pos, "%s%c:%llu+%u",
                                       pos ? " " : "", missSnap[i].kind,
                                       (unsigned long long)missSnap[i].block, missSnap[i].count);
                if (n > 0) pos += size_t(n) < sizeof(missStr) - pos ? size_t(n) : sizeof(missStr) - pos - 1;
            }
            if (pos > 0) note("wake-miss[%u]: [%s]", chunkIdx, missStr);
            publishWakeHotRanges();
        }
        sm8750_usbhost_set_wake_step(33);
        if (!parseFlagArg("erhai-usb-no-usb-pm")) {
            if (IOService *usbPmParent = findUsbPmParent(candDev)) {
                (void)usbPmParent->addPowerChild(this);
            }
        }
        sm8750_usbhost_set_wake_step(34);
        sm8750_usbhost_wake_done();
        sm8750_usbhost_reset_live_step();
        return;
    }
    copyStr(fRejectWhy, sizeof(fRejectWhy), why && why[0] ? why : "unknown");
    const bool ack = fPmAckPending;
    fPmAckPending = false;
    IOLockWakeup(fLock, &fOnlineWait, true);
    IOLockWakeup(fLock, &fQueueSpaceWait, true);
    IOLockUnlock(fLock);
    note("REFUSED rebind (%s); ZERO bytes written", why);
    candDev->close(candOwner);
    candDev->release();
    candOwner->release();
    if (ack) acknowledgeSetPowerState();
}

uint32_t ErhaiUsbDiskProxy::runReplay(uint32_t maxItems) {
    uint32_t sent = 0;
    bool wakeSpace = false;
    IOLockLock(fLock);
    for (;;) {
        IOSimpleLockLock(fSlotLock);
        const bool capped = (maxItems != 0 && sent >= maxItems);
        const bool more = !capped && (fPm.state == ProxyStateMachine::State::Replaying ||
                                      fPm.state == ProxyStateMachine::State::Online) &&
                          fPm.queued > 0 && fBackend && fWrapFree && !fSyncBusy && fPm.inFlight < fMaxQd;
        if (!more) {
            if (fPm.state == ProxyStateMachine::State::Replaying && fPm.queued == 0) fPm.finishReplay();
            IOSimpleLockUnlock(fSlotLock);
            break;
        }
        if (fPm.queued >= kQueueCap) wakeSpace = true;
        QueuedIo q = fQueue[fQHead];
        fQHead = (fQHead + 1) % kQueueCap;
        --fPm.queued;
        IOSimpleLockUnlock(fSlotLock);
        ++sent;
        const IOReturn r = dispatchDirectLocked(q.buffer, q.block, q.count, q.hasAttr ? &q.attr : nullptr, q.comp);
        if (r != kIOReturnSuccess) {
            __atomic_fetch_add(&fStatReplayErr, 1ULL, __ATOMIC_RELAXED);
            IOLockUnlock(fLock);
            if (q.comp.action) IOStorage::complete(&q.comp, r, 0);
            q.buffer->release();
            IOLockLock(fLock);
        } else {
            __atomic_fetch_add(&fStatReplayed, 1ULL, __ATOMIC_RELAXED);
            q.buffer->release();
        }
    }
    const bool online = fPm.state == ProxyStateMachine::State::Online;
    const bool ack = online && fPmAckPending;
    if (ack) fPmAckPending = false;
    if (wakeSpace) IOLockWakeup(fLock, &fQueueSpaceWait, true);
    if (online) IOLockWakeup(fLock, &fOnlineWait, true);
    IOLockUnlock(fLock);
    if (ack) acknowledgeSetPowerState();
    return sent;
}

IOReturn ErhaiUsbDiskProxy::setProperties(OSObject *properties) {
    OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
    OSData *warm = dict ? OSDynamicCast(OSData, dict->getObject("WakePinWarm")) : nullptr;
    if (!warm) return IOService::setProperties(properties);
    if (!kauth_cred_issuser(kauth_cred_get())) return kIOReturnNotPrivileged;
    if (!fCacheReady || !fCacheLock || !fWarmQueue || !fSaved) return kIOReturnNotReady;
    const unsigned len = warm->getLength();
    if (len == 0 || (len % sizeof(WakeHotRange)) != 0 || len > kWakeHotMaxRanges * sizeof(WakeHotRange)) {
        return kIOReturnBadArgument;
    }
    const auto *in = static_cast<const WakeHotRange *>(warm->getBytesNoCopy());
    const unsigned n = len / sizeof(WakeHotRange);
    uint32_t accepted = 0;
    IOLockLock(fLock);
    for (unsigned i = 0; i < n; ++i) {
        if (!isValidWarmRange(fSaved->blockSize, fSaved->totalBlocks, in[i].block, in[i].count)) continue;
        uint64_t blk = in[i].block;
        uint64_t rem = in[i].count;
        while (rem > 0) {
            const uint32_t chunk = rem > kCacheMaxReadSectors ? kCacheMaxReadSectors : uint32_t(rem);
            IOSimpleLockLock(fCacheLock);
            fCache.markHotRange(blk, chunk);
            IOSimpleLockUnlock(fCacheLock);
            if (fWarmCount < kWakeHotMaxRanges) {
                fWarmQueue[fWarmTail] = WakeHotRange{blk, chunk, 0};
                fWarmTail = (fWarmTail + 1u) % kWakeHotMaxRanges;
                ++fWarmCount;
                IOSimpleLockLock(fCacheLock);
                ++fCache.warmQueued;
                IOSimpleLockUnlock(fCacheLock);
                ++accepted;
            }
            blk += chunk;
            rem -= chunk;
        }
    }
    // Queue +/-128 KiB neighbor read-ahead into SmallLruPool (pad=1; never pollutes PinPool or WakeHotSet).
    // Spread evenly across all input ranges (not only 0..511), avoid overlapping adjacent hot slices,
    // and enforce the 1024-entry cap on both low and high neighbors.
    uint32_t neighborAdded = 0;
    IOSimpleLockLock(fCacheLock);
    const bool lruOn = fCache.lruEnabled;
    IOSimpleLockUnlock(fCacheLock);
    if (lruOn && n > 0) {
        const unsigned stride = (n > 512u) ? ((n + 511u) / 512u) : 1u;
        for (unsigned pass = 0; pass < stride && fWarmCount < kWakeHotMaxRanges && neighborAdded < 1024u; ++pass) {
            for (unsigned i = pass; i < n && fWarmCount < kWakeHotMaxRanges && neighborAdded < 1024u; i += stride) {
                if (!isValidWarmRange(fSaved->blockSize, fSaved->totalBlocks, in[i].block, in[i].count)) continue;
                uint64_t loStart = in[i].block > kWakeNeighborSectors ? in[i].block - kWakeNeighborSectors : 0ull;
                if (i > 0 && in[i - 1].block < in[i].block) {
                    const uint64_t prevEnd = in[i - 1].block + in[i - 1].count;
                    if (prevEnd > in[i - 1].block && prevEnd > loStart) loStart = prevEnd;
                }
                if (neighborAdded < 1024u && fWarmCount < kWakeHotMaxRanges && in[i].block > loStart) {
                    const uint64_t loLen = (in[i].block - loStart) & ~uint64_t(kCacheSectorsPerPage - 1u);
                    const uint64_t loAlignedStart = in[i].block - loLen;
                    if (loLen > 0 && isValidWarmRange(fSaved->blockSize, fSaved->totalBlocks, loAlignedStart, loLen)) {
                        fWarmQueue[fWarmTail] = WakeHotRange{loAlignedStart, uint32_t(loLen), 1u};
                        fWarmTail = (fWarmTail + 1u) % kWakeHotMaxRanges;
                        ++fWarmCount;
                        ++neighborAdded;
                    }
                }
                const uint64_t hiStart = in[i].block + in[i].count;
                if (neighborAdded < 1024u && fWarmCount < kWakeHotMaxRanges &&
                    hiStart > in[i].block && fSaved->totalBlocks > hiStart) {
                    uint64_t hiAvail = fSaved->totalBlocks - hiStart;
                    if (i + 1u < n && in[i + 1u].block >= hiStart) {
                        const uint64_t gap = in[i + 1u].block - hiStart;
                        if (gap < hiAvail) hiAvail = gap;
                    }
                    const uint64_t hiLen = (hiAvail < kWakeNeighborSectors ? hiAvail : kWakeNeighborSectors) & ~uint64_t(kCacheSectorsPerPage - 1u);
                    if (hiLen > 0 && isValidWarmRange(fSaved->blockSize, fSaved->totalBlocks, hiStart, hiLen)) {
                        fWarmQueue[fWarmTail] = WakeHotRange{hiStart, uint32_t(hiLen), 1u};
                        fWarmTail = (fWarmTail + 1u) % kWakeHotMaxRanges;
                        ++fWarmCount;
                        ++neighborAdded;
                    }
                }
            }
        }
    }
    if (accepted > 0 || neighborAdded > 0) IOLockWakeup(fLock, &fWorkerWait, true);
    IOLockUnlock(fLock);
    note("wake-warm: queued %u slice(s) + %u neighbor(s) from %u range(s)", accepted, neighborAdded, n);
    return kIOReturnSuccess;
}

void ErhaiUsbDiskProxy::workerMain(void *arg, wait_result_t) {
    auto *self = static_cast<ErhaiUsbDiskProxy *>(arg);
    for (;;) {
        IOLockLock(self->fLock);
        for (;;) {
            if (self->fWorkerStop || self->fPmSleepReq || self->fPendingBackend) break;
            if (self->fWarmMd && !__atomic_load_n(&self->fWarmBusy, __ATOMIC_ACQUIRE)) break;
            IOSimpleLockLock(self->fSlotLock);
            const bool canReplay = (self->fPm.state == ProxyStateMachine::State::Replaying ||
                                    self->fPm.state == ProxyStateMachine::State::Online) &&
                                   self->fPm.queued > 0 && self->fBackend && self->fWrapFree &&
                                   !self->fSyncBusy && self->fPm.inFlight < self->fMaxQd;
            const bool canWarm = self->fCacheReady && self->fWarmQueue && self->fWarmCount > 0 &&
                                 !__atomic_load_n(&self->fWarmBusy, __ATOMIC_ACQUIRE) && !self->fWarmMd &&
                                 self->fPm.state == ProxyStateMachine::State::Online &&
                                 self->fPm.queued == 0 && self->fBackend && self->fWrapFree &&
                                 !self->fSyncBusy && self->fPm.inFlight < 2u;
            IOSimpleLockUnlock(self->fSlotLock);
            if (canReplay || canWarm) break;
            IOLockSleep(self->fLock, &self->fWorkerWait, THREAD_UNINT);
        }
        if (self->fWorkerStop) {
            IOLockUnlock(self->fLock);
            return;
        }
        IOBufferMemoryDescriptor *doneMd = nullptr;
        if (self->fWarmMd && !__atomic_load_n(&self->fWarmBusy, __ATOMIC_ACQUIRE)) {
            doneMd = self->fWarmMd;
            self->fWarmMd = nullptr;
        }
        const bool doSleep = self->fPmSleepReq;
        self->fPmSleepReq = false;
        const bool hasCand = self->fPendingBackend != nullptr;
        WakeHotRange warmItem = {};
        bool popWarm = false;
        if (!doSleep && !hasCand && self->fCacheReady && self->fWarmQueue && self->fWarmCount > 0 &&
            !__atomic_load_n(&self->fWarmBusy, __ATOMIC_ACQUIRE) && !self->fWarmMd &&
            self->fPm.state == ProxyStateMachine::State::Online &&
            self->fPm.queued == 0 && self->fBackend && self->fWrapFree && !self->fSyncBusy) {
            warmItem = self->fWarmQueue[self->fWarmHead];
            self->fWarmHead = (self->fWarmHead + 1u) % kWakeHotMaxRanges;
            --self->fWarmCount;
            popWarm = true;
        }
        IOLockUnlock(self->fLock);

        if (doneMd) {
            doneMd->complete();
            doneMd->release();
        }
        if (doSleep) {
            self->runSleepOff();
        } else if (hasCand) {
            self->runCandidateVerify();
        } else if (popWarm) {
            bool already = false;
            int32_t chkSlots[kCacheMaxReadPages] = {};
            uint32_t chkPages = 0;
            IOSimpleLockLock(self->fCacheLock);
            if (warmItem.pad == 1u) {
                already = self->fCache.lookupAll(warmItem.block, warmItem.count, chkSlots, chkPages);
                if (already) self->fCache.unpinSlots(chkSlots, chkPages);
            } else {
                already = self->fCache.lookupAllPinOnly(warmItem.block, warmItem.count);
                if (already) ++self->fCache.warmDone;
            }
            IOSimpleLockUnlock(self->fCacheLock);
            if (!already) {
                const size_t bytes = size_t(warmItem.count) * 512u;
                IOBufferMemoryDescriptor *md =
                    IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionIn, bytes, 4096);
                if (md && md->prepare(kIODirectionIn) == kIOReturnSuccess) {
                    IOLockLock(self->fLock);
                    IOSimpleLockLock(self->fSlotLock);
                    const bool okNow = self->fPm.maySubmitDirect() && self->fBackend && self->fWrapFree &&
                                       !self->fSyncBusy && self->fPm.inFlight < self->fMaxQd &&
                                       self->fPm.queued == 0 && !self->fWarmMd;
                    IOSimpleLockUnlock(self->fSlotLock);
                    if (okNow) {
                        __atomic_store_n(&self->fWarmBusy, true, __ATOMIC_RELEASE);
                        self->fWarmMd = md;
                        IOStorageCompletion comp = {self, warmDone, nullptr};
                        const IOReturn r = self->dispatchDirectLocked(md, warmItem.block, warmItem.count, nullptr, comp);
                        if (r != kIOReturnSuccess) {
                            self->fWarmMd = nullptr;
                            __atomic_store_n(&self->fWarmBusy, false, __ATOMIC_RELEASE);
                            IOLockUnlock(self->fLock);
                            md->complete();
                            md->release();
                        } else {
                            if (warmItem.pad == 0u) {
                                IOSimpleLockLock(self->fCacheLock);
                                ++self->fCache.warmDone;
                                IOSimpleLockUnlock(self->fCacheLock);
                            }
                            IOLockUnlock(self->fLock);
                        }
                    } else {
                        if (self->fWarmCount < kWakeHotMaxRanges) {
                            self->fWarmHead = (self->fWarmHead + kWakeHotMaxRanges - 1u) % kWakeHotMaxRanges;
                            self->fWarmQueue[self->fWarmHead] = warmItem;
                            ++self->fWarmCount;
                        }
                        IOLockUnlock(self->fLock);
                        md->complete();
                        md->release();
                    }
                } else {
                    OSSafeReleaseNULL(md);
                }
            }
        } else {
            self->runReplay();
        }
    }
}

class ErhaiUsbDiskBackend : public IOService {
    OSDeclareDefaultStructors(ErhaiUsbDiskBackend)

public:
    IOBlockStorageDevice *fDev = nullptr;

    static bool isUnderUsbHostNub(IOService *provider) {
        IORegistryEntry *e = provider;
        for (unsigned depth = 0; e && depth < 32; ++depth) {
            if (e->metaCast("Sm8750UsbHostNub")) return true;
            e = e->getParentEntry(gIOServicePlane);
        }
        return false;
    }

    IOService *probe(IOService *provider, SInt32 *score) override {
        if (!bootArgEnabled()) return nullptr;
        IOBlockStorageDevice *dev = OSDynamicCast(IOBlockStorageDevice, provider);
        if (!dev) return nullptr;
        if (!isUnderUsbHostNub(provider)) {
            note("probe skip: not under Sm8750UsbHostNub");
            return nullptr;
        }
        if (gGlobalLock) {
            IOLockLock(gGlobalLock);
            const bool busyOnline = gProxy && gProxy->fPm.state == ProxyStateMachine::State::Online && gProxy->fBackend != nullptr;
            IOLockUnlock(gGlobalLock);
            if (busyOnline) return nullptr;
        }
        if (gProxy && gProxy->fPm.state != ProxyStateMachine::State::Online) sm8750_usbhost_set_wake_step(27);
        note("probe match: claiming IOBlockStorageServices under Sm8750UsbHostNub (score 10000)");
        if (score) *score = 10000;
        return IOService::probe(provider, score);
    }

    bool start(IOService *provider) override {
        if (!IOService::start(provider)) return false;
        if (!gGlobalLock) gGlobalLock = IOLockAlloc();
        fDev = OSDynamicCast(IOBlockStorageDevice, provider);
        if (!fDev || !gGlobalLock || !fDev->open(this)) return false;

        IOLockLock(gGlobalLock);
        ErhaiUsbDiskProxy *existing = gProxy;
        if (existing) existing->retain();
        IOLockUnlock(gGlobalLock);

        if (existing) {
            existing->submitCandidate(fDev, this);
            existing->release();
            return true;
        }

        ErhaiUsbDiskProxy *proxy = OSTypeAlloc(ErhaiUsbDiskProxy);
        if (!proxy || !proxy->initWithFirstBackend(fDev, this)) {
            OSSafeReleaseNULL(proxy);
            fDev->close(this);
            return false;
        }
        IOLockLock(gGlobalLock);
        gProxy = proxy;
        IOLockUnlock(gGlobalLock);
        if (!proxy->attach(IOService::getPlatform()) || !proxy->start(IOService::getPlatform())) {
            IOLockLock(gGlobalLock);
            if (gProxy == proxy) gProxy = nullptr;
            IOLockUnlock(gGlobalLock);
            proxy->detach(IOService::getPlatform());
            proxy->release();
            fDev->close(this);
            return false;
        }
        return true;
    }

    bool willTerminate(IOService *provider, IOOptionBits options) override {
        if (gProxy) gProxy->onBackendTerminated(this);
        return IOService::willTerminate(provider, options);
    }

    IOReturn message(UInt32 type, IOService *provider, void *argument) override {
        if (type == kIOMessageServiceIsTerminated && gProxy)
            gProxy->onBackendTerminated(this);
        return IOService::message(type, provider, argument);
    }

    void stop(IOService *provider) override {
        if (gProxy) gProxy->onBackendTerminated(this);
        if (fDev && fDev->isOpen(this)) fDev->close(this);
        fDev = nullptr;
        IOService::stop(provider);
    }
};

OSDefineMetaClassAndStructors(ErhaiUsbDiskBackend, IOService)

#if defined(__arm64__) && defined(__APPLE__)
// Invoked via a single SHA-256-guarded BL replacement at
// IOSCSIBlockCommandsDevice::EnablePolling()+0x58 (tools/build-support/fast-scsi-poll.py).
// Preserves x1..x29 and sp; returns 20 ms for fixed disks waiting on initial attach
// (fMediaIsRemovable == 0, fPollingMode == 1), otherwise stock 1000 ms.
__asm__(
    ".text\n"
    ".align 2\n"
    ".globl _erhai_scsi_poll_delay_ms\n"
    "_erhai_scsi_poll_delay_ms:\n"
    "  bti c\n"
    "  ldrb w0, [x19, #241]\n"
    "  cbnz w0, 1f\n"
    "  ldr w0, [x19, #264]\n"
    "  cmp w0, #1\n"
    "  mov w0, #20\n"
    "  b.eq 2f\n"
    "1:\n"
    "  mov w0, #1000\n"
    "2:\n"
    "  ret\n"
);
#endif
