#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
import hashlib
import importlib.util
import struct
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
_SPEC = importlib.util.spec_from_file_location('fast_scsi_poll', REPO / 'tools/build-support/fast-scsi-poll.py')
MOD = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(MOD)


def build_synthetic_kc(sbc_text, proxy_text, sbc_vm=0xFFFFFFE00AE1FDD0, proxy_vm=0xFFFFFFE00ABE6E70):
    def macho(vm, sz, fo):
        seg = struct.pack('<II16sQQQQIIII', 0x19, 72, b'__TEXT_EXEC'.ljust(16, b'\0'),
                          vm, sz, fo, sz, 5, 5, 0, 0)
        hdr = struct.pack('<IIIIIIII', 0xFEEDFACF, 0x0100000C, 0, 2, 1, len(seg), 0, 0)
        return hdr + seg

    def fileset_cmd(bundle, vm, fo):
        name = bundle.encode() + b'\0'
        size = (32 + len(name) + 7) & ~7
        body = struct.pack('<QQII', vm, fo, 32, 0) + name
        return struct.pack('<II', 0x80000035, size) + body + bytes(size - 8 - len(body))

    entries = [
        (MOD.SBC_BUNDLE, sbc_vm, 0x1000, len(sbc_text), sbc_text),
        (MOD.PROXY_BUNDLE, proxy_vm, 0x20000, len(proxy_text), proxy_text),
    ]
    cmds = b''
    for idx, (bundle, vm, fo, _sz, _blob) in enumerate(entries):
        cmds += fileset_cmd(bundle, vm, fo + 0x100 * idx)
    buf = bytearray(0x40000)
    struct.pack_into('<IIIIIIII', buf, 0, 0xFEEDFACF, 0x0100000C, 0, 2, len(entries), len(cmds), 0, 0)
    buf[32:32 + len(cmds)] = cmds
    for idx, (_bundle, vm, fo, sz, blob) in enumerate(entries):
        kh_fo = fo + 0x100 * idx
        text_fo = fo + 0x1000
        mh = macho(vm, sz, text_fo)
        buf[kh_fo:kh_fo + len(mh)] = mh
        buf[text_fo:text_fo + sz] = blob
    return bytes(buf)


def make_sbc_text(bad_ctx=False):
    sz = MOD.SITE_OFFSET_IN_SBC_TEXT + 0x100
    b = bytearray(sz)
    off = MOD.SITE_OFFSET_IN_SBC_TEXT
    before = b'\x11' * 8 if bad_ctx else MOD.CONTEXT_BEFORE
    b[off - 8:off] = before
    struct.pack_into('<I', b, off, MOD.OLD_INSN)
    b[off + 4:off + 12] = MOD.CONTEXT_AFTER
    return bytes(b)


class FastScsiPollTests(unittest.TestCase):
    def setUp(self):
        self.orig_pin = MOD.PINNED_SBC_TEXT_SHA256
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)

    def tearDown(self):
        MOD.PINNED_SBC_TEXT_SHA256 = self.orig_pin
        self.tmp.cleanup()

    def test_patches_valid_site_and_decodes_exact_bl(self):
        sbc_text = make_sbc_text()
        proxy_text = b'\0' * 0x40 + MOD.LEAF_INSNS + b'\0' * 0x20
        MOD.PINNED_SBC_TEXT_SHA256 = hashlib.sha256(sbc_text).hexdigest()
        kc = self.dir / 'kc.bin'
        kc.write_bytes(build_synthetic_kc(sbc_text, proxy_text))
        self.assertTrue(MOD.patch_collection(kc))
        out = kc.read_bytes()
        site_fo = 0x2000 + MOD.SITE_OFFSET_IN_SBC_TEXT
        site_vm = 0xFFFFFFE00AE1FDD0 + MOD.SITE_OFFSET_IN_SBC_TEXT
        leaf_vm = 0xFFFFFFE00ABE6E70 + 0x40
        insn = struct.unpack_from('<I', out, site_fo)[0]
        self.assertEqual(MOD.decode_bl(site_vm, insn), leaf_vm)

    def test_wrong_sha_skips_cleanly(self):
        sbc_text = make_sbc_text()
        kc = self.dir / 'kc.bin'
        orig = build_synthetic_kc(sbc_text, MOD.LEAF_INSNS)
        kc.write_bytes(orig)
        self.assertFalse(MOD.patch_collection(kc))
        self.assertEqual(kc.read_bytes(), orig)

    def test_bad_context_refused(self):
        sbc_text = make_sbc_text(bad_ctx=True)
        MOD.PINNED_SBC_TEXT_SHA256 = hashlib.sha256(sbc_text).hexdigest()
        kc = self.dir / 'kc.bin'
        kc.write_bytes(build_synthetic_kc(sbc_text, MOD.LEAF_INSNS))
        with self.assertRaises(ValueError):
            MOD.patch_collection(kc)

    def test_missing_or_duplicate_leaf_refused(self):
        sbc_text = make_sbc_text()
        MOD.PINNED_SBC_TEXT_SHA256 = hashlib.sha256(sbc_text).hexdigest()
        for proxy_text in (b'\0' * 0x40, MOD.LEAF_INSNS * 2):
            kc = self.dir / 'kc.bin'
            kc.write_bytes(build_synthetic_kc(sbc_text, proxy_text))
            with self.assertRaises(ValueError):
                MOD.patch_collection(kc)

    def test_bl_out_of_range_refused(self):
        with self.assertRaises(ValueError):
            MOD.encode_bl(0xFFFFFFE00AE2D7E4, 0xFFFFFFE01AE2D7E4)


if __name__ == '__main__':
    unittest.main()
