#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Focused tests for external USB-C NVMe + Slot A/B + official-release-only OTA."""
from contextlib import closing
import io
import json
from pathlib import Path
import runpy
import struct
import sys
import tempfile
import unittest
from unittest import mock
import uuid
import zlib

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / 'tools/installer'))
sys.path.insert(0, str(REPO / 'image'))

import boot_slot
import layout
import tablet


def build_gpt(path: Path, parts, sector=512, total_sectors=1024):
    """Write a minimal valid primary GPT at LBA 1 with entries at LBA 2."""
    buf = bytearray(total_sectors * sector)
    entry_size = 128
    num_entries = 128
    entries = bytearray(num_entries * entry_size)
    for idx, (kind_guid, first_lba, last_lba, name) in enumerate(parts):
        off = idx * entry_size
        entries[off:off + 16] = uuid.UUID(kind_guid).bytes_le
        entries[off + 16:off + 32] = uuid.uuid4().bytes_le
        struct.pack_into('<QQQ', entries, off + 32, first_lba, last_lba, 0)
        encoded = name.encode('utf-16le')[:72]
        entries[off + 56:off + 56 + len(encoded)] = encoded
    entries_crc = zlib.crc32(entries) & 0xFFFFFFFF
    hdr = bytearray(sector)
    hdr[0:8] = b'EFI PART'
    struct.pack_into('<III', hdr, 8, 0x00010000, 92, 0)
    struct.pack_into('<QQQQ', hdr, 24, 1, total_sectors - 1, 34, total_sectors - 34)
    hdr[56:72] = uuid.uuid4().bytes_le
    struct.pack_into('<QIII', hdr, 72, 2, num_entries, entry_size, entries_crc)
    struct.pack_into('<I', hdr, 16, zlib.crc32(hdr[:92]) & 0xFFFFFFFF)
    buf[sector:2 * sector] = hdr
    buf[2 * sector:2 * sector + len(entries)] = entries
    path.write_bytes(buf)


class ExternalOtaTests(unittest.TestCase):
    def test_fork_urls_and_official_releases_only(self):
        fork = 'TakotsuboChen/onepluspad-2pro-macos-external-nvme'
        self.assertIn(fork, tablet.RELEASES_API)
        prebuilt = runpy.run_path(str(REPO / 'tools/build-support/prebuilt.py'))
        self.assertIn(fork, prebuilt['DEFAULT_RELEASE_BASE'])
        self.assertIn(f'github: "{fork}"', (REPO / 'boards/erhai/status-profile.json5').read_text())
        self.assertIn(f'#define REPO_URL "github.com/{fork}"', (REPO / 'boot/installer/ui/ui.c').read_text())

        both = ('PREBUILT-SHA256SUMS', 'installer.img')
        def rel(tag, pre=False, draft=False):
            return dict(tag_name=tag, prerelease=pre, draft=draft,
                        assets=[dict(name=n, browser_download_url=f'https://x/{tag}/{n}') for n in both])
        entries = [rel('v1.2.0', pre=True), rel('v1.1.0', draft=True), rel('v1.0.1')]
        with mock.patch.object(tablet.urllib.request, 'urlopen', return_value=io.BytesIO(json.dumps(entries).encode())):
            got = tablet.latest_release()
        self.assertEqual(got['version'], '1.0.1')

    def test_parse_gpt_apfs_and_crc_check(self):
        with tempfile.TemporaryDirectory() as tmp:
            img = Path(tmp) / 'usb.bin'
            build_gpt(img, [
                (layout.APFS, 2048, 4095, 'iSCPreboot'),
                (layout.APFS, 4096, 8191, 'main'),
            ], sector=512, total_sectors=10000)
            parts = tablet.parse_gpt_apfs(img, sector=512)
            self.assertEqual(parts, [
                (1, 2048 * 512, 2048 * 512),
                (2, 4096 * 512, 4096 * 512),
            ])
            # Corrupt one byte in the entry table -> rejected by CRC32
            data = bytearray(img.read_bytes())
            data[2 * 512 + 40] ^= 0xFF
            img.write_bytes(data)
            self.assertEqual(tablet.parse_gpt_apfs(img, sector=512), [])

    def test_layout_validate_accepts_external_macos(self):
        model = layout.VARIANTS[layout.DEFAULT_MODEL]
        fixed = layout.protected(layout.DEFAULT_MODEL)
        parts = [layout.Partition(p['number'], p['first'], p['last'], p['name'], p['type'], str(uuid.uuid4()).upper())
                 for p in fixed]
        user_start = model['super_last_lba'] + 1
        user_last = user_start + layout.CFG['android_gib'] * layout.GIB // layout.SECTOR - 1
        parts.append(layout.Partition(15, user_start, user_last, 'userdata', layout.ANDROID, str(uuid.uuid4()).upper()))
        esp_start = layout.align(user_last + 1)
        esp_last = esp_start + layout.GIB // layout.SECTOR - 1
        nv_start = esp_last + 1
        nv_last = nv_start + layout.CFG['macos_nvram_mib'] * layout.MIB // layout.SECTOR - 1
        parts.append(layout.Partition(16, esp_start, esp_last, 'macos_esp', layout.EFI, str(uuid.uuid4()).upper()))
        parts.append(layout.Partition(17, nv_start, nv_last, 'macos_nvram', layout.NVRAM, str(uuid.uuid4()).upper()))
        sectors = layout.CFG['disk_sectors']
        tbl = layout.Table(sectors, sectors - 6, str(uuid.uuid4()).upper(), parts)
        self.assertEqual(layout.validate(tbl), 'external-macos')


    def test_boot_slot_marks_slot_b(self):
        sector = 512
        total = 256
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp) / 'ufs.bin'
            buf = bytearray(total * sector)
            entries = bytearray(128 * 128)
            def set_part(idx, first, last, name, attrs):
                off = idx * 128
                entries[off:off + 16] = uuid.uuid4().bytes_le
                entries[off + 16:off + 32] = uuid.uuid4().bytes_le
                struct.pack_into('<QQQ', entries, off + 32, first, last, attrs)
                enc = name.encode('utf-16le')
                entries[off + 56:off + 56 + len(enc)] = enc
            set_part(0, 64, 95, 'boot_a', 0)
            set_part(1, 96, 127, 'boot_b', boot_slot.ACTIVE)
            def write_hdr(lba, other, entry_lba):
                h = bytearray(sector)
                h[0:8] = b'EFI PART'
                struct.pack_into('<III', h, 8, 0x00010000, 92, 0)
                struct.pack_into('<QQQQ', h, 24, lba, other, 34, total - 34)
                h[56:72] = b'\x11' * 16
                struct.pack_into('<QIII', h, 72, entry_lba, 128, 128, zlib.crc32(entries) & 0xFFFFFFFF)
                struct.pack_into('<I', h, 16, zlib.crc32(h[:92]) & 0xFFFFFFFF)
                buf[lba * sector:(lba + 1) * sector] = h
                buf[entry_lba * sector:entry_lba * sector + len(entries)] = entries
            write_hdr(1, total - 1, 2)
            write_hdr(total - 1, 1, total - 33)
            p.write_bytes(buf)
            kept = []
            with closing(boot_slot.Disk(p, sector)) as disk:
                self.assertTrue(boot_slot.mark(disk, (2, 96, 127), kept.append, part_name='boot_b'))
                self.assertFalse(boot_slot.mark(disk, (2, 96, 127), kept.append, part_name='boot_b'))
            self.assertEqual(len(kept), 1)




    def test_plan_external_creates_esp_and_nvram_without_macos_partition(self):
        fixed = [
            layout.Partition(p['number'], p['first'], p['last'], p['name'], p['type'], str(uuid.uuid4()).upper())
            for p in layout.protected(layout.DEFAULT_MODEL)
        ]
        last = layout.CFG['last_usable_lba']
        stock_tbl = layout.Table(
            layout.CFG['disk_sectors'], last, str(uuid.uuid4()).upper(),
            fixed + [layout.Partition(15, fixed[-1].last + 1, last, 'userdata', layout.ANDROID, '')],
        )
        planned = layout.plan_external(stock_tbl)
        names = [p.name for p in planned.parts[14:]]
        self.assertEqual(names, ['userdata', 'macos_esp', 'macos_nvram'])
        self.assertEqual(planned.part('macos_esp').size, layout.GIB)
        self.assertGreater(planned.part('userdata').size, 200 * layout.GIB)
        self.assertEqual(layout.validate(planned), 'external-macos')

    def test_raw_gpt_relocate_updates_primary_and_backup_crc(self):
        import runpy
        import struct
        import zlib
        mod = runpy.run_path(str(REPO / 'tools/build-support/tablet.py'))
        sector = 512
        logical = 24 * (1 << 30)
        # Simulate non-MiB aligned disk (+3 sectors)
        target = logical + 3 * sector
        with tempfile.NamedTemporaryFile(dir='/tmp', delete=False) as tf:
            path = Path(tf.name)
        try:
            # Build minimal sparse file with system_disk.gpt()
            import sys
            sys.path.insert(0, str(REPO / 'image'))
            import system_disk
            with open(path, 'wb') as f:
                f.truncate(target)
                for off, data in system_disk.gpt(logical):
                    f.seek(off)
                    f.write(data)
            mod['_write_raw_gpt_size'](str(path), target, logical)
            with open(path, 'rb') as f:
                mbr = f.read(sector)
                self.assertEqual(struct.unpack_from('<I', mbr, 458)[0], target // sector - 1)
                hdr = f.read(sector)
                hsize, hcrc = struct.unpack_from('<II', hdr, 12)
                backup_lba = struct.unpack_from('<Q', hdr, 32)[0]
                self.assertEqual(backup_lba, target // sector - 1)
                chk = bytearray(hdr[:hsize]); chk[16:20] = bytes(4)
                self.assertEqual(zlib.crc32(chk) & 0xFFFFFFFF, hcrc)
                f.seek(backup_lba * sector)
                bhdr = f.read(sector)
                self.assertEqual(bhdr[:8], b'EFI PART')
                bchk = bytearray(bhdr[:hsize]); bchk[16:20] = bytes(4)
                self.assertEqual(zlib.crc32(bchk) & 0xFFFFFFFF, struct.unpack_from('<I', bhdr, 16)[0])
            self.assertIsNotNone(tablet.read_gpt_guid(path))
        finally:
            path.unlink(missing_ok=True)

    def test_external_system_view_uses_disk_window(self):
        import system_disk
        dummy = tablet.TabletInstaller.__new__(tablet.TabletInstaller)
        dummy.external_macos = dict(device='/dev/sdg2')
        dummy.channel = mock.Mock()
        seen = {}
        class FakeTxn:
            def __init__(self, source):
                seen['has_read'] = callable(getattr(source, 'read', None))
                seen['data'] = source.read([0])[0]
                self.old_xid = 42
        fake_tools = mock.Mock(Transaction=FakeTxn)
        with tempfile.NamedTemporaryFile(delete=False) as tf:
            tf.write(b'NXSB' + bytes(system_disk.PAGE - 4))
            img = Path(tf.name)
        try:
            dummy.channel.path.return_value = img
            with mock.patch.object(system_disk, 'volume_tools', return_value=fake_tools), \
                 mock.patch.object(system_disk, 'volumes_of', return_value={0: (1, 'AA')}):
                xid, vols = dummy.external_system_view()
            self.assertTrue(seen['has_read'])
            self.assertEqual(seen['data'][:4], b'NXSB')
            self.assertEqual((xid, vols), (42, {0: (1, 'AA')}))
        finally:
            img.unlink(missing_ok=True)

if __name__ == '__main__':
    unittest.main()
