#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build, sign and stage the ErhaiUsbDiskProxy wake-cache warmer LaunchDaemon."""
import os
from pathlib import Path
import shutil
import subprocess
import sys


def build(work):
    source = Path(__file__).resolve().parent
    obj = work / 'erhai-wake-warm.o'
    root = work / 'install'
    target = root / 'usr/local/libexec/erhai-wake-warm'
    target.parent.mkdir(parents=True, exist_ok=True)
    sdk, cc, ld, signer = (os.environ[k] for k in ('SDK', 'CC', 'LD', 'SIGNER'))
    sdk_ver = os.environ.get('SDK_VERSION', '26.1')
    subprocess.run([cc, '-target', 'arm64e-apple-macos14.0', '-isysroot', sdk,
                    '-std=c11', '-D_DARWIN_C_SOURCE', '-Wall', '-Wextra', '-Werror', '-O2',
                    '-c', source / 'erhai-wake-warm.c', '-o', obj], check=True)
    subprocess.run([ld, '-arch', 'arm64e', '-platform_version', 'macos', '14.0', sdk_ver,
                    '-syslibroot', sdk, '-o', target, obj,
                    '-framework', 'CoreFoundation', '-framework', 'IOKit', '-lSystem'], check=True)
    subprocess.run([signer, 'sign', '--config-file', '/dev/null', '--binary-identifier',
                    'org.erhai.wake-warm', target], check=True)
    target.chmod(0o755)
    launch = root / 'Library/LaunchDaemons/org.erhai.wake-warm.plist'
    launch.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(source / launch.name, launch)
    launch.chmod(0o644)


if __name__ == '__main__':
    build(Path(sys.argv[1]))
