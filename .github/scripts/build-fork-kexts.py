#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the fork's 6 modified native kexts purely on Linux inside erhai-macos-build (no macos-26, no KDK).

All inputs are 100% public open-source repositories pinned by commit/SHA-256:
  - apple-oss-distributions/xnu (pinned by pins/kernel.lock.toml, patched via tools/xnu-tree)
  - Droid-VM/macOS-DroidVM k27/iig DriverKit headers (pinned by pins/kernel-build.lock.toml)
  - apple-oss-distributions/IOStorageFamily (IOStorageFamily-333.40.1)
  - apple-oss-distributions/IOHIDFamily (IOHIDFamily-2222.40.11)
  - apple-oss-distributions/IOGraphics IOGraphicsTypes.h (IOGraphics-599)
  - APSL-2.0 IOHIDEventTypes.h & IOHIDEventFieldDefs.h
"""
import argparse
import base64
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import sys
import tomllib

REPO = Path(__file__).resolve().parents[2]
DRIVERS = REPO / 'drivers'
BOARD_TOML = REPO / 'boards/erhai/board.toml'
GLUE = DRIVERS / 'common/kext/NativeKextGlue.cpp'
CLANG = Path('/usr/lib/llvm-21/bin/clang')
MIG = Path('/opt/apple-toolchain/bin/mig')

IOSTORAGE_URL = 'https://github.com/apple-oss-distributions/IOStorageFamily.git'
IOSTORAGE_COMMIT = 'cb6ed80c16eef46aa79277815d025b53bb029251'
IOHID_URL = 'https://github.com/apple-oss-distributions/IOHIDFamily.git'
IOHID_COMMIT = 'fc78745e5f004903c250572af7303ff64f8c9b81'
ERHAISTATUS_URL = 'https://github.com/TakotsuboChen/ErhaiStatus-ext.git'
ERHAISTATUS_COMMIT = 'c413b3fb2907e44ce908a06d306d1839172ea322'

PINNED_FILES = [
    (
        'IOKit/graphics/IOGraphicsTypes.h',
        'https://raw.githubusercontent.com/apple-oss-distributions/IOGraphics/'
        '4d3fd008c80d1414c9da8f02ea67d534b47158c2/IOGraphicsFamily/IOKit/graphics/IOGraphicsTypes.h',
        'https://api.github.com/repos/apple-oss-distributions/IOGraphics/'
        'contents/IOGraphicsFamily/IOKit/graphics/IOGraphicsTypes.h?ref=4d3fd008c80d1414c9da8f02ea67d534b47158c2',
        'e7221e3a52e4e9d880f2ea89880d33fa0fb3df00997276d7e723ea3a698cda46',
    ),
    (
        'IOKit/hid/IOHIDEventTypes.h',
        'https://raw.githubusercontent.com/razmashat/IOHIDFamilt-source/'
        '2be65c829ebdf16ac1ff7b2ef11f78ba75f19148/IOHIDFamily/IOHIDEventTypes.h',
        'https://api.github.com/repos/razmashat/IOHIDFamilt-source/'
        'contents/IOHIDFamily/IOHIDEventTypes.h?ref=2be65c829ebdf16ac1ff7b2ef11f78ba75f19148',
        '622bc1939c06ca9d74ffa1f67ac3fcd419554f6ea49c67bb1f966dc9c9ff9062',
    ),
    (
        'IOKit/hid/IOHIDEventFieldDefs.h',
        'https://raw.githubusercontent.com/razmashat/IOHIDFamilt-source/'
        '2be65c829ebdf16ac1ff7b2ef11f78ba75f19148/IOHIDFamily/IOHIDEventFieldDefs.h',
        'https://api.github.com/repos/razmashat/IOHIDFamilt-source/'
        'contents/IOHIDFamily/IOHIDEventFieldDefs.h?ref=2be65c829ebdf16ac1ff7b2ef11f78ba75f19148',
        '79e4f831816ac6cf6e703fab0d25df22999947e09b4eafd229bb582c97003547',
    ),
]

FEATURE_HEADERS = {
    'config_dtrace.h': '#define CONFIG_DTRACE 1\n',
    'crypto.h': '#define CRYPTO 1\n',
    'hibernation.h': '#define HIBERNATION 0\n',
    'iokitcpp.h': '#define IOKITCPP 1\n',
    'kdebug.h': '#define KDEBUG 0\n',
    'mach_assert.h': '#define MACH_ASSERT 0\n',
    'networking.h': '#define NETWORKING 1\n',
    'meta_features.h': (
        '#include <iokitcpp.h>\n#include <kdebug.h>\n#include <networking.h>\n'
        '#include <hibernation.h>\n#include <crypto.h>\n#include <config_dtrace.h>\n'
        '#include <mach_assert.h>\n'
    ),
}

MIG_USER = [
    'clock', 'clock_priv', 'host_priv', 'host_security', 'mach_host',
    'mach_port', 'mach_vm', 'processor', 'processor_set', 'task', 'thread_act', 'vm_map', 'upl',
]
MIG_SERVER = ['clock_reply', 'exc', 'mach_exc', 'notify']

COMMON_INC = [
    DRIVERS / 'common/include',
    DRIVERS / 'common/irq',
    DRIVERS / 'common/smmu',
    DRIVERS / 'common/scm',
    DRIVERS / 'common/mdt',
    DRIVERS / 'common/fat',
    DRIVERS / 'common/rpmh',
    DRIVERS / 'common/hid',
]

# Exact DEVELOPMENT_ARM64_BCM2837 kernel compiler defines (matches upstream XNU build).
CPP_DEFS = [
    'XNU_BUILT_WITH_BTI', 'ARM64_BOARD_CONFIG_BCM2837', 'arm64', 'ARM64', '__ARM64__', 'LP64',
    'PAGE_SIZE_FIXED', 'VM_KERNEL_LINK_ADDRESS=0xfffffff007004000', '__API__=v4', 'IOASSERT=0',
    'XNU_TARGET_OS_OSX', 'XNU_PLATFORM_iPhoneOS', 'APPLE', 'KERNEL', 'KERNEL_PRIVATE', 'XNU_KERNEL_PRIVATE',
    'PRIVATE', '__MACHO__=1', 'volatile=__volatile', 'XNU_KERN_EVENT_DATA_IS_VLA',
    'CURRENT_MACHINE_CONFIG_LC=bcm2837', 'INET', 'MACH', 'VLAN', 'IF_FAKE', 'IF_HEADLESS', 'IF_REDIRECT',
    'AH_ALL_CRYPTO', 'PF', 'PFLOG', 'DUMMYNET', 'TRAFFIC_MGT', 'MULTICAST', 'MULTIPATH', 'MPTCP', 'SYSV_SEM',
    'SYSV_MSG', 'SYSV_SHM', 'PSYNCH', 'FLOW_DIVERT', 'NECP', 'CONTENT_FILTER', 'PACKET_MANGLER', 'SKYWALK',
    'CONFIG_NEXUS_USER_PIPE', 'CONFIG_NEXUS_KERNEL_PIPE', 'CONFIG_NEXUS_FLOWSWITCH', 'CONFIG_NEXUS_NETIF',
    'KCTL_TEST', 'SOCKETS', 'SENDFILE', 'CONFIG_FSE', 'CONFIG_IMAGEBOOT', 'CONFIG_IMAGEBOOT_IMG4', 'FIFO',
    'FDESC', 'DEVFS', 'ROUTEFS', 'NULLFS', 'BINDFS', 'FS_COMPRESSION', 'NAMEDSTREAMS', 'CONFIG_APPLEDOUBLE',
    'CONFIG_VOLFS', 'CONFIG_IMGSRC_ACCESS', 'CONFIG_TRIGGERS', 'CONFIG_EXT_RESOLVER', 'CONFIG_SEARCHFS',
    'CONFIG_MNT_SUID', 'CONFIG_MNT_ROOTSNAP', 'CONFIG_FIRMLINKS', 'CONFIG_DATALESS_FILES',
    'CONFIG_UNION_MOUNTS', 'CONFIG_FILE_LEASES', 'CONFIG_NETBOOT', 'IPSEC', 'IPSEC_ESP', 'CRYPTO_SHA2',
    'ENCRYPTED_SWAP', 'CONFIG_IMG4', 'ZLIB', 'IF_BRIDGE', 'CONFIG_KN_HASHSIZE=64', 'CONFIG_VNODES=263168',
    'CONFIG_NC_HASH=4096', 'CONFIG_VFS_NAMES=4096', 'CONFIG_MAX_CLUSTERS=8', 'CONFIG_MIN_NBUF=256',
    'CONFIG_MIN_NIOBUF=128', 'CONFIG_NMBCLUSTERS=((1024 * 512) / MCLBYTES)', 'CONFIG_TCBHASHSIZE=4096',
    'CONFIG_AIO_MAX=90', 'CONFIG_AIO_PROCESS_MAX=16', 'CONFIG_AIO_THREAD_COUNT=4', 'CONFIG_MAXVIFS=32',
    'CONFIG_MFCTBLSIZ=256', 'CONFIG_MSG_BSIZE_REL=131072', 'CONFIG_MSG_BSIZE_DEV=131072',
    'CONFIG_MSG_BSIZE=CONFIG_MSG_BSIZE_DEV', 'CONFIG_IPC_TABLE_ENTRIES_SIZE_MAX=7340032',
    'CONFIG_IPC_TABLE_REQUEST_SIZE_MAX=2097152', 'CONFIG_IPC_KERNEL_MAP_SIZE=64', 'CONFIG_PMAP_PPL',
    'NOS_ARM_ASM', 'NOS_ARM_PMAP', 'CONFIG_DYNAMIC_CODE_SIGNING', 'CONFIG_SECOND_STATIC_TRUST_CACHE',
    'CONFIG_SUPPLEMENTAL_SIGNATURES', 'CONFIG_CODE_DECRYPTION', 'CONFIG_PROTECT', 'CONFIG_MEMORYSTATUS',
    'CONFIG_DEFERRED_RECLAIM', 'CONFIG_PHYS_WRITE_ACCT', 'VM_PRESSURE_EVENTS', 'CONFIG_IOSCHED',
    'CONFIG_IO_ACCOUNTING', 'IMPORTANCE_INHERITANCE', 'CONFIG_TELEMETRY', 'CONFIG_PROC_UUID_POLICY',
    'CONFIG_ECC_LOGGING', 'CONFIG_COREDUMP', 'CONFIG_UCOREDUMP', 'CONFIG_VNGUARD', 'CONFIG_SLEEP',
    'CONFIG_MAX_THREADS=500', 'NO_KERNEL_HID', 'LIBKERNCPP', 'CONFIG_BLOCKS', 'CONFIG_KEC_FIPS',
    'CONFIG_PERSONAS', 'CONFIG_MACF', 'CONFIG_MACF_SOCKET_SUBSET', 'CONFIG_AUDIT', 'CONFIG_ARCADE',
    'CONFIG_SETUID', 'CONFIG_SECURE_BSD_ROOT', 'CONFIG_KAS_INFO', 'CONFIG_PROC_RESOURCE_LIMITS',
    'CONFIG_ZLEAKS', 'CONFIG_VOUCHER_DEPRECATED', 'KPERF', 'PGO', 'DEVELOPMENT', 'MACH_BSD', 'IOKIT',
    'CONFIG_THREAD_MAX=2560', 'CONFIG_TASK_MAX=1024', 'CONFIG_ZONE_MAP_MIN=120586240',
    'CONFIG_VC_PROGRESS_WHITE', 'CONFIG_SCHED_TIMESHARE_CORE', 'CONFIG_CLUTCH', 'CONFIG_SCHED_AUTO_JOIN',
    'CONFIG_SCHED_SFI', 'CONFIG_SCHED_DEFERRED_AST', 'CONFIG_PREADOPT_TG',
    'CONFIG_SKIP_PRECISE_USER_KERNEL_TIME', 'MACH_KDP', 'CONFIG_SERIAL_KDP',
    'CONFIG_KDP_INTERACTIVE_DEBUGGING', 'CONFIG_KDP_COREDUMP_ENCRYPTION', 'CONFIG_TASKWATCH',
    'CONFIG_USER_NOTIFICATION', 'CONFIG_ATM', 'CONFIG_COALITIONS', 'CONFIG_SYSDIAGNOSE', 'CONFIG_CSR',
    'CONFIG_CSR_FROM_DT', 'CONFIG_IO_COMPRESSION_STATS', 'SERIAL_CONSOLE', 'VIDEO_CONSOLE',
    'CONFIG_REQUIRES_U32_MUNGING', 'CONFIG_MACH_BRIDGE_RECV_TIME', 'CONFIG_QUIESCE_COUNTER',
    'CONFIG_ARM_PFZ', 'CONFIG_DARKBOOT', 'CONFIG_SERVICE_PORT_INFO', 'CONFIG_DELAY_IDLE_SLEEP',
    'CONFIG_PROC_UDATA_STORAGE', 'CONFIG_DEBUG_SYSCALL_REJECTION', 'CONFIG_EXT_PANICLOG',
    'CONFIG_TASK_SUSPEND_STATS', 'ALTERNATE_DEBUGGER', 'CONFIG_MACH_APPROXIMATE_TIME',
    'CONFIG_KERNEL_INTEGRITY', 'CONFIG_RESLIDE_SHARED_CACHE', '__PTRAUTH_INTRINSICS__=1',
    'XNU_SOURCE_CORECRYPTO14=0', 'XNU_SOURCE_PTHREAD=0', 'XNU_NATIVE_PAN=1', 'XNU_ARM_DT_PLATFORM=1',
    'XNU_ARMCPU=1', 'XNU_NATIVE_CS_HASH_CACHE=1', 'XNU_VM_GUEST=0', 'XNU_OWNER_DATA_MOUNT=1',
    'XNU_NATIVE_RAM_BLOCK=1', 'XNU_OWNER_CACHE_MOUNT=1', 'XNU_OWNER_BOOT_MANIFEST=1',
    'SM8750_SLEEP_SDAM_OFFSET=0x68', 'DRIVER_PRIVATE', 'IOKIT_KERNEL_PRIVATE', 'DRIVERKIT_PRIVATE=1',
    'IOMATCHDEBUG=1', 'IOALLOCDEBUG=1', 'PRIVATE_WIFI_ONLY=1',
]
C_DEFS = [
    'ARM64_BOARD_CONFIG_BCM2837', 'arm64', 'ARM64', '__ARM64__', 'LP64', 'PAGE_SIZE_FIXED',
    'VM_KERNEL_LINK_ADDRESS=0xfffffff007004000', 'XNU_BUILT_WITH_BTI', '__API__=v4', 'XNU_TARGET_OS_OSX',
    'XNU_PLATFORM_iPhoneOS', 'APPLE', 'KERNEL', 'KERNEL_PRIVATE', 'XNU_KERNEL_PRIVATE', 'PRIVATE',
    '__MACHO__=1', 'volatile=__volatile', 'XNU_KERN_EVENT_DATA_IS_VLA', 'CURRENT_MACHINE_CONFIG_LC=bcm2837',
    'MACH', 'AH_ALL_CRYPTO', 'TRAFFIC_MGT', 'MULTICAST', 'PSYNCH', 'FLOW_DIVERT', 'NECP', 'CONTENT_FILTER',
    'PACKET_MANGLER', 'CONFIG_IMAGEBOOT_IMG4', 'NULLFS', 'BINDFS', 'NAMEDSTREAMS', 'CONFIG_APPLEDOUBLE',
    'CONFIG_VOLFS', 'CONFIG_IMGSRC_ACCESS', 'CONFIG_EXT_RESOLVER', 'CONFIG_SEARCHFS', 'CONFIG_MNT_SUID',
    'CONFIG_MNT_ROOTSNAP', 'CONFIG_FIRMLINKS', 'CONFIG_DATALESS_FILES', 'CONFIG_UNION_MOUNTS',
    'CONFIG_FILE_LEASES', 'CONFIG_NETBOOT', 'IPSEC', 'IPSEC_ESP', 'CRYPTO_SHA2', 'ENCRYPTED_SWAP',
    'CONFIG_IMG4', 'CONFIG_KN_HASHSIZE=64', 'CONFIG_VNODES=263168', 'CONFIG_NC_HASH=4096',
    'CONFIG_VFS_NAMES=4096', 'CONFIG_MAX_CLUSTERS=8', 'CONFIG_MIN_NBUF=256', 'CONFIG_MIN_NIOBUF=128',
    'CONFIG_NMBCLUSTERS=((1024 * 512) / MCLBYTES)', 'CONFIG_TCBHASHSIZE=4096', 'CONFIG_AIO_MAX=90',
    'CONFIG_AIO_PROCESS_MAX=16', 'CONFIG_AIO_THREAD_COUNT=4', 'CONFIG_MAXVIFS=32', 'CONFIG_MFCTBLSIZ=256',
    'CONFIG_MSG_BSIZE_REL=131072', 'CONFIG_MSG_BSIZE_DEV=131072', 'CONFIG_MSG_BSIZE=CONFIG_MSG_BSIZE_DEV',
    'CONFIG_IPC_TABLE_ENTRIES_SIZE_MAX=7340032', 'CONFIG_IPC_TABLE_REQUEST_SIZE_MAX=2097152',
    'CONFIG_IPC_KERNEL_MAP_SIZE=64', 'CONFIG_PMAP_PPL', 'NOS_ARM_ASM', 'NOS_ARM_PMAP',
    'CONFIG_DYNAMIC_CODE_SIGNING', 'CONFIG_SECOND_STATIC_TRUST_CACHE', 'CONFIG_SUPPLEMENTAL_SIGNATURES',
    'CONFIG_CODE_DECRYPTION', 'CONFIG_PROTECT', 'CONFIG_MEMORYSTATUS', 'CONFIG_DEFERRED_RECLAIM',
    'CONFIG_PHYS_WRITE_ACCT', 'VM_PRESSURE_EVENTS', 'CONFIG_IOSCHED', 'CONFIG_IO_ACCOUNTING',
    'CONFIG_TELEMETRY', 'CONFIG_PROC_UUID_POLICY', 'CONFIG_COREDUMP', 'CONFIG_UCOREDUMP', 'CONFIG_VNGUARD',
    'IOKITCPP', 'CONFIG_SLEEP', 'CONFIG_MAX_THREADS=500', 'NO_KERNEL_HID', 'LIBKERNCPP', 'CONFIG_BLOCKS',
    'CONFIG_KEC_FIPS', 'CONFIG_PERSONAS', 'CONFIG_MACF_SOCKET_SUBSET', 'CONFIG_ARCADE', 'CONFIG_SETUID',
    'CONFIG_SECURE_BSD_ROOT', 'CONFIG_KAS_INFO', 'CONFIG_PROC_RESOURCE_LIMITS', 'CONFIG_ZLEAKS',
    'CONFIG_VOUCHER_DEPRECATED', 'KPERF', 'PGO', 'DEVELOPMENT', 'MACH_BSD', 'IOKIT',
    'CONFIG_THREAD_MAX=2560', 'CONFIG_TASK_MAX=1024', 'CONFIG_ZONE_MAP_MIN=120586240',
    'CONFIG_VC_PROGRESS_WHITE', 'CONFIG_SCHED_TIMESHARE_CORE', 'CONFIG_CLUTCH', 'CONFIG_SCHED_AUTO_JOIN',
    'CONFIG_SCHED_SFI', 'CONFIG_SCHED_DEFERRED_AST', 'CONFIG_PREADOPT_TG',
    'CONFIG_SKIP_PRECISE_USER_KERNEL_TIME', 'MACH_KDP', 'CONFIG_SERIAL_KDP',
    'CONFIG_KDP_INTERACTIVE_DEBUGGING', 'CONFIG_KDP_COREDUMP_ENCRYPTION', 'CONFIG_TASKWATCH',
    'CONFIG_USER_NOTIFICATION', 'CONFIG_ATM', 'CONFIG_COALITIONS', 'CONFIG_SYSDIAGNOSE', 'CONFIG_CSR',
    'CONFIG_CSR_FROM_DT', 'CONFIG_IO_COMPRESSION_STATS', 'SERIAL_CONSOLE', 'VIDEO_CONSOLE',
    'CONFIG_REQUIRES_U32_MUNGING', 'CONFIG_MACH_BRIDGE_RECV_TIME', 'CONFIG_QUIESCE_COUNTER',
    'CONFIG_ARM_PFZ', 'CONFIG_DARKBOOT', 'CONFIG_SERVICE_PORT_INFO', 'CONFIG_DELAY_IDLE_SLEEP',
    'CONFIG_PROC_UDATA_STORAGE', 'CONFIG_DEBUG_SYSCALL_REJECTION', 'CONFIG_EXT_PANICLOG',
    'CONFIG_TASK_SUSPEND_STATS', 'ALTERNATE_DEBUGGER', 'CONFIG_MACH_APPROXIMATE_TIME',
    'CONFIG_KERNEL_INTEGRITY', 'CONFIG_RESLIDE_SHARED_CACHE', '__PTRAUTH_INTRINSICS__=1',
    'XNU_SOURCE_CORECRYPTO14=0', 'XNU_SOURCE_PTHREAD=0', 'XNU_NATIVE_PAN=1', 'XNU_ARM_DT_PLATFORM=1',
    'XNU_ARMCPU=1', 'XNU_NATIVE_CS_HASH_CACHE=1', 'XNU_VM_GUEST=0', 'XNU_OWNER_DATA_MOUNT=1',
    'XNU_NATIVE_RAM_BLOCK=1', 'XNU_OWNER_CACHE_MOUNT=1', 'XNU_OWNER_BOOT_MANIFEST=1',
    'SM8750_SLEEP_SDAM_OFFSET=0x68', 'DRIVER_PRIVATE', '_KERNEL_BUILD', 'KERNEL_BUILD', 'MACH_KERNEL',
    'BSD_BUILD', 'BSD_KERNEL_PRIVATE',
]


def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


def run(cmd, *, cwd=None, env=None):
    subprocess.run([str(c) for c in cmd], cwd=cwd, env=env, check=True)


def git_env():
    return dict(os.environ, GIT_CONFIG_COUNT='1', GIT_CONFIG_KEY_0='http.version', GIT_CONFIG_VALUE_0='HTTP/1.1')


def git_fetch_commit(dest, url, commit, sparse=None):
    marker = dest / '.pinned'
    if marker.is_file() and marker.read_text().strip() == commit:
        return
    shutil.rmtree(dest, ignore_errors=True)
    dest.mkdir(parents=True)
    env = git_env()
    run(['git', '-C', dest, 'init', '--quiet'], env=env)
    run(['git', '-C', dest, 'remote', 'add', 'origin', url], env=env)
    if sparse:
        run(['git', '-C', dest, 'config', 'core.sparseCheckout', 'true'], env=env)
        (dest / '.git/info/sparse-checkout').write_text(sparse + '\n')
    run(['git', '-C', dest, 'fetch', '--quiet', '--depth', '1', '--filter=blob:none', 'origin', commit], env=env)
    run(['git', '-C', dest, 'checkout', '--quiet', 'FETCH_HEAD'], env=env)
    marker.write_text(commit + '\n')


def fetch_pinned_file(dest, raw_url, api_url, want_sha256):
    if dest.is_file() and sha256_bytes(dest.read_bytes()) == want_sha256:
        return
    dest.parent.mkdir(parents=True, exist_ok=True)
    for url, is_api in ((raw_url, False), (api_url, True)):
        tmp = dest.with_suffix(dest.suffix + '.part')
        cmd = ['curl', '-4', '-fL', '--http1.1', '--retry', '4', '--retry-all-errors', '--retry-delay', '2',
               '-sS', '-o', str(tmp)]
        if is_api:
            cmd += ['-H', 'Accept: application/vnd.github+json']
            tok = os.environ.get('GH_TOKEN') or os.environ.get('GITHUB_TOKEN')
            if tok:
                cmd += ['-H', f'Authorization: Bearer {tok}']
        cmd.append(url)
        rc = subprocess.run(cmd).returncode
        if rc != 0 or not tmp.is_file():
            tmp.unlink(missing_ok=True)
            continue
        data = base64.b64decode(json.loads(tmp.read_text())['content']) if is_api else tmp.read_bytes()
        tmp.unlink(missing_ok=True)
        if sha256_bytes(data) == want_sha256:
            dest.write_bytes(data)
            return
    raise SystemExit(f'Failed fetching SHA-256 verified header: {dest.name}')


def prepare_sources(work, xnu_override=None, deps_override=None):
    deps = deps_override.resolve() if deps_override else work / 'deps'
    deps.mkdir(parents=True, exist_ok=True)

    # 1. Pinned XNU + repository kernel patches (via tools/xnu-tree).
    if xnu_override:
        xnu = xnu_override.resolve()
    else:
        xnu = work / 'xnu'
        if not (xnu / '.git').exists():
            run([sys.executable, REPO / 'tools/xnu-tree', 'sync', xnu], env=git_env())

    # 2. Pinned open-source Droid-VM k27/iig DriverKit headers.
    kb = tomllib.loads((REPO / 'pins/kernel-build.lock.toml').read_text())['builder']
    iig_root = deps / 'builder'
    git_fetch_commit(iig_root, kb['url'], kb['commit'], sparse='k27/iig/DEVELOPMENT_ARM64_BCM2837/iokit/DriverKit')
    iig_dir = iig_root / 'k27/iig/DEVELOPMENT_ARM64_BCM2837/iokit/DriverKit'

    # 3. Pinned open-source IOStorageFamily & IOHIDFamily headers.
    iostor = deps / 'IOStorageFamily'
    git_fetch_commit(iostor, IOSTORAGE_URL, IOSTORAGE_COMMIT)
    iohid = deps / 'IOHIDFamily'
    git_fetch_commit(iohid, IOHID_URL, IOHID_COMMIT)

    # 4. SHA-256 verified standalone APSL-2.0 headers.
    extra = deps / 'extra'
    for rel, raw_url, api_url, digest in PINNED_FILES:
        fetch_pinned_file(extra / rel, raw_url, api_url, digest)

    return xnu, iig_dir, iostor, iohid, extra


def generate_mig(os_exp, xnu):
    mach_dir = os_exp / 'mach'
    if (mach_dir / '.mig-done').is_file():
        return
    if mach_dir.is_symlink():
        mach_dir.unlink()
        mach_dir.mkdir()
        for child in (xnu / 'osfmk/mach').iterdir():
            (mach_dir / child.name).symlink_to(child)
    mig_env = dict(os.environ, PATH='/opt/apple-toolchain/bin:/usr/lib/llvm-21/bin:/usr/bin:/bin',
                   MIGCC=str(CLANG), MIGCOM='/opt/apple-toolchain/bin/migcom')
    common = [
        '-cc', str(CLANG),
        '-DKERNEL', '-DKERNEL_PRIVATE',
        '-DXNU_KERNEL_PRIVATE', '-DPRIVATE', '-D__API__=v4',
        '-Darm64', '-DARM64', '-D__ARM64__', '-DLP64', '-DPAGE_SIZE_FIXED',
        '-D__MACHO__=1', '-DAPPLE', '-D__arm64__', '-D__LP64__',
        f'-I{os_exp}',
        f'-I{xnu / "bsd"}',
        f'-I{xnu / "libkern"}',
        f'-I{xnu / "pexpert"}',
        f'-I{xnu / "EXTERNAL_HEADERS"}',
    ]
    def run_mig(name, server):
        defs_file = xnu / 'osfmk/mach' / f'{name}.defs'
        if not defs_file.is_file():
            return
        flag, out_name = ('-sheader', f'{name}_server.h') if server else ('-header', f'{name}.h')
        other = '-header' if server else '-sheader'
        cmd = [str(MIG), flag, str(mach_dir / out_name), other, '/dev/null',
               '-user', '/dev/null', '-server', '/dev/null', *common, str(defs_file)]
        res = subprocess.run(cmd, env=mig_env, capture_output=True, text=True)
        if res.returncode:
            raise SystemExit(f'MIG failed for {name} (server={server}):\n{res.stderr}')
    for n in MIG_USER:
        run_mig(n, False)
    for n in MIG_SERVER:
        run_mig(n, True)
    (mach_dir / '.mig-done').write_text('ok\n')


def stage_headers(work, xnu, iig_dir, iostor, iohid, extra):
    inc = work / 'include'
    feat = work / 'features'
    exp = work / 'EXPORT_HDRS'
    shutil.rmtree(inc, ignore_errors=True)
    shutil.rmtree(feat, ignore_errors=True)
    inc.mkdir(parents=True)
    feat.mkdir(parents=True)
    for name, body in FEATURE_HEADERS.items():
        (feat / name).write_text(body)
    for src in (
        DRIVERS / 'common/smmu/Sm8750SmmuLock.h',
        DRIVERS / 'common/smmu/DramStage1.h',
        DRIVERS / 'common/log/LogLine.h',
        DRIVERS / 'soc/frametrace/FrameTrace.h',
        DRIVERS / 'soc/gpu/GpuFrame.h',
    ):
        shutil.copyfile(src, inc / src.name)
    run([sys.executable, DRIVERS / 'soc/wifi/board-header.py', BOARD_TOML, inc / 'ErhaiWifiBoard.h'])
    run([sys.executable, DRIVERS / 'soc/usb/host/board-header.py', BOARD_TOML, inc / 'ErhaiUsbHostBoard.h'])
    run([sys.executable, DRIVERS / 'soc/power/compile.py', '--header', BOARD_TOML, inc / 'ErhaiPowerBoard.h'])
    board = tomllib.loads(BOARD_TOML.read_text())
    (inc / 'ErhaiUsbRepeater.inc').write_text(''.join(
        f'{{0x{reg:02x}, 0x{val:02x}}},\n' for reg, val in board['usb']['repeater']['tuning']))

    # IOKit/storage (IOStorageFamily-333.40.1)
    stor_dir = inc / 'IOKit/storage'
    stor_dir.mkdir(parents=True)
    for h in iostor.glob('*.h'):
        (stor_dir / h.name).symlink_to(h)

    # IOKit/hid, IOKit/hidevent, IOKit/hidsystem (IOHIDFamily-2222.40.11 + APSL-2.0 event defs)
    for sub in ('hid', 'hidevent', 'hidsystem'):
        (inc / 'IOKit' / sub).mkdir(parents=True)
    for h in (iohid / 'IOHIDFamily').glob('*.h'):
        (inc / 'IOKit/hid' / h.name).symlink_to(h)
        (inc / 'IOKit/hidevent' / h.name).symlink_to(h)
    for h in (iohid / 'IOHIDSystem/IOKit/hidsystem').glob('*.h'):
        (inc / 'IOKit/hidsystem' / h.name).symlink_to(h)
    evt_types = (extra / 'IOKit/hid/IOHIDEventTypes.h').read_text()
    evt_compat = (
        evt_types
        + '\n#ifndef IOHID_EVENT_TIMESTAMP_TYPE_COMPAT\n'
        '#define IOHID_EVENT_TIMESTAMP_TYPE_COMPAT\n'
        'typedef uint32_t IOHIDEventTimestampType;\n'
        '#endif\n'
    )
    (inc / 'IOKit/hid/IOHIDEventTypes.h').write_text(evt_compat)
    (inc / 'IOKit/hidevent/IOHIDEventTypes.h').write_text(evt_compat)
    (inc / 'IOKit/hid/IOHIDEventFieldDefs.h').symlink_to(extra / 'IOKit/hid/IOHIDEventFieldDefs.h')

    # IOKit/graphics/IOGraphicsTypes.h
    gfx_dir = inc / 'IOKit/graphics'
    gfx_dir.mkdir(parents=True)
    (gfx_dir / 'IOGraphicsTypes.h').symlink_to(extra / 'IOKit/graphics/IOGraphicsTypes.h')

    # Minimal HIDDriverKit Dispatch(IORPC) macro headers (no DriverKit ivars/virtuals added).
    hdk = inc / 'HIDDriverKit'
    hdk.mkdir(parents=True)
    (hdk / 'IOHIDEventService.h').write_text(
        '#pragma once\n'
        '#define IOHIDEventService_Methods public: virtual kern_return_t Dispatch(const IORPC rpc) APPLE_KEXT_OVERRIDE;\n'
        '#define IOHIDEventService_KernelMethods\n'
    )
    (hdk / 'IOHIDInterface.h').write_text(
        '#pragma once\n'
        '#define IOHIDInterface_Methods public: virtual kern_return_t Dispatch(const IORPC rpc) APPLE_KEXT_OVERRIDE;\n'
        '#define IOHIDInterface_KernelMethods\n'
    )

    # Minimal TargetConditionals.h for open-source IOStorageFamily/IOHIDFamily headers.
    (inc / 'TargetConditionals.h').write_text(
        '#ifndef __TARGETCONDITIONALS__\n#define __TARGETCONDITIONALS__\n'
        '#ifndef TARGET_OS_MAC\n#define TARGET_OS_MAC 1\n#endif\n'
        '#ifndef TARGET_OS_WIN32\n#define TARGET_OS_WIN32 0\n#endif\n'
        '#ifndef TARGET_OS_UNIX\n#define TARGET_OS_UNIX 0\n#endif\n'
        '#ifndef TARGET_OS_OSX\n#define TARGET_OS_OSX 1\n#endif\n'
        '#ifndef TARGET_OS_IPHONE\n#define TARGET_OS_IPHONE 1\n#endif\n'
        '#ifndef TARGET_OS_IOS\n#define TARGET_OS_IOS 1\n#endif\n'
        '#ifndef TARGET_OS_SIMULATOR\n#define TARGET_OS_SIMULATOR 0\n#endif\n'
        '#ifndef TARGET_OS_EMBEDDED\n#define TARGET_OS_EMBEDDED 0\n#endif\n'
        '#ifndef TARGET_OS_DRIVERKIT\n#define TARGET_OS_DRIVERKIT 0\n#endif\n'
        '#ifndef TARGET_CPU_ARM64\n#define TARGET_CPU_ARM64 1\n#endif\n'
        '#ifndef TARGET_RT_64_BIT\n#define TARGET_RT_64_BIT 1\n#endif\n'
        '#ifndef TARGET_RT_LITTLE_ENDIAN\n#define TARGET_RT_LITTLE_ENDIAN 1\n#endif\n'
        '#endif\n'
    )

    if not exp.is_dir():
        exp.mkdir(parents=True)
        for sub in ('bsd', 'libkern', 'pexpert', 'libsa', 'security', 'san'):
            s = xnu / sub
            if s.is_dir():
                (exp / sub).symlink_to(s)
        io_exp = exp / 'iokit'
        io_exp.mkdir()
        for child in (xnu / 'iokit').iterdir():
            if child.name == 'DriverKit':
                continue
            (io_exp / child.name).symlink_to(child)
        dk_exp = io_exp / 'DriverKit'
        dk_exp.mkdir()
        for child in (xnu / 'iokit/DriverKit').iterdir():
            (dk_exp / child.name).symlink_to(child)
        for child in iig_dir.iterdir():
            dst = dk_exp / child.name
            if not dst.exists() and not dst.is_symlink():
                dst.symlink_to(child)
        os_exp = exp / 'osfmk'
        os_exp.mkdir()
        for child in (xnu / 'osfmk').iterdir():
            (os_exp / child.name).symlink_to(child)
        (os_exp / 'string.h').symlink_to(xnu / 'osfmk/libsa/string.h')
    generate_mig(exp / 'osfmk', xnu)
    return inc, feat, exp


def base_flags(inc_root, feat, exp, xnu, work, is_c):
    cmd = [
        str(CLANG),
        '-xc' if is_c else '-xc++',
        '--target=arm64e-apple-ios26.0.0',
        '-arch', 'arm64e',
        '-march=armv8.5a+crypto',
        '-std=gnu11' if is_c else '-std=gnu++2b',
        '-c', '-O2', '-mkernel', '-fapple-kext',
        '-nostdlibinc', '-fno-builtin', '-fno-common',
        '-ftrivial-auto-var-init=zero', '-fsigned-bitfields', '-fmerge-all-constants',
        '-momit-leaf-frame-pointer', '-fno-strict-aliasing',
        '-mios-version-min=26.0',
        '-fptrauth-function-pointer-type-discrimination',
        f'-ffile-prefix-map={REPO}=/project',
        f'-ffile-prefix-map={work}=/build',
        f'-ffile-prefix-map={xnu}=/xnu',
        '-U', 'ARM_LARGE_MEMORY', '-U', 'ARM_LARGE_MEMORY_KERNONLY',
    ]
    if not is_c:
        cmd += ['-fsized-deallocation', '-fc++-static-destructors=none']
    for d in (C_DEFS if is_c else CPP_DEFS):
        cmd += ['-D', d]
    cmd += ['-include', str(feat / 'meta_features.h')]
    for h in [
        feat,
        xnu / 'iokit',
        exp / 'iokit', exp / 'osfmk', exp / 'bsd', exp / 'libkern',
        exp / 'pexpert', exp / 'libsa', exp / 'security', exp / 'san',
        xnu / 'EXTERNAL_HEADERS',
        inc_root,
        *COMMON_INC,
    ]:
        cmd += ['-I', str(h)]
    cmd += [
        '-Wall', '-Wextra', '-Werror',
        '-Wno-unused-parameter', '-Wno-c99-designator', '-Wno-reorder-init-list',
        '-Wno-deprecated-enum-enum-conversion', '-Wframe-larger-than=2048',
        '-Wno-unnecessary-virtual-specifier', '-Wno-missing-designated-field-initializers',
        '-Wno-error=unknown-warning-option',
    ]
    return cmd


def compile_kext(out_root, prefix, name, sources, includes, defines, descriptor,
                 inc_root, feat, exp, xnu, work):
    target = out_root / prefix / name
    target.mkdir(parents=True, exist_ok=True)
    tag = re.sub(r'^(Sm8750|Adreno830|Erhai)', '', name) or name
    built_names = []
    for src in [*sources, GLUE]:
        src = Path(src).resolve()
        dst = target / (src.stem + '.o')
        cmd = base_flags(inc_root, feat, exp, xnu, work, src.suffix == '.c') + [f'-DSM8750_KEXT_NAME="{tag}"']
        for i in includes:
            cmd += ['-I', str(i)]
        for d in defines:
            cmd += ['-U', d[2:]] if d.startswith('U:') else ['-D', d]
        cmd += [str(src), '-o', str(dst)]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode:
            print(res.stdout + res.stderr, file=sys.stderr)
            raise SystemExit(f'Failed compiling {prefix}/{name}/{src.name}')
        built_names.append(f'/build/{prefix}/{name}/{dst.name}')
        print(f'OK {prefix}/{name}/{dst.name} ({dst.stat().st_size} B)')
    (target / 'objects.json').write_text(json.dumps(built_names, indent=1) + '\n')
    spec = json.loads(Path(descriptor).read_text())
    if name in ('NativeUfs', 'Sm8750Dwc3'):
        spec.setdefault('libraries', {})['org.erhai.driver.ARMPlatformStandIn'] = '1.0.0'
    spec['objects'] = f'/build/{prefix}/{name}/objects.json'
    (out_root / prefix / f'{name}.json').write_text(json.dumps(spec, indent=2) + '\n')


def compile_erhaistatus(deps, out_root):
    src = deps / 'ErhaiStatus-ext'
    git_fetch_commit(src, ERHAISTATUS_URL, ERHAISTATUS_COMMIT)
    run([sys.executable, src / 'tests/localization_test.py'])
    sdk = os.environ.get('MACOS_SDK')
    if not sdk:
        raise SystemExit('MACOS_SDK is not set in build container')
    stage = out_root / 'erhaistatus'
    build_tmp = deps / 'erhaistatus-build'
    shutil.rmtree(stage, ignore_errors=True)
    shutil.rmtree(build_tmp, ignore_errors=True)
    stage.mkdir(parents=True)
    build_tmp.mkdir(parents=True)
    entitlements = build_tmp / 'ErhaiStatus.entitlements.plist'
    entitlements.write_bytes(plistlib.dumps({'com.apple.private.tcc.allow': ['kTCCServiceAccessibility']}))
    env = dict(
        os.environ,
        SDK=sdk,
        CC='/usr/lib/ccache/clang',
        LD='/opt/apple-toolchain/bin/aarch64-apple-darwin-ld',
        SIGNER='/usr/local/bin/rcodesign',
        ARCHS='arm64',
    )
    run([sys.executable, src / 'build.py', build_tmp, '--entitlements', entitlements], env=env)
    app_src = build_tmp / 'ErhaiStatus.app'
    app_dst = stage / 'ErhaiStatus.app'
    shutil.copytree(app_src, app_dst, symlinks=False)
    (app_dst / 'Contents/MacOS/ErhaiStatus').chmod(0o755)
    for rel in (
        'Contents/MacOS/ErhaiStatus',
        'Contents/Info.plist',
        'Contents/Resources/AppIcon.icns',
        'Contents/Resources/en.lproj/Localizable.strings',
        'Contents/Resources/zh-Hans.lproj/Localizable.strings',
        'Contents/Resources/zh-Hant.lproj/Localizable.strings',
    ):
        if not (app_dst / rel).is_file():
            raise SystemExit(f'Built ErhaiStatus.app missing required file: {rel}')
    print(f'OK erhaistatus/ErhaiStatus.app (commit {ERHAISTATUS_COMMIT[:8]})')


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--xnu-dir', type=Path, default=None, help='Reuse existing patched XNU tree')
    parser.add_argument('--deps-dir', type=Path, default=None, help='Reuse cached deps dir')
    args = parser.parse_args()
    work, out = args.work.resolve(), args.out.resolve()
    work.mkdir(parents=True, exist_ok=True)
    out.mkdir(parents=True, exist_ok=True)
    for child in list(out.iterdir()):
        shutil.rmtree(child) if child.is_dir() and not child.is_symlink() else child.unlink()

    clang_ver = subprocess.check_output([str(CLANG), '--version'], text=True).splitlines()[0]
    print(f'CLANG: {clang_ver}')
    xnu, iig_dir, iostor, iohid, extra = prepare_sources(work, args.xnu_dir, args.deps_dir)
    inc, feat, exp = stage_headers(work, xnu, iig_dir, iostor, iohid, extra)

    board = tomllib.loads(BOARD_TOML.read_text())
    power = DRIVERS / 'soc/power'
    limit = REPO / 'drivers/board/erhai/charge' if 'pump' in board['power'] else power / 'wired'
    host = DRIVERS / 'soc/usb/host'

    # 1. persistent-kexts/NativeUfs (matches upstream erhai-prebuilt-kernel.tar.zst)
    compile_kext(out, 'persistent-kexts', 'NativeUfs', [DRIVERS / 'soc/ufs/NativeUfs.cpp'],
                 [inc, xnu / 'osfmk'], ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1', 'NATIVE_UFS_DATA_WRITES=1'],
                 DRIVERS / 'soc/ufs/NativeUfs.json', inc, feat, exp, xnu, work)

    # 2. NativeRamBlock
    compile_kext(out, 'native-kexts', 'NativeRamBlock', [DRIVERS / 'common/ramblock/NativeRamBlock.cpp'],
                 [inc, xnu / 'osfmk'], ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'],
                 DRIVERS / 'common/ramblock/NativeRamBlock.json', inc, feat, exp, xnu, work)

    # 3. ErhaiPower
    compile_kext(out, 'native-kexts', 'ErhaiPower',
                 [power / 'ErhaiPower.cpp', power / 'AppleSMCBridge.cpp',
                  power / 'PowerSource.cpp', power / 'protocol/BatteryBattmgr.c'],
                 [power, power / 'protocol', inc, power / 'Sm8750Power', limit, DRIVERS / 'common/tlmm'],
                 ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'],
                 power / 'ErhaiPower.json', inc, feat, exp, xnu, work)

    # 4. Sm8750UsbHost
    compile_kext(out, 'native-kexts', 'Sm8750UsbHost',
                 [host / 'Sm8750UsbHost/Sm8750UsbHost.cpp', host / 'Sm8750UsbHost/Usbss.cpp'],
                 [host / 'Sm8750UsbHost', DRIVERS / 'soc/usb/Sm8750Dwc3', power / 'Sm8750Power', inc,
                  DRIVERS / 'common/tlmm', DRIVERS / 'common/usbss'],
                 [], host / 'Sm8750UsbHost.json', inc, feat, exp, xnu, work)

    # 5. Sm8750XhciHost
    xhci = out / 'native-kexts/Sm8750XhciHost'
    xhci.mkdir(parents=True, exist_ok=True)
    abi = host / 'tooling/k27/xhci-abi.py'
    run([sys.executable, abi, 'header', '--out', xhci])
    obj, thunks = xhci / 'Sm8750XhciHost.o', xhci / 'xhci-thunks.o'
    cmd = base_flags(inc, feat, exp, xnu, work, False) + [
        '-DSM8750_KEXT_NAME="XhciHost"', '-I', str(xhci),
        str((host / 'Sm8750XhciHost/Sm8750XhciHost.cpp').resolve()), '-o', str(obj),
    ]
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode:
        print(res.stdout + res.stderr, file=sys.stderr)
        raise SystemExit('Failed compiling Sm8750XhciHost.cpp')
    run([sys.executable, abi, 'thunks', obj, '--out', xhci])
    run([CLANG, '-target', 'arm64e-apple-ios', '-c', xhci / 'xhci-thunks.S', '-o', thunks])
    run([sys.executable, abi, 'check-object', obj, '--thunks', thunks])
    print(f'OK native-kexts/Sm8750XhciHost/Sm8750XhciHost.o ({obj.stat().st_size} B) + thunks ({thunks.stat().st_size} B)')
    for extra_file in list(xhci.iterdir()):
        if extra_file.name not in ('Sm8750XhciHost.o', 'xhci-thunks.o'):
            extra_file.unlink()
    (xhci / 'objects.json').write_text(json.dumps([
        '/build/native-kexts/Sm8750XhciHost/Sm8750XhciHost.o',
        '/build/native-kexts/Sm8750XhciHost/xhci-thunks.o',
    ]) + '\n')
    spec = json.loads((host / 'Sm8750XhciHost.json').read_text())
    spec['objects'] = '/build/native-kexts/Sm8750XhciHost/objects.json'
    (out / 'native-kexts/Sm8750XhciHost.json').write_text(json.dumps(spec, indent=2) + '\n')

    # 6. ErhaiUsbDiskProxy
    compile_kext(out, 'native-kexts', 'ErhaiUsbDiskProxy',
                 [host / 'ErhaiUsbDiskProxy/ErhaiUsbDiskProxy.cpp'],
                 [host / 'ErhaiUsbDiskProxy', inc],
                 ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'],
                 host / 'ErhaiUsbDiskProxy/ErhaiUsbDiskProxy.json', inc, feat, exp, xnu, work)
    shutil.copyfile(host / 'Sm8750UsbHostStackA2.json', out / 'native-kexts/Sm8750UsbHostStackA2.json')

    # 7. Fork ErhaiStatus-ext (prerelease filter + opt-in toggle, signed with Accessibility entitlement)
    compile_erhaistatus(args.deps_dir.resolve() if args.deps_dir else work / 'deps', out)

    report = {'clang': clang_ver, 'erhaistatus_commit': ERHAISTATUS_COMMIT, 'files': {}}
    for p in sorted(out.rglob('*')):
        if p.is_file():
            report['files'][p.relative_to(out).as_posix()] = sha256_bytes(p.read_bytes())
    (out / 'build-report.json').write_text(json.dumps(report, indent=2, sort_keys=True) + '\n')
    print(f'Built {len(report["files"])} artifact(s) cleanly on Linux.')


if __name__ == '__main__':
    main()
