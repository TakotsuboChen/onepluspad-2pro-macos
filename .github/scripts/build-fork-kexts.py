#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the fork's modified native kext objects on a GitHub-hosted macos-26 runner (no KDK, no local PC)."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys
import tomllib

REPO = Path(__file__).resolve().parents[2]
DRIVERS = REPO / 'drivers'
BOARD_TOML = REPO / 'boards/erhai/board.toml'
GLUE = DRIVERS / 'common/kext/NativeKextGlue.cpp'


def run(cmd, *, cwd=None, env=None):
    subprocess.run([str(c) for c in cmd], cwd=cwd, env=env, check=True)


def find_macos_sdk():
    for pattern in ('/Applications/Xcode_26.1*.app', '/Applications/Xcode_26.2*.app', '/Applications/Xcode.app'):
        for app in sorted(Path('/').glob(pattern.lstrip('/'))):
            sdk = app / 'Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX26.1.sdk'
            if sdk.is_dir():
                return sdk, app
            sdks = sorted((app / 'Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs').glob('MacOSX26*.sdk'))
            if sdks:
                return sdks[0], app
    out = subprocess.check_output(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip()
    dev = subprocess.check_output(['xcode-select', '-p'], text=True).strip()
    return Path(out), Path(dev).parents[1]


def find_clang(app):
    # Prefer Homebrew llvm@21 if present (matches upstream container LLVM 21), else Xcode clang.
    for cand in ('/opt/homebrew/opt/llvm@21/bin/clang', '/opt/homebrew/opt/llvm/bin/clang',
                 app / 'Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang'):
        p = Path(cand)
        if p.is_file():
            return p
    return Path(shutil.which('clang'))


def fetch_xnu(work):
    pin = tomllib.loads((REPO / 'pins/kernel.lock.toml').read_text())['xnu']
    xnu = work / 'xnu'
    if (xnu / '.pinned').is_file() and (xnu / '.pinned').read_text().strip() == pin['commit']:
        return xnu
    shutil.rmtree(xnu, ignore_errors=True)
    xnu.mkdir(parents=True)
    run(['git', '-C', xnu, 'init', '--quiet'])
    run(['git', '-C', xnu, 'remote', 'add', 'origin', pin['url']])
    run(['git', '-C', xnu, 'fetch', '--quiet', '--depth', '1', 'origin', pin['commit']])
    run(['git', '-C', xnu, 'checkout', '--quiet', 'FETCH_HEAD'])
    (xnu / '.pinned').write_text(pin['commit'] + '\n')
    return xnu


def stage_headers(work, sdk, xnu):
    inc = work / 'include'
    shutil.rmtree(inc, ignore_errors=True)
    inc.mkdir(parents=True)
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
    k_hdrs = sdk / 'System/Library/Frameworks/Kernel.framework/Headers'
    (inc / 'IOKit').mkdir(parents=True)
    for group in ('storage', 'graphics', 'hidsystem', 'hid', 'hidevent'):
        (inc / 'IOKit' / group).symlink_to(k_hdrs / 'IOKit' / group)
    (inc / 'IOKit/network').symlink_to(DRIVERS / 'common/network/include')
    (inc / 'HIDDriverKit').symlink_to(k_hdrs / 'HIDDriverKit')
    (inc / 'TargetConditionals.h').symlink_to(sdk / 'usr/include/TargetConditionals.h')

    # Check if xnu installhdrs works cleanly; otherwise construct direct source include view.
    export_root = work / 'EXPORT_HDRS'
    if not export_root.is_dir():
        export_root.mkdir(parents=True)
        for sub in ('iokit', 'osfmk', 'bsd', 'libkern', 'pexpert', 'libsa', 'security', 'san'):
            src = xnu / sub
            if src.is_dir():
                (export_root / sub).symlink_to(src)
    return inc, export_root, k_hdrs


def base_flags(clang, sdk, xnu, export_root, work, is_c):
    common_inc = [
        DRIVERS / 'common/include',
        DRIVERS / 'common/irq',
        DRIVERS / 'common/smmu',
        DRIVERS / 'common/scm',
        DRIVERS / 'common/mdt',
        DRIVERS / 'common/fat',
        DRIVERS / 'common/rpmh',
        DRIVERS / 'common/hid',
    ]
    flags = [
        str(clang),
        '-xc' if is_c else '-xc++',
        '--target=arm64e-apple-ios26.0',
        '-arch', 'arm64e',
        '-march=armv8.5a+crypto',
        '-std=gnu11' if is_c else '-std=gnu++2b',
        '-c',
        '-O2',
        '-mkernel',
        '-fapple-kext',
        '-nostdlibinc',
        '-fno-builtin',
        '-fno-common',
        '-ftrivial-auto-var-init=zero',
        '-fsigned-bitfields',
        '-fmerge-all-constants',
        '-momit-leaf-frame-pointer',
        '-fno-strict-aliasing',
        '-mios-version-min=26.0',
        f'-ffile-prefix-map={REPO}=/project',
        f'-ffile-prefix-map={work}=/build',
        '-DARM64_BOARD_CONFIG_BCM2837',
        '-DCURRENT_MACHINE_CONFIG_LC=bcm2837',
        '-Darm64', '-DARM64', '-D__ARM64__', '-DLP64', '-DPAGE_SIZE_FIXED',
        '-DXNU_BUILT_WITH_BTI',
        '-D__API__=v4',
        '-DIOASSERT=0',
        '-DXNU_TARGET_OS_OSX',
        '-DXNU_PLATFORM_iPhoneOS',
        '-DAPPLE', '-DKERNEL', '-DKERNEL_PRIVATE', '-DXNU_KERNEL_PRIVATE',
        '-DPRIVATE', '-DDRIVER_PRIVATE', '-DIOKIT_KERNEL_PRIVATE', '-D__MACHO__=1',
        '-Dvolatile=__volatile',
        '-Wall', '-Wextra', '-Werror',
        '-Wno-unused-parameter', '-Wno-c99-designator', '-Wno-reorder-init-list',
        '-Wno-deprecated-enum-enum-conversion', '-Wframe-larger-than=2048',
        '-Wno-missing-designated-field-initializers',
    ]
    if not is_c:
        flags += ['-fsized-deallocation', '-fc++-static-destructors=none', '-Wno-unnecessary-virtual-specifier']
    hdrs = [
        export_root / 'iokit',
        export_root / 'osfmk',
        export_root / 'bsd',
        export_root / 'libkern',
        export_root / 'pexpert',
        export_root / 'libsa',
        export_root / 'security',
        export_root / 'san',
        xnu / 'EXTERNAL_HEADERS',
        sdk / 'System/Library/Frameworks/Kernel.framework/Headers',
        *common_inc,
    ]
    for h in hdrs:
        flags += ['-I', str(h)]
    return flags


def compile_kext(out_root, prefix, name, sources, includes, defines, descriptor,
                 clang, sdk, xnu, export_root, work):
    target = out_root / prefix / name
    target.mkdir(parents=True, exist_ok=True)
    tag = re.sub(r'^(Sm8750|Adreno830|Erhai)', '', name) or name
    built_names = []
    for src in [*sources, GLUE]:
        src = Path(src).resolve()
        dst = target / (src.stem + '.o')
        cmd = base_flags(clang, sdk, xnu, export_root, work, is_c=(src.suffix == '.c'))
        cmd += [f'-DSM8750_KEXT_NAME="{tag}"']
        for inc in includes:
            cmd += ['-I', str(inc)]
        for d in defines:
            cmd += ['-U', d[2:]] if d.startswith('U:') else ['-D', d]
        cmd += [str(src), '-o', str(dst)]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode:
            print(res.stdout + res.stderr, file=sys.stderr)
            raise SystemExit(f'Failed compiling {prefix}/{name}/{src.name}')
        built_names.append(f'/build/{prefix}/{name}/{dst.name}')
    (target / 'objects.json').write_text(json.dumps(built_names, indent=1) + '\n')
    spec = json.loads(Path(descriptor).read_text())
    if name in ('NativeUfs', 'Sm8750Dwc3'):
        spec.setdefault('libraries', {})['org.erhai.driver.ARMPlatformStandIn'] = '1.0.0'
    spec['objects'] = f'/build/{prefix}/{name}/objects.json'
    (out_root / prefix / f'{name}.json').write_text(json.dumps(spec, indent=2) + '\n')


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--out', type=Path, required=True)
    args = parser.parse_args()
    work, out = args.work.resolve(), args.out.resolve()
    work.mkdir(parents=True, exist_ok=True)
    shutil.rmtree(out, ignore_errors=True)
    out.mkdir(parents=True)

    sdk, app = find_macos_sdk()
    clang = find_clang(app)
    print(f'SDK: {sdk}\nCLANG: {clang}')
    clang_ver = subprocess.check_output([str(clang), '--version'], text=True).splitlines()[0]
    print(clang_ver)

    xnu = fetch_xnu(work)
    inc, export_root, _ = stage_headers(work, sdk, xnu)
    board = tomllib.loads(BOARD_TOML.read_text())
    power_board = board['power']
    power = DRIVERS / 'soc/power'
    limit = REPO / 'boards/erhai/drivers/charge' if 'pump' in power_board else power / 'wired'
    host = DRIVERS / 'soc/usb/host'

    # 1. NativeUfs (RO + persistent RW)
    compile_kext(out, 'native-kexts', 'NativeUfs', [DRIVERS / 'soc/ufs/NativeUfs.cpp'],
                 [inc, xnu / 'osfmk'], ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'],
                 DRIVERS / 'soc/ufs/NativeUfs.json', clang, sdk, xnu, export_root, work)
    compile_kext(out, 'persistent-kexts', 'NativeUfs', [DRIVERS / 'soc/ufs/NativeUfs.cpp'],
                 [inc, xnu / 'osfmk'], ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1', 'NATIVE_UFS_DATA_WRITES=1'],
                 DRIVERS / 'soc/ufs/NativeUfs.json', clang, sdk, xnu, export_root, work)

    # 2. NativeRamBlock
    compile_kext(out, 'native-kexts', 'NativeRamBlock', [DRIVERS / 'common/ramblock/NativeRamBlock.cpp'],
                 [inc, xnu / 'osfmk'], ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'],
                 DRIVERS / 'common/ramblock/NativeRamBlock.json', clang, sdk, xnu, export_root, work)

    # 3. ErhaiPower
    compile_kext(out, 'native-kexts', 'ErhaiPower',
                 [power / 'ErhaiPower.cpp', power / 'AppleSMCBridge.cpp',
                  power / 'PowerSource.cpp', power / 'protocol/BatteryBattmgr.c'],
                 [power, power / 'protocol', inc, power / 'Sm8750Power', limit, DRIVERS / 'common/tlmm'],
                 ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'],
                 power / 'ErhaiPower.json', clang, sdk, xnu, export_root, work)

    # 4. Sm8750UsbHost
    compile_kext(out, 'native-kexts', 'Sm8750UsbHost',
                 [host / 'Sm8750UsbHost/Sm8750UsbHost.cpp', host / 'Sm8750UsbHost/Usbss.cpp'],
                 [host / 'Sm8750UsbHost', DRIVERS / 'soc/usb/Sm8750Dwc3', power / 'Sm8750Power', inc,
                  DRIVERS / 'common/tlmm', DRIVERS / 'common/usbss'],
                 [], host / 'Sm8750UsbHost.json', clang, sdk, xnu, export_root, work)

    # 5. Sm8750XhciHost (ABI header + thunks generated purely from Sm8750UsbHostStackA2.json)
    xhci_dir = out / 'native-kexts/Sm8750XhciHost'
    xhci_dir.mkdir(parents=True, exist_ok=True)
    abi = host / 'tooling/k27/xhci-abi.py'
    run([sys.executable, abi, 'header', '--out', xhci_dir])
    obj = xhci_dir / 'Sm8750XhciHost.o'
    thunks = xhci_dir / 'xhci-thunks.o'
    cmd = base_flags(clang, sdk, xnu, export_root, work, is_c=False) + [
        '-DSM8750_KEXT_NAME="XhciHost"', '-I', str(xhci_dir),
        str((host / 'Sm8750XhciHost/Sm8750XhciHost.cpp').resolve()), '-o', str(obj),
    ]
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode:
        print(res.stdout + res.stderr, file=sys.stderr)
        raise SystemExit('Failed compiling Sm8750XhciHost.cpp')
    run([sys.executable, abi, 'thunks', obj, '--out', xhci_dir])
    run([clang, '-target', 'arm64e-apple-ios', '-c', xhci_dir / 'xhci-thunks.S', '-o', thunks])
    run([sys.executable, abi, 'check-object', obj, '--thunks', thunks])
    # Drop generated source/header artifacts so only objects.json + .o ship in the archive.
    for extra in list(xhci_dir.iterdir()):
        if extra.name not in ('Sm8750XhciHost.o', 'xhci-thunks.o'):
            extra.unlink()
    (xhci_dir / 'objects.json').write_text(json.dumps([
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
                 host / 'ErhaiUsbDiskProxy/ErhaiUsbDiskProxy.json', clang, sdk, xnu, export_root, work)
    shutil.copyfile(host / 'Sm8750UsbHostStackA2.json', out / 'native-kexts/Sm8750UsbHostStackA2.json')

    report = {'clang': clang_ver, 'sdk': str(sdk), 'files': {}}
    for p in sorted(out.rglob('*')):
        if p.is_file():
            rel = p.relative_to(out).as_posix()
            report['files'][rel] = hashlib.sha256(p.read_bytes()).hexdigest()
    (out / 'build-report.json').write_text(json.dumps(report, indent=2, sort_keys=True) + '\n')
    print(f'Built {len(report["files"])} artifact(s) cleanly.')


if __name__ == '__main__':
    main()
