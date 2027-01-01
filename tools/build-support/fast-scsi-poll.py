#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Shorten IOSCSIBlockCommandsDevice's initial fixed-disk media poll delay (1000 -> 20 ms).

Apple's EnablePolling() delays the very first TEST_UNIT_READY by 1000 ms on every attach
(and after every VBUS-cut wake). This post-link step replaces only the literal `mov w0, #1000`
with a direct `bl` to ErhaiUsbDiskProxy's 9-instruction leaf `_erhai_scsi_poll_delay_ms`, which
returns 20 ms only when fMediaIsRemovable == 0 and fPollingMode == 1 (keeping removable media
and SD card readers at stock 1000 ms).

No Apple bytes are stored here: the site is pinned by IOSCSIBlockCommandsDevice's __TEXT_EXEC
SHA-256 and exact instruction context. Unrecognized macOS builds warn and pass through unchanged.
"""
import hashlib
import os
import struct
import sys
from pathlib import Path

SBC_BUNDLE = 'com.apple.iokit.IOSCSIBlockCommandsDevice'
PROXY_BUNDLE = 'org.erhai.driver.ErhaiUsbDiskProxy'

# macOS 27.3.1 (26C91) IOSCSIBlockCommandsDevice __TEXT_EXEC
PINNED_SBC_TEXT_SHA256 = '1f5586028f6d57299da1ab7d5037bd3eb49fe7999be68777b28d3dba1436b339'
SITE_OFFSET_IN_SBC_TEXT = 0xDA14  # EnablePolling()+0x58
OLD_INSN = 0x52807D00             # mov w0, #1000
CONTEXT_BEFORE = struct.pack('<II', 0xD73F0910, 0x910023E2)  # blraa x8, x16; add x2, sp, #8
CONTEXT_AFTER = struct.pack('<II', 0x52884801, 0x72A001E1)   # mov w1, #0x4240; movk w1, #0xf, lsl #16

# Exact 9-instruction leaf emitted by ErhaiUsbDiskProxy.cpp
LEAF_INSNS = struct.pack(
    '<9I',
    0xD503245F,  # bti c
    0x3943C660,  # ldrb w0, [x19, #241]
    0x350000A0,  # cbnz w0, +0x14
    0xB9410A60,  # ldr w0, [x19, #264]
    0x7100041F,  # cmp w0, #1
    0x52800280,  # mov w0, #20
    0x54000040,  # b.eq +0x08
    0x52807D00,  # mov w0, #1000
    0xD65F03C0,  # ret
)

MAX_BL_DELTA = 128 * 1024 * 1024


def find_fileset_text_exec(data, bundle_id):
    if len(data) < 32 or struct.unpack_from('<I', data, 0)[0] != 0xFEEDFACF:
        raise ValueError('expected thin 64-bit Mach-O kernel collection')
    ncmds = struct.unpack_from('<I', data, 16)[0]
    at = 32
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from('<II', data, at)
        if cmd == 0x80000035:  # LC_FILESET_ENTRY
            _vmaddr, fileoff, str_off, _res = struct.unpack_from('<QQII', data, at + 8)
            name_at = at + str_off
            name_end = data.index(b'\0', name_at)
            if bytes(data[name_at:name_end]).decode('ascii', 'replace') == bundle_id:
                kncmds = struct.unpack_from('<I', data, fileoff + 16)[0]
                kat = fileoff + 32
                for _ in range(kncmds):
                    kcmd, ksize = struct.unpack_from('<II', data, kat)
                    if kcmd == 0x19:  # LC_SEGMENT_64
                        segname = bytes(data[kat + 8:kat + 24]).rstrip(b'\0')
                        if segname == b'__TEXT_EXEC':
                            vm, _vmsz, fo, fsz = struct.unpack_from('<QQQQ', data, kat + 24)
                            return vm, fo, fsz
                    kat += ksize
                raise ValueError(f'{bundle_id}: missing __TEXT_EXEC segment')
        at += cmdsize
    return None


def encode_bl(pc, target):
    delta = target - pc
    if delta % 4 != 0 or delta < -MAX_BL_DELTA or delta >= MAX_BL_DELTA:
        raise ValueError(f'BL out of range: pc={pc:#x} target={target:#x} delta={delta:#x}')
    return 0x94000000 | ((delta >> 2) & 0x03FFFFFF)


def decode_bl(pc, insn):
    if (insn & 0xFC000000) != 0x94000000:
        raise ValueError(f'not a BL instruction: {insn:#010x}')
    imm = insn & 0x03FFFFFF
    if imm & 0x02000000:
        imm -= 0x04000000
    return pc + imm * 4


def patch_collection(kc_path, out_path=None):
    kc_path = Path(kc_path)
    data = bytearray(kc_path.read_bytes())
    sbc = find_fileset_text_exec(data, SBC_BUNDLE)
    if sbc is None:
        print(f'fast-scsi-poll: {SBC_BUNDLE} absent; skipped')
        return False
    sbc_vm, sbc_fo, sbc_sz = sbc
    sbc_hash = hashlib.sha256(data[sbc_fo:sbc_fo + sbc_sz]).hexdigest()
    if sbc_hash != PINNED_SBC_TEXT_SHA256:
        print(f'fast-scsi-poll: WARNING: {SBC_BUNDLE} __TEXT_EXEC sha256 {sbc_hash} != {PINNED_SBC_TEXT_SHA256}; skipped')
        return False

    site_fo = sbc_fo + SITE_OFFSET_IN_SBC_TEXT
    site_vm = sbc_vm + SITE_OFFSET_IN_SBC_TEXT
    if site_fo + 12 > sbc_fo + sbc_sz or site_fo < sbc_fo + 8:
        raise ValueError('fast-scsi-poll: patch site outside __TEXT_EXEC')
    if bytes(data[site_fo - 8:site_fo]) != CONTEXT_BEFORE:
        raise ValueError('fast-scsi-poll: EnablePolling context before site differs')
    if struct.unpack_from('<I', data, site_fo)[0] != OLD_INSN:
        raise ValueError('fast-scsi-poll: expected mov w0, #1000 at EnablePolling()+0x58')
    if bytes(data[site_fo + 4:site_fo + 12]) != CONTEXT_AFTER:
        raise ValueError('fast-scsi-poll: EnablePolling context after site differs')

    proxy = find_fileset_text_exec(data, PROXY_BUNDLE)
    if proxy is None:
        print(f'fast-scsi-poll: WARNING: {PROXY_BUNDLE} absent; skipped')
        return False
    proxy_vm, proxy_fo, proxy_sz = proxy
    proxy_text = bytes(data[proxy_fo:proxy_fo + proxy_sz])
    count = proxy_text.count(LEAF_INSNS)
    if count != 1:
        raise ValueError(f'fast-scsi-poll: expected 1 _erhai_scsi_poll_delay_ms leaf in {PROXY_BUNDLE}, found {count}')
    leaf_off = proxy_text.index(LEAF_INSNS)
    leaf_vm = proxy_vm + leaf_off

    bl_insn = encode_bl(site_vm, leaf_vm)
    assert decode_bl(site_vm, bl_insn) == leaf_vm
    struct.pack_into('<I', data, site_fo, bl_insn)

    dst = Path(out_path) if out_path else kc_path
    tmp = dst.with_name(dst.name + '.new')
    tmp.write_bytes(data)
    os.replace(tmp, dst)
    print(f'fast-scsi-poll: patched {SBC_BUNDLE} EnablePolling()+0x58 ({site_vm:#x}) -> '
          f'bl {leaf_vm:#x} ({bl_insn:#010x})')
    return True


if __name__ == '__main__':
    if len(sys.argv) not in (2, 3):
        raise SystemExit('usage: fast-scsi-poll.py KC.bin [OUT.bin]')
    try:
        patch_collection(sys.argv[1], sys.argv[2] if len(sys.argv) == 3 else None)
    except (OSError, ValueError) as err:
        raise SystemExit(str(err)) from None
