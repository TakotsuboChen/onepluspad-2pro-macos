// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <vector>
#include "UsbDiskProxyCore.h"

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

    puts("PROXY_CORE_HOST_PASS");
    return 0;
}
