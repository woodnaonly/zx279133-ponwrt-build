#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check the final kernel config and staged Honk rootfs. Never run target code."""
import argparse
import hashlib
from pathlib import Path
import re
import subprocess

PKG = Path(__file__).resolve().parents[1] / 'overlays-73/package/network/services/pon-honk'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--kernel-config', required=True, type=Path, help='merged Linux .config')
    parser.add_argument('--root', required=True, type=Path, help='staged target rootfs')
    args = parser.parse_args()
    guard = PKG / 'files/honk-preflight'
    if subprocess.run(['sh', guard, '--kernel-config', args.kernel_config]).returncode:
        parser.error('missing compiled-in kernel prerequisites')
    kernel = args.kernel_config.read_text().splitlines()
    btf = [line for line in kernel if line.startswith('CONFIG_DEBUG_INFO_BTF=')
           or line == '# CONFIG_DEBUG_INFO_BTF is not set']
    if not btf or btf[-1] != 'CONFIG_DEBUG_INFO_BTF=y':
        parser.error('RAM profile requires CONFIG_DEBUG_INFO_BTF=y')
    digest = re.search(r'^HONK_CORE_HASH:=([a-f0-9]{64})$', (PKG / 'Makefile').read_text(), re.M)
    root = args.root
    core = root / 'usr/bin/honk-core'
    check = root / 'usr/sbin/honk-preflight'
    license_file = root / 'usr/share/licenses/pon-honk/LICENSE'
    bundle = root / 'etc/ssl/certs/ca-certificates.crt'
    for path in (core, check, license_file, bundle):
        if path.is_symlink() or not path.is_file() or not path.resolve().is_relative_to(root.resolve()):
            parser.error(f'expected regular file in rootfs: {path}')
    if b'-----BEGIN CERTIFICATE-----' not in bundle.read_bytes():
        parser.error('missing system CA bundle')
    if not digest or hashlib.sha256(core.read_bytes()).hexdigest() != digest[1]:
        parser.error('honk-core does not match the pinned release binary')
    if check.read_bytes() != guard.read_bytes() or not license_file.stat().st_size:
        parser.error('wrong preflight or empty license')
    if any(p.stat().st_mode & 0o7777 != 0o755 for p in (core, check)):
        parser.error('unexpected executable modes (expected 0755)')
    for subdir in ('etc/init.d', 'etc/rc.d', 'etc/uci-defaults'):
        if any((root / subdir).glob('*honk*')):
            parser.error(f'unexpected Honk startup hook in {subdir}')
    print('SK-D840N Honk RAM staging OK; runtime BTF, mounts and TCX not tested.')


if __name__ == '__main__':
    main()
