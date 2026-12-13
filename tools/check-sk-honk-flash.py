#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Validate the dev flash Honk bundle (honk-core + doona + LuCI + external BTF)."""
import argparse
import hashlib
from pathlib import Path
import re
import struct
import subprocess

ROOT_REPO = Path(__file__).resolve().parents[1]
PKG = ROOT_REPO / 'overlays-73/package/network/services/pon-honk-flash'
PREFLIGHT = ROOT_REPO / 'overlays-73/package/network/services/pon-honk/files/honk-preflight'


def check_raw_btf(path: Path) -> None:
    raw = path.read_bytes()
    if len(raw) < 24:
        raise ValueError(f'external raw BTF too small: {path}')
    magic, ver, _, hdr_len, _, _, str_off, str_len = struct.unpack('<HBBIIIII', raw[:24])
    if magic != 0xEB9F or ver != 1 or hdr_len < 24 or hdr_len + str_off + str_len > len(raw):
        raise ValueError(f'invalid raw BTF header in {path}')
    strtab = raw[hdr_len + str_off:hdr_len + str_off + str_len]
    if b'sk_buff\x00' not in strtab or b'task_struct\x00' not in strtab:
        raise ValueError(f'raw BTF missing sk_buff/task_struct in {path}')


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--kernel-config', required=True, type=Path, help='merged Linux .config')
    parser.add_argument('--root', required=True, type=Path, help='staged target rootfs')
    args = parser.parse_args(argv)

    res = subprocess.run(
        ['sh', str(PREFLIGHT), '--without-nfqueue', '--kernel-config', str(args.kernel_config)],
        capture_output=True,
        text=True,
    )
    if res.returncode != 0:
        parser.error(f'missing flash Honk kernel prerequisites:\n{res.stdout}{res.stderr}')

    kcfg = args.kernel_config.read_text(encoding='utf-8').splitlines()
    if 'CONFIG_DEBUG_INFO_BTF=y' in kcfg:
        parser.error('flash kernel must not enable built-in CONFIG_DEBUG_INFO_BTF=y')

    makefile = (PKG / 'Makefile').read_text(encoding='utf-8')
    digest = re.search(r'^HONK_CORE_HASH:=([a-f0-9]{64})$', makefile, re.M)
    if not digest:
        parser.error('HONK_CORE_HASH missing from pon-honk-flash/Makefile')

    root = args.root.resolve()
    required_files = [
        'usr/bin/honk-core',
        'usr/sbin/honk-preflight',
        'usr/share/licenses/pon-honk/LICENSE',
        'usr/lib/debug/boot/vmlinux',
        'usr/share/doona/index.html',
        'etc/init.d/honk',
        'etc/honk/config.dae',
        'lib/upgrade/keep.d/pon-honk-flash',
        'usr/share/luci/menu.d/luci-app-honk.json',
        'usr/share/rpcd/acl.d/luci-app-honk.json',
        'usr/share/rpcd/ucode/luci.honk',
        'www/luci-static/resources/view/honk/index.js',
    ]
    for rel in required_files:
        p = root / rel
        if p.is_symlink() or not p.is_file() or not p.resolve().is_relative_to(root):
            parser.error(f'expected regular file in rootfs: {rel}')

    bundle = root / 'etc/ssl/certs/ca-certificates.crt'
    if not bundle.is_file() or b'-----BEGIN CERTIFICATE-----' not in bundle.read_bytes():
        parser.error('missing system CA bundle')

    core = root / 'usr/bin/honk-core'
    if hashlib.sha256(core.read_bytes()).hexdigest() != digest[1]:
        parser.error('honk-core does not match pinned release hash')

    check_raw_btf(root / 'usr/lib/debug/boot/vmlinux')

    for rel in ('usr/bin/honk-core', 'usr/sbin/honk-preflight', 'etc/init.d/honk', 'usr/share/rpcd/ucode/luci.honk'):
        if (root / rel).stat().st_mode & 0o111 == 0:
            parser.error(f'expected executable mode on {rel}')

    for rel in ('usr/lib/debug/boot/vmlinux', 'usr/share/doona/index.html', 'www/luci-static/resources/view/honk/index.js'):
        if (root / rel).stat().st_mode & 0o004 == 0:
            parser.error(f'expected world-readable mode on {rel}')

    conf = root / 'etc/honk/config.dae'
    conf_text = conf.read_text(encoding='utf-8')
    if 'nfqueue_enable: false' not in conf_text or "ui: '/usr/share/doona'" not in conf_text:
        parser.error('config.dae missing nfqueue_enable: false or doona UI path')
    if conf.stat().st_mode & 0o077:
        parser.error('config.dae must not be group/world accessible (expected 0600)')

    rc_dir = root / 'etc/rc.d'
    if rc_dir.is_dir() and any(rc_dir.glob('*honk*')):
        parser.error('honk init script must stay disabled by default in flash rootfs')

    print('SK-D840N dev flash Honk staging OK (honk-core + doona + LuCI + external raw BTF).')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
