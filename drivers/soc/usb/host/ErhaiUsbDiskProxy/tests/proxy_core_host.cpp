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

    // WakeReadCache tests.
    std::vector<CacheSlot> table(kCacheSlots);
    std::vector<uint8_t> pool(size_t(kCacheSlots) * kCachePageBytes, 0);
    auto slotPtr = [&](int32_t s) -> uint8_t * { return pool.data() + size_t(s) * kCachePageBytes; };
    WakeReadCacheMeta c;
    c.attach(table.data());

    // Basic alignment & overlap checks.
    assert(isCacheableRange(512, 0, 8));
    assert(isCacheableRange(512, 1024, kCacheMaxReadSectors));
    assert(!isCacheableRange(512, 1, 8));
    assert(!isCacheableRange(512, 0, 7));
    assert(!isCacheableRange(512, 0, 0));
    assert(!isCacheableRange(512, 0, kCacheMaxReadSectors + 8));
    assert(!isCacheableRange(4096, 0, 8));
    assert(rangesOverlap(100, 8, 107, 1));
    assert(!rangesOverlap(100, 8, 108, 8));
    assert(rangesOverlap(100, 8, 99, 2));
    assert(rangesOverlap(UINT64_MAX - 2, 8, 10, 8));

    // Fill 4 consecutive pages (LBA 800..831).
    uint64_t ep = c.writeEpoch;
    for (uint64_t i = 0; i < 4; ++i) {
        int32_t s = c.beginFill(100 + i, ep);
        assert(s >= 0);
        memset(slotPtr(s), int(0x10 + i), kCachePageBytes);
        assert(c.finishFill(s, 100 + i, ep, true));
    }
    assert(c.validCount == 4 && c.fills == 4);

    // Duplicate fill is skipped cleanly.
    assert(c.beginFill(101, ep) < 0);

    // Full multi-page lookup hits & pins; partial miss returns false without bumping validCount.
    int32_t slots[kCacheMaxReadPages] = {};
    uint32_t nPages = 0;
    assert(c.lookupAll(800, 32, slots, nPages) && nPages == 4);
    assert(slotPtr(slots[0])[0] == 0x10 && slotPtr(slots[3])[0] == 0x13);
    assert(table[slots[1]].pin == 1);
    c.unpinSlots(slots, nPages);
    assert(table[slots[1]].pin == 0);
    assert(!c.lookupAll(800, 40, slots, nPages) && nPages == 0);

    // Partial-sector write invalidates overlapping 4 KiB page only.
    c.invalidateRange(810, 1);  // touches page 101 (808..815)
    assert(c.validCount == 3 && c.invals == 1);
    assert(!c.lookupAll(800, 32, slots, nPages));
    assert(c.lookupAll(800, 8, slots, nPages) && nPages == 1);
    c.unpinSlots(slots, nPages);
    assert(c.lookupAll(816, 16, slots, nPages) && nPages == 2);
    c.unpinSlots(slots, nPages);

    // Concurrent write during pinned read marks InvalidatePending and frees on unpin.
    assert(c.lookupAll(800, 8, slots, nPages) && nPages == 1);
    assert(table[slots[0]].pin == 1);
    c.invalidateRange(800, 8);
    assert(table[slots[0]].state == CacheSlotState::InvalidatePending && table[slots[0]].pin == 1);
    c.unpinSlots(slots, nPages);
    assert(table[slots[0]].state == CacheSlotState::Empty && table[slots[0]].pin == 0);

    // Concurrent write during Filling sets InvalidatePending and discards stale read.
    ep = c.writeEpoch;
    int32_t sRace = c.beginFill(101, ep);
    assert(sRace >= 0);
    c.invalidateRange(808, 8);
    assert(table[sRace].state == CacheSlotState::InvalidatePending);
    assert(!c.finishFill(sRace, 101, ep, true));
    assert(table[sRace].state == CacheSlotState::Empty);
    assert(!c.lookupAll(808, 8, slots, nPages));

    // Huge write (> half cache) invalidates everything cleanly.
    c.invalidateRange(0, uint64_t(kCacheSlots) * kCacheSectorsPerPage);
    assert(c.validCount == 0);

    // 2-way LRU eviction & pin protection: find 3 distinct pages hashing to the same set.
    std::vector<uint64_t> col;
    uint32_t targetSet = cacheHashPage(1);
    for (uint64_t p = 1; col.size() < 3 && p < 1000000; ++p) {
        if (cacheHashPage(p) == targetSet) col.push_back(p);
    }
    assert(col.size() == 3);
    ep = c.writeEpoch;
    for (int i = 0; i < 2; ++i) {
        int32_t s = c.beginFill(col[i], ep);
        assert(s >= 0);
        assert(c.finishFill(s, col[i], ep, true));
    }
    // Pin both ways: eviction must be skipped cleanly.
    int32_t pinA[kCacheMaxReadPages] = {}, pinB[kCacheMaxReadPages] = {};
    uint32_t nA = 0, nB = 0;
    assert(c.lookupAll(col[0] * 8, 8, pinA, nA) && nA == 1);
    assert(c.lookupAll(col[1] * 8, 8, pinB, nB) && nB == 1);
    assert(c.beginFill(col[2], ep) < 0);
    c.unpinSlots(pinA, nA);
    c.unpinSlots(pinB, nB);
    // Touch col[0] so col[1] becomes LRU.
    assert(c.lookupAll(col[0] * 8, 8, slots, nPages));
    c.unpinSlots(slots, nPages);
    int32_t sEvict = c.beginFill(col[2], ep);
    assert(sEvict >= 0 && c.finishFill(sEvict, col[2], ep, true));
    assert(c.lookupAll(col[0] * 8, 8, slots, nPages));
    c.unpinSlots(slots, nPages);
    assert(!c.lookupAll(col[1] * 8, 8, slots, nPages));
    assert(c.lookupAll(col[2] * 8, 8, slots, nPages));
    c.unpinSlots(slots, nPages);

    // Wake op log & reset.
    c.beginWakeWindow();
    c.recordWakeOp('H', 800, 8);
    c.recordWakeOp('M', 900, 16);
    c.recordWakeOp('W', 1000, 8);
    c.recordWakeOp('U', 1200, 600);
    assert(c.wakeHits == 1 && c.wakeMisses == 1 && c.wakeWritesCur == 1 && c.wakeUncachedCur == 1);
    assert(c.wakeLogCount == 4 && c.wakeHitBytes == 4096);
    c.beginWakeWindow();
    assert(c.wakeLogCount == 0 && c.wakeHits == 0 && c.hits == 1);

    puts("PROXY_CORE_HOST_PASS");
    return 0;
}
