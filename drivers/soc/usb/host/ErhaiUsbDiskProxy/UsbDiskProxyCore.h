// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable identity verification (GPT CRC32 + APFS NXSB Fletcher-64 + inquiry strings) and
// sleep/VBUS-cut state machine for ErhaiUsbDiskProxy. No IOKit dependencies; host-tested.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace erhaiusbproxy {

constexpr size_t kMaxPartitions = 16;
constexpr size_t kMaxApfsContainers = 8;
constexpr size_t kMaxStr = 64;
constexpr size_t kMaxRev = 16;
constexpr size_t kGptEntryBytes = 128;
constexpr uint32_t kApfsMagic = 0x4253584eu;     // "NXSB" little-endian at offset 0x20
constexpr uint32_t kApfsTypeNxsb = 0x1u;
constexpr uint32_t kApfsDefaultBlock = 4096u;
constexpr uint32_t kApfsMaxDescScan = 64u;       // bounded descriptor ring scan

// Apple APFS partition type GUID (mixed-endian on-disk GPT encoding):
// 7C3457EF-0000-11AA-AA11-00306543ECAC
constexpr uint8_t kApfsTypeGuid[16] = {
    0xef, 0x57, 0x34, 0x7c, 0x00, 0x00, 0xaa, 0x11,
    0xaa, 0x11, 0x00, 0x30, 0x65, 0x43, 0xec, 0xac,
};

inline uint16_t rd16le(const uint8_t *p) { return uint16_t(p[0]) | (uint16_t(p[1]) << 8); }
inline uint32_t rd32le(const uint8_t *p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
inline uint64_t rd64le(const uint8_t *p) {
    return uint64_t(rd32le(p)) | (uint64_t(rd32le(p + 4)) << 32);
}

inline uint32_t crc32Update(uint32_t crc, const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b)
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xedb88320u) : (crc >> 1);
    }
    return crc;
}

inline uint32_t crc32(const uint8_t *data, size_t len) {
    return ~crc32Update(0xffffffffu, data, len);
}

// APFS Fletcher-64 checksum (Apple File System Reference): words [2..N) summed mod (2^32-1).
inline uint64_t apfsFletcher64(const uint8_t *block, size_t blockSize) {
    if (blockSize < 16 || (blockSize & 3u) != 0) return ~0ull;
    uint64_t sum1 = 0, sum2 = 0;
    const size_t words = blockSize / 4;
    for (size_t i = 2; i < words; ++i) {
        sum1 = (sum1 + rd32le(block + i * 4)) % 0xffffffffull;
        sum2 = (sum2 + sum1) % 0xffffffffull;
    }
    const uint64_t chk1 = 0xffffffffull - ((sum1 + sum2) % 0xffffffffull);
    const uint64_t chk2 = 0xffffffffull - ((sum1 + chk1) % 0xffffffffull);
    return (chk2 << 32) | chk1;
}

inline bool guidIsZero(const uint8_t g[16]) {
    uint8_t acc = 0;
    for (int i = 0; i < 16; ++i) acc |= g[i];
    return acc == 0;
}

inline void copyStr(char *dst, size_t cap, const char *src) {
    if (!cap) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t i = 0;
    while (i + 1 < cap && src[i] != '\0') { dst[i] = src[i]; ++i; }
    dst[i] = '\0';
}

struct PartInfo {
    uint8_t typeGuid[16];
    uint8_t uniqueGuid[16];
    uint64_t firstLba;
    uint64_t lastLba;
};

struct ApfsInfo {
    uint8_t partIndex;
    uint8_t uuid[16];
    uint32_t blockSize;
    uint64_t xid;
    uint64_t nextOid;
    uint64_t nextXid;
};

struct DiskIdentity {
    uint32_t blockSize = 0;
    uint64_t totalBlocks = 0;
    uint8_t diskGuid[16] = {};
    uint8_t partCount = 0;
    PartInfo parts[kMaxPartitions] = {};
    uint8_t apfsCount = 0;
    ApfsInfo apfs[kMaxApfsContainers] = {};
    char vendor[kMaxStr] = {};
    char product[kMaxStr] = {};
    char revision[kMaxRev] = {};
    char serial[kMaxStr] = {};
};

struct GptLayout {
    uint64_t entryLba = 0;
    uint32_t entryCount = 0;
    uint32_t entrySize = 0;
    uint32_t entriesCrc = 0;
    uint8_t diskGuid[16] = {};
};

// Parse and CRC-verify primary GPT header (LBA 1). Returns false on bad signature, size, or header CRC.
inline bool parseGptHeader(const uint8_t *hdr, size_t len, uint64_t totalBlocks, GptLayout &out) {
    if (!hdr || len < 92) return false;
    static const uint8_t kSig[8] = {'E', 'F', 'I', ' ', 'P', 'A', 'R', 'T'};
    if (memcmp(hdr, kSig, 8) != 0) return false;
    const uint32_t hdrSize = rd32le(hdr + 12);
    if (hdrSize < 92 || hdrSize > len) return false;
    const uint32_t wantCrc = rd32le(hdr + 16);
    uint32_t crc = 0xffffffffu;
    crc = crc32Update(crc, hdr, 16);
    static const uint8_t kZero[4] = {};
    crc = crc32Update(crc, kZero, 4);
    crc = crc32Update(crc, hdr + 20, hdrSize - 20);
    if (~crc != wantCrc) return false;
    if (rd64le(hdr + 24) != 1) return false;
    const uint64_t entryLba = rd64le(hdr + 72);
    const uint32_t entryCount = rd32le(hdr + 80);
    const uint32_t entrySize = rd32le(hdr + 84);
    if (entrySize < kGptEntryBytes || entrySize > 512 || entryCount == 0 || entryCount > 1024) return false;
    if (entryLba < 2 || entryLba >= totalBlocks) return false;
    out.entryLba = entryLba;
    out.entryCount = entryCount;
    out.entrySize = entrySize;
    out.entriesCrc = rd32le(hdr + 88);
    memcpy(out.diskGuid, hdr + 56, 16);
    return true;
}

// Verify GPT entries CRC32 and populate DiskIdentity.parts[] (up to kMaxPartitions non-empty entries).
inline bool parseGptEntries(const GptLayout &layout, const uint8_t *entries, size_t entriesBytes,
                            uint32_t blockSize, uint64_t totalBlocks, DiskIdentity &out) {
    const size_t need = size_t(layout.entryCount) * size_t(layout.entrySize);
    if (!entries || entriesBytes < need) return false;
    if (crc32(entries, need) != layout.entriesCrc) return false;
    out.blockSize = blockSize;
    out.totalBlocks = totalBlocks;
    memcpy(out.diskGuid, layout.diskGuid, 16);
    out.partCount = 0;
    for (uint32_t i = 0; i < layout.entryCount; ++i) {
        const uint8_t *e = entries + size_t(i) * size_t(layout.entrySize);
        if (guidIsZero(e)) continue;
        if (out.partCount >= kMaxPartitions) return false;
        PartInfo &p = out.parts[out.partCount++];
        memcpy(p.typeGuid, e, 16);
        memcpy(p.uniqueGuid, e + 16, 16);
        p.firstLba = rd64le(e + 32);
        p.lastLba = rd64le(e + 40);
        if (p.firstLba == 0 || p.lastLba < p.firstLba || p.lastLba >= totalBlocks) return false;
    }
    return out.partCount > 0;
}

inline bool isApfsPartition(const PartInfo &p) {
    return memcmp(p.typeGuid, kApfsTypeGuid, 16) == 0;
}

// Verify an APFS NXSB superblock (Block 0 or checkpoint descriptor) with Fletcher-64.
// References: Apple File System Reference nx_superblock_t (o_cksum@0, o_xid@16, o_type@24,
// nx_magic@32, nx_block_size@36, nx_uuid@72, nx_next_oid@88, nx_next_xid@96,
// nx_xp_desc_blocks@104, nx_xp_desc_base@112).
inline bool parseApfsNxsb(const uint8_t *blk, size_t len, uint8_t partIndex, ApfsInfo &out,
                          uint32_t *descBlocksOut = nullptr, uint64_t *descBaseOut = nullptr) {
    if (!blk || len < 128) return false;
    if (rd32le(blk + 32) != kApfsMagic) return false;
    if ((rd32le(blk + 24) & 0xffffu) != kApfsTypeNxsb) return false;
    const uint32_t bs = rd32le(blk + 36);
    if (bs < 512 || bs > len || (bs & (bs - 1u)) != 0) return false;
    if (apfsFletcher64(blk, bs) != rd64le(blk)) return false;
    out.partIndex = partIndex;
    memcpy(out.uuid, blk + 72, 16);
    out.blockSize = bs;
    out.xid = rd64le(blk + 16);
    out.nextOid = rd64le(blk + 88);
    out.nextXid = rd64le(blk + 96);
    if (descBlocksOut) *descBlocksOut = rd32le(blk + 104);
    if (descBaseOut) *descBaseOut = rd64le(blk + 112);
    return true;
}

inline void updateLatestApfs(ApfsInfo &cur, const uint8_t *blk, size_t len) {
    ApfsInfo cand = {};
    if (parseApfsNxsb(blk, len, cur.partIndex, cand) &&
        memcmp(cand.uuid, cur.uuid, 16) == 0 &&
        cand.blockSize == cur.blockSize &&
        cand.xid > cur.xid) {
        cur = cand;
    }
}

// Strict equality check before allowing any queued writes to reach a re-enumerated backend.
// Non-empty strings saved before sleep must match identically.
inline bool matchesIdentity(const DiskIdentity &saved, const DiskIdentity &cand, const char **why) {
    auto fail = [&](const char *m) { if (why) *why = m; return false; };
    if (saved.blockSize == 0 || saved.totalBlocks == 0 || saved.partCount == 0)
        return fail("saved identity incomplete");
    if (saved.blockSize != cand.blockSize) return fail("block size mismatch");
    if (saved.totalBlocks != cand.totalBlocks) return fail("total blocks mismatch");
    if (memcmp(saved.diskGuid, cand.diskGuid, 16) != 0) return fail("GPT disk GUID mismatch");
    if (saved.partCount != cand.partCount) return fail("partition count mismatch");
    for (uint8_t i = 0; i < saved.partCount; ++i) {
        const PartInfo &a = saved.parts[i], &b = cand.parts[i];
        if (memcmp(a.typeGuid, b.typeGuid, 16) != 0 ||
            memcmp(a.uniqueGuid, b.uniqueGuid, 16) != 0 ||
            a.firstLba != b.firstLba || a.lastLba != b.lastLba)
            return fail("GPT partition entry mismatch");
    }
    if (saved.apfsCount == 0 || saved.apfsCount != cand.apfsCount)
        return fail("APFS container count mismatch");
    for (uint8_t i = 0; i < saved.apfsCount; ++i) {
        const ApfsInfo &a = saved.apfs[i], &b = cand.apfs[i];
        if (a.partIndex != b.partIndex || memcmp(a.uuid, b.uuid, 16) != 0 ||
            a.blockSize != b.blockSize || a.xid != b.xid ||
            a.nextOid != b.nextOid || a.nextXid != b.nextXid)
            return fail("APFS container identity/xid mismatch");
    }
    if (saved.vendor[0] && strcmp(saved.vendor, cand.vendor) != 0) return fail("vendor string mismatch");
    if (saved.product[0] && strcmp(saved.product, cand.product) != 0) return fail("product string mismatch");
    if (saved.serial[0] && strcmp(saved.serial, cand.serial) != 0) return fail("serial string mismatch");
    if (why) *why = "";
    return true;
}

// Sleep / VBUS-cut state machine. No I/O is dispatched directly unless state == Online.
class ProxyStateMachine {
public:
    enum class State : uint8_t {
        Online,
        Freezing,
        Syncing,
        Suspended,
        Verifying,
        Replaying,
        BlockedMismatch,
        BlockedTimeout,
    };

    State state = State::Online;
    uint32_t inFlight = 0;
    uint32_t queued = 0;
    bool expectDisconnect = false;
    bool syncOk = false;
    uint32_t rebinds = 0;
    uint32_t rejections = 0;
    uint32_t mismatches = 0;

    bool maySubmitDirect() const { return state == State::Online && inFlight < 512; }
    bool isBlocked() const { return state == State::BlockedMismatch || state == State::BlockedTimeout; }
    bool mayQueue() const {
        return state == State::Freezing || state == State::Syncing ||
               state == State::Suspended || state == State::Verifying || state == State::Replaying;
    }
    bool isReadyForVbusCut() const { return state == State::Suspended && syncOk && inFlight == 0; }

    bool beginFreeze() {
        if (state != State::Online) return false;
        state = State::Freezing;
        syncOk = false;
        expectDisconnect = false;
        return true;
    }
    bool startSync() {
        if (state != State::Freezing || inFlight != 0) return false;
        state = State::Syncing;
        return true;
    }
    bool finishSync(bool ok) {
        if (state != State::Syncing) return false;
        syncOk = ok;
        if (!ok) {
            state = State::Replaying;
            return false;
        }
        expectDisconnect = true;
        state = State::Suspended;
        return true;
    }
    void abortFreeze() {
        if (state == State::Freezing || state == State::Syncing) {
            expectDisconnect = false;
            syncOk = false;
            state = State::Replaying;
        }
    }
    bool onUnexpectedDisconnect() {
        if (expectDisconnect) {
            expectDisconnect = false;
            return true;  // expected VBUS cut
        }
        if (state == State::Online || state == State::Replaying) {
            state = State::Suspended;
            syncOk = false;
            return false;
        }
        return false;
    }
    bool beginVerify() {
        if (state != State::Suspended && state != State::BlockedMismatch && state != State::BlockedTimeout)
            return false;
        state = State::Verifying;
        return true;
    }
    bool finishVerify(bool matched) {
        if (state != State::Verifying) return false;
        if (!matched) {
            ++mismatches;
            state = State::BlockedMismatch;
            return false;
        }
        ++rebinds;
        syncOk = false;
        expectDisconnect = false;
        state = State::Replaying;
        return true;
    }
    void markTimeout() {
        if (state == State::Suspended || state == State::Verifying)
            state = State::BlockedTimeout;
    }
    void finishReplay() {
        if (state == State::Replaying && queued == 0)
            state = State::Online;
    }
};

}  // namespace erhaiusbproxy
