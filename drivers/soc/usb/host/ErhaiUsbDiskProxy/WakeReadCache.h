// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable two-tier 4-way set-associative clean read-only wake block cache for
// ErhaiUsbDiskProxy. No IOKit dependencies; host-tested.
//
// Architecture (v4):
//   - PinPool (64 MiB, 16384 x 4 KiB, 4-way): strictly reserved for wake-hot pages
//     (any page ever touched during a wake window or loaded via root-only WakePinWarm).
//     Normal Online reads/writes can NEVER evict PinPool slots.
//   - SmallLruPool (512 MiB, 131072 x 4 KiB, 4-way): caches non-hot Online reads
//     <= 64 KiB (and +/-64 KiB neighbor prefetches around hot ranges) so sequential
//     bulk streams do not thrash small metadata pages.
//   - WritePool (64 MiB, 16384 x 4 KiB, 4-way): write-through caches clean completed
//     Online writes <= 256 KiB (hot pages write-through directly into PinPool) so
//     freshly written APFS metadata, logs, and shifted blocks survive VBUS-cut sleep
//     without evicting PinPool or SmallLruPool.
//   - WakeHotSet (65536 open-addressed slots, max 32768 unique pages): remembers
//     every wake-hot pageIdx even across write invalidations so the next read/write
//     refills it directly back into PinPool.
//
// Safety invariants:
//   - Only clean, completed, 4 KiB-aligned READs (<= 256 KiB) and WRITEs (<= 256 KiB)
//     are ever cached. Unmaps are never cached.
//   - Every write/unmap bumps writeEpoch and invalidates overlapping 4 KiB pages in
//     ALL THREE pools immediately (marking any Filling/pinned slot InvalidatePending
//     so racing readers discard stale data). Write-through slots use a per-submission
//     token and only become Valid after disk completion succeeds with exact byte count.
//   - Metadata lock is held only during state transitions, never across byte copies.
//   - Cache hits are served only while Suspended/Verifying with inFlight==0 and no
//     overlapping write in the replay queue.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace erhaiusbproxy {

constexpr uint32_t kCachePageBytes = 4096u;
constexpr uint32_t kCacheSectorsPerPage = 8u;              // 512 B logical sectors
constexpr uint32_t kCacheMaxReadPages = 64u;               // 256 KiB max cached/served read
constexpr uint32_t kCacheMaxReadSectors = kCacheMaxReadPages * kCacheSectorsPerPage;
constexpr uint32_t kSmallLruMaxSectors = 128u;             // 64 KiB max non-hot Online fill
constexpr uint32_t kCacheChunkPages = 256u;                // 1 MiB per allocation chunk
constexpr uint32_t kPinNumChunks = 64u;                    // 64 MiB PinPool
constexpr uint32_t kLruNumChunks = 512u;                   // 512 MiB SmallLruPool
constexpr uint32_t kWriteNumChunks = 64u;                  // 64 MiB WritePool
constexpr uint32_t kCacheNumChunks = kPinNumChunks + kLruNumChunks + kWriteNumChunks;  // 640 MiB total
constexpr uint32_t kPinSlots = kCacheChunkPages * kPinNumChunks;      // 16384
constexpr uint32_t kLruSlots = kCacheChunkPages * kLruNumChunks;      // 131072
constexpr uint32_t kWriteSlots = kCacheChunkPages * kWriteNumChunks;  // 16384
constexpr uint32_t kWriteBase = kPinSlots + kLruSlots;                // 147456
constexpr uint32_t kCacheSlots = kWriteBase + kWriteSlots;            // 163840
constexpr uint32_t kCacheWays = 4u;
constexpr uint32_t kPinSets = kPinSlots / kCacheWays;      // 4096
constexpr uint32_t kLruSets = kLruSlots / kCacheWays;      // 32768
constexpr uint32_t kWriteSets = kWriteSlots / kCacheWays;  // 4096
constexpr uint32_t kWakeNeighborSectors = 128u;            // +/-64 KiB neighbor read-ahead into SmallLruPool
constexpr uint32_t kWakeHotCap = 65536u;                   // 512 KiB open-addressed hash set
constexpr uint32_t kWakeHotMaxEntries = 32768u;            // <= 50% load factor
constexpr uint32_t kWakeHotMaxRanges = 4096u;              // <= 64 KiB serialized property
constexpr uint64_t kWakeHotEmpty = UINT64_MAX;
constexpr uint32_t kWakeLogCap = 64u;

static_assert((kPinSets & (kPinSets - 1u)) == 0, "kPinSets must be power of two");
static_assert((kLruSets & (kLruSets - 1u)) == 0, "kLruSets must be power of two");
static_assert((kWriteSets & (kWriteSets - 1u)) == 0, "kWriteSets must be power of two");
static_assert((kWakeHotCap & (kWakeHotCap - 1u)) == 0, "kWakeHotCap must be power of two");

inline uint64_t cacheMix64(uint64_t pageIdx) {
    uint64_t x = pageIdx * 0x9e3779b97f4a7c15ull;
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27;
    return x;
}

inline uint32_t pinSetIndex(uint64_t pageIdx) {
    return uint32_t(cacheMix64(pageIdx)) & (kPinSets - 1u);
}

inline uint32_t lruSetIndex(uint64_t pageIdx) {
    return uint32_t(cacheMix64(pageIdx ^ 0xa5a5a5a55a5a5a5aull)) & (kLruSets - 1u);
}

inline uint32_t writeSetIndex(uint64_t pageIdx) {
    return uint32_t(cacheMix64(pageIdx ^ 0x517cc1b727220a95ull)) & (kWriteSets - 1u);
}

inline bool isCacheableRange(uint32_t blockSize, uint64_t block, uint64_t count) {
    if (blockSize != 512u || count == 0 || count > kCacheMaxReadSectors) return false;
    if ((block & (kCacheSectorsPerPage - 1u)) != 0) return false;
    if ((count & (kCacheSectorsPerPage - 1u)) != 0) return false;
    if (block + count < block) return false;
    return true;
}

inline bool isValidWarmRange(uint32_t blockSize, uint64_t totalBlocks, uint64_t block, uint64_t count) {
    if (blockSize != 512u || count == 0 || count > (uint64_t(kWakeHotMaxEntries) * kCacheSectorsPerPage)) return false;
    if ((block & (kCacheSectorsPerPage - 1u)) != 0) return false;
    if ((count & (kCacheSectorsPerPage - 1u)) != 0) return false;
    if (block + count < block) return false;
    if (totalBlocks != 0 && block + count > totalBlocks) return false;
    return true;
}

inline bool rangesOverlap(uint64_t aStart, uint64_t aCount, uint64_t bStart, uint64_t bCount) {
    if (aCount == 0 || bCount == 0) return false;
    const uint64_t aEnd = aStart + aCount;
    const uint64_t bEnd = bStart + bCount;
    if (aEnd < aStart || bEnd < bStart) return true;
    return aStart < bEnd && bStart < aEnd;
}

enum class CacheSlotState : uint8_t {
    Empty = 0,
    Filling = 1,
    Valid = 2,
    InvalidatePending = 3,
};

struct CacheSlot {
    uint64_t pageIdx = 0;
    uint64_t fillEpoch = 0;
    uint32_t lastUse = 0;
    uint16_t pin = 0;
    CacheSlotState state = CacheSlotState::Empty;
};

struct WakeHotRange {
    uint64_t block = 0;
    uint32_t count = 0;
    uint32_t pad = 0;
};

static_assert(sizeof(WakeHotRange) == 16, "WakeHotRange ABI must stay 16 bytes");

struct WakeOpRec {
    uint64_t block = 0;
    uint32_t count = 0;
    char kind = 0;  // 'H' cache hit, 'M' read miss, 'W' write, 'U' uncacheable read
};

// Sort uint64_t array in-place using iterative heapsort (zero recursion, O(n log n)).
inline void sortU64(uint64_t *arr, uint32_t n) {
    if (n < 2) return;
    auto siftDown = [arr](uint32_t start, uint32_t end) {
        uint32_t root = start;
        for (;;) {
            uint32_t child = root * 2u + 1u;
            if (child >= end) break;
            if (child + 1u < end && arr[child] < arr[child + 1u]) ++child;
            if (arr[root] >= arr[child]) break;
            const uint64_t t = arr[root];
            arr[root] = arr[child];
            arr[child] = t;
            root = child;
        }
    };
    for (uint32_t start = n / 2u; start > 0; --start) siftDown(start - 1u, n);
    for (uint32_t end = n; end > 1u; --end) {
        const uint64_t t = arr[0];
        arr[0] = arr[end - 1u];
        arr[end - 1u] = t;
        siftDown(0, end - 1u);
    }
}

inline uint32_t coalesceHotPages(uint64_t *pages, uint32_t pageCount,
                                 WakeHotRange *out, uint32_t maxRanges) {
    if (!pages || !out || pageCount == 0 || maxRanges == 0) return 0;
    sortU64(pages, pageCount);
    uint32_t nOut = 0;
    uint64_t runStart = pages[0];
    uint64_t runLen = 1;
    for (uint32_t i = 1; i <= pageCount; ++i) {
        if (i < pageCount && pages[i] == runStart + runLen - 1ull) continue;
        const bool cont = (i < pageCount) &&
                          (pages[i] == runStart + runLen) &&
                          (runLen < kCacheMaxReadPages);
        if (cont) {
            ++runLen;
            continue;
        }
        if (nOut < maxRanges) {
            out[nOut].block = runStart * kCacheSectorsPerPage;
            out[nOut].count = uint32_t(runLen * kCacheSectorsPerPage);
            out[nOut].pad = 0;
            ++nOut;
        }
        if (i < pageCount) {
            runStart = pages[i];
            runLen = 1;
        }
    }
    return nOut;
}

class WakeReadCacheMeta {
public:
    CacheSlot *slots = nullptr;       // [0, kPinSlots) PinPool, [kPinSlots, kWriteBase) SmallLruPool, [kWriteBase, kCacheSlots) WritePool
    uint64_t *hotSet = nullptr;       // kWakeHotCap open-addressed hash table
    bool lruEnabled = false;          // true if SmallLruPool chunks allocated
    bool writeEnabled = false;        // true if WritePool chunks allocated
    uint64_t writeEpoch = 1;
    uint32_t useClock = 0;
    uint32_t pinValid = 0;
    uint32_t lruValid = 0;
    uint32_t writeValid = 0;
    uint32_t hotCount = 0;
    uint32_t hotGen = 0;
    bool hotDirty = false;

    uint64_t fills = 0;
    uint64_t pinFills = 0;
    uint64_t writeFills = 0;
    uint64_t bulkSkips = 0;
    uint64_t invals = 0;
    uint64_t epochSkips = 0;
    uint64_t hits = 0;
    uint64_t pinHits = 0;
    uint64_t lruHits = 0;
    uint64_t writeHits = 0;
    uint64_t promoted = 0;
    uint64_t misses = 0;
    uint64_t wakeWrites = 0;
    uint64_t wakeUncached = 0;
    uint64_t wakeHitBytes = 0;
    uint64_t warmQueued = 0;
    uint64_t warmDone = 0;
    uint64_t preRefills = 0;
    uint64_t preRefillPages = 0;

    WakeOpRec wakeLog[kWakeLogCap] = {};
    uint32_t wakeLogCount = 0;
    uint32_t wakeHits = 0;
    uint32_t wakeMisses = 0;
    uint32_t wakeWritesCur = 0;
    uint32_t wakeUncachedCur = 0;

    void attach(CacheSlot *table, uint64_t *hotTable, bool hasLruPool, bool hasWritePool = false) {
        slots = table;
        hotSet = hotTable;
        lruEnabled = hasLruPool;
        writeEnabled = hasWritePool;
        resetAll();
    }

    void resetAll() {
        if (slots) {
            for (uint32_t i = 0; i < kCacheSlots; ++i) slots[i] = CacheSlot{};
        }
        if (hotSet) {
            for (uint32_t i = 0; i < kWakeHotCap; ++i) hotSet[i] = kWakeHotEmpty;
        }
        ++writeEpoch;
        pinValid = 0;
        lruValid = 0;
        writeValid = 0;
        hotCount = 0;
        hotDirty = false;
        useClock = 0;
    }

    void beginWakeWindow() {
        wakeLogCount = 0;
        wakeHits = 0;
        wakeMisses = 0;
        wakeWritesCur = 0;
        wakeUncachedCur = 0;
    }

    bool isHot(uint64_t pageIdx) const {
        if (!hotSet || pageIdx == kWakeHotEmpty) return false;
        uint32_t idx = uint32_t(cacheMix64(pageIdx)) & (kWakeHotCap - 1u);
        for (uint32_t probe = 0; probe < kWakeHotCap; ++probe) {
            const uint64_t v = hotSet[idx];
            if (v == pageIdx) return true;
            if (v == kWakeHotEmpty) return false;
            idx = (idx + 1u) & (kWakeHotCap - 1u);
        }
        return false;
    }

    bool markHot(uint64_t pageIdx) {
        if (!hotSet || pageIdx == kWakeHotEmpty) return false;
        uint32_t idx = uint32_t(cacheMix64(pageIdx)) & (kWakeHotCap - 1u);
        for (uint32_t probe = 0; probe < kWakeHotCap; ++probe) {
            const uint64_t v = hotSet[idx];
            if (v == pageIdx) return false;
            if (v == kWakeHotEmpty) {
                if (hotCount >= kWakeHotMaxEntries) return false;
                hotSet[idx] = pageIdx;
                ++hotCount;
                ++hotGen;
                hotDirty = true;
                return true;
            }
            idx = (idx + 1u) & (kWakeHotCap - 1u);
        }
        return false;
    }

    void markHotRange(uint64_t block, uint64_t count) {
        if (!isCacheableRange(512u, block, count)) return;
        const uint64_t firstPage = block / kCacheSectorsPerPage;
        const uint32_t pages = uint32_t(count / kCacheSectorsPerPage);
        for (uint32_t i = 0; i < pages; ++i) (void)markHot(firstPage + i);
    }

    uint32_t snapshotHotPages(uint64_t *out, uint32_t maxOut) const {
        if (!hotSet || !out || maxOut == 0) return 0;
        uint32_t n = 0;
        for (uint32_t i = 0; i < kWakeHotCap && n < maxOut; ++i) {
            if (hotSet[i] != kWakeHotEmpty) out[n++] = hotSet[i];
        }
        return n;
    }

    bool hasValidPinPage(uint64_t pageIdx) const {
        if (!slots) return false;
        const uint32_t pBase = pinSetIndex(pageIdx) * kCacheWays;
        for (uint32_t w = 0; w < kCacheWays; ++w) {
            const CacheSlot &s = slots[pBase + w];
            if (s.state == CacheSlotState::Valid && s.pageIdx == pageIdx) return true;
        }
        return false;
    }

    uint32_t snapshotMissingHotPages(uint64_t *out, uint32_t maxOut) const {
        if (!hotSet || !slots || !out || maxOut == 0) return 0;
        uint32_t n = 0;
        for (uint32_t i = 0; i < kWakeHotCap && n < maxOut; ++i) {
            const uint64_t p = hotSet[i];
            if (p != kWakeHotEmpty && !hasValidPinPage(p)) out[n++] = p;
        }
        return n;
    }

    void recordWakeOp(char kind, uint64_t block, uint64_t count) {
        if (kind == 'H') {
            ++hits;
            ++wakeHits;
            wakeHitBytes += count * 512ull;
        } else if (kind == 'M') {
            ++misses;
            ++wakeMisses;
        } else if (kind == 'W') {
            ++wakeWrites;
            ++wakeWritesCur;
        } else if (kind == 'U') {
            ++wakeUncached;
            ++wakeUncachedCur;
        }
        if (wakeLogCount < kWakeLogCap) {
            WakeOpRec &r = wakeLog[wakeLogCount++];
            r.kind = kind;
            r.block = block;
            r.count = count > 0xffffffffull ? 0xffffffffu : uint32_t(count);
        }
    }

    static bool isPinSlot(int32_t slotIdx) {
        return slotIdx >= 0 && uint32_t(slotIdx) < kPinSlots;
    }

    static bool isWriteSlot(int32_t slotIdx) {
        return slotIdx >= 0 && uint32_t(slotIdx) >= kWriteBase && uint32_t(slotIdx) < kCacheSlots;
    }

    void decValid(int32_t slotIdx) {
        if (uint32_t(slotIdx) < kPinSlots) { if (pinValid > 0) --pinValid; }
        else if (uint32_t(slotIdx) < kWriteBase) { if (lruValid > 0) --lruValid; }
        else { if (writeValid > 0) --writeValid; }
    }

    int32_t reserveInPool(uint32_t poolBase, uint32_t setIdx, uint64_t pageIdx, uint64_t startEpoch) {
        const uint32_t base = poolBase + setIdx * kCacheWays;
        int32_t emptyIdx = -1;
        int32_t lruIdx = -1;
        uint32_t lruAge = 0;
        for (uint32_t w = 0; w < kCacheWays; ++w) {
            const uint32_t idx = base + w;
            CacheSlot &s = slots[idx];
            if ((s.state == CacheSlotState::Valid ||
                 s.state == CacheSlotState::Filling ||
                 s.state == CacheSlotState::InvalidatePending) &&
                s.pageIdx == pageIdx) {
                if (s.state == CacheSlotState::Valid) s.lastUse = ++useClock;
                return -1;
            }
            if (s.state == CacheSlotState::Empty) {
                if (s.pin == 0 && emptyIdx < 0) emptyIdx = int32_t(idx);
            } else if (s.state == CacheSlotState::Valid && s.pin == 0) {
                const uint32_t age = useClock - s.lastUse;
                if (lruIdx < 0 || age >= lruAge) {
                    lruIdx = int32_t(idx);
                    lruAge = age;
                }
            }
        }
        const int32_t chosen = emptyIdx >= 0 ? emptyIdx : lruIdx;
        if (chosen < 0) return -1;
        CacheSlot &dst = slots[chosen];
        if (dst.state == CacheSlotState::Valid) decValid(chosen);
        dst.pageIdx = pageIdx;
        dst.fillEpoch = startEpoch;
        dst.state = CacheSlotState::Filling;
        dst.lastUse = ++useClock;
        return chosen;
    }

    // Reserve a slot for filling `pageIdx` under `startEpoch`.
    // Hot pages always enter PinPool; non-hot Online reads enter SmallLruPool only if <= 64 KiB.
    int32_t beginFill(uint64_t pageIdx, uint64_t countSectors, uint64_t startEpoch, bool forceHot = false) {
        if (!slots || startEpoch != writeEpoch) {
            ++epochSkips;
            return -1;
        }
        if (forceHot || isHot(pageIdx)) {
            return reserveInPool(0, pinSetIndex(pageIdx), pageIdx, startEpoch);
        }
        if (!lruEnabled) return -1;
        if (countSectors > kSmallLruMaxSectors) {
            ++bulkSkips;
            return -1;
        }
        return reserveInPool(kPinSlots, lruSetIndex(pageIdx), pageIdx, startEpoch);
    }

    // Reserve a write-through slot after invalidateRange(block, count) bumped writeEpoch to `writeToken`.
    // Uses a per-submission token (not global writeEpoch) so unrelated concurrent writes do not cancel each other.
    int32_t beginWriteThrough(uint64_t pageIdx, uint64_t writeToken) {
        if (!slots || writeToken == 0) return -1;
        if (isHot(pageIdx)) {
            return reserveInPool(0, pinSetIndex(pageIdx), pageIdx, writeToken);
        }
        if (!writeEnabled) return -1;
        return reserveInPool(kWriteBase, writeSetIndex(pageIdx), pageIdx, writeToken);
    }

    bool finishWriteThrough(int32_t slotIdx, uint64_t pageIdx, uint64_t writeToken, bool writeOk) {
        if (!slots || slotIdx < 0 || uint32_t(slotIdx) >= kCacheSlots || writeToken == 0) return false;
        CacheSlot &s = slots[slotIdx];
        if (s.state == CacheSlotState::InvalidatePending && s.pageIdx == pageIdx && s.fillEpoch == writeToken) {
            if (s.pin == 0) {
                s.state = CacheSlotState::Empty;
                s.pageIdx = 0;
                s.fillEpoch = 0;
            }
            ++epochSkips;
            return false;
        }
        if (s.state != CacheSlotState::Filling || s.pageIdx != pageIdx || s.fillEpoch != writeToken) {
            ++epochSkips;
            return false;
        }
        if (writeOk) {
            s.state = CacheSlotState::Valid;
            s.lastUse = ++useClock;
            ++fills;
            if (uint32_t(slotIdx) < kPinSlots) {
                ++pinValid;
                ++pinFills;
            } else if (uint32_t(slotIdx) >= kWriteBase) {
                ++writeValid;
                ++writeFills;
            } else {
                ++lruValid;
            }
            return true;
        }
        if (s.pin == 0) {
            s.state = CacheSlotState::Empty;
            s.pageIdx = 0;
            s.fillEpoch = 0;
        }
        return false;
    }

    bool finishFill(int32_t slotIdx, uint64_t pageIdx, uint64_t startEpoch, bool copyOk) {
        if (!slots || slotIdx < 0 || uint32_t(slotIdx) >= kCacheSlots) return false;
        CacheSlot &s = slots[slotIdx];
        if (copyOk &&
            s.state == CacheSlotState::Filling &&
            s.pageIdx == pageIdx &&
            s.fillEpoch == startEpoch &&
            writeEpoch == startEpoch) {
            s.state = CacheSlotState::Valid;
            s.lastUse = ++useClock;
            ++fills;
            if (uint32_t(slotIdx) < kPinSlots) {
                ++pinValid;
                ++pinFills;
            } else if (uint32_t(slotIdx) >= kWriteBase) {
                ++writeValid;
                ++writeFills;
            } else {
                ++lruValid;
            }
            return true;
        }
        if (s.state == CacheSlotState::Filling || s.state == CacheSlotState::InvalidatePending) {
            if (s.pin == 0) {
                s.state = CacheSlotState::Empty;
                s.pageIdx = 0;
                s.fillEpoch = 0;
            }
        }
        ++epochSkips;
        return false;
    }

    void invalidateSlot(CacheSlot &s, int32_t slotIdx) {
        if (s.state == CacheSlotState::Valid) {
            if (s.pin > 0) {
                s.state = CacheSlotState::InvalidatePending;
            } else {
                s.state = CacheSlotState::Empty;
                s.pageIdx = 0;
                s.fillEpoch = 0;
            }
            decValid(slotIdx);
            ++invals;
        } else if (s.state == CacheSlotState::Filling) {
            s.state = CacheSlotState::InvalidatePending;
            ++invals;
        }
    }

    void invalidateRange(uint64_t block, uint64_t count) {
        ++writeEpoch;
        if (!slots || count == 0) return;
        const uint64_t firstPage = block / kCacheSectorsPerPage;
        const uint64_t endSector = block + count;
        const bool wrap = endSector < block;
        const uint64_t lastPage = wrap ? firstPage + kCacheSlots : (endSector - 1ull) / kCacheSectorsPerPage;
        if (wrap || lastPage - firstPage >= (kPinSets / 2u)) {
            for (uint32_t i = 0; i < kCacheSlots; ++i) {
                invalidateSlot(slots[i], int32_t(i));
            }
            return;
        }
        for (uint64_t p = firstPage; p <= lastPage; ++p) {
            const uint32_t pBase = pinSetIndex(p) * kCacheWays;
            for (uint32_t w = 0; w < kCacheWays; ++w) {
                const uint32_t idx = pBase + w;
                if (slots[idx].pageIdx == p) invalidateSlot(slots[idx], int32_t(idx));
            }
            if (lruEnabled) {
                const uint32_t lBase = kPinSlots + lruSetIndex(p) * kCacheWays;
                for (uint32_t w = 0; w < kCacheWays; ++w) {
                    const uint32_t idx = lBase + w;
                    if (slots[idx].pageIdx == p) invalidateSlot(slots[idx], int32_t(idx));
                }
            }
            if (writeEnabled) {
                const uint32_t wBase = kWriteBase + writeSetIndex(p) * kCacheWays;
                for (uint32_t w = 0; w < kCacheWays; ++w) {
                    const uint32_t idx = wBase + w;
                    if (slots[idx].pageIdx == p) invalidateSlot(slots[idx], int32_t(idx));
                }
            }
        }
    }

    // Search PinPool, then WritePool, then SmallLruPool. Pins all matched slots until unpinSlots().
    bool lookupAll(uint64_t block, uint64_t count, int32_t outSlots[kCacheMaxReadPages], uint32_t &outPages) {
        outPages = 0;
        if (!slots || !isCacheableRange(512u, block, count)) return false;
        const uint32_t pages = uint32_t(count / kCacheSectorsPerPage);
        const uint64_t firstPage = block / kCacheSectorsPerPage;
        for (uint32_t i = 0; i < pages; ++i) {
            const uint64_t p = firstPage + i;
            int32_t hit = -1;
            const uint32_t pBase = pinSetIndex(p) * kCacheWays;
            for (uint32_t w = 0; w < kCacheWays; ++w) {
                CacheSlot &s = slots[pBase + w];
                if (s.state == CacheSlotState::Valid && s.pageIdx == p && s.pin < 0xffffu) {
                    hit = int32_t(pBase + w);
                    break;
                }
            }
            if (hit < 0 && writeEnabled) {
                const uint32_t wBase = kWriteBase + writeSetIndex(p) * kCacheWays;
                for (uint32_t w = 0; w < kCacheWays; ++w) {
                    CacheSlot &s = slots[wBase + w];
                    if (s.state == CacheSlotState::Valid && s.pageIdx == p && s.pin < 0xffffu) {
                        hit = int32_t(wBase + w);
                        break;
                    }
                }
            }
            if (hit < 0 && lruEnabled) {
                const uint32_t lBase = kPinSlots + lruSetIndex(p) * kCacheWays;
                for (uint32_t w = 0; w < kCacheWays; ++w) {
                    CacheSlot &s = slots[lBase + w];
                    if (s.state == CacheSlotState::Valid && s.pageIdx == p && s.pin < 0xffffu) {
                        hit = int32_t(lBase + w);
                        break;
                    }
                }
            }
            if (hit < 0) return false;
            outSlots[i] = hit;
        }
        for (uint32_t i = 0; i < pages; ++i) {
            CacheSlot &s = slots[outSlots[i]];
            s.lastUse = ++useClock;
            ++s.pin;
        }
        outPages = pages;
        return true;
    }

    bool lookupAllPinOnly(uint64_t block, uint64_t count) const {
        if (!slots || !isCacheableRange(512u, block, count)) return false;
        const uint32_t pages = uint32_t(count / kCacheSectorsPerPage);
        const uint64_t firstPage = block / kCacheSectorsPerPage;
        for (uint32_t i = 0; i < pages; ++i) {
            const uint64_t p = firstPage + i;
            const uint32_t pBase = pinSetIndex(p) * kCacheWays;
            bool ok = false;
            for (uint32_t w = 0; w < kCacheWays; ++w) {
                const CacheSlot &s = slots[pBase + w];
                if (s.state == CacheSlotState::Valid && s.pageIdx == p) { ok = true; break; }
            }
            if (!ok) return false;
        }
        return true;
    }

    void unpinSlots(const int32_t inSlots[kCacheMaxReadPages], uint32_t pages) {
        if (!slots) return;
        for (uint32_t i = 0; i < pages; ++i) {
            const int32_t idx = inSlots[i];
            if (idx < 0 || uint32_t(idx) >= kCacheSlots) continue;
            CacheSlot &s = slots[idx];
            if (s.pin > 0) --s.pin;
            if (s.pin == 0 && s.state == CacheSlotState::InvalidatePending) {
                s.state = CacheSlotState::Empty;
                s.pageIdx = 0;
                s.fillEpoch = 0;
            }
        }
    }
};

}  // namespace erhaiusbproxy
