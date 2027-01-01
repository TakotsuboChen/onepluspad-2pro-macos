#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Assemble a 7-asset official-parity fork release from upstream archives + cloud-built fork kexts."""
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
import tarfile
import tempfile
import tomllib

REPO = Path(__file__).resolve().parents[2]
UPSTREAM_RELEASES = 'https://github.com/yzddmr6/onepluspad-2pro-macos/releases/download'
FORK_SLUG = b'TakotsuboChen/onepluspad-2pro-macos-ext'
PRIVACY_REGEXES = (
    re.compile(rb'(?<!/var)/(?:home|Users)/[A-Za-z0-9._-]+/'),
    re.compile(rb'\b192\.168\.\d{1,3}\.\d{1,3}\b'),
)


def sha256_file(path):
    with open(path, 'rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def download(url, dest):
    dest.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(['curl', '-4', '-fL', '--http1.1', '--retry', '5', '--retry-all-errors',
                    '--retry-delay', '2', '-sS', '-o', str(dest), url], check=True)


def replace_kernel_kexts(upstream_zst, fork_kexts, out_zst):
    replace_prefixes = (
        'persistent-kexts/NativeUfs/',
        'persistent-kexts/NativeUfs.json',
        'native-kexts/NativeRamBlock/',
        'native-kexts/NativeRamBlock.json',
        'native-kexts/ErhaiPower/',
        'native-kexts/ErhaiPower.json',
        'native-kexts/Sm8750UsbHost/',
        'native-kexts/Sm8750UsbHost.json',
        'native-kexts/Sm8750XhciHost/',
        'native-kexts/Sm8750XhciHost.json',
        'native-kexts/ErhaiUsbDiskProxy/',
        'native-kexts/ErhaiUsbDiskProxy.json',
        'native-kexts/Sm8750UsbHostStackA2.json',
        'native-kexts/Sm8750Sensors/',
        'native-kexts/Sm8750Sensors.json',
    )
    with tempfile.TemporaryDirectory(prefix='.repack-kernel-') as tmp:
        tdir = Path(tmp)
        in_tar = tdir / 'in.tar'
        out_tar = tdir / 'out.tar'
        subprocess.run(['zstd', '-d', '-f', str(upstream_zst), '-o', str(in_tar)], check=True)
        stage = tdir / 'root'
        stage.mkdir()
        with tarfile.open(in_tar, 'r') as tf:
            tf.extractall(stage)
        for prefix in replace_prefixes:
            target = stage / prefix.rstrip('/')
            if prefix.endswith('/') and target.is_dir():
                shutil.rmtree(target)
            elif target.is_file() or target.is_symlink():
                target.unlink()
        for src in sorted(fork_kexts.rglob('*')):
            if not src.is_file() or src.name == 'build-report.json':
                continue
            rel = src.relative_to(fork_kexts)
            if rel.parts[0] not in ('persistent-kexts', 'native-kexts'):
                continue
            dst = stage / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(src, dst)
            dst.chmod(0o644)
        with tarfile.open(out_tar, 'w', format=tarfile.GNU_FORMAT) as tf:
            for item in sorted(stage.rglob('*')):
                if item.is_dir() and not item.is_symlink():
                    continue
                rel = item.relative_to(stage).as_posix()
                info = tf.gettarinfo(str(item), arcname=rel)
                info.uid = info.gid = 0
                info.uname = info.gname = ''
                info.mtime = 0
                info.mode = 0o755 if (item.stat().st_mode & 0o111) and not item.is_symlink() else 0o644
                if item.is_file() and not item.is_symlink():
                    with item.open('rb') as stream:
                        tf.addfile(info, stream)
                else:
                    tf.addfile(info)
        subprocess.run(['zstd', '-q', '-T0', '-19', '-f', str(out_tar), '-o', str(out_zst)], check=True)


def replace_erhaistatus_app(upstream_zst, fork_app, wake_warm_root, out_zst):
    """Replace ErhaiStatus.app and stage erhai-wake-warm inside erhai-prebuilt-userland.tar.zst."""
    if not fork_app.is_dir():
        raise SystemExit(f'Missing built ErhaiStatus-ext app at {fork_app}')
    ww_bin = wake_warm_root / 'usr/local/libexec/erhai-wake-warm'
    ww_plist = wake_warm_root / 'Library/LaunchDaemons/org.erhai.wake-warm.plist'
    if not ww_bin.is_file() or not ww_plist.is_file():
        raise SystemExit(f'Missing built erhai-wake-warm artifacts under {wake_warm_root}')
    with tempfile.TemporaryDirectory(prefix='.repack-userland-') as tmp:
        tdir = Path(tmp)
        in_tar = tdir / 'in.tar'
        out_tar = tdir / 'out.tar'
        subprocess.run(['zstd', '-d', '-f', str(upstream_zst), '-o', str(in_tar)], check=True)
        stage = tdir / 'root'
        stage.mkdir()
        with tarfile.open(in_tar, 'r') as tf:
            tf.extractall(stage)
        target = stage / 'utilities/install/Applications/ErhaiStatus.app'
        shutil.rmtree(target, ignore_errors=True)
        shutil.copytree(fork_app, target, symlinks=False)
        exe_rel = 'utilities/install/Applications/ErhaiStatus.app/Contents/MacOS/ErhaiStatus'
        if not (stage / exe_rel).is_file():
            raise SystemExit(f'Missing executable after staging ErhaiStatus-ext: {exe_rel}')
        ww_rel = 'utilities/install/usr/local/libexec/erhai-wake-warm'
        ww_plist_rel = 'utilities/install/Library/LaunchDaemons/org.erhai.wake-warm.plist'
        (stage / ww_rel).parent.mkdir(parents=True, exist_ok=True)
        (stage / ww_plist_rel).parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(ww_bin, stage / ww_rel)
        shutil.copyfile(ww_plist, stage / ww_plist_rel)
        util_mod = runpy.run_path(str(REPO / 'tools/build-support/utilities.py'))
        eu_rel = 'utilities/install/usr/local/bin/erhai-update'
        eu_text = util_mod['update_script']()
        if FORK_SLUG.decode('ascii') not in eu_text:
            raise SystemExit('erhai-update missing fork slug!')
        (stage / eu_rel).parent.mkdir(parents=True, exist_ok=True)
        (stage / eu_rel).write_text(eu_text, encoding='utf-8')
        with tarfile.open(out_tar, 'w', format=tarfile.GNU_FORMAT) as tf:
            for item in sorted(stage.rglob('*')):
                if item.is_dir() and not item.is_symlink():
                    continue
                rel = item.relative_to(stage).as_posix()
                info = tf.gettarinfo(str(item), arcname=rel)
                info.uid = info.gid = 0
                info.uname = info.gname = ''
                info.mtime = 0
                is_exec = rel in (exe_rel, ww_rel, eu_rel) or ((item.stat().st_mode & 0o111) and not item.is_symlink() and not rel.startswith('utilities/install/Applications/ErhaiStatus.app/'))
                info.mode = 0o755 if is_exec else 0o644
                if item.is_file() and not item.is_symlink():
                    with item.open('rb') as stream:
                        tf.addfile(info, stream)
                else:
                    tf.addfile(info)
        subprocess.run(['zstd', '-q', '-T0', '-19', '-f', str(out_tar), '-o', str(out_zst)], check=True)
    print('erhaistatus-ext replace: PASSED')
    print('erhai-wake-warm stage: PASSED')
    print('erhai-update fork patch: PASSED')


def scan_privacy(dist):
    hits = []
    for f in sorted(dist.iterdir()):
        if not f.is_file():
            continue
        data = subprocess.check_output(['tar', '--zstd', '-xOf', str(f)]) if f.name.endswith('.tar.zst') else f.read_bytes()
        for rx in PRIVACY_REGEXES:
            m = rx.search(data)
            if m:
                hits.append((f.name, m.group(0).decode('utf-8', 'replace')))
    extra = os.environ.get('PRIVACY_DENY_REGEX', '')
    if extra:
        erx = re.compile(extra.encode('utf-8'), re.IGNORECASE)
        for f in sorted(dist.iterdir()):
            if f.is_file():
                blob = subprocess.check_output(['tar', '--zstd', '-xOf', str(f)]) if f.name.endswith('.tar.zst') else f.read_bytes()
                if erx.search(blob):
                    hits.append((f.name, 'secret-pattern'))
    if hits:
        raise SystemExit(f'Privacy scan failed: {hits}')
    print('PRIVACY_HITS: []')


def prefetch_installer_pins(inputs):
    """Prefetch pinned installer and UI inputs via curl with mirror fallbacks (avoids urllib 403 from Cloudflare)."""
    ui_lock = tomllib.loads((REPO / 'pins/installer-ui.lock.toml').read_text())
    inst_lock = tomllib.loads((REPO / 'pins/installer.lock.toml').read_text())
    pins = [
        ui_lock['lvgl'], *ui_lock['cjson'], *ui_lock['font'], *ui_lock['deb'],
        *inst_lock['deb'], *inst_lock['build'], *inst_lock['tool'], *inst_lock['kernel_tool'],
    ]
    seen = set()
    for pin in pins:
        name = pin.get('filename')
        want = pin.get('sha256')
        if not name or not want or name in seen:
            continue
        seen.add(name)
        dst = inputs / name
        if dst.is_file() and sha256_file(dst) == want:
            continue
        urls = [u for u in (pin.get('url'), pin.get('mirror')) if u]
        if any('ports.ubuntu.com/' in u for u in urls) and name.endswith('.deb'):
            urls.append(f'https://launchpad.net/ubuntu/+archive/primary/+files/{name}')
        if 'NotoSansCJKsc-Regular.otf' in name:
            urls.append(
                'https://fastly.jsdelivr.net/gh/notofonts/noto-cjk@'
                '523d033d6cb47f4a80c58a35753646f5c3608a78/Sans/OTF/SimplifiedChinese/NotoSansCJKsc-Regular.otf'
            )
        tmp = dst.with_suffix(dst.suffix + '.part')
        ok = False
        for u in urls:
            rc = subprocess.run([
                'curl', '-4', '-fL', '--http1.1', '--connect-timeout', '10', '--max-time', '120',
                '--retry', '2', '--retry-delay', '2', '-sS', '-o', str(tmp), u,
            ]).returncode
            if rc == 0 and tmp.is_file() and sha256_file(tmp) == want:
                tmp.replace(dst)
                ok = True
                break
            tmp.unlink(missing_ok=True)
        if not ok:
            print(f'WARNING: prefetch failed for {name}; tools/installer-build will retry directly', flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--upstream-tag', required=True)
    parser.add_argument('--version', required=True)
    parser.add_argument('--kexts', type=Path, required=True)
    parser.add_argument('--inputs', type=Path, required=True)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--dist', type=Path, required=True)
    args = parser.parse_args()

    version = args.version.lstrip('v')
    dist = args.dist.resolve()
    inputs = args.inputs.resolve()
    work = args.work.resolve()
    shutil.rmtree(dist, ignore_errors=True)
    dist.mkdir(parents=True)
    inputs.mkdir(parents=True, exist_ok=True)
    work.mkdir(parents=True, exist_ok=True)

    pb = runpy.run_path(str(REPO / 'tools/build-support/prebuilt.py'))
    build_mod = runpy.run_path(str(REPO / 'tools/build'))
    inst_mod = runpy.run_path(str(REPO / 'tools/installer-build'))
    base = f'{UPSTREAM_RELEASES}/{args.upstream_tag}'
    up_dir = work / 'upstream'
    shutil.rmtree(up_dir, ignore_errors=True)
    up_dir.mkdir()
    download(f'{base}/PREBUILT-SHA256SUMS', up_dir / 'PREBUILT-SHA256SUMS')
    download(f'{base}/prebuilt-manifest.json', up_dir / 'prebuilt-manifest.json')
    up_sums = {}
    for line in (up_dir / 'PREBUILT-SHA256SUMS').read_text().splitlines():
        m = re.fullmatch(r'([0-9a-f]{64})  (.+)', line.strip())
        if m:
            up_sums[m.group(2)] = m.group(1)

    for name in ('erhai-prebuilt-boot.tar.zst', 'erhai-prebuilt-host-tools.tar.zst',
                 'erhai-prebuilt-userland.tar.zst', 'erhai-prebuilt-kernel.tar.zst'):
        dst = up_dir / name
        download(f'{base}/{name}', dst)
        if sha256_file(dst) != up_sums[name]:
            raise SystemExit(f'Upstream digest mismatch: {name}')

    for name in ('erhai-prebuilt-boot.tar.zst', 'erhai-prebuilt-host-tools.tar.zst'):
        shutil.copyfile(up_dir / name, dist / name)

    kexts_dir = args.kexts.resolve()
    replace_kernel_kexts(up_dir / 'erhai-prebuilt-kernel.tar.zst', kexts_dir,
                         dist / 'erhai-prebuilt-kernel.tar.zst')
    erhai_app = kexts_dir / 'erhaistatus/ErhaiStatus.app'
    wake_warm_root = kexts_dir / 'wake-warm'
    if erhai_app.is_dir():
        replace_erhaistatus_app(up_dir / 'erhai-prebuilt-userland.tar.zst', erhai_app,
                              wake_warm_root, dist / 'erhai-prebuilt-userland.tar.zst')
    else:
        raise SystemExit(f'Missing ErhaiStatus-ext bundle in artifact: {erhai_app}')

    manifest = json.loads((up_dir / 'prebuilt-manifest.json').read_text())
    manifest['version'] = version
    manifest['upstream_tag'] = args.upstream_tag
    manifest['fork_repo'] = FORK_SLUG.decode('ascii')
    dvers = build_mod['driver_versions']()
    comps = manifest.setdefault('components', {})
    report_path = kexts_dir / 'build-report.json'
    erhai_commit = os.environ.get('ERHAISTATUS_EXT_COMMIT') or (
        json.loads(report_path.read_text()).get('erhaistatus_commit') if report_path.is_file() else None
    )
    if erhai_commit:
        comps['utilities'] = hashlib.sha256(f"{comps.get('utilities', '')}+{erhai_commit}".encode()).hexdigest()
        manifest['erhaistatus_ext_commit'] = erhai_commit
    drvs = comps.setdefault('drivers', {})
    for group in ('power', 'storage', 'usb', 'sensors'):
        if group in dvers:
            drvs[group] = dvers[group]
    comps['installer'] = inst_mod['installer_version'](900, release_version=version)
    for role, filename in pb['ARCHIVE_NAMES'].items():
        path = dist / filename
        manifest['archives'][role] = {
            'filename': filename,
            'bytes': path.stat().st_size,
            'sha256': sha256_file(path),
        }
    (dist / 'prebuilt-manifest.json').write_text(json.dumps(manifest, indent=2, sort_keys=True) + '\n')

    sums_lines = ''.join(
        f'{sha256_file(dist / name)}  {name}\n'
        for name in sorted(['prebuilt-manifest.json', *pb['ARCHIVE_NAMES'].values()])
    )
    (dist / 'PREBUILT-SHA256SUMS').write_text(sums_lines)

    prefetch_installer_pins(inputs)
    env = dict(os.environ, ERHAI_PULL_IMAGE='1', GIT_CONFIG_COUNT='1', GIT_CONFIG_KEY_0='http.version', GIT_CONFIG_VALUE_0='HTTP/1.1')
    inst_out = work / 'ram-installer'
    subprocess.run([sys.executable, REPO / 'tools/installer-build', '--inputs', inputs,
                    '--output', inst_out, '--prebuilt-sums', dist / 'PREBUILT-SHA256SUMS',
                    '--release-version', version], check=True, env=env)
    initramfs_img = inst_out / 'esp/initramfs.img'
    if initramfs_img.is_file():
        with tempfile.TemporaryDirectory() as check_dir:
            subprocess.run(
                ['sh', '-eu', '-c', 'xz -dc "$1" | (cd "$2" && cpio -id --quiet opt/erhai/release.json etc/erhai-installer.json opt/erhai/src/VERSION)',
                 '_', str(initramfs_img), check_dir],
                check=True,
            )
            rel_j = json.loads((Path(check_dir) / 'opt/erhai/release.json').read_text())
            inst_j = json.loads((Path(check_dir) / 'etc/erhai-installer.json').read_text())
            src_ver = (Path(check_dir) / 'opt/erhai/src/VERSION').read_text().strip()
            expected_base = f'{pb["DEFAULT_RELEASE_BASE"]}/v{version}'
            if (rel_j.get('version') != version or rel_j.get('assets') != expected_base
                    or inst_j.get('version') != version or inst_j.get('url') != f'{expected_base}/installer.img'
                    or src_ver != version):
                raise SystemExit(
                    f'Installer version mismatch for {version}: release.json={rel_j}, '
                    f'erhai-installer.json={inst_j}, src/VERSION={src_ver!r}'
                )
            print(f'installer version check: {version} PRESENT in release.json, erhai-installer.json, src/VERSION')
    ui_bin = inst_out / 'ui/erhai-installer-ui'
    if ui_bin.is_file():
        blob = ui_bin.read_bytes()
        if FORK_SLUG not in blob or b'install-external' not in blob:
            raise SystemExit('Built erhai-installer-ui missing fork slug or install-external string!')
        print('erhai-installer-ui check: fork URL + install-external PRESENT')
    shutil.copyfile(inst_out / 'installer.img', dist / 'installer.img')
    (dist / 'PREBUILT-SHA256SUMS').write_text(
        sums_lines + f'{sha256_file(dist / "installer.img")}  installer.img\n'
    )

    pb['verify_clean_prebuilt'](dist)
    print('verify_clean_prebuilt: PASSED')
    scan_privacy(dist)


if __name__ == '__main__':
    main()
