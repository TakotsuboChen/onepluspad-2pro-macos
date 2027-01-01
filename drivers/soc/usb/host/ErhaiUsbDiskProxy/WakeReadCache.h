// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable 2-way set-associative clean read-only wake block cache and wake-op log for
// ErhaiUsbDiskProxy. No IOKit dependencies; host-tested.
//
// Safety invariants:
//   - Only clean, completed, 4 KiB-aligned READs (<= 256 KiB) are ever cached.
//   - Writes and unmaps are never cached; every write/unmap bumps writeEpoch and
//     invalidates all overlapping 4 KiB pages immediately (marking any slot currently
//     in kFilling as kInvalidatePending so a racing reader discards stale data).
//   - Cache fills hold the caller's metadata lock only during state transitions, never
//     while copying page bytes into chunk storage.
//   - Cache hits are served only while the proxy is Suspended/Verifying with inFlight==0
//     and no overlapping write exists in the replay queue.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace erhaiusbproxy {

constexpr uint32_t kCachePageBytes = 4096u;
constexpr uint32_t kCacheSectorsPerPage = 8u;         // 512 B logical sectors
constexpr uint32_t kCacheMaxReadPages = 64u;          // 256 KiB max cached/served read
constexpr uint32_t kCacheMaxReadSectors = kCacheMaxReadPages * kCacheSectorsPerPage;
constexpr uint32_t kCacheChunkPages = 256u;           // 1 MiB per allocation chunk
constexpr uint32_t kCacheNumChunks = 64u;             // 64 MiB total
constexpr uint32_t kCacheSlots = kCacheChunkPages * kCacheNumChunks;  // 16384
constexpr uint32_t kCacheWays = 2u;
constexpr uint32_t kCacheSets = kCacheSlots / kCacheWays;             // 8192
constexpr uint32_t kWakeLogCap = 64u;

static_assert((kCacheSets & (kCacheSets - 1u)) == 0, "kCacheSets must be power of two");

inline uint32_t cacheHashPage(uint64_t pageIdx) {
    // SplitMix-style mix so sequential/strided APFS B-tree blocks distribute evenly.
    uint64_t x = pageIdx * 0x9e3779b97f4a7c15ull;
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27;
    return uint32_t(x) & (kCacheSets - 1u);
}

inline bool isCacheableRange(uint32_t blockSize, uint64_t block, uint64_t count) {
    if (blockSize != 512u || count == 0 || count > kCacheMaxReadSectors) return false;
    if ((block & (kCacheSectorsPerPage - 1u)) != 0) return false;
    if ((count & (kCacheSectorsPerPage - 1u)) != 0) return false;
    if (block + count < block) return false;
    return true;
}

inline bool rangesOverlap(uint64_t aStart, uint64_t aCount, uint64_t bStart, uint64_t bCount) {
    if (aCount == 0 || bCount == 0) return false;
    const uint64_t aEnd = aStart + aCount;
    const uint64_t bEnd = bStart + bCount;
    // Saturating guard on uint64_t wraparound.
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
    uint16_t pin = 0;  // active copy readers holding this slot (prevents eviction/reuse)
    CacheSlotState state = CacheSlotState::Empty;
};

struct WakeOpRec {
    uint64_t block = 0;
    uint32_t count = 0;
    char kind = 0;  // 'H' cache hit, 'M' read miss, 'W' write, 'U' uncacheable read
};

// Metadata and lookup/invalidation state machine; caller supplies chunk memory pointers
// and synchronizes metadata access with its own leaf lock.
class WakeReadCacheMeta {
public:
    CacheSlot *slots = nullptr;
    uint64_t writeEpoch = 1;
    uint32_t useClock = 0;
    uint32_t validCount = 0;
    uint64_t fills = 0;
    uint64_t invals = 0;
    uint64_t epochSkips = 0;
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t wakeWrites = 0;
    uint64_t wakeUncached = 0;
    uint64_t wakeHitBytes = 0;

    WakeOpRec wakeLog[kWakeLogCap] = {};
    uint32_t wakeLogCount = 0;
    uint32_t wakeHits = 0;
    uint32_t wakeMisses = 0;
    uint32_t wakeWritesCur = 0;
    uint32_t wakeUncachedCur = 0;

    void attach(CacheSlot *table) {
        slots = table;
        resetAll();
    }

    void resetAll() {
        if (slots) {
            for (uint32_t i = 0; i < kCacheSlots; ++i) {
                slots[i] = CacheSlot{};
            }
        }
        ++writeEpoch;
        validCount = 0;
        useClock = 0;
    }

    void beginWakeWindow() {
        wakeLogCount = 0;
        wakeHits = 0;
        wakeMisses = 0;
        wakeWritesCur = 0;
        wakeUncachedCur = 0;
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

    // Reserve a slot for filling `pageIdx` under `startEpoch`.
    // Returns slot index [0, kCacheSlots) or -1 to skip caching this page.
    int32_t beginFill(uint64_t pageIdx, uint64_t startEpoch) {
        if (!slots || startEpoch != writeEpoch) {
            ++epochSkips;
            return -1;
        }
        const uint32_t base = cacheHashPage(pageIdx) * kCacheWays;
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
                return -1;  // already present or in-flight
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
        if (chosen < 0) return -1;  // both ways currently Filling/InvalidatePending
        CacheSlot &dst = slots[chosen];
        if (dst.state == CacheSlotState::Valid && validCount > 0) --validCount;
        dst.pageIdx = pageIdx;
        dst.fillEpoch = startEpoch;
        dst.state = CacheSlotState::Filling;
        dst.lastUse = ++useClock;
        return chosen;
    }

    // Commit or abort a reserved fill slot after copying bytes without holding the lock.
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
            ++validCount;
            ++fills;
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

    // Invalidate every cached 4 KiB page overlapping [block, block+count) in 512 B sectors.
    // Always bumps writeEpoch so any concurrent in-flight read fill is discarded cleanly.
    void invalidateRange(uint64_t block, uint64_t count) {
        ++writeEpoch;
        if (!slots || count == 0) return;
        const uint64_t firstPage = block / kCacheSectorsPerPage;
        const uint64_t endSector = block + count;
        const bool wrap = endSector < block;
        const uint64_t lastPage = wrap ? firstPage + kCacheSlots : (endSector - 1ull) / kCacheSectorsPerPage;
        if (wrap || lastPage - firstPage >= (kCacheSlots / 2u)) {
            for (uint32_t i = 0; i < kCacheSlots; ++i) {
                CacheSlot &s = slots[i];
                if (s.state == CacheSlotState::Valid) {
                    if (s.pin > 0) {
                        s.state = CacheSlotState::InvalidatePending;
                    } else {
                        s.state = CacheSlotState::Empty;
                        s.pageIdx = 0;
                    }
                    if (validCount > 0) --validCount;
                    ++invals;
                } else if (s.state == CacheSlotState::Filling) {
                    s.state = CacheSlotState::InvalidatePending;
                    ++invals;
                }
            }
            return;
        }
        for (uint64_t p = firstPage; p <= lastPage; ++p) {
            const uint32_t base = cacheHashPage(p) * kCacheWays;
            for (uint32_t w = 0; w < kCacheWays; ++w) {
                CacheSlot &s = slots[base + w];
                if (s.pageIdx != p) continue;
                if (s.state == CacheSlotState::Valid) {
                    if (s.pin > 0) {
                        s.state = CacheSlotState::InvalidatePending;
                    } else {
                        s.state = CacheSlotState::Empty;
                        s.pageIdx = 0;
                    }
                    if (validCount > 0) --validCount;
                    ++invals;
                } else if (s.state == CacheSlotState::Filling) {
                    s.state = CacheSlotState::InvalidatePending;
                    ++invals;
                }
            }
        }
    }

    // Look up all pages of an aligned 4 KiB read range and pin them so concurrent
    // fills/invalidations cannot overwrite their chunk memory until unpinSlots() runs.
    bool lookupAll(uint64_t block, uint64_t count, int32_t outSlots[kCacheMaxReadPages], uint32_t &outPages) {
        outPages = 0;
        if (!slots || !isCacheableRange(512u, block, count)) return false;
        const uint32_t pages = uint32_t(count / kCacheSectorsPerPage);
        const uint64_t firstPage = block / kCacheSectorsPerPage;
        for (uint32_t i = 0; i < pages; ++i) {
            const uint64_t p = firstPage + i;
            const uint32_t base = cacheHashPage(p) * kCacheWays;
            int32_t hit = -1;
            for (uint32_t w = 0; w < kCacheWays; ++w) {
                CacheSlot &s = slots[base + w];
                if (s.state == CacheSlotState::Valid && s.pageIdx == p && s.pin < 0xffffu) {
                    hit = int32_t(base + w);
                    break;
                }
            }
            if (hit < 0) return false;
            outSlots[i] = hit;
        }
        // Pin & bump LRU only after confirming the full request hits.
        for (uint32_t i = 0; i < pages; ++i) {
            CacheSlot &s = slots[outSlots[i]];
            s.lastUse = ++useClock;
            ++s.pin;
        }
        outPages = pages;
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
