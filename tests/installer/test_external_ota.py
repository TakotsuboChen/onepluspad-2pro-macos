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
import types
import unittest
from unittest import mock
import uuid
import zlib

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / 'tools/installer'))
sys.path.insert(0, str(REPO / 'image'))

import boot_slot
import layout
import setup_server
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
        fork = 'TakotsuboChen/onepluspad-2pro-macos-ext'
        self.assertIn(fork, tablet.RELEASES_API)
        prebuilt = runpy.run_path(str(REPO / 'tools/build-support/prebuilt.py'))
        self.assertIn(fork, prebuilt['DEFAULT_RELEASE_BASE'])
        self.assertIn(f'github: "{fork}"', (REPO / 'boards/erhai/status-profile.json5').read_text())
        self.assertIn(f'#define REPO_URL "github.com/{fork}"', (REPO / 'boot/installer/ui/ui.c').read_text())

        def rel(tag, pre=False, draft=False):
            return dict(tag_name=tag, prerelease=pre, draft=draft,
                        assets=[dict(name='installer.img', browser_download_url=f'https://x/{tag}/installer.img',
                                     digest='sha256:' + 'a' * 64)])
        entries = [rel('v26.12.2', pre=True), rel('v26.12.3', draft=True), rel('v26.12.1'), rel('v1.1.0')]
        with mock.patch.object(tablet.urllib.request, 'urlopen', return_value=io.BytesIO(json.dumps(entries).encode())):
            got = tablet.latest_release()
        self.assertEqual(got['version'], '26.12.1')
        self.assertFalse(got['prerelease'])
        with mock.patch.object(tablet.urllib.request, 'urlopen', return_value=io.BytesIO(json.dumps(entries).encode())):
            got_pre = tablet.latest_release(include_prerelease=True)
        self.assertEqual(got_pre['version'], '26.12.2')
        self.assertTrue(got_pre['prerelease'])
        self.assertIsNone(tablet.parse_version('v1.1.0-ext.1'))

    def test_setup_server_include_prerelease_toggle(self):
        seen = []
        def fake_latest(include_prerelease=False):
            seen.append(include_prerelease)
            if include_prerelease:
                return dict(version='26.12.2', tag='v26.12.2', prerelease=True,
                            image_url='https://x/v26.12.2/installer.img', sha256='a' * 64)
            return dict(version='26.12.1', tag='v26.12.1', prerelease=False,
                        image_url='https://x/v26.12.1/installer.img', sha256='a' * 64)
        with tempfile.TemporaryDirectory() as tmp:
            sent = []
            net = Path(tmp) / 'erhai-net'
            net.write_text('#!/bin/sh\necho \'{"state":"COMPLETED","ip":"10.0.0.2"}\'\n')
            net.chmod(0o755)
            class StubProbe:
                def __init__(self, mode, **kw):
                    self.mode = mode
                    self.external_macos = None
                    self.table = types.SimpleNamespace(parts=[], sectors=0)
                    self.model = {'name': 'erhai'}
                def cleanup(self): pass
                def connect(self): pass
                def installed_layout(self): return 'android-macos'
                def read_esp(self): return dict(version=dict(version='26.12.1', macos='27.3.1 (26C91)'), state={})
                def power(self): return 80, True
                def modes(self, esp): return ['update']
                def boot_choices(self, esp, systems): return None
                def assembly(self): return {'RELAYS': ()}
                def path(self, p): return Path(tmp) / 'missing'
            srv = setup_server.Server(lambda line: sent.append(json.loads(line)), installer=StubProbe, net=str(net),
                               release=dict(version='26.12.1', macos='27.3.1 (26C91)'),
                               mark=lambda: None, latest_release=fake_latest)
            srv.start()
            self.assertFalse(sent[-1]['include_prerelease'])
            srv.handle(dict(action='check_update'))
            srv.checking.join(5)
            self.assertEqual(seen, [False])
            self.assertEqual(sent[-1]['update_check']['state'], 'up_to_date')
            srv.handle(dict(action='include_prerelease', value=True))
            self.assertTrue(sent[-1]['include_prerelease'])
            srv.handle(dict(action='check_update'))
            srv.checking.join(5)
            self.assertEqual(seen, [False, True])
            self.assertEqual(sent[-1]['screen'], 'confirm')
            self.assertEqual(sent[-1]['target_version'], '26.12.2')
            self.assertTrue(sent[-1]['target_prerelease'])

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
                my_lba, backup_lba, first_usable, last_usable = struct.unpack_from('<QQQQ', hdr, 24)
                entry_lba = struct.unpack_from('<Q', hdr, 72)[0]
                num_entries, entry_size = struct.unpack_from('<II', hdr, 80)
                table_sectors = (num_entries * entry_size + sector - 1) // sector
                target_sectors = target // sector
                expected_backup_entry = target_sectors - 1 - table_sectors
                expected_last_usable = expected_backup_entry - 1
                self.assertEqual(my_lba, 1)
                self.assertEqual(backup_lba, target_sectors - 1)
                self.assertEqual(first_usable, 34)
                self.assertEqual(last_usable, expected_last_usable)
                self.assertEqual(entry_lba, 2)
                chk = bytearray(hdr[:hsize]); chk[16:20] = bytes(4)
                self.assertEqual(zlib.crc32(chk) & 0xFFFFFFFF, hcrc)
                f.seek(backup_lba * sector)
                bhdr = f.read(sector)
                self.assertEqual(bhdr[:8], b'EFI PART')
                b_my, b_alt, b_first, b_last = struct.unpack_from('<QQQQ', bhdr, 24)
                b_entry_lba = struct.unpack_from('<Q', bhdr, 72)[0]
                self.assertEqual(b_my, target_sectors - 1)
                self.assertEqual(b_alt, 1)
                self.assertEqual(b_first, 34)
                self.assertEqual(b_last, expected_last_usable)
                self.assertEqual(b_entry_lba, expected_backup_entry)
                bchk = bytearray(bhdr[:hsize]); bchk[16:20] = bytes(4)
                self.assertEqual(zlib.crc32(bchk) & 0xFFFFFFFF, struct.unpack_from('<I', bhdr, 16)[0])
            self.assertIsNotNone(tablet.read_gpt_guid(path))
        finally:
            path.unlink(missing_ok=True)

    def test_progress_resets_rate_history_when_subphase_restarts(self):
        prog = setup_server.Progress(('check', 'partition', 'download', 'assemble', 'boot'), {'download': 100})
        prog.update('download', 40 * (1 << 30), 40 * (1 << 30))
        prog.samples['download'] = [(0.0, 0), (1.0, 40 * (1 << 30))]
        prog.started['download'] = (0.0, 0)
        prog.update('download', 0, 1000)
        self.assertEqual(len(prog.samples['download']), 1)
        self.assertEqual(prog.done['download'], 0)
        self.assertEqual(prog.total['download'], 1000)

    def test_external_system_view_uses_disk_window(self):
        import system_disk
        dummy = tablet.TabletInstaller.__new__(tablet.TabletInstaller)
        dummy.external_macos = dict(disk='/dev/sdg', device='/dev/sdg2', offset=system_disk.PAGE)
        dummy.channel = mock.Mock()
        seen = {}
        class FakeTxn:
            def __init__(self, source):
                seen['has_read'] = callable(getattr(source, 'read', None))
                seen['data'] = source.read([0])[0]
                self.old_xid = 42
        fake_tools = mock.Mock(Transaction=FakeTxn)
        with tempfile.NamedTemporaryFile(delete=False) as tf:
            tf.write(bytes(system_disk.PAGE) + b'NXSB' + bytes(system_disk.PAGE - 4))
            img = Path(tf.name)
        try:
            dummy.channel.path.return_value = img
            with mock.patch.object(system_disk, 'volume_tools', return_value=fake_tools), \
                 mock.patch.object(system_disk, 'volumes_of', return_value={0: (1, 'AA')}):
                xid, vols = dummy.external_system_view()
            dummy.channel.path.assert_called_once_with('/dev/sdg')
            self.assertTrue(seen['has_read'])
            self.assertEqual(seen['data'][:4], b'NXSB')
            self.assertEqual((xid, vols), (42, {0: (1, 'AA')}))
        finally:
            img.unlink(missing_ok=True)

    def test_external_update_confirm_and_run_end_to_end(self):
        import contextlib
        import setup_server
        import system_disk

        def make_ext_table():
            model = layout.VARIANTS[layout.DEFAULT_MODEL]
            fixed = [layout.Partition(p['number'], p['first'], p['last'], p['name'], p['type'], str(uuid.uuid4()).upper())
                     for p in layout.protected(layout.DEFAULT_MODEL)]
            user_start = model['super_last_lba'] + 1
            user_last = user_start + 120 * layout.GIB // layout.SECTOR - 1
            esp_start = layout.align(user_last + 1)
            esp_last = esp_start + layout.GIB // layout.SECTOR - 1
            nv_start = esp_last + 1
            nv_last = nv_start + layout.CFG['macos_nvram_mib'] * layout.MIB // layout.SECTOR - 1
            parts = fixed + [
                layout.Partition(15, user_start, user_last, 'userdata', layout.ANDROID, str(uuid.uuid4()).upper()),
                layout.Partition(16, esp_start, esp_last, 'macos_esp', layout.EFI, str(uuid.uuid4()).upper()),
                layout.Partition(17, nv_start, nv_last, 'macos_nvram', layout.NVRAM, str(uuid.uuid4()).upper()),
            ]
            return layout.Table(layout.CFG['disk_sectors'], layout.CFG['disk_sectors'] - 6, str(uuid.uuid4()).upper(), parts)

        tbl = make_ext_table()
        with tempfile.TemporaryDirectory() as tmp:
            td = Path(tmp)
            esp_root = td / 'esp'
            (esp_root / 'EFI/DARWIN/scan').mkdir(parents=True)
            (esp_root / 'EFI/UniXNU').mkdir(parents=True)
            out_dir = td / 'out'
            out_dir.mkdir()
            (out_dir / 'BOOT.BIN').write_bytes(b'NEWBOOT')
            (out_dir / 'VERSION').write_text(json.dumps(dict(version='1.0.1', macos='27.3.1 (26C91)',
                                                             root_code_sha256='R', disk_bytes=123)))
            (out_dir / 'UniXNU.efi').write_bytes(b'NEWEFI')
            (esp_root / 'EFI/DARWIN/BOOT.BIN').write_bytes(b'OLDBOOT')
            (esp_root / 'EFI/DARWIN/VERSION').write_text(json.dumps(dict(version='1.0.0', macos='27.3.1 (26C91)',
                                                                         root_code_sha256='R', disk_bytes=123)))
            (esp_root / 'EFI/DARWIN/scan/disk.json').write_text(json.dumps(dict(main=dict(volumes=[
                dict(index=0, role=1, uuid='U0'), dict(index=2, role=16, uuid='U2')]))))
            (esp_root / 'EFI/DARWIN/scan/root-inventory.json').write_text(json.dumps(dict(records=[])))

            class FakeProbe:
                def assembly(self):
                    return dict(update_bytes=lambda: 100 << 20)
                existing = 'external-macos'
                table = tbl
                external_macos = dict(disk='/dev/sdg', device='/dev/sdg2', offset=0, size=237 * layout.GIB, sector=512)
                def installed_layout(self):
                    return 'android-macos'
                def power(self):
                    return 90, False
                def assembly(self):
                    return {'RELAYS': (), 'update_bytes': lambda: 1}
                def new_macos(self):
                    return None

            srv = setup_server.Server.__new__(setup_server.Server)
            srv.probe = FakeProbe()
            srv.mode = 'update'
            srv.layout = 'android-macos'
            srv.sizes = {}
            srv.change = None
            srv.target_release = None
            srv.region = 'zh_CN'
            srv.events = None
            srv.progress = None
            srv.esp = dict(environment="EFI/erhai-installer/1.0.1-test")
            msg = srv.confirm()
            self.assertEqual(msg['screen'], 'confirm')
            self.assertEqual(msg['mode'], 'update')
            self.assertEqual(msg['erase'], [])
            self.assertEqual(msg['keep'], ['android_data', 'android_system', 'macos_data'])
            self.assertEqual(msg['sizes'], [['android', 120], ['macos', 237]])

            # Exercise TabletInstaller.update() external branch end-to-end
            inst = tablet.TabletInstaller.__new__(tablet.TabletInstaller)
            inst.mode = 'update'
            inst.table = tbl
            inst.existing = 'external-macos'
            inst.boot_part = 'boot_b'
            inst.slot = 'b'
            inst.work = td / 'work'
            inst.work.mkdir()
            (inst.work / 'live-boot_b.img').write_bytes(b'BOOTIMG')
            inst.outputs = {}
            inst.manifest = {}
            inst.args = mock.Mock(layout='android-macos')
            inst.external_macos = dict(disk='/dev/sdg', device='/dev/sdg2', offset=0, size=237 * layout.GIB, sector=512)
            inst.events = mock.Mock()
            inst.channel = mock.Mock()
            inst.fb = mock.Mock()
            inst.check_power = mock.Mock()
            inst.assembly = mock.Mock(return_value=dict(preflight=lambda: None))
            inst.installed_layout = mock.Mock(return_value='android-macos')
            inst.fetch_env = mock.Mock()
            inst.boot_components = mock.Mock(return_value=dict(
                payload=out_dir / 'BOOT.BIN', version=out_dir / 'VERSION', uni_xnu_efi=out_dir / 'UniXNU.efi'))
            inst.inspect_boot = mock.Mock(return_value=(True, {'have_android': 1}))
            inst.keeps_boot = mock.Mock(return_value=True)
            inst.write_boot = mock.Mock()
            inst.mark_boot = mock.Mock()
            inst.esp = lambda write=False, table=None: contextlib.nullcontext(esp_root)
            fake_img = td / 'ext.img'
            fake_img.write_bytes(b'NXSB' + bytes(system_disk.PAGE - 4))
            inst.channel.path.return_value = fake_img
            class FakeTxn:
                def __init__(self, source):
                    assert source.read([0])[0][:4] == b'NXSB'
                    self.old_xid = 99
            fake_tools = mock.Mock(Transaction=FakeTxn)
            with mock.patch.object(system_disk, 'volume_tools', return_value=fake_tools),                  mock.patch.object(system_disk, 'volumes_of', return_value={0: (1, 'U0'), 2: (16, 'U2')}),                  mock.patch.object(tablet.macos_release, 'release', return_value=dict(root_code_sha256='R')),                  mock.patch.object(tablet.macos_release, 'system_code', return_value='R'):
                inst.complete = inst.mark_boot
                inst.update()
            self.assertEqual((esp_root / 'EFI/DARWIN/BOOT.BIN').read_bytes(), b'NEWBOOT')
            self.assertEqual((esp_root / 'EFI/DARWIN/BOOT.PREV.BIN').read_bytes(), b'OLDBOOT')
            self.assertEqual((esp_root / 'EFI/UniXNU/UniXNU.efi').read_bytes(), b'NEWEFI')
            self.assertEqual(json.loads((esp_root / 'EFI/DARWIN/VERSION').read_text())['version'], '1.0.1')
            inst.write_boot.assert_not_called()
            inst.mark_boot.assert_called_once()
            inst.fb.run.assert_called_once_with('reboot')

    def test_read_tablet_allows_slot_b_only_for_local_installer(self):
        import main as inst_main
        sample = (
            'MODEL=OnePlus,erhai-opd2413\n'
            'CMDLINE=rdinit=/init erhai.installer=1 oplusboot.serialno=S oplusboot.prjname=24926\n'
            'SECTOR=4096\n'
            'SLOTS active=b android=b vendor_boot_a=-\n'
            'MOUNTS\n'
        )
        for fb_mode, should_pass in (('local', True), ('fastboot', False)):
            obj = inst_main.Installer.__new__(inst_main.Installer)
            obj.args = mock.Mock(fastboot=fb_mode, serial='S')
            obj.manifest = None
            obj.boot_identity = mock.Mock(return_value=['24926'])
            with mock.patch.object(inst_main, 'parse', side_effect=RuntimeError('PARSED_OK')),                  mock.patch.object(inst_main, 'BOARD', {'CONFIG': {'variants': [{'product': 'OnePlus Pad 2 Pro'}]}, 'DTS': Path('erhai.dts')}):
                if should_pass:
                    with self.assertRaisesRegex(RuntimeError, 'PARSED_OK'):
                        obj.read_tablet(sample)
                else:
                    with self.assertRaisesRegex(ValueError, 'Only active slot A is supported'):
                        obj.read_tablet(sample)

    def test_external_boot_args_passed_only_for_external(self):
        import contextlib, runpy
        bs_tablet = runpy.run_path(str(REPO / 'tools/build-support/tablet.py'))
        self.assertEqual(bs_tablet['EXTERNAL_BOOT_ARGS'], ('erhai-usb-vbus-sleep=1', 'erhai-usb-sleep-wd=45'))
        with tempfile.TemporaryDirectory() as tmp:
            td = Path(tmp)
            esp_root = td / 'esp'
            (esp_root / 'EFI/DARWIN').mkdir(parents=True)
            (esp_root / 'EFI/DARWIN/VERSION').write_text(json.dumps({'product': 'OnePlus Pad 2 Pro'}) + '\n')
            inst = tablet.TabletInstaller.__new__(tablet.TabletInstaller)
            inst.work = td / 'work'
            inst.work.mkdir()
            inst.args = mock.Mock(layout='android-macos')
            inst.model = {'name': 'erhai', 'product': 'OnePlus Pad 2 Pro'}
            inst.product = None
            inst.transferred = mock.Mock()
            inst.path = lambda p: td / 'dl'
            inst.esp = lambda write=False, table=None: contextlib.nullcontext(esp_root)
            calls = []
            def fake_update(**kw):
                calls.append(kw)
                return {'files': {}}
            inst.release_assets = lambda: None
            inst.assembly = mock.Mock(return_value={'update': fake_update})
            for ext in (True, False):
                inst.external_macos = {'disk': '/dev/sdg'} if ext else None
                inst.boot_components()
            self.assertEqual([c.get('external', False) for c in calls], [True, False])

        with tempfile.TemporaryDirectory() as tmp:
            td = Path(tmp)
            (td / 'boot-inputs').mkdir()
            (td / 'boot-inputs/erhai-abl.dtb').write_bytes(b'DTB')
            captured = []
            fake_build = {
                'digest': lambda _p: 'PIN',
                'PIN': {'linux_boot': {'dtb_sha256': 'PIN'}},
                'boot_arguments': lambda _o, _d, reset_after=0, boot_args=(): (captured.append(boot_args) or 'ARGS'),
            }
            with mock.patch('subprocess.run'):
                bs_tablet['boot_files'](fake_build, td, td / 'd.json', td / 'i.json', td / 's.img', td / 't.tc',
                                        td / 'p.img', {'main': {'volumes': [{'role': 1, 'uuid': 'U'}]}}, td / 'out',
                                        'OnePlus Pad 2 Pro', extra_boot_args=bs_tablet['EXTERNAL_BOOT_ARGS'])
                bs_tablet['boot_files'](fake_build, td, td / 'd.json', td / 'i.json', td / 's.img', td / 't.tc',
                                        td / 'p.img', {'main': {'volumes': [{'role': 1, 'uuid': 'U'}]}}, td / 'out',
                                        'OnePlus Pad 2 Pro')
            self.assertEqual(captured, [bs_tablet['EXTERNAL_BOOT_ARGS'], ()])

    def test_refresh_external_usb_updates_welcome_only_when_idle(self):
        srv = setup_server.Server(lambda _line: None, release={'version': '1.1.0'})
        sent = []
        srv.send = lambda msg, remember=True: (sent.append(msg), srv.history.__setitem__(slice(None), [msg]) if remember else None)
        probe = mock.Mock()
        probe.path = Path('/nonexistent')
        probe.existing = 'android'
        probe.external_usb_disk = None
        probe.external_macos = None
        srv.probe = probe
        srv.history = [{'screen': 'welcome'}]
        srv.welcome = lambda saved=False: {'screen': 'welcome', 'modes': ['install-external', 'install'] if probe.external_usb_disk else ['install']}
        disk = {'device': '/dev/sdg', 'size': 256 * 1024**3, 'sector': 512, 'guid': 'G'}
        with mock.patch.object(setup_server.tablet, 'find_external_usb_disk', return_value=disk),              mock.patch.object(setup_server.Path, 'exists', return_value=False):
            # Ignored off the welcome screen
            srv.history = [{'screen': 'account'}]
            self.assertFalse(srv.refresh_external_usb())
            self.assertEqual(sent, [])
            # Updates welcome when NVMe is plugged in after unplugging PC cable
            srv.history = [{'screen': 'welcome'}]
            self.assertTrue(srv.refresh_external_usb())
            self.assertEqual(probe.external_usb_disk, disk)
            self.assertEqual(sent[-1]['modes'], ['install-external', 'install'])
            # No duplicate redraw when unchanged
            self.assertFalse(srv.refresh_external_usb())
            self.assertEqual(len(sent), 1)

    def test_install_external_confirm_reports_sizes(self):
        from layout import Partition, Table, GIB
        srv = setup_server.Server(lambda _line: None, release={'version': '1.1.0'})
        srv.mode = 'install-external'
        srv.layout = 'android-macos'
        srv.change = None
        srv.target_release = None
        srv.new_progress = lambda: mock.Mock(total={'check': 1}, steps=('check',))
        probe = mock.Mock()
        probe.assembly.return_value = {'RELAYS': ()}
        probe.installed_layout.return_value = None
        probe.existing = 'android'
        probe.external_macos = None
        probe.external_usb_disk = {'device': '/dev/sdg', 'size': 240 * GIB, 'sector': 512, 'guid': 'G'}
        probe.table = Table(1000, 994, 'T', [
            Partition(1, 0, (200 * GIB // 4096) - 1, 'userdata', 'U', ''),
            Partition(2, 200 * GIB // 4096, 200 * GIB // 4096 + 9, 'macos_esp', 'E', ''),
            Partition(3, 200 * GIB // 4096 + 10, 200 * GIB // 4096 + 19, 'macos_nvram', 'N', ''),
        ])
        srv.probe = probe
        with mock.patch.dict(setup_server.PARTITIONS, {'android': ('userdata',), 'macos': ('macos',)}):
            msg = srv.confirm()
        self.assertEqual(msg['erase'], ['external_disk'])
        self.assertEqual(msg['keep'], ['android_data', 'android_system'])
        self.assertEqual(msg['sizes'], [['android', 200], ['macos', 240]])

    def test_assemble_external_uses_bytes_key_and_allows_non_gpt(self):
        import contextlib, runpy
        bs_tablet = runpy.run_path(str(REPO / 'tools/build-support/tablet.py'))
        target_bytes = 256 * (1 << 30) + 512 * 13  # non-MiB aligned 512 B disk
        seen_verify = []
        seen_gpt = []
        def fake_verify(device, expected_disk_guid=None, allow_non_gpt=False):
            seen_verify.append((device, expected_disk_guid, allow_non_gpt))
            return {'device': device, 'bytes': target_bytes, 'sector_bytes': 512, 'existing_gpt_guid': None}
        fake_steps = mock.Mock(total=100)
        with tempfile.TemporaryDirectory() as tmp:
            td = Path(tmp)
            esp = td / 'esp'
            (esp / 'EFI/DARWIN/scan').mkdir(parents=True)
            with mock.patch.object(bs_tablet['system_disk'], 'verify_external_target', side_effect=fake_verify),                  mock.patch.object(bs_tablet['system_disk'], 'finish', return_value={0}),                  mock.patch.object(bs_tablet['system_disk'], 'volumes', return_value={'main': {'volumes': []}}),                  mock.patch.object(bs_tablet['build_volumes'], 'check'),                  mock.patch.dict(bs_tablet['assemble_external'].__globals__, {
                     'zero': lambda *_a: 'unmap',
                     'loop': lambda *_a: '/dev/loop99',
                     'detach': lambda *_a: None,
                     'scratch_filesystem': lambda *_a: contextlib.nullcontext('new'),
                     'macos_build': lambda: '26C91',
                     'make_system': lambda *_a, **_kw: ({}, esp, {'stage0': td / 's0'}, {'version': '1.1.0'}, fake_steps),
                     '_write_raw_gpt_size': lambda dev, tb, lg: seen_gpt.append((dev, tb, lg)),
                 }),                  mock.patch('subprocess.run'):
                res = bs_tablet['assemble_external']('/dev/sdg', 'android-macos', td / 'r.toml', td / 'dl', out=td / 'out')
            self.assertEqual(seen_verify, [('/dev/sdg', None, True)])
            self.assertEqual(res['stats']['target_bytes'], target_bytes)
            self.assertEqual(res['stats']['logical'], (target_bytes // (1 << 20)) * (1 << 20))
            self.assertEqual(seen_gpt, [('/dev/sdg', target_bytes, res['stats']['logical'])])
            self.assertTrue((esp / 'EFI/DARWIN/scan/disk.json').is_file())

    def test_verify_external_target_allow_non_gpt_flag(self):
        import system_disk
        with tempfile.TemporaryDirectory() as tmp:
            img = Path(tmp) / 'exfat.img'
            # Minimal MBR + exFAT boot sector signature
            buf = bytearray(4096)
            buf[3:11] = b'EXFAT   '
            buf[510:512] = b'\x55\xaa'
            img.write_bytes(buf)
            fd = __import__('os').open(img, __import__('os').O_RDONLY)
            try:
                fake_st = mock.Mock(st_mode=0o060660, st_rdev=__import__('os').makedev(8, 96))
                sys_block = Path(tmp) / 'sys/class/block/sdg'
                (sys_block / 'queue').mkdir(parents=True)
                (sys_block / 'dev').write_text('8:96\n')
                (sys_block / 'ro').write_text('0\n')
                (sys_block / 'queue/logical_block_size').write_text('512\n')
                (sys_block / 'size').write_text(str((64 * (1 << 30)) // 512) + '\n')
                with mock.patch('os.fstat', return_value=fake_st),                      mock.patch.object(system_disk, '_is_usb_block_device', return_value=True),                      mock.patch.object(system_disk, '_holders_present', return_value=None),                      mock.patch.object(system_disk, '_mounted_on_disk', return_value=None),                      mock.patch.object(system_disk, '_swap_on_disk', return_value=None),                      mock.patch.object(system_disk, '_inspect_existing_disk', return_value=(None, 'exFAT')):
                    with self.assertRaisesRegex(ValueError, 'refusing non-GPT'):
                        system_disk._validate_target_fd(fd, Path('/dev/sdg'), None, str(Path(tmp) / 'sys'), '/proc/mounts', '/proc/swaps')
                    info = system_disk._validate_target_fd(fd, Path('/dev/sdg'), None, str(Path(tmp) / 'sys'), '/proc/mounts', '/proc/swaps', allow_non_gpt=True)
                    self.assertEqual(info['bytes'], 64 * (1 << 30))
                    self.assertIsNone(info['existing_gpt_guid'])
            finally:
                __import__('os').close(fd)

    def test_installer_forces_bot_for_rtl9210(self):
        root = Path(__file__).resolve().parents[2]
        init_text = (root / 'boot/installer/init').read_text(encoding='utf-8')
        build_text = (root / 'tools/installer-build').read_text(encoding='utf-8')
        self.assertIn('usb-storage.quirks=0bda:9210:u', build_text)
        self.assertIn('0bda:9210:u', init_text)
        self.assertLess(init_text.index('usb_quirks='), init_text.index('insmod /lib/modules/uas.ko'))
        self.assertIn('stabilize_usb_storage', init_text)

    def test_write_boot_restores_live_on_flash_failure(self):
        with tempfile.TemporaryDirectory() as tmp:
            td = Path(tmp)
            inst = tablet.TabletInstaller.__new__(tablet.TabletInstaller)
            inst.work = td
            inst.boot_part = 'boot_b'
            inst.args = mock.Mock(layout='android-macos', next_boot=None)
            inst.board_toml = td / 'board.toml'
            inst.gop_toml = td / 'gop.toml'
            inst.boot_inputs = mock.Mock()
            inst.file = lambda role: td / role
            inst.inspect_boot = lambda _p: (True, {})
            inst.has_esp = lambda: False
            flashed = []
            def fake_flash(part, path):
                flashed.append((part, Path(path).read_bytes()))
                if len(flashed) == 1:
                    raise OSError('simulated flash failure')
            inst.fb = mock.Mock(flash=fake_flash)
            def fake_download(_src, dst):
                Path(dst).write_bytes(b'LIVE')
            inst.channel = mock.Mock(download=fake_download, run=mock.Mock())
            def fake_hook(**_kw):
                (td / 'boot-target.img').write_bytes(b'NEW!')
            def fake_seal(_target, _ref, _avb, out):
                Path(out).write_bytes(b'NEW!')
                return out
            fake_mod = {'hook_boot_image': fake_hook, 'seal_boot_version': fake_seal}
            with mock.patch.object(tablet.runpy, 'run_path', return_value=fake_mod):
                with self.assertRaises(OSError):
                    inst.write_boot(False)
            self.assertEqual(flashed, [('boot_b', b'NEW!'), ('boot_b', b'LIVE')])

    def test_installer_version_tracks_release_version(self):
        root = Path(__file__).resolve().parents[2]
        inst_mod = __import__('runpy').run_path(str(root / 'tools/installer-build'))
        k_default = inst_mod['installer_version'](900)
        k_v1 = inst_mod['installer_version'](900, release_version='26.12.2')
        k_v2 = inst_mod['installer_version'](900, release_version='26.12.3')
        self.assertNotEqual(k_default, k_v1)
        self.assertNotEqual(k_v1, k_v2)

    @staticmethod
    def _external_ufs_table():
        model = layout.VARIANTS[layout.DEFAULT_MODEL]
        fixed = [layout.Partition(p['number'], p['first'], p['last'], p['name'], p['type'], str(uuid.uuid4()).upper())
                 for p in layout.protected(layout.DEFAULT_MODEL)]
        user_start = model['super_last_lba'] + 1
        user_last = user_start + layout.CFG['android_gib'] * layout.GIB // layout.SECTOR - 1
        esp_start = layout.align(user_last + 1)
        esp_last = esp_start + layout.GIB // layout.SECTOR - 1
        nv_start = esp_last + 1
        nv_last = nv_start + layout.CFG['macos_nvram_mib'] * layout.MIB // layout.SECTOR - 1
        parts = fixed + [
            layout.Partition(15, user_start, user_last, 'userdata', layout.ANDROID, str(uuid.uuid4()).upper()),
            layout.Partition(16, esp_start, esp_last, 'macos_esp', layout.EFI, str(uuid.uuid4()).upper()),
            layout.Partition(17, nv_start, nv_last, 'macos_nvram', layout.NVRAM, str(uuid.uuid4()).upper()),
        ]
        return layout.Table(layout.CFG['disk_sectors'], layout.CFG['disk_sectors'] - 6, str(uuid.uuid4()).upper(), parts)

    def test_external_modes_skips_resize_without_internal_macos_partition(self):
        inst = tablet.TabletInstaller.__new__(tablet.TabletInstaller)
        inst.table = self._external_ufs_table()
        inst.existing = 'external-macos'
        inst.external_macos = dict(disk='/dev/sdg', device='/dev/sdg2', offset=4096, size=200 * layout.GIB, sector=512)
        inst.external_usb_disk = dict(device='/dev/sdg', size=200 * layout.GIB, sector=512, guid='G')
        inst.installed_layout = lambda: 'android-macos'
        esp = dict(version=dict(version='27.1.2'), identity='OPD2413', android=True, state=None)
        self.assertIsNone(inst.can_give('android-macos'))
        self.assertEqual(inst.modes(esp), ['update', 'reinstall-macos', 'install-external', 'install', 'restore-android'])

    def test_external_macos_data_mounts_external_apfs_directly(self):
        inst = tablet.TabletInstaller.__new__(tablet.TabletInstaller)
        inst.table = self._external_ufs_table()
        inst.external_macos = dict(disk='/dev/sdg', device='/dev/sdg2', offset=4096, size=1024 * 4096, sector=512)
        inst.path = lambda p: Path('/host') / str(p).lstrip('/')
        inst.channel = mock.Mock()
        loops = []
        detached = []
        inst.assembly = mock.Mock(return_value=dict(
            MODULE='/opt/apfs.ko',
            loop=lambda *a, **kw: (loops.append((a, kw)) or '/dev/loop7'),
            detach=detached.append,
        ))
        with inst.macos_data() as mount_path:
            self.assertEqual(mount_path, Path('/host') / tablet.DATA_MOUNT.lstrip('/'))
        self.assertEqual(loops, [((Path('/host/dev/sdg'), 4096, 1024 * 4096), {'read_only': True})])
        self.assertEqual(detached, ['/dev/loop7'])
        cmds = [call.args[0] for call in inst.channel.run.call_args_list]
        self.assertEqual(len(cmds), 2)
        self.assertIn('mount -t apfs -o ro,vol=', cmds[0])
        self.assertIn('/dev/loop7', cmds[0])
        self.assertEqual(cmds[1], f'umount {tablet.DATA_MOUNT}')

    def test_external_sizes_with_skips_internal_shares(self):
        srv = setup_server.Server(lambda _line: None, release=dict(version='27.1.4'))
        srv.mode = 'install'
        srv.layout = None
        srv.sizes = {}
        srv.stopped = {}
        srv.region = 'zh_CN'
        srv.probe = mock.Mock(
            table=self._external_ufs_table(),
            external_macos=dict(disk='/dev/sdg', device='/dev/sdg2', offset=4096, size=200 * layout.GIB, sector=512),
            installed_layout=lambda: 'android-macos',
        )
        expected = setup_server.shares(srv.planned('android-macos', {}), 'android-macos')
        self.assertEqual(srv.sizes_with('android-macos'), expected)
        screen = srv.layouts()
        self.assertEqual(screen['screen'], 'layouts')
        self.assertIn('android-macos', [opt['id'] for opt in screen['options']])

    def test_refresh_external_usb_reverts_on_welcome_error(self):
        srv = setup_server.Server(lambda _line: None, release={'version': '27.1.4'})
        probe = mock.Mock(path=Path('/nonexistent'), existing='external-macos',
                          external_usb_disk=None, external_macos=None)
        srv.probe = probe
        srv.history = [{'screen': 'welcome'}]
        srv.welcome = mock.Mock(side_effect=ValueError('boom'))
        disk = {'device': '/dev/sdg', 'size': 256 * 1024**3, 'sector': 512, 'guid': 'G'}
        ext = {'disk': '/dev/sdg', 'device': '/dev/sdg2', 'offset': 4096, 'size': 200 * 1024**3, 'sector': 512}
        with mock.patch.object(setup_server.tablet, 'find_external_usb_disk', return_value=disk), \
             mock.patch.object(setup_server.tablet, 'find_external_macos', return_value=ext), \
             mock.patch.object(setup_server.Path, 'exists', return_value=False):
            with self.assertRaisesRegex(ValueError, 'boom'):
                srv.refresh_external_usb()
        self.assertIsNone(probe.external_usb_disk)
        self.assertIsNone(probe.external_macos)

    def test_slot_b_unmarked_warning_and_note(self):
        out = boot_slot.WARNING.format(part='boot_b', label='B', slot='b', error='simulated')
        self.assertIn('boot_b', out)
        self.assertIn('--set-active=b', out)
        self.assertIn('B 槽', out)
        self.assertNotIn('--set-active=a', out)
        sent = []
        srv = setup_server.Server(lambda line: sent.append(json.loads(line)), release={'version': '27.1.4'})
        srv.mode = 'update'
        srv.options = {}
        srv.layout = 'android-macos'
        srv.sizes = {}
        srv.region = 'zh_CN'
        srv.account = None
        srv.target_release = None
        srv.allow_relays = False
        srv.source = 'github'
        srv.log = io.StringIO()
        srv.progress = mock.Mock()
        srv.new_progress = lambda: srv.progress
        srv.show_progress = mock.Mock()
        srv.flush_log = mock.Mock()
        srv.reserved = lambda _layout: []
        fake_inst = mock.Mock(slot='b', boot_unmarked=True, args=mock.Mock(layout='android-macos'))
        srv.make = lambda _mode, **_kw: fake_inst
        srv.run()
        self.assertEqual(sent[-1]['note'], 'unmarked-b')
        self.assertEqual(sent[-1]['reboot_in'], 0)

    def test_complete_passes_active_boot_part_to_boot_slot(self):
        import contextlib, main as inst_main
        inst = tablet.TabletInstaller.__new__(tablet.TabletInstaller)
        inst.boot_part = 'boot_b'
        inst.table = self._external_ufs_table()
        inst.channel = mock.Mock()
        inst.mounted_esp = lambda _esp, write=False: contextlib.nullcontext()
        with mock.patch.object(inst_main.boot_slot, 'request', return_value=True) as req:
            inst.complete()
        req.assert_called_once_with(inst.channel, inst_main.CFG['disk'] + '16', part_name='boot_b')
        self.assertFalse(inst.boot_unmarked)


if __name__ == '__main__':
    unittest.main()
