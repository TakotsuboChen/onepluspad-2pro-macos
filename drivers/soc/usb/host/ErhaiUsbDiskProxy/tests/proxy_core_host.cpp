// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <vector>
#include "UsbDiskProxyCore.h"
#include "WakeReadCache.h"

using namespace erhaiusbproxy;

static void put32(uint8_t *p, uint32_t v) {
    p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24);
}
static void put64(uint8_t *p, uint64_t v) { put32(p, uint32_t(v)); put32(p + 4, uint32_t(v >> 32)); }

static void makeApfsBlock(std::vector<uint8_t> &b, const uint8_t uuid[16], uint64_t xid,
                          uint64_t nextOid, uint64_t nextXid, uint32_t descBlocks = 2, uint64_t descBase = 10) {
    b.assign(4096, 0);
    put64(b.data() + 8, 1);
    put64(b.data() + 16, xid);
    put32(b.data() + 24, 0x40000000u | kApfsTypeNxsb);
    put32(b.data() + 32, kApfsMagic);
    put32(b.data() + 36, 4096);
    memcpy(b.data() + 72, uuid, 16);
    put64(b.data() + 88, nextOid);
    put64(b.data() + 96, nextXid);
    put32(b.data() + 104, descBlocks);
    put64(b.data() + 112, descBase);
    put64(b.data(), apfsFletcher64(b.data(), b.size()));
}

static void buildGpt(std::vector<uint8_t> &hdr, std::vector<uint8_t> &entries,
                     const uint8_t diskGuid[16], const uint8_t partGuid[16],
                     uint64_t firstLba, uint64_t lastLba) {
    entries.assign(4 * kGptEntryBytes, 0);
    memcpy(entries.data(), kApfsTypeGuid, 16);
    memcpy(entries.data() + 16, partGuid, 16);
    put64(entries.data() + 32, firstLba);
    put64(entries.data() + 40, lastLba);

    hdr.assign(512, 0);
    memcpy(hdr.data(), "EFI PART", 8);
    put32(hdr.data() + 8, 0x00010000u);
    put32(hdr.data() + 12, 92);
    put64(hdr.data() + 24, 1);
    put64(hdr.data() + 32, 100000);
    put64(hdr.data() + 40, 34);
    put64(hdr.data() + 48, 99966);
    memcpy(hdr.data() + 56, diskGuid, 16);
    put64(hdr.data() + 72, 2);
    put32(hdr.data() + 80, 4);
    put32(hdr.data() + 84, kGptEntryBytes);
    put32(hdr.data() + 88, crc32(entries.data(), entries.size()));
    put32(hdr.data() + 16, crc32(hdr.data(), 92));
}

int main() {
    const uint8_t diskGuid[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    const uint8_t partGuid[16] = {21,22,23,24,25,26,27,28,29,30,31,32,33,34,35,36};
    const uint8_t nxUuid[16] = {41,42,43,44,45,46,47,48,49,50,51,52,53,54,55,56};
    std::vector<uint8_t> hdr, entries;
    buildGpt(hdr, entries, diskGuid, partGuid, 40, 90000);

    GptLayout layout;
    assert(parseGptHeader(hdr.data(), hdr.size(), 100001, layout));
    DiskIdentity saved;
    assert(parseGptEntries(layout, entries.data(), entries.size(), 512, 100001, saved));
    assert(saved.partCount == 1 && isApfsPartition(saved.parts[0]));

    std::vector<uint8_t> badHdr = hdr;
    badHdr[60] ^= 1;
    assert(!parseGptHeader(badHdr.data(), badHdr.size(), 100001, layout));

    std::vector<uint8_t> badEnt = entries;
    badEnt[20] ^= 1;
    DiskIdentity tmp;
    assert(parseGptHeader(hdr.data(), hdr.size(), 100001, layout));
    assert(!parseGptEntries(layout, badEnt.data(), badEnt.size(), 512, 100001, tmp));

    std::vector<uint8_t> b0, b1;
    makeApfsBlock(b0, nxUuid, 700, 1000, 701);
    makeApfsBlock(b1, nxUuid, 864, 1050, 865);
    assert(parseApfsNxsb(b0.data(), b0.size(), 0, saved.apfs[0]));
    saved.apfsCount = 1;
    updateLatestApfs(saved.apfs[0], b1.data(), b1.size());
    assert(saved.apfs[0].xid == 864 && saved.apfs[0].nextOid == 1050);
    copyStr(saved.vendor, sizeof(saved.vendor), "VENDOR");
    copyStr(saved.product, sizeof(saved.product), "USB-NVME");
    copyStr(saved.serial, sizeof(saved.serial), "SN12345");

    std::vector<uint8_t> badNx = b1;
    badNx[75] ^= 0x80;
    ApfsInfo dummy;
    assert(!parseApfsNxsb(badNx.data(), badNx.size(), 0, dummy));

    const char *why = nullptr;
    DiskIdentity cand = saved;
    assert(matchesIdentity(saved, cand, &why));

    cand = saved; cand.diskGuid[3] ^= 1; assert(!matchesIdentity(saved, cand, &why));
    cand = saved; cand.parts[0].uniqueGuid[7] ^= 1; assert(!matchesIdentity(saved, cand, &why));
    cand = saved; cand.parts[0].lastLba -= 1; assert(!matchesIdentity(saved, cand, &why));
    cand = saved; cand.apfs[0].uuid[0] ^= 1; assert(!matchesIdentity(saved, cand, &why));
    cand = saved; cand.apfs[0].xid -= 1; assert(!matchesIdentity(saved, cand, &why));
    cand = saved; cand.apfs[0].xid += 1; assert(!matchesIdentity(saved, cand, &why));
    cand = saved; copyStr(cand.serial, sizeof(cand.serial), "SN99999");
    assert(!matchesIdentity(saved, cand, &why));
    cand = saved; cand.totalBlocks += 8; assert(!matchesIdentity(saved, cand, &why));
    cand = saved; cand.apfsCount = 0; assert(!matchesIdentity(saved, cand, &why));

    ProxyStateMachine pm;
    assert(pm.maySubmitDirect() && !pm.isReadyForVbusCut());
    assert(pm.beginFreeze());
    assert(!pm.maySubmitDirect() && pm.mayQueue());
    pm.inFlight = 1;
    assert(!pm.startSync());
    pm.inFlight = 0;
    assert(pm.startSync());
    assert(!pm.isReadyForVbusCut());
    assert(pm.finishSync(true));
    assert(pm.isReadyForVbusCut());
    assert(pm.onUnexpectedDisconnect());
    assert(pm.beginVerify());
    assert(!pm.maySubmitDirect() && pm.mayQueue());
    assert(!pm.finishVerify(false));
    assert(pm.state == ProxyStateMachine::State::BlockedMismatch);
    assert(!pm.maySubmitDirect() && !pm.mayQueue() && pm.isBlocked());
    assert(pm.beginVerify());
    assert(pm.finishVerify(true));
    assert(pm.state == ProxyStateMachine::State::Replaying);
    pm.queued = 2;
    pm.finishReplay();
    assert(pm.state == ProxyStateMachine::State::Replaying);
    pm.queued = 0;
    pm.finishReplay();
    assert(pm.state == ProxyStateMachine::State::Online && pm.maySubmitDirect() && pm.rebinds == 1);

    assert(pm.beginFreeze() && pm.startSync() && !pm.finishSync(false));
    assert(!pm.isReadyForVbusCut() && pm.state == ProxyStateMachine::State::Replaying);

    pm.finishReplay();
    assert(!pm.onUnexpectedDisconnect());
    assert(!pm.isReadyForVbusCut());

    // WakeReadCache v7 tests (full-associative PinPool + 4-way SmallLruPool & WritePool).
    const uint32_t testPinC = kStdPinNumChunks, testLruC = kStdLruNumChunks, testWrC = kStdWriteNumChunks;
    assert(testPinC == 64u && testLruC == 256u && testWrC == 64u);
    assert(kLgPinNumChunks == 2048u && kLgLruNumChunks == 128u && kLgWriteNumChunks == 128u && kMaxCacheNumChunks == 2304u);
    const uint32_t testTotalSlots = (testPinC + testLruC + testWrC) * kCacheChunkPages;
    std::vector<CacheSlot> table(testTotalSlots);
    std::vector<uint64_t> hotTable(kWakeHotCap);
    std::vector<int32_t> pinIdxTable(kPinIndexCap);
    std::vector<uint8_t> slotTag(testTotalSlots, 0);
    WakeReadCacheMeta c;
    c.attach(table.data(), hotTable.data(), pinIdxTable.data(), testPinC, testLruC, testWrC);
    assert(floorPow2(0) == 0 && floorPow2(1) == 1 && floorPow2(1500) == 1024 && floorPow2(2048) == 2048);

    // Basic alignment, warm validation & overlap checks.
    assert(isCacheableRange(512, 0, 8));
    assert(isCacheableRange(512, 1024, kCacheMaxReadSectors));
    assert(!isCacheableRange(512, 1, 8));
    assert(!isCacheableRange(512, 0, 7));
    assert(!isCacheableRange(512, 0, 0));
    assert(!isCacheableRange(512, 0, kCacheMaxReadSectors + 8));
    assert(!isCacheableRange(4096, 0, 8));
    assert(isValidWarmRange(512, 10000, 800, 32));
    assert(!isValidWarmRange(512, 10000, 9992, 16));
    assert(!isValidWarmRange(512, 10000, 801, 8));
    assert(!isValidWarmRange(512, 10000, UINT64_MAX - 8, 16));
    assert(rangesOverlap(100, 8, 107, 1));
    assert(!rangesOverlap(100, 8, 108, 8));
    assert(rangesOverlap(100, 8, 99, 2));
    assert(rangesOverlap(UINT64_MAX - 2, 8, 10, 8));

    // Bulk non-hot Online read (> 128 KiB) is skipped by SmallLruPool; <= 128 KiB is admitted.
    uint64_t ep = c.writeEpoch;
    bool bulkFlag = false;
    assert(c.beginFill(500, 512, ep, false, &bulkFlag) < 0 && c.bulkSkips == 1 && bulkFlag);
    int32_t s72k = c.beginFill(499, 144, ep);  // 72 KiB (e.g. login.keychain-db)
    assert(s72k >= 0 && !c.isPinSlot(s72k) && !c.isWriteSlot(s72k));
    assert(c.finishFill(s72k, 499, ep, true));
    // Bulk wake-hot read (> 128 KiB) is admitted into PinPool.
    c.markHotRange(500 * 8, 256);
    int32_t sHotBulk = c.beginFill(500, 256, ep);
    assert(sHotBulk >= 0 && c.isPinSlot(sHotBulk));
    assert(c.finishFill(sHotBulk, 500, ep, true));
    assert(c.pinValid == 1 && c.pinFills == 1);

    // Fill 4 consecutive non-hot small pages (LBA 800..831) -> SmallLruPool.
    for (uint64_t i = 0; i < 4; ++i) {
        int32_t s = c.beginFill(100 + i, 32, ep);
        assert(s >= 0 && !c.isPinSlot(s));
        slotTag[size_t(s)] = uint8_t(0x10 + i);
        assert(c.finishFill(s, 100 + i, ep, true));
    }
    assert(c.lruValid == 5 && c.pinValid == 1);

    // Duplicate fill is skipped cleanly.
    assert(c.beginFill(101, 8, ep) < 0);

    // Full multi-page lookup hits & pins; partial miss returns false without bumping validCount.
    int32_t slots[kCacheMaxReadPages] = {};
    uint32_t nPages = 0;
    assert(c.lookupAll(800, 32, slots, nPages) && nPages == 4);
    assert(slotTag[size_t(slots[0])] == 0x10 && slotTag[size_t(slots[3])] == 0x13);
    assert(table[slots[1]].pin == 1);
    c.unpinSlots(slots, nPages);
    assert(table[slots[1]].pin == 0);
    assert(!c.lookupAll(800, 40, slots, nPages) && nPages == 0);

    // Wake-hot immunity: 200k non-hot SmallLruPool fills must NEVER evict PinPool page 500.
    for (uint64_t p = 10000; p < 210000; ++p) {
        int32_t s = c.beginFill(p, 8, ep);
        assert(s >= 0 && !c.isPinSlot(s));
        assert(c.finishFill(s, p, ep, true));
    }
    assert(c.lookupAllPinOnly(500 * 8, 8));
    assert(c.lookupAll(500 * 8, 8, slots, nPages) && nPages == 1 && c.isPinSlot(slots[0]));
    c.unpinSlots(slots, nPages);

    // Write invalidates PinPool page 500, WakeHotSet remembers it, snapshotMissingHotPages catches it.
    std::vector<uint64_t> missSnap(kWakeHotMaxEntries);
    auto hasPage = [&](uint64_t target, uint32_t count) {
        for (uint32_t i = 0; i < count; ++i) if (missSnap[i] == target) return true;
        return false;
    };
    uint32_t missN = c.snapshotMissingHotPages(missSnap.data(), kWakeHotMaxEntries);
    assert(missN == 31 && !hasPage(500, missN));  // 500 filled, 501..531 still missing
    c.invalidateRange(500 * 8 + 2, 1);
    assert(!c.lookupAllPinOnly(500 * 8, 8));
    assert(c.isHot(500));
    missN = c.snapshotMissingHotPages(missSnap.data(), kWakeHotMaxEntries);
    assert(missN == 32 && hasPage(500, missN));
    ep = c.writeEpoch;
    int32_t sRefill = c.beginFill(500, 256, ep);
    assert(sRefill >= 0 && c.isPinSlot(sRefill));
    assert(c.finishFill(sRefill, 500, ep, true));
    assert(c.lookupAllPinOnly(500 * 8, 8));
    missN = c.snapshotMissingHotPages(missSnap.data(), kWakeHotMaxEntries);
    assert(missN == 31 && !hasPage(500, missN));

    // Coalescing hot pages into sorted ranges.
    c.markHotRange(1000 * 8, 24);
    c.markHotRange(1003 * 8, 8);
    c.markHotRange(2000 * 8, 8);
    std::vector<uint64_t> snap(kWakeHotMaxEntries);
    uint32_t snapN = c.snapshotHotPages(snap.data(), kWakeHotMaxEntries);
    std::vector<WakeHotRange> outR(kWakeHotMaxRanges);
    uint32_t nR = coalesceHotPages(snap.data(), snapN, outR.data(), kWakeHotMaxRanges);
    assert(nR >= 3);
    bool saw1000 = false, saw2000 = false;
    for (uint32_t i = 0; i < nR; ++i) {
        if (outR[i].block == 1000 * 8 && outR[i].count == 32) saw1000 = true;
        if (outR[i].block == 2000 * 8 && outR[i].count == 8) saw2000 = true;
    }
    assert(saw1000 && saw2000);
    // Duplicate pages must coalesce cleanly without emitting duplicates.
    uint64_t dupPages[5] = {50, 50, 51, 51, 52};
    WakeHotRange dupOut[4] = {};
    assert(coalesceHotPages(dupPages, 5, dupOut, 4) == 1);
    assert(dupOut[0].block == 50 * 8 && dupOut[0].count == 24);

    // Concurrent write during pinned read marks InvalidatePending and frees on unpin.
    int32_t sPinFill = c.beginFill(100, 8, ep, true);
    assert(sPinFill >= 0 && c.finishFill(sPinFill, 100, ep, true));
    assert(c.lookupAll(800, 8, slots, nPages) && nPages == 1);
    assert(table[slots[0]].pin == 1);
    c.invalidateRange(800, 8);
    assert(table[slots[0]].state == CacheSlotState::InvalidatePending && table[slots[0]].pin == 1);
    c.unpinSlots(slots, nPages);
    assert(table[slots[0]].state == CacheSlotState::Empty && table[slots[0]].pin == 0);

    // Concurrent write during Filling sets InvalidatePending and discards stale read.
    ep = c.writeEpoch;
    int32_t sRace = c.beginFill(101, 8, ep, true);
    assert(sRace >= 0);
    c.invalidateRange(808, 8);
    assert(table[sRace].state == CacheSlotState::InvalidatePending);
    assert(!c.finishFill(sRace, 101, ep, true));
    assert(table[sRace].state == CacheSlotState::Empty);
    assert(!c.lookupAll(808, 8, slots, nPages));

    // Huge write (> half pool) invalidates all pools cleanly.
    c.invalidateRange(0, uint64_t(testTotalSlots) * kCacheSectorsPerPage);
    assert(c.pinValid == 0 && c.lruValid == 0);

    // Full-associative PinPool invariant check helper & collision-free capacity tests.
    auto checkPinInvariants = [](const WakeReadCacheMeta &m) {
        uint32_t actualUsed = 0, actualValid = 0;
        for (uint32_t i = 0; i < m.pinSlots; ++i) {
            if (m.slots[i].state != CacheSlotState::Empty) {
                ++actualUsed;
                assert(m.pinIndexFind(m.slots[i].pageIdx) == int32_t(i));
                if (m.slots[i].state == CacheSlotState::Valid) ++actualValid;
            }
        }
        assert(m.pinUsed == actualUsed && m.pinValid == actualValid);
        uint32_t indexed = 0;
        for (uint32_t i = 0; i < kPinIndexCap; ++i) {
            const int32_t s = m.pinIndex[i];
            if (s == kPinIdxEmpty) continue;
            assert(s >= 0 && uint32_t(s) < m.pinSlots);
            assert(m.slots[s].state != CacheSlotState::Empty);
            ++indexed;
        }
        assert(indexed == actualUsed);
    };

    // Previously, 5 pages hashing to the same 4-way set evicted one. Now PinPool holds ALL 5
    // (and up to 100% of pinSlots = 16384 std / 524288 lg) with zero conflict evictions!
    std::vector<uint64_t> col;
    uint32_t targetSet = c.pinSetIndex(1);
    for (uint64_t p = 1; col.size() < 8 && p < 1000000; ++p) {
        if (c.pinSetIndex(p) == targetSet) col.push_back(p);
    }
    assert(col.size() == 8);
    ep = c.writeEpoch;
    for (int i = 0; i < 8; ++i) {
        int32_t s = c.beginFill(col[i], 8, ep, true);
        assert(s >= 0 && c.finishFill(s, col[i], ep, true));
    }
    assert(c.pinEvicts == 0 && c.pinValid == 8 && c.pinUsed == 8);
    for (int i = 0; i < 8; ++i) assert(c.lookupAllPinOnly(col[i] * 8, 8));
    checkPinInvariants(c);

    // Fill std PinPool to 100% (16384/16384), verify 0 evictions, pin 0..3, evict #4 via clock.
    c.resetAll();
    c.pinEvicts = 0;
    c.pinWriteInvals = 0;
    c.pinLargeWrInvals = 0;
    ep = c.writeEpoch;
    for (uint32_t i = 0; i < c.pinSlots; ++i) {
        int32_t s = c.beginFill(5000000ull + i, 8, ep, true);
        assert(s >= 0 && c.finishFill(s, 5000000ull + i, ep, true));
    }
    assert(c.pinValid == c.pinSlots && c.pinUsed == c.pinSlots && c.pinEvicts == 0);
    for (uint32_t i = 0; i < c.pinSlots; ++i) assert(c.lookupAllPinOnly((5000000ull + i) * 8, 8));
    int32_t pSlots[4][kCacheMaxReadPages] = {};
    uint32_t pN[4] = {};
    for (int i = 0; i < 4; ++i) assert(c.lookupAll((5000000ull + i) * 8, 8, pSlots[i], pN[i]) && pN[i] == 1);
    int32_t sEvict = c.beginFill(9999999ull, 8, ep, true);
    assert(sEvict >= 0 && c.finishFill(sEvict, 9999999ull, ep, true));
    assert(c.pinEvicts == 1 && c.pinValid == c.pinSlots && c.pinUsed == c.pinSlots);
    for (int i = 0; i < 4; ++i) {
        assert(c.lookupAllPinOnly((5000000ull + i) * 8, 8));
        c.unpinSlots(pSlots[i], pN[i]);
    }
    assert(c.lookupAllPinOnly(9999999ull * 8, 8));
    checkPinInvariants(c);

    // Large/unaligned write invalidation accounting vs normal write invalidation.
    c.invalidateRange(9999999ull * 8, 8, true);
    assert(c.pinWriteInvals == 1 && c.pinLargeWrInvals == 1 && !c.lookupAllPinOnly(9999999ull * 8, 8));
    c.invalidateRange(5000000ull * 8, 8, false);
    assert(c.pinWriteInvals == 2 && c.pinLargeWrInvals == 1);
    checkPinInvariants(c);

    // WritePool write-through tests: concurrent unrelated writes do not abort each other,
    // overlapping writes drop the older token, failed writes discard cleanly, and bulk <= 256 KiB
    // writes hit lookupAll() without evicting SmallLruPool or PinPool.
    c.resetAll();
    const uint64_t bulkWriteBlock = 50072848ull;
    const uint64_t bulkWritePage = bulkWriteBlock / kCacheSectorsPerPage;
    c.invalidateRange(bulkWriteBlock, kCacheMaxReadSectors);
    const uint64_t tokA = c.writeEpoch;
    int32_t wSlotA = c.beginWriteThrough(bulkWritePage, tokA);
    assert(wSlotA >= 0 && c.isWriteSlot(wSlotA));
    // Unrelated concurrent write on another page bumps writeEpoch, must NOT cancel tokA.
    c.invalidateRange(bulkWriteBlock + 1024, 8);
    const uint64_t tokB = c.writeEpoch;
    int32_t wSlotB = c.beginWriteThrough(bulkWritePage + 128, tokB);
    assert(wSlotB >= 0 && c.isWriteSlot(wSlotB));
    assert(c.finishWriteThrough(wSlotA, bulkWritePage, tokA, true));
    assert(c.finishWriteThrough(wSlotB, bulkWritePage + 128, tokB, true));
    assert(c.writeValid == 2 && c.writeFills == 2 && c.pinValid == 0 && c.lruValid == 0);
    assert(c.lookupAll(bulkWriteBlock, 8, slots, nPages) && nPages == 1 && c.isWriteSlot(slots[0]));
    c.unpinSlots(slots, nPages);

    // Failed write discards slot without publishing stale data.
    c.invalidateRange(bulkWriteBlock + 2048, 8);
    const uint64_t tokFail = c.writeEpoch;
    int32_t wFail = c.beginWriteThrough(bulkWritePage + 256, tokFail);
    assert(wFail >= 0);
    assert(!c.finishWriteThrough(wFail, bulkWritePage + 256, tokFail, false));
    assert(!c.lookupAll(bulkWriteBlock + 2048, 8, slots, nPages));

    // Overlapping newer write marks in-flight write InvalidatePending and skips duplicating pageIdx;
    // when older write completes it must return false and free the slot back to Empty.
    c.invalidateRange(bulkWriteBlock, 8);
    const uint64_t tokOld = c.writeEpoch;
    int32_t wOld = c.beginWriteThrough(bulkWritePage, tokOld);
    assert(wOld >= 0);
    c.invalidateRange(bulkWriteBlock, 8);
    const uint64_t tokSkip = c.writeEpoch;
    assert(c.beginWriteThrough(bulkWritePage, tokSkip) < 0);
    assert(table[wOld].state == CacheSlotState::InvalidatePending);
    assert(!c.finishWriteThrough(wOld, bulkWritePage, tokOld, true));
    assert(table[wOld].state == CacheSlotState::Empty);
    assert(!c.lookupAll(bulkWriteBlock, 8, slots, nPages));
    // Subsequent write after old completion caches cleanly.
    c.invalidateRange(bulkWriteBlock, 8);
    const uint64_t tokNew = c.writeEpoch;
    int32_t wNew = c.beginWriteThrough(bulkWritePage, tokNew);
    assert(wNew >= 0 && c.finishWriteThrough(wNew, bulkWritePage, tokNew, true));
    assert(c.lookupAll(bulkWriteBlock, 8, slots, nPages) && nPages == 1 && slots[0] == wNew);
    c.unpinSlots(slots, nPages);

    // Hot page write-through lands directly in PinPool.
    c.markHotRange(bulkWriteBlock + 4096, 8);
    c.invalidateRange(bulkWriteBlock + 4096, 8);
    const uint64_t tokHot = c.writeEpoch;
    int32_t wHot = c.beginWriteThrough(bulkWritePage + 512, tokHot);
    assert(wHot >= 0 && c.isPinSlot(wHot));
    assert(c.finishWriteThrough(wHot, bulkWritePage + 512, tokHot, true));
    assert(c.lookupAllPinOnly(bulkWriteBlock + 4096, 8));

    // 16 MiB + 4 KiB write must NOT full-wipe the 384 MiB pool (threshold is totalSlots/12 = 8192 pages = 32 MiB).
    {
        c.resetAll();
        const uint64_t rep = c.writeEpoch;
        int32_t keepSlot = c.beginFill(900000, 8, rep, true);
        assert(keepSlot >= 0 && c.finishFill(keepSlot, 900000, rep, true));
        c.invalidateRange(100000 * 8, (4096u + 1u) * kCacheSectorsPerPage);
        assert(c.lookupAllPinOnly(900000 * 8, 8));
        // Over-threshold write (> 32 MiB) MUST invalidate all pools cleanly.
        c.invalidateRange(100000 * 8, (8192u + 8u) * kCacheSectorsPerPage);
        assert(c.pinValid == 0 && c.lruValid == 0 && c.writeValid == 0);
    }

    // Large-RAM tier (2048+128+128 = 2304 MiB) geometry, 524288/524288 zero-conflict fill, & backward-shift fuzz.
    {
        const uint32_t lgSlots = (kLgPinNumChunks + kLgLruNumChunks + kLgWriteNumChunks) * kCacheChunkPages;
        std::vector<CacheSlot> lgTable(lgSlots);
        std::vector<uint64_t> lgHot(kWakeHotCap);
        std::vector<int32_t> lgPinIdx(kPinIndexCap);
        WakeReadCacheMeta lg;
        lg.attach(lgTable.data(), lgHot.data(), lgPinIdx.data(), kLgPinNumChunks, kLgLruNumChunks, kLgWriteNumChunks);
        assert(lg.pinSlots == 524288u && lg.lruSlots == 32768u && lg.writeSlots == 32768u && lg.totalSlots == lgSlots);
        const uint64_t lep = lg.writeEpoch;
        int32_t ls = lg.beginFill(777, 144, lep);
        assert(ls >= 0 && !lg.isPinSlot(ls) && !lg.isWriteSlot(ls) && lg.finishFill(ls, 777, lep, true));
        lg.invalidateRange(778 * 8, 8);
        const uint64_t ltok = lg.writeEpoch;
        int32_t lw = lg.beginWriteThrough(778, ltok);
        assert(lw >= 0 && lg.isWriteSlot(lw) && lg.finishWriteThrough(lw, 778, ltok, true));
        assert(lg.lookupAll(777 * 8, 16, slots, nPages) && nPages == 2);
        lg.unpinSlots(slots, nPages);
        // 32 MiB write on 2304 MiB pool (threshold 49152 pages = 192 MiB) must NOT wipe unrelated page 777.
        lg.invalidateRange(500000 * 8, 8192u * kCacheSectorsPerPage);
        assert(lg.lookupAll(777 * 8, 16, slots, nPages) && nPages == 2);
        lg.unpinSlots(slots, nPages);

        // Full 524288/524288 PinPool fill (zero collisions) + randomized insert/delete backward-shift stress.
        lg.resetAll();
        lg.pinEvicts = 0;
        const uint64_t fep = lg.writeEpoch;
        for (uint32_t i = 0; i < lg.pinSlots; ++i) {
            const uint64_t pg = 4000000ull + uint64_t(i) * 3ull;
            int32_t s = lg.beginFill(pg, 8, fep, true);
            assert(s >= 0 && lg.finishFill(s, pg, fep, true));
        }
        assert(lg.pinValid == 524288u && lg.pinUsed == 524288u && lg.pinEvicts == 0);
        checkPinInvariants(lg);
        // Delete half via invalidateRange (triggers heavy backward-shift deletion), then reinsert & recheck.
        uint64_t xors = 0x123456789abcdef1ull;
        for (uint32_t step = 0; step < 50000u; ++step) {
            xors ^= xors << 13; xors ^= xors >> 7; xors ^= xors << 17;
            const uint32_t pick = uint32_t(xors % 600000u);
            const uint64_t pg = 4000000ull + uint64_t(pick) * 3ull;
            if ((step & 1u) == 0u) {
                lg.invalidateRange(pg * 8, 8);
            } else {
                const uint64_t epNow = lg.writeEpoch;
                int32_t s = lg.beginFill(pg, 8, epNow, true);
                if (s >= 0) (void)lg.finishFill(s, pg, epNow, (step % 7u) != 0u);
            }
        }
        checkPinInvariants(lg);
    }

    // Wake op log, dedicated missLog immunity when h+w >= 64, and reset.
    c.beginWakeWindow();
    for (uint32_t i = 0; i < 64u; ++i) c.recordWakeOp('H', 800 + i * 8, 8);
    c.recordWakeOp('M', 9000, 16);
    c.recordWakeOp('W', 10000, 8);
    c.recordWakeOp('U', 12000, 600);
    assert(c.wakeHits == 64 && c.wakeMisses == 1 && c.wakeWritesCur == 1 && c.wakeUncachedCur == 1);
    assert(c.wakeLogCount == kWakeLogCap);
    assert(c.missLogCount == 2 && c.missLog[0].kind == 'M' && c.missLog[0].block == 9000 &&
           c.missLog[1].kind == 'U' && c.missLog[1].block == 12000);
    c.beginWakeWindow();
    assert(c.wakeLogCount == 0 && c.missLogCount == 0 && c.wakeHits == 0 && c.hits == 64);

    puts("PROXY_CORE_HOST_PASS");
    return 0;
}
