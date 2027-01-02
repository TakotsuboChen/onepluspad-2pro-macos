#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Shorten IOSCSIArchitectureModelFamily's unconditional post-TUR inquiry sleeps.

After the initial TEST_UNIT_READY during peripheral attach (and after every VBUS-cut wake),
IOSCSIArchitectureModelFamily unconditionally sleeps 100 ms before sending INQUIRY (0x12),
and sleeps 1000 ms between retries if INQUIRY fails. This SHA-256-guarded post-link step
shortens those two literals to 10 ms and 100 ms respectively (preserving all register state
and error/device-type branches).

No Apple bytes are stored here: both sites are pinned by IOSCSIArchitectureModelFamily's
__TEXT_EXEC SHA-256 and exact instruction context. Unrecognized macOS builds warn and pass
through unchanged.
"""
import hashlib
import os
import struct
import sys
from pathlib import Path

SAMF_BUNDLE = 'com.apple.iokit.IOSCSIArchitectureModelFamily'

# macOS 27.3.1 (26C91) IOSCSIArchitectureModelFamily __TEXT_EXEC
PINNED_SAMF_TEXT_SHA256 = '579db531ca1d07559f79a29e3957330917aae1eb4a6bcfbef1156c111b188fe5'

PATCHES = (
    # (name, offset_in_text_exec, old_insn, new_insn, ctx_before, ctx_after)
    (
        'post-tur-sleep',
        0x1151C,
        0x52800C80,  # mov w0, #100
        0x52800140,  # mov w0, #10
        struct.pack('<II', 0x7100101F, 0x540008A0),  # cmp w0, #4; b.eq ...
        struct.pack('<II', 0x9400334F, 0xAA1503E0),  # bl IOSleep; mov x0, x21
    ),
    (
        'inquiry-retry-sleep',
        0x115EC,
        0x52807D00,  # mov w0, #1000
        0x52800C80,  # mov w0, #100
        struct.pack('<II', 0x7100101F, 0x54000220),  # cmp w0, #4; b.eq ...
        struct.pack('<II', 0x9400331B, 0x71000739),  # bl IOSleep; subs w25, w25, #1
    ),
)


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


def patch_collection(kc_path, out_path=None):
    kc_path = Path(kc_path)
    data = bytearray(kc_path.read_bytes())
    samf = find_fileset_text_exec(data, SAMF_BUNDLE)
    if samf is None:
        print(f'fast-scsi-inquiry: {SAMF_BUNDLE} absent; skipped')
        return False
    samf_vm, samf_fo, samf_sz = samf
    samf_hash = hashlib.sha256(data[samf_fo:samf_fo + samf_sz]).hexdigest()
    if samf_hash != PINNED_SAMF_TEXT_SHA256:
        print(f'fast-scsi-inquiry: WARNING: {SAMF_BUNDLE} __TEXT_EXEC sha256 {samf_hash} != {PINNED_SAMF_TEXT_SHA256}; skipped')
        return False

    for name, off, old_insn, new_insn, ctx_before, ctx_after in PATCHES:
        site_fo = samf_fo + off
        if site_fo + 12 > samf_fo + samf_sz or site_fo < samf_fo + 8:
            raise ValueError(f'fast-scsi-inquiry: {name} site outside __TEXT_EXEC')
        if bytes(data[site_fo - 8:site_fo]) != ctx_before:
            raise ValueError(f'fast-scsi-inquiry: {name} context before site differs')
        if struct.unpack_from('<I', data, site_fo)[0] != old_insn:
            raise ValueError(f'fast-scsi-inquiry: {name} expected {old_insn:#010x} at {off:#x}')
        if bytes(data[site_fo + 4:site_fo + 12]) != ctx_after:
            raise ValueError(f'fast-scsi-inquiry: {name} context after site differs')
        struct.pack_into('<I', data, site_fo, new_insn)
        print(f'fast-scsi-inquiry: patched {name} ({samf_vm + off:#x}) {old_insn:#010x} -> {new_insn:#010x}')

    dst = Path(out_path) if out_path else kc_path
    tmp = dst.with_name(dst.name + '.new')
    tmp.write_bytes(data)
    os.replace(tmp, dst)
    return True


if __name__ == '__main__':
    if len(sys.argv) not in (2, 3):
        raise SystemExit('usage: fast-scsi-inquiry.py KC.bin [OUT.bin]')
    try:
        patch_collection(sys.argv[1], sys.argv[2] if len(sys.argv) == 3 else None)
    except (OSError, ValueError) as err:
        raise SystemExit(str(err)) from None
