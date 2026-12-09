#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the shipped AArch64/musl zte-pond & zte-ponctl binaries under QEMU without hardware."""
import argparse
import os
from pathlib import Path
import stat
import subprocess
import tempfile


def run(root, qemu):
    pond = root / 'usr/sbin/zte-pond'
    ponctl = root / 'usr/sbin/zte-ponctl'
    assert pond.is_file(), f'missing {pond}'
    assert ponctl.is_file(), f'missing {ponctl}'

    with tempfile.TemporaryDirectory(prefix='sk-pon-target-') as tmp:
        directory = Path(tmp)
        env = {**os.environ, 'QEMU_LD_PREFIX': str(root)}

        def exec_bin(binary, *args):
            return subprocess.run(
                [qemu, '-L', str(root), str(binary), *args],
                cwd=tmp, env=env, capture_output=True, text=True, timeout=20,
            )

        ver = exec_bin(pond, '--version')
        assert ver.returncode == 0, (ver.returncode, ver.stdout, ver.stderr)
        assert ver.stdout.startswith('zte-pond '), ver.stdout
        ver_str = ver.stdout.strip().split(' ', 1)[1]

        for flag in ('--version', '-V'):
            ctl_ver = exec_bin(ponctl, flag)
            assert ctl_ver.returncode == 0, (flag, ctl_ver.returncode, ctl_ver.stdout, ctl_ver.stderr)
            assert ctl_ver.stderr == '', (flag, ctl_ver.stderr)
            assert ctl_ver.stdout.strip() == f'zte-ponctl {ver_str}', (flag, ctl_ver.stdout)

        hlp = exec_bin(ponctl, '--help')
        assert hlp.returncode == 0, (hlp.returncode, hlp.stdout, hlp.stderr)
        assert 'Usage: zte-ponctl' in hlp.stdout, hlp.stdout
        assert '--version' in hlp.stdout, hlp.stdout

        # Valid legacy identity migrates atomically into 0600 /etc/config/pon with enabled='0'.
        legacy = directory / 'identity'
        pon_cfg = directory / 'pon'
        legacy.write_text(
            'SN=5445535401020304\n'
            'REGID=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff00112233\n',
            encoding='utf-8',
        )
        mig = exec_bin(pond, '--migrate', '-c', str(pon_cfg), '--legacy-identity', str(legacy))
        assert mig.returncode == 0, (mig.returncode, mig.stdout, mig.stderr)
        assert pon_cfg.is_file()
        assert stat.S_IMODE(pon_cfg.stat().st_mode) == 0o600
        cfg_txt = pon_cfg.read_text(encoding='utf-8')
        assert "option enabled '0'" in cfg_txt, cfg_txt
        assert "option serial_number '5445535401020304'" in cfg_txt, cfg_txt
        assert "option registration_id_format 'hex'" in cfg_txt, cfg_txt

        # Malformed / injection-bearing legacy entries are ignored, never written verbatim.
        bad_legacy = directory / 'bad_identity'
        bad_cfg = directory / 'bad_pon'
        bad_legacy.write_text("SN='; id #\nREGID=nothex\n", encoding='utf-8')
        mig2 = exec_bin(pond, '--migrate', '-c', str(bad_cfg), '--legacy-identity', str(bad_legacy))
        assert mig2.returncode == 0, (mig2.returncode, mig2.stdout, mig2.stderr)
        bad_txt = bad_cfg.read_text(encoding='utf-8')
        assert '; id' not in bad_txt and 'nothex' not in bad_txt, bad_txt
        assert "option enabled '0'" in bad_txt, bad_txt
        assert not (directory / 'zte-pond-status.json').exists()

    print('PASS: shipped AArch64 zte-pond/zte-ponctl binaries, --version, --help, and atomic 0600 --migrate')


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('root', type=Path)
    parser.add_argument('--qemu', default='qemu-aarch64')
    args = parser.parse_args()
    run(args.root.resolve(), args.qemu)
