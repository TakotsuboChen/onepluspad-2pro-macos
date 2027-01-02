// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable two-tier 4-way set-associative clean read-only wake block cache for
// ErhaiUsbDiskProxy. No IOKit dependencies; host-tested.
//
// Architecture (v9):
//   - PinPool (64 MiB std / 2048 MiB >=10 GiB RAM, full-associative O(1) via 1048576-entry
//     backward-shift hash index + clock eviction): strictly reserved for wake-hot pages
//     (touched during a wake window or loaded via root-only WakePinWarm). Zero set-conflict
//     evictions up to 100% capacity (524288 unique 4 KiB pages on >=10 GiB RAM).
//     Normal Online reads/writes can NEVER evict PinPool slots.
//   - SmallLruPool (256 MiB std / 128 MiB >=10 GiB RAM, 4-way): caches non-hot Online reads
//     <= 128 KiB (and +/-128 KiB neighbor prefetches around hot ranges) while leaving RAM
//     free for macOS's own UBC instead of double-buffering gigabytes of wired memory.
//   - WritePool (64 MiB std / 128 MiB >=10 GiB RAM, 4-way): write-through caches clean completed
//     Online writes <= 256 KiB (hot pages write-through directly into PinPool) so
//     freshly written APFS metadata, logs, and shifted blocks survive VBUS-cut sleep
//     without evicting PinPool or SmallLruPool.
//   - WakeHotSet (1048576 open-addressed slots, max 524288 unique pages): remembers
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
constexpr uint32_t kSmallLruMaxSectors = 256u;             // 128 KiB max non-hot Online fill
constexpr uint32_t kCacheChunkPages = 256u;                // 1 MiB per allocation chunk
constexpr uint32_t kStdPinNumChunks = 64u;                 // 64 MiB PinPool (< 10 GiB RAM)
constexpr uint32_t kStdLruNumChunks = 256u;                // 256 MiB SmallLruPool (< 10 GiB RAM)
constexpr uint32_t kStdWriteNumChunks = 64u;               // 64 MiB WritePool (< 10 GiB RAM)
constexpr uint32_t kLgPinNumChunks = 2048u;                // 2048 MiB PinPool (>= 10 GiB RAM)
constexpr uint32_t kLgLruNumChunks = 128u;                 // 128 MiB SmallLruPool (>= 10 GiB RAM)
constexpr uint32_t kLgWriteNumChunks = 128u;               // 128 MiB WritePool (>= 10 GiB RAM)
constexpr uint32_t kMaxCacheNumChunks = kLgPinNumChunks + kLgLruNumChunks + kLgWriteNumChunks;  // 2304 MiB max
constexpr uint32_t kCacheWays = 4u;
constexpr uint32_t kWakeNeighborSectors = 256u;            // +/-128 KiB neighbor read-ahead into SmallLruPool
constexpr uint32_t kWakeHotCap = 1048576u;                 // 8 MiB open-addressed hash set
constexpr uint32_t kWakeHotMaxEntries = 524288u;           // <= 50% load factor
constexpr uint32_t kWakeHotMaxRanges = 16384u;             // <= 256 KiB serialized property
constexpr uint32_t kPinIndexCap = 1048576u;                // 4 MiB backward-shift index (<= 50% load for 524288 PinPool slots)
constexpr int32_t kPinIdxEmpty = -1;
constexpr uint64_t kWakeHotEmpty = UINT64_MAX;
constexpr uint32_t kWakeLogCap = 64u;
constexpr uint32_t kWakeMissLogCap = 64u;

static_assert((kWakeHotCap & (kWakeHotCap - 1u)) == 0, "kWakeHotCap must be power of two");
static_assert((kPinIndexCap & (kPinIndexCap - 1u)) == 0, "kPinIndexCap must be power of two");
static_assert(kLgPinNumChunks * kCacheChunkPages <= kPinIndexCap / 2u, "PinPool must stay <= 50% pinIndex load");

inline bool isCachePow2(uint32_t v) {
    return v != 0 && (v & (v - 1u)) == 0;
}

inline uint32_t floorPow2(uint32_t v) {
    if (v == 0) return 0;
    uint32_t p = 1u;
    while ((p << 1u) != 0 && (p << 1u) <= v) p <<= 1u;
    return p;
}

inline uint64_t cacheMix64(uint64_t pageIdx) {
    uint64_t x = pageIdx * 0x9e3779b97f4a7c15ull;
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27;
    return x;
}

inline uint32_t poolSetIndex(uint64_t pageIdx, uint64_t salt, uint32_t setMask) {
    return uint32_t(cacheMix64(pageIdx ^ salt)) & setMask;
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
    uint8_t ref = 0;  // clock second-chance bit for full-associative PinPool (fits in trailing pad)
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
    CacheSlot *slots = nullptr;       // [0, pinSlots) PinPool, [pinSlots, writeBase) SmallLruPool, [writeBase, totalSlots) WritePool
    uint64_t *hotSet = nullptr;       // kWakeHotCap open-addressed hash table
    int32_t *pinIndex = nullptr;      // kPinIndexCap open-addressed index (pageIdx -> PinPool slotIdx)
    uint32_t pinSlots = 0;
    uint32_t lruSlots = 0;
    uint32_t writeSlots = 0;
    uint32_t writeBase = 0;
    uint32_t totalSlots = 0;
    uint32_t pinSets = 0;
    uint32_t pinSetMask = 0;
    uint32_t lruSetMask = 0;
    uint32_t writeSetMask = 0;
    bool lruEnabled = false;          // true if SmallLruPool chunks allocated
    bool writeEnabled = false;        // true if WritePool chunks allocated
    uint64_t writeEpoch = 1;
    uint32_t useClock = 0;
    uint32_t pinCursor = 0;
    uint32_t pinUsed = 0;
    uint32_t pinValid = 0;
    uint32_t lruValid = 0;
    uint32_t writeValid = 0;
    uint32_t hotCount = 0;
    uint32_t hotGen = 0;
    bool hotDirty = false;

    uint64_t fills = 0;
    uint64_t pinFills = 0;
    uint64_t pinEvicts = 0;
    uint64_t pinWriteInvals = 0;
    uint64_t pinLargeWrInvals = 0;
    uint64_t writeFills = 0;
    uint64_t bulkSkips = 0;        // 4 KiB pages skipped by SmallLruPool (> 128 KiB non-hot reads)
    uint64_t bulkSkipReads = 0;    // count of > 128 KiB non-hot reads skipped by SmallLruPool
    uint64_t over256kReads = 0;    // count of > 256 KiB reads bypassed entirely
    uint64_t writeSkips = 0;       // count of writes bypassed by WritePool (> 256 KiB or unaligned)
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
    WakeOpRec missLog[kWakeMissLogCap] = {};
    uint32_t wakeLogCount = 0;
    uint32_t missLogCount = 0;
    uint32_t wakeHits = 0;
    uint32_t wakeMisses = 0;
    uint32_t wakeWritesCur = 0;
    uint32_t wakeUncachedCur = 0;

    void attach(CacheSlot *table, uint64_t *hotTable, int32_t *pinIndexTable,
                uint32_t pinChunksIn, uint32_t lruChunksIn, uint32_t writeChunksIn) {
        slots = table;
        hotSet = hotTable;
        pinIndex = pinIndexTable;
        pinSlots = isCachePow2(pinChunksIn) ? pinChunksIn * kCacheChunkPages : 0u;
        lruSlots = isCachePow2(lruChunksIn) ? lruChunksIn * kCacheChunkPages : 0u;
        writeSlots = isCachePow2(writeChunksIn) ? writeChunksIn * kCacheChunkPages : 0u;
        writeBase = pinSlots + lruSlots;
        totalSlots = writeBase + writeSlots;
        pinSets = pinSlots / kCacheWays;
        pinSetMask = pinSets > 0 ? pinSets - 1u : 0u;
        lruSetMask = lruSlots > 0 ? (lruSlots / kCacheWays) - 1u : 0u;
        writeSetMask = writeSlots > 0 ? (writeSlots / kCacheWays) - 1u : 0u;
        lruEnabled = (lruSlots > 0);
        writeEnabled = (writeSlots > 0);
        resetAll();
    }

    uint32_t pinHashSlot(uint64_t pageIdx) const {
        return uint32_t(cacheMix64(pageIdx)) & (kPinIndexCap - 1u);
    }

    int32_t pinIndexFind(uint64_t pageIdx) const {
        if (!pinIndex || !slots || pinSlots == 0) return -1;
        const uint32_t mask = kPinIndexCap - 1u;
        uint32_t idx = pinHashSlot(pageIdx);
        for (uint32_t probe = 0; probe < kPinIndexCap; ++probe) {
            const int32_t sIdx = pinIndex[idx];
            if (sIdx == kPinIdxEmpty) return -1;
            if (sIdx >= 0 && uint32_t(sIdx) < pinSlots &&
                slots[sIdx].state != CacheSlotState::Empty &&
                slots[sIdx].pageIdx == pageIdx) {
                return sIdx;
            }
            idx = (idx + 1u) & mask;
        }
        return -1;
    }

    void pinIndexInsert(uint64_t pageIdx, int32_t slotIdx) {
        if (!pinIndex || slotIdx < 0 || uint32_t(slotIdx) >= pinSlots) return;
        const uint32_t mask = kPinIndexCap - 1u;
        uint32_t idx = pinHashSlot(pageIdx);
        for (uint32_t probe = 0; probe < kPinIndexCap; ++probe) {
            const int32_t cur = pinIndex[idx];
            if (cur == kPinIdxEmpty || cur == slotIdx) {
                pinIndex[idx] = slotIdx;
                return;
            }
            idx = (idx + 1u) & mask;
        }
    }

    void pinIndexRemove(uint64_t pageIdx, int32_t slotIdx) {
        if (!pinIndex || !slots) return;
        const uint32_t mask = kPinIndexCap - 1u;
        uint32_t idx = pinHashSlot(pageIdx);
        uint32_t hole = kPinIndexCap;
        for (uint32_t probe = 0; probe < kPinIndexCap; ++probe) {
            const int32_t cur = pinIndex[idx];
            if (cur == kPinIdxEmpty) return;
            if (cur == slotIdx) {
                hole = idx;
                break;
            }
            idx = (idx + 1u) & mask;
        }
        if (hole == kPinIndexCap) return;
        uint32_t scan = (hole + 1u) & mask;
        for (uint32_t probe = 0; probe < kPinIndexCap; ++probe) {
            const int32_t cur = pinIndex[scan];
            if (cur == kPinIdxEmpty) {
                pinIndex[hole] = kPinIdxEmpty;
                return;
            }
            const uint32_t home = pinHashSlot(slots[cur].pageIdx);
            const uint32_t dHole = (hole - home) & mask;
            const uint32_t dScan = (scan - home) & mask;
            if (dHole < dScan) {
                pinIndex[hole] = cur;
                hole = scan;
            }
            scan = (scan + 1u) & mask;
        }
        pinIndex[hole] = kPinIdxEmpty;
    }

    void pinReleaseToEmpty(int32_t slotIdx) {
        CacheSlot &s = slots[slotIdx];
        if (uint32_t(slotIdx) < pinSlots && s.state != CacheSlotState::Empty) {
            pinIndexRemove(s.pageIdx, slotIdx);
            if (pinUsed > 0) --pinUsed;
        }
        s.state = CacheSlotState::Empty;
        s.pageIdx = 0;
        s.fillEpoch = 0;
        s.ref = 0;
    }

    uint32_t pinSetIndex(uint64_t pageIdx) const {
        return poolSetIndex(pageIdx, 0ull, pinSetMask);
    }

    uint32_t lruSetIndex(uint64_t pageIdx) const {
        return poolSetIndex(pageIdx, 0xa5a5a5a55a5a5a5aull, lruSetMask);
    }

    uint32_t writeSetIndex(uint64_t pageIdx) const {
        return poolSetIndex(pageIdx, 0x517cc1b727220a95ull, writeSetMask);
    }

    void resetAll() {
        if (slots) {
            for (uint32_t i = 0; i < totalSlots; ++i) slots[i] = CacheSlot{};
        }
        if (hotSet) {
            for (uint32_t i = 0; i < kWakeHotCap; ++i) hotSet[i] = kWakeHotEmpty;
        }
        if (pinIndex) {
            for (uint32_t i = 0; i < kPinIndexCap; ++i) pinIndex[i] = kPinIdxEmpty;
        }
        ++writeEpoch;
        pinCursor = 0;
        pinUsed = 0;
        pinValid = 0;
        lruValid = 0;
        writeValid = 0;
        hotCount = 0;
        hotDirty = false;
        useClock = 0;
    }

    void beginWakeWindow() {
        wakeLogCount = 0;
        missLogCount = 0;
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
        const int32_t sIdx = pinIndexFind(pageIdx);
        return sIdx >= 0 && slots[sIdx].state == CacheSlotState::Valid;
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
        if ((kind == 'M' || kind == 'U') && missLogCount < kWakeMissLogCap) {
            WakeOpRec &r = missLog[missLogCount++];
            r.kind = kind;
            r.block = block;
            r.count = count > 0xffffffffull ? 0xffffffffu : uint32_t(count);
        }
    }

    bool isPinSlot(int32_t slotIdx) const {
        return slotIdx >= 0 && uint32_t(slotIdx) < pinSlots;
    }

    bool isWriteSlot(int32_t slotIdx) const {
        return slotIdx >= 0 && uint32_t(slotIdx) >= writeBase && uint32_t(slotIdx) < totalSlots;
    }

    void decValid(int32_t slotIdx) {
        if (uint32_t(slotIdx) < pinSlots) { if (pinValid > 0) --pinValid; }
        else if (uint32_t(slotIdx) < writeBase) { if (lruValid > 0) --lruValid; }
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

    int32_t reserveInPinPool(uint64_t pageIdx, uint64_t startEpoch) {
        if (!slots || !pinIndex || pinSlots == 0) return -1;
        const int32_t existing = pinIndexFind(pageIdx);
        if (existing >= 0) {
            CacheSlot &s = slots[existing];
            if (s.state == CacheSlotState::Valid) {
                s.lastUse = ++useClock;
                s.ref = 1;
            }
            return -1;
        }
        int32_t chosen = -1;
        if (pinUsed < pinSlots) {
            uint32_t idx = pinCursor;
            for (uint32_t step = 0; step < pinSlots; ++step) {
                CacheSlot &s = slots[idx];
                if (s.state == CacheSlotState::Empty && s.pin == 0) {
                    chosen = int32_t(idx);
                    pinCursor = (idx + 1u == pinSlots) ? 0u : (idx + 1u);
                    break;
                }
                idx = (idx + 1u == pinSlots) ? 0u : (idx + 1u);
            }
        }
        if (chosen < 0) {
            // PinPool is 100% full: clock second-chance eviction (never skips unpinned Valid slots).
            uint32_t idx = pinCursor;
            for (uint32_t step = 0; step < pinSlots * 2u; ++step) {
                CacheSlot &s = slots[idx];
                if (s.state == CacheSlotState::Valid && s.pin == 0) {
                    if (s.ref != 0) {
                        s.ref = 0;
                    } else {
                        chosen = int32_t(idx);
                        pinCursor = (idx + 1u == pinSlots) ? 0u : (idx + 1u);
                        break;
                    }
                }
                idx = (idx + 1u == pinSlots) ? 0u : (idx + 1u);
            }
        }
        if (chosen < 0) return -1;
        CacheSlot &dst = slots[chosen];
        if (dst.state == CacheSlotState::Valid) {
            pinIndexRemove(dst.pageIdx, chosen);
            decValid(chosen);
            ++pinEvicts;
        } else {
            ++pinUsed;
        }
        dst.pageIdx = pageIdx;
        dst.fillEpoch = startEpoch;
        dst.state = CacheSlotState::Filling;
        dst.lastUse = ++useClock;
        dst.ref = 1;
        pinIndexInsert(pageIdx, chosen);
        return chosen;
    }

    // Reserve a slot for filling `pageIdx` under `startEpoch`.
    // Hot pages always enter full-associative PinPool; non-hot Online reads enter SmallLruPool only if <= 128 KiB.
    int32_t beginFill(uint64_t pageIdx, uint64_t countSectors, uint64_t startEpoch,
                      bool forceHot = false, bool *outBulkSkip = nullptr) {
        if (!slots || pinSlots == 0 || startEpoch != writeEpoch) {
            ++epochSkips;
            return -1;
        }
        if (forceHot || isHot(pageIdx)) {
            return reserveInPinPool(pageIdx, startEpoch);
        }
        if (!lruEnabled) return -1;
        if (countSectors > kSmallLruMaxSectors) {
            ++bulkSkips;
            if (outBulkSkip) *outBulkSkip = true;
            return -1;
        }
        return reserveInPool(pinSlots, lruSetIndex(pageIdx), pageIdx, startEpoch);
    }

    // Reserve a write-through slot after invalidateRange(block, count) bumped writeEpoch to `writeToken`.
    // Uses a per-submission token (not global writeEpoch) so unrelated concurrent writes do not cancel each other.
    int32_t beginWriteThrough(uint64_t pageIdx, uint64_t writeToken) {
        if (!slots || pinSlots == 0 || writeToken == 0) return -1;
        if (isHot(pageIdx)) {
            return reserveInPinPool(pageIdx, writeToken);
        }
        if (!writeEnabled) return -1;
        return reserveInPool(writeBase, writeSetIndex(pageIdx), pageIdx, writeToken);
    }

    bool finishWriteThrough(int32_t slotIdx, uint64_t pageIdx, uint64_t writeToken, bool writeOk) {
        if (!slots || slotIdx < 0 || uint32_t(slotIdx) >= totalSlots || writeToken == 0) return false;
        CacheSlot &s = slots[slotIdx];
        if (s.state == CacheSlotState::InvalidatePending && s.pageIdx == pageIdx && s.fillEpoch == writeToken) {
            if (s.pin == 0) pinReleaseToEmpty(slotIdx);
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
            s.ref = 1;
            ++fills;
            if (uint32_t(slotIdx) < pinSlots) {
                ++pinValid;
                ++pinFills;
            } else if (uint32_t(slotIdx) >= writeBase) {
                ++writeValid;
                ++writeFills;
            } else {
                ++lruValid;
            }
            return true;
        }
        if (s.pin == 0) pinReleaseToEmpty(slotIdx);
        return false;
    }

    bool finishFill(int32_t slotIdx, uint64_t pageIdx, uint64_t startEpoch, bool copyOk) {
        if (!slots || slotIdx < 0 || uint32_t(slotIdx) >= totalSlots) return false;
        CacheSlot &s = slots[slotIdx];
        if (copyOk &&
            s.state == CacheSlotState::Filling &&
            s.pageIdx == pageIdx &&
            s.fillEpoch == startEpoch &&
            writeEpoch == startEpoch) {
            s.state = CacheSlotState::Valid;
            s.lastUse = ++useClock;
            s.ref = 1;
            ++fills;
            if (uint32_t(slotIdx) < pinSlots) {
                ++pinValid;
                ++pinFills;
            } else if (uint32_t(slotIdx) >= writeBase) {
                ++writeValid;
                ++writeFills;
            } else {
                ++lruValid;
            }
            return true;
        }
        if (s.state == CacheSlotState::Filling || s.state == CacheSlotState::InvalidatePending) {
            if (s.pin == 0) pinReleaseToEmpty(slotIdx);
        }
        ++epochSkips;
        return false;
    }

    void invalidateSlot(CacheSlot &s, int32_t slotIdx, bool largeOrUnaligned = false) {
        const bool inPin = (uint32_t(slotIdx) < pinSlots);
        if (s.state == CacheSlotState::Valid) {
            if (inPin) {
                ++pinWriteInvals;
                if (largeOrUnaligned) ++pinLargeWrInvals;
            }
            decValid(slotIdx);
            ++invals;
            if (s.pin > 0) {
                s.state = CacheSlotState::InvalidatePending;
            } else {
                pinReleaseToEmpty(slotIdx);
            }
        } else if (s.state == CacheSlotState::Filling) {
            if (inPin) {
                ++pinWriteInvals;
                if (largeOrUnaligned) ++pinLargeWrInvals;
            }
            s.state = CacheSlotState::InvalidatePending;
            ++invals;
        }
    }

    void invalidateRange(uint64_t block, uint64_t count, bool largeOrUnaligned = false) {
        ++writeEpoch;
        if (!slots || totalSlots == 0 || count == 0) return;
        const uint64_t firstPage = block / kCacheSectorsPerPage;
        const uint64_t endSector = block + count;
        const bool wrap = endSector < block;
        const uint64_t lastPage = wrap ? firstPage + totalSlots : (endSector - 1ull) / kCacheSectorsPerPage;
        const uint32_t activePools = 1u + (lruEnabled ? 1u : 0u) + (writeEnabled ? 1u : 0u);
        const uint64_t fullWipePages = totalSlots / (kCacheWays * activePools);
        if (wrap || lastPage - firstPage >= fullWipePages) {
            for (uint32_t i = 0; i < totalSlots; ++i) {
                invalidateSlot(slots[i], int32_t(i), largeOrUnaligned);
            }
            return;
        }
        for (uint64_t p = firstPage; p <= lastPage; ++p) {
            const int32_t pIdx = pinIndexFind(p);
            if (pIdx >= 0) invalidateSlot(slots[pIdx], pIdx, largeOrUnaligned);
            if (lruEnabled) {
                const uint32_t lBase = pinSlots + lruSetIndex(p) * kCacheWays;
                for (uint32_t w = 0; w < kCacheWays; ++w) {
                    const uint32_t idx = lBase + w;
                    if (slots[idx].pageIdx == p) invalidateSlot(slots[idx], int32_t(idx), largeOrUnaligned);
                }
            }
            if (writeEnabled) {
                const uint32_t wBase = writeBase + writeSetIndex(p) * kCacheWays;
                for (uint32_t w = 0; w < kCacheWays; ++w) {
                    const uint32_t idx = wBase + w;
                    if (slots[idx].pageIdx == p) invalidateSlot(slots[idx], int32_t(idx), largeOrUnaligned);
                }
            }
        }
    }

    // Search PinPool (O(1) full-associative), then WritePool, then SmallLruPool. Pins all matched slots until unpinSlots().
    bool lookupAll(uint64_t block, uint64_t count, int32_t outSlots[kCacheMaxReadPages], uint32_t &outPages) {
        outPages = 0;
        if (!slots || pinSlots == 0 || !isCacheableRange(512u, block, count)) return false;
        const uint32_t pages = uint32_t(count / kCacheSectorsPerPage);
        const uint64_t firstPage = block / kCacheSectorsPerPage;
        for (uint32_t i = 0; i < pages; ++i) {
            const uint64_t p = firstPage + i;
            int32_t hit = -1;
            const int32_t pIdx = pinIndexFind(p);
            if (pIdx >= 0) {
                CacheSlot &s = slots[pIdx];
                if (s.state == CacheSlotState::Valid && s.pin < 0xffffu) hit = pIdx;
            }
            if (hit < 0 && writeEnabled) {
                const uint32_t wBase = writeBase + writeSetIndex(p) * kCacheWays;
                for (uint32_t w = 0; w < kCacheWays; ++w) {
                    CacheSlot &s = slots[wBase + w];
                    if (s.state == CacheSlotState::Valid && s.pageIdx == p && s.pin < 0xffffu) {
                        hit = int32_t(wBase + w);
                        break;
                    }
                }
            }
            if (hit < 0 && lruEnabled) {
                const uint32_t lBase = pinSlots + lruSetIndex(p) * kCacheWays;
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
            s.ref = 1;
            ++s.pin;
        }
        outPages = pages;
        return true;
    }

    bool lookupAllPinOnly(uint64_t block, uint64_t count) const {
        if (!slots || pinSlots == 0 || !isCacheableRange(512u, block, count)) return false;
        const uint32_t pages = uint32_t(count / kCacheSectorsPerPage);
        const uint64_t firstPage = block / kCacheSectorsPerPage;
        for (uint32_t i = 0; i < pages; ++i) {
            const int32_t pIdx = pinIndexFind(firstPage + i);
            if (pIdx < 0 || slots[pIdx].state != CacheSlotState::Valid) return false;
        }
        return true;
    }

    void unpinSlots(const int32_t inSlots[kCacheMaxReadPages], uint32_t pages) {
        if (!slots) return;
        for (uint32_t i = 0; i < pages; ++i) {
            const int32_t idx = inSlots[i];
            if (idx < 0 || uint32_t(idx) >= totalSlots) continue;
            CacheSlot &s = slots[idx];
            if (s.pin > 0) --s.pin;
            if (s.pin == 0 && s.state == CacheSlotState::InvalidatePending) {
                pinReleaseToEmpty(idx);
            }
        }
    }
};

}  // namespace erhaiusbproxy
