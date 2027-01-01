#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for external USB raw system disk safety gates and write path in image/system_disk.py."""
import os
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest import mock
import uuid
import zlib

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / 'image'))
import system_disk  # noqa: E402

DISK_BYTES = system_disk.MIN_DISK_BYTES
DISK_SECTORS = DISK_BYTES // system_disk.SECTOR


def make_gpt_header(disk_guid, current_lba=1, backup_lba=DISK_SECTORS - 1, crc_corrupt=False):
    block = bytearray(system_disk.SECTOR)
    struct.pack_into('<8sIIIIQQQQ16sQIII', block, 0, b'EFI PART', 0x10000, 92, 0, 0,
                     current_lba, backup_lba, 34, DISK_SECTORS - 34,
                     uuid.UUID(disk_guid).bytes_le, 2, 128, 128, 0)
    crc = zlib.crc32(block[:92]) ^ (1 if crc_corrupt else 0)
    struct.pack_into('<I', block, 16, crc)
    return bytes(block)


def make_sysfs(root, dev_name, bus='usb', sector_bytes=512, sectors=DISK_SECTORS,
               partition=False, ro='0', dev_num='8:32', extra_bus=None, child_part=None,
               holder=None):
    sys_root = Path(root) / 'sys'
    for name in ('usb', 'scsi', 'nvme', 'ufs', 'mmc'):
        (sys_root / 'bus' / name).mkdir(parents=True, exist_ok=True)
    dev_dir = sys_root / 'devices' / 'pci0000:00'
    if bus == 'usb':
        usb_node = dev_dir / 'usb2' / '2-1'
        usb_node.mkdir(parents=True, exist_ok=True)
        (usb_node / 'subsystem').symlink_to(sys_root / 'bus' / 'usb')
        block_parent = usb_node / 'host1' / 'target1:0:0' / '1:0:0:0'
        block_parent.mkdir(parents=True, exist_ok=True)
        (block_parent / 'subsystem').symlink_to(sys_root / 'bus' / 'scsi')
    else:
        block_parent = dev_dir / f'{bus}0'
        block_parent.mkdir(parents=True, exist_ok=True)
        (block_parent / 'subsystem').symlink_to(sys_root / 'bus' / bus)
    if extra_bus:
        extra_node = block_parent / f'{extra_bus}0'
        extra_node.mkdir(parents=True, exist_ok=True)
        (extra_node / 'subsystem').symlink_to(sys_root / 'bus' / extra_bus)
        block_parent = extra_node
    block_node = block_parent / 'block' / dev_name
    block_node.mkdir(parents=True, exist_ok=True)
    (block_node / 'queue').mkdir()
    (block_node / 'queue' / 'logical_block_size').write_text(f'{sector_bytes}\n', encoding='utf-8')
    (block_node / 'size').write_text(f'{sectors}\n', encoding='utf-8')
    if dev_num is not None:
        (block_node / 'dev').write_text(f'{dev_num}\n', encoding='utf-8')
    if ro is not None:
        (block_node / 'ro').write_text(f'{ro}\n', encoding='utf-8')
    (block_node / 'holders').mkdir()
    if holder:
        (block_node / 'holders' / holder).mkdir()
    if partition:
        (block_node / 'partition').write_text('1\n', encoding='utf-8')
    if child_part:
        cp = block_node / child_part
        cp.mkdir()
        (cp / 'partition').write_text('1\n', encoding='utf-8')
        (cp / 'holders').mkdir()
    class_block = sys_root / 'class' / 'block'
    class_block.mkdir(parents=True, exist_ok=True)
    (class_block / dev_name).symlink_to(block_node)
    return sys_root


def _patch_blk(is_blk=True, major=8, minor=32):
    return (mock.patch.object(system_disk.stat, 'S_ISBLK', return_value=is_blk),
            mock.patch.object(system_disk.os, 'major', return_value=major),
            mock.patch.object(system_disk.os, 'minor', return_value=minor))


class ExternalDiskSafetyTests(unittest.TestCase):
    GUID = '11223344-5566-7788-99AA-BBCCDDEEFF00'
    OTHER_GUID = 'AABBCCDD-EEFF-0011-2233-445566778899'

    def _setup(self, tmp, dev_name='sdc', gpt_guid=None, backup_only=False, crc_corrupt=False,
               lba0=None, ext_magic=False, mounts='', swaps='', file_bytes=None, **sysfs_kw):
        dev = Path(tmp) / dev_name
        sectors = sysfs_kw.get('sectors', DISK_SECTORS)
        size = file_bytes if file_bytes is not None else (sectors * system_disk.SECTOR)
        with dev.open('wb') as f:
            f.truncate(size)
            if lba0:
                f.seek(0)
                f.write(lba0)
            if ext_magic:
                f.seek(1080)
                f.write(b'\x53\xef')
            if gpt_guid:
                if backup_only:
                    f.seek(DISK_BYTES - system_disk.SECTOR)
                    f.write(make_gpt_header(gpt_guid, current_lba=DISK_SECTORS - 1, backup_lba=1, crc_corrupt=crc_corrupt))
                else:
                    f.seek(system_disk.SECTOR)
                    f.write(make_gpt_header(gpt_guid, crc_corrupt=crc_corrupt))
        sys_root = make_sysfs(tmp, dev_name, **sysfs_kw)
        mounts_path = Path(tmp) / 'mounts'
        mounts_path.write_text(mounts, encoding='utf-8')
        swaps_path = Path(tmp) / 'swaps'
        swaps_path.write_text(swaps, encoding='utf-8')
        return dev, sys_root, mounts_path, swaps_path

    def test_accepts_blank_usb_512b_whole_disk_and_symlink(self):
        with tempfile.TemporaryDirectory() as tmp:
            dev, sys_root, mounts, swaps = self._setup(tmp)
            link = Path(tmp) / 'usb-by-id'
            link.symlink_to(dev)
            p1, p2, p3 = _patch_blk()
            with p1, p2, p3:
                info = system_disk.verify_external_target(link, sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)
            self.assertEqual(info['device'], str(dev.resolve()))
            self.assertEqual(info['bytes'], DISK_BYTES)
            self.assertIsNone(info['existing_gpt_guid'])

    def test_rejects_symlink_spoofing_nvme_and_devnum_mismatch(self):
        with tempfile.TemporaryDirectory() as tmp:
            nvme, sys_root, mounts, swaps = self._setup(tmp, dev_name='nvme0n1', bus='nvme', dev_num='259:0')
            fake_usb = Path(tmp) / 'sdc'
            fake_usb.symlink_to(nvme)
            p1, p2, p3 = _patch_blk(major=259, minor=0)
            with p1, p2, p3:
                with self.assertRaisesRegex(ValueError, 'non-USB'):
                    system_disk.verify_external_target(fake_usb, sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)
        with tempfile.TemporaryDirectory() as tmp:
            dev, sys_root, mounts, swaps = self._setup(tmp, dev_num='8:16')
            p1, p2, p3 = _patch_blk(major=8, minor=32)
            with p1, p2, p3:
                with self.assertRaisesRegex(ValueError, 'device number'):
                    system_disk.verify_external_target(dev, sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)

    def test_accepts_existing_gpt_only_with_matching_guid_incl_backup(self):
        with tempfile.TemporaryDirectory() as tmp:
            dev, sys_root, mounts, swaps = self._setup(tmp, gpt_guid=self.GUID)
            p1, p2, p3 = _patch_blk()
            with p1, p2, p3:
                with self.assertRaisesRegex(ValueError, 'requires expected_disk_guid'):
                    system_disk.verify_external_target(dev, sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)
                with self.assertRaisesRegex(ValueError, 'does not match expected'):
                    system_disk.verify_external_target(dev, expected_disk_guid=self.OTHER_GUID,
                                                       sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)
                info = system_disk.verify_external_target(dev, expected_disk_guid=self.GUID.lower(),
                                                          sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)
            self.assertEqual(info['existing_gpt_guid'], self.GUID)
        with tempfile.TemporaryDirectory() as tmp:
            dev, sys_root, mounts, swaps = self._setup(tmp, gpt_guid=self.GUID, backup_only=True, file_bytes=DISK_BYTES)
            p1, p2, p3 = _patch_blk()
            with p1, p2, p3:
                with self.assertRaisesRegex(ValueError, 'requires expected_disk_guid'):
                    system_disk.verify_external_target(dev, sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)
                with self.assertRaisesRegex(ValueError, 'does not match expected'):
                    system_disk.verify_external_target(dev, expected_disk_guid=self.OTHER_GUID,
                                                       sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)
                info = system_disk.verify_external_target(dev, expected_disk_guid=self.GUID,
                                                          sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)
            self.assertEqual(info['existing_gpt_guid'], self.GUID)
        # Non-MiB disk with backup GPT only at aligned_end - SECTOR (DISK_BYTES - SECTOR).
        with tempfile.TemporaryDirectory() as tmp:
            extra_sectors = DISK_SECTORS + 123
            dev, sys_root, mounts, swaps = self._setup(tmp, gpt_guid=self.GUID, backup_only=True,
                                                       sectors=extra_sectors, file_bytes=extra_sectors * system_disk.SECTOR)
            p1, p2, p3 = _patch_blk()
            with p1, p2, p3:
                with self.assertRaisesRegex(ValueError, 'requires expected_disk_guid'):
                    system_disk.verify_external_target(dev, sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)
                info = system_disk.verify_external_target(dev, expected_disk_guid=self.GUID,
                                                          sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)
            self.assertEqual(info['existing_gpt_guid'], self.GUID)
        with tempfile.TemporaryDirectory() as tmp:
            dev, sys_root, mounts, swaps = self._setup(tmp)
            p1, p2, p3 = _patch_blk()
            with p1, p2, p3, self.assertRaisesRegex(ValueError, 'does not match expected'):
                system_disk.verify_external_target(dev, expected_disk_guid=self.GUID,
                                                   sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)

    def test_rejects_non_gpt_populated_signatures(self):
        mbr = bytearray(system_disk.SECTOR)
        mbr[446 + 4] = 0x07
        mbr[510:512] = b'\x55\xaa'
        pmbr = bytearray(system_disk.SECTOR)
        pmbr[446 + 4] = 0xee
        pmbr[510:512] = b'\x55\xaa'
        cases = [
            ('LUKS', dict(lba0=b'LUKS\xba\xbe' + bytes(64))),
            ('APFS', dict(lba0=bytes(32) + b'NXSB' + bytes(32))),
            ('EXFAT', dict(lba0=bytes(3) + b'EXFAT   ' + bytes(32))),
            ('NTFS', dict(lba0=bytes(3) + b'NTFS    ' + bytes(32))),
            ('ext2/3/4', dict(ext_magic=True)),
            ('MBR', dict(lba0=bytes(mbr))),
            ('protective-MBR-without-valid-GPT', dict(lba0=bytes(pmbr))),
        ]
        for label, kw in cases:
            with tempfile.TemporaryDirectory() as tmp:
                dev, sys_root, mounts, swaps = self._setup(tmp, **kw)
                p1, p2, p3 = _patch_blk()
                with p1, p2, p3:
                    with self.assertRaisesRegex(ValueError, label):
                        system_disk.verify_external_target(dev, sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)

    def test_rejects_corrupt_gpt_and_non_usb_buses(self):
        with tempfile.TemporaryDirectory() as tmp:
            dev, sys_root, mounts, swaps = self._setup(tmp, gpt_guid=self.GUID, crc_corrupt=True)
            p1, p2, p3 = _patch_blk()
            with p1, p2, p3:
                with self.assertRaisesRegex(ValueError, 'CRC mismatch'):
                    system_disk.verify_external_target(dev, sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)
        for bus in ('nvme', 'ufs', 'mmc'):
            with tempfile.TemporaryDirectory() as tmp:
                dev, sys_root, mounts, swaps = self._setup(tmp, bus=bus)
                p1, p2, p3 = _patch_blk()
                with p1, p2, p3:
                    with self.assertRaisesRegex(ValueError, 'non-USB'):
                        system_disk.verify_external_target(dev, sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)
        with tempfile.TemporaryDirectory() as tmp:
            dev, sys_root, mounts, swaps = self._setup(tmp, bus='usb', extra_bus='nvme')
            p1, p2, p3 = _patch_blk()
            with p1, p2, p3:
                with self.assertRaisesRegex(ValueError, 'non-USB'):
                    system_disk.verify_external_target(dev, sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)

    def test_rejects_partition_ro_missing_ro_4k_small_holders_mounts_swaps_nonblk(self):
        with tempfile.TemporaryDirectory() as tmp:
            dev, sys_root, mounts, swaps = self._setup(tmp, partition=True)
            p1, p2, p3 = _patch_blk()
            with p1, p2, p3, self.assertRaisesRegex(ValueError, 'partition node'):
                system_disk.verify_external_target(dev, sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)
        for ro in ('1', None):
            with tempfile.TemporaryDirectory() as tmp:
                dev, sys_root, mounts, swaps = self._setup(tmp, ro=ro)
                p1, p2, p3 = _patch_blk()
                with p1, p2, p3, self.assertRaisesRegex(ValueError, 'read-only'):
                    system_disk.verify_external_target(dev, sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)
        with tempfile.TemporaryDirectory() as tmp:
            dev, sys_root, mounts, swaps = self._setup(tmp, sector_bytes=4096)
            p1, p2, p3 = _patch_blk()
            with p1, p2, p3, self.assertRaisesRegex(ValueError, 'logical sector size'):
                system_disk.verify_external_target(dev, sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)
        with tempfile.TemporaryDirectory() as tmp:
            dev, sys_root, mounts, swaps = self._setup(tmp, sectors=DISK_SECTORS - 1)
            p1, p2, p3 = _patch_blk()
            with p1, p2, p3, self.assertRaisesRegex(ValueError, 'below minimum'):
                system_disk.verify_external_target(dev, sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)
        with tempfile.TemporaryDirectory() as tmp:
            dev, sys_root, mounts, swaps = self._setup(tmp, holder='dm-0')
            p1, p2, p3 = _patch_blk()
            with p1, p2, p3, self.assertRaisesRegex(ValueError, 'device-mapper/raid'):
                system_disk.verify_external_target(dev, sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)
        with tempfile.TemporaryDirectory() as tmp:
            dev, sys_root, mounts, swaps = self._setup(tmp, child_part='sdc1')
            (sys_root / 'class' / 'block' / 'sdc' / 'sdc1' / 'holders' / 'dm-1').mkdir()
            p1, p2, p3 = _patch_blk()
            with p1, p2, p3, self.assertRaisesRegex(ValueError, 'device-mapper/raid'):
                system_disk.verify_external_target(dev, sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)
        with tempfile.TemporaryDirectory() as tmp:
            dev, sys_root, mounts, swaps = self._setup(tmp)
            (sys_root / 'class' / 'block' / 'sdc' / 'holders').rmdir()
            p1, p2, p3 = _patch_blk()
            with p1, p2, p3, self.assertRaisesRegex(ValueError, 'holders-unavailable'):
                system_disk.verify_external_target(dev, sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)
        with tempfile.TemporaryDirectory() as tmp:
            dev, sys_root, mounts, swaps = self._setup(tmp, child_part='sdc1')
            (sys_root / 'class' / 'block' / 'sdc' / 'sdc1' / 'holders').rmdir()
            p1, p2, p3 = _patch_blk()
            with p1, p2, p3, self.assertRaisesRegex(ValueError, 'holders-unavailable'):
                system_disk.verify_external_target(dev, sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)
        with tempfile.TemporaryDirectory() as tmp:
            dev, sys_root, mounts, swaps = self._setup(tmp)
            swaps.unlink()
            p1, p2, p3 = _patch_blk()
            with p1, p2, p3, self.assertRaisesRegex(ValueError, 'swaps status unavailable'):
                system_disk.verify_external_target(dev, sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)
        with tempfile.TemporaryDirectory() as tmp:
            dev, sys_root, mounts, swaps = self._setup(tmp, file_bytes=128)
            p1, p2, p3 = _patch_blk()
            with p1, p2, p3, self.assertRaisesRegex(ValueError, 'short read'):
                system_disk.verify_external_target(dev, sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)
        with tempfile.TemporaryDirectory() as tmp:
            dev, sys_root, mounts, swaps = self._setup(tmp, child_part='sdc3')
            mounts.write_text(f'{dev}3 /mnt/test exfat rw 0 0\n', encoding='utf-8')
            p1, p2, p3 = _patch_blk()
            with p1, p2, p3, self.assertRaisesRegex(ValueError, 'mounted'):
                system_disk.verify_external_target(dev, sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)
        with tempfile.TemporaryDirectory() as tmp:
            dev, sys_root, mounts, swaps = self._setup(tmp, child_part='sdc2')
            swaps.write_text(f'Filename Type Size Used Priority\n{dev}2 partition 1024 0 -2\n', encoding='utf-8')
            p1, p2, p3 = _patch_blk()
            with p1, p2, p3, self.assertRaisesRegex(ValueError, 'active swap'):
                system_disk.verify_external_target(dev, sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)
        with tempfile.TemporaryDirectory() as tmp:
            dev, sys_root, mounts, swaps = self._setup(tmp)
            p1, p2, p3 = _patch_blk(is_blk=False)
            with p1, p2, p3, mock.patch.object(system_disk.os, 'open') as open_spy:
                with self.assertRaisesRegex(ValueError, 'not a block device'):
                    system_disk.verify_external_target(dev, sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)
                mkapfs = Path(tmp) / 'mkapfs'
                mkapfs.write_bytes(b'stub')
                os.chmod(mkapfs, 0o755)
                with self.assertRaisesRegex(ValueError, 'not a block device'):
                    system_disk.write_external_disk(None, dev, {}, mkapfs, sysfs_root=sys_root,
                                                    mounts_path=mounts, swaps_path=swaps)
            open_spy.assert_not_called()

    def test_write_external_disk_preflight_and_roundtrip_and_non_mib_volumes(self):
        # Disk has 123 extra sectors past whole MiB; assemble() -> volumes(..., logical=logical) must succeed without size_of mismatch.
        extra_sectors = DISK_SECTORS + 123
        with tempfile.TemporaryDirectory() as tmp:
            dev, sys_root, mounts, swaps = self._setup(tmp, sectors=extra_sectors, file_bytes=extra_sectors * system_disk.SECTOR)
            missing_mkapfs = Path(tmp) / 'missing-mkapfs'
            p1, p2, p3 = _patch_blk()
            with p1, p2, p3, self.assertRaisesRegex(ValueError, 'mkapfs binary not found'):
                system_disk.write_external_disk(None, dev, {}, missing_mkapfs, sysfs_root=sys_root,
                                                mounts_path=mounts, swaps_path=swaps)
            mkapfs = Path(tmp) / 'mkapfs'
            mkapfs.write_bytes(b'stub')
            os.chmod(mkapfs, 0o755)
            with p1, p2, p3, mock.patch.object(system_disk.os, 'access', return_value=False):
                with self.assertRaisesRegex(ValueError, 'not executable'):
                    system_disk.write_external_disk(None, dev, {}, mkapfs, sysfs_root=sys_root,
                                                    mounts_path=mounts, swaps_path=swaps)
            with p1, p2, p3, self.assertRaisesRegex(ValueError, 'OS image file not found'):
                system_disk.write_external_disk(Path(tmp) / 'missing.img', dev, {}, mkapfs, sysfs_root=sys_root,
                                                mounts_path=mounts, swaps_path=swaps)
            # os_image=None on a blank disk must fail before assemble() writes LBA 0/1.
            with p1, p2, p3, mock.patch.object(system_disk, 'assemble') as asm_spy:
                with self.assertRaisesRegex(ValueError, 'NXSB'):
                    system_disk.write_external_disk(None, dev, {}, mkapfs, sysfs_root=sys_root,
                                                    mounts_path=mounts, swaps_path=swaps)
                asm_spy.assert_not_called()
            # Pre-stage APFS NXSB superblock magic at main container + 32 to exercise the os_image=None contract.
            _, main_part = system_disk.geometry(DISK_BYTES)
            with dev.open('r+b') as fh:
                fh.seek(main_part[0] + 32)
                fh.write(b'NXSB')
                fh.flush()
            seen = {'flags': []}
            real_open = os.open

            def open_spy(path, flags, *args, **kwargs):
                seen['flags'].append(flags)
                return real_open(path, flags, *args, **kwargs)

            class FakeMap:
                def flush(self):
                    pass

            class FakeImage:
                def __init__(self, path, offset, size):
                    seen['image_size'] = size
                    self.map = FakeMap()
                    self.handle = mock.Mock()

            fake_tools = mock.Mock()
            fake_tools.ROLES = {'D': 0x40, 'B': 0x10, 'V': 0x08}
            fake_tools.Image = FakeImage
            fake_tools.Container = lambda img: mock.Mock(volumes=lambda: [])
            fake_tools.add_volumes = mock.Mock()

            def fake_isc(tools, mk, isc_path, uuids):
                seen['isc_dir'] = Path(isc_path).parent
                Path(isc_path).write_bytes(b'')

            with p1, p2, p3, \
                    mock.patch.object(system_disk, 'volume_tools', return_value=fake_tools), \
                    mock.patch.object(system_disk, 'isc_container', side_effect=fake_isc), \
                    mock.patch.object(system_disk, 'copy_into'), \
                    mock.patch.object(system_disk.os, 'open', side_effect=open_spy), \
                    mock.patch.object(system_disk.os, 'fsync', wraps=os.fsync) as fsync_spy:
                layout = system_disk.write_external_disk(None, dev, {'Data': '1', 'Preboot': '2', 'VM': '3'}, mkapfs,
                                                         sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)
            self.assertEqual(layout['isc']['size'], system_disk.ISC_BYTES)
            self.assertEqual(layout['main']['size'], DISK_BYTES - system_disk.ISC_BYTES - 2 * system_disk.MIB)
            self.assertNotEqual(seen['isc_dir'].parent, Path('/dev'))
            self.assertTrue(seen['flags'][0] & os.O_EXCL)
            if hasattr(os, 'O_NOFOLLOW'):
                self.assertTrue(seen['flags'][0] & os.O_NOFOLLOW)
            self.assertTrue(fsync_spy.called)
            # Corrupt primary GPT entries CRC and confirm _verify_gpt_copy rejects it.
            with dev.open('r+b') as fh:
                fh.seek(2 * system_disk.SECTOR)
                fh.write(b'\xff')
                fh.flush()
                with self.assertRaisesRegex(ValueError, 'entries CRC mismatch'):
                    system_disk._verify_gpt_copy(fh.fileno(), 1, DISK_BYTES, expect_backup_lba=DISK_SECTORS - 1)
            # Corrupt backup LBA pointer and confirm rejection.
            with dev.open('rb') as fh:
                with self.assertRaisesRegex(ValueError, 'backup LBA'):
                    system_disk._verify_gpt_copy(fh.fileno(), DISK_SECTORS - 1, DISK_BYTES, expect_backup_lba=99)
            # Corrupt primary entries_lba (with recomputed CRC) and confirm rejection.
            with dev.open('r+b') as fh:
                fh.seek(system_disk.SECTOR)
                hdr = bytearray(fh.read(system_disk.SECTOR))
                struct.pack_into('<Q', hdr, 72, 3)
                struct.pack_into('<I', hdr, 16, 0)
                struct.pack_into('<I', hdr, 16, zlib.crc32(hdr[:92]))
                fh.seek(system_disk.SECTOR)
                fh.write(hdr)
                fh.flush()
                with self.assertRaisesRegex(ValueError, 'entries LBA'):
                    system_disk._verify_gpt_copy(fh.fileno(), 1, DISK_BYTES, expect_backup_lba=DISK_SECTORS - 1)
            # Corrupt usable LBA range (with recomputed CRC) and confirm rejection.
            with dev.open('r+b') as fh:
                fh.seek(system_disk.SECTOR)
                hdr = bytearray(fh.read(system_disk.SECTOR))
                struct.pack_into('<Q', hdr, 40, 35)
                struct.pack_into('<I', hdr, 16, 0)
                struct.pack_into('<I', hdr, 16, zlib.crc32(hdr[:92]))
                fh.seek(system_disk.SECTOR)
                fh.write(hdr)
                fh.flush()
                with self.assertRaisesRegex(ValueError, 'usable LBA range'):
                    system_disk._verify_gpt_copy(fh.fileno(), 1, DISK_BYTES, expect_backup_lba=DISK_SECTORS - 1)

    def test_write_external_disk_rejects_bad_postwrite_mbr(self):
        good_mbr = bytearray(system_disk.SECTOR)
        good_mbr[446 + 4] = 0xee
        struct.pack_into('<II', good_mbr, 446 + 8, 1, DISK_SECTORS - 1)
        good_mbr[510:512] = b'\x55\xaa'
        cases = [
            ('protective MBR verification', lambda m: m.__setitem__(slice(510, 512), b'\x00\x00')),
            ('protective MBR verification', lambda m: m.__setitem__(446 + 4, 0x07)),
            ('extra partition slots', lambda m: m.__setitem__(446 + 16 + 4, 0x83)),
            ('protective MBR range', lambda m: struct.pack_into('<I', m, 446 + 8, 2)),
            ('protective MBR range', lambda m: struct.pack_into('<I', m, 446 + 12, DISK_SECTORS - 2)),
        ]
        for pattern, mutate in cases:
            with tempfile.TemporaryDirectory() as tmp:
                dev, sys_root, mounts, swaps = self._setup(tmp)
                mkapfs = Path(tmp) / 'mkapfs'
                mkapfs.write_bytes(b'stub')
                os.chmod(mkapfs, 0o755)
                _, main_part = system_disk.geometry(DISK_BYTES)
                with dev.open('r+b') as fh:
                    fh.seek(main_part[0] + 32)
                    fh.write(b'NXSB')
                    fh.flush()

                def fake_assemble(os_img, path, logical, uuids, mk, scratch=None):
                    mbr = bytearray(good_mbr)
                    mutate(mbr)
                    with open(path, 'r+b') as out:
                        out.seek(0)
                        out.write(mbr)
                    return {}

                p1, p2, p3 = _patch_blk()
                with p1, p2, p3, mock.patch.object(system_disk, 'assemble', side_effect=fake_assemble):
                    with self.assertRaisesRegex(ValueError, pattern):
                        system_disk.write_external_disk(None, dev, {}, mkapfs, sysfs_root=sys_root,
                                                        mounts_path=mounts, swaps_path=swaps)

    def test_write_external_disk_rejects_oversized_and_non_int_logical(self):
        with tempfile.TemporaryDirectory() as tmp:
            dev, sys_root, mounts, swaps = self._setup(tmp)
            mkapfs = Path(tmp) / 'mkapfs'
            mkapfs.write_bytes(b'stub')
            os.chmod(mkapfs, 0o755)
            p1, p2, p3 = _patch_blk()
            with p1, p2, p3:
                for bad in (True, float(DISK_BYTES)):
                    with self.assertRaisesRegex(ValueError, 'integer byte count'):
                        system_disk.write_external_disk(None, dev, {}, mkapfs, logical=bad,
                                                        sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)
                with self.assertRaisesRegex(ValueError, 'exceeds device capacity'):
                    system_disk.write_external_disk(None, dev, {}, mkapfs, logical=DISK_BYTES + system_disk.MIB,
                                                    sysfs_root=sys_root, mounts_path=mounts, swaps_path=swaps)

    def test_parse_gpt_disk_guid_matches_system_disk_gpt_and_rejects_bad_headers(self):
        parts = dict(system_disk.gpt(DISK_BYTES))
        want = str(uuid.UUID(bytes_le=uuid.uuid5(system_disk.NAMESPACE, 'disk').bytes_le)).upper()
        self.assertEqual(system_disk.parse_gpt_disk_guid(parts[system_disk.SECTOR]), want)
        with self.assertRaisesRegex(ValueError, 'not a GPT header'):
            system_disk.parse_gpt_disk_guid(b'short')
        with self.assertRaisesRegex(ValueError, 'invalid GPT header fields'):
            system_disk.parse_gpt_disk_guid(parts[system_disk.SECTOR], current_lba=2)
        for off, fmt, val in ((8, '<I', 0x20000), (12, '<I', 91), (12, '<I', system_disk.SECTOR + 1), (20, '<I', 1)):
            bad = bytearray(parts[system_disk.SECTOR])
            struct.pack_into(fmt, bad, off, val)
            with self.assertRaisesRegex(ValueError, 'invalid GPT header fields'):
                system_disk.parse_gpt_disk_guid(bad, current_lba=1)


if __name__ == '__main__':
    unittest.main()
