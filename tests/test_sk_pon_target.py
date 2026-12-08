#!/usr/bin/env python3
"""Run the shipped AArch64/musl daemon's real libuci/Rust path, without hardware."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile


def run(root, qemu):
    with tempfile.TemporaryDirectory(prefix='sk-pon-target-') as tmp:
        directory = Path(tmp)

        def check(config, expected):
            (directory / 'pon').write_text(config, encoding='utf-8')
            result = subprocess.run([qemu, '-L', str(root), str(root / 'usr/sbin/zxpond'), '--check', tmp],
                                    cwd=tmp, env={**os.environ, 'QEMU_LD_PREFIX': str(root)},
                                    capture_output=True, text=True, timeout=20)
            assert result.returncode == expected, (result.returncode, result.stderr)
            assert not result.stdout and not result.stderr

        valid = """config pon 'pon'
    option enabled '1'
    option pon_mode 'xgpon'
    option oam_mode 'auto'
    option ctc_version '30'
    option serial_number 'TEST01020304'
    option mac_address 'd0:45:8d:84:09:00'
    option gpon_password '1234567890'
    option registration_id_format 'text'
    option registration_id 'fixture-registration'
    option equipment_id 'SK-D840N'
    option omci_psk '000102030405060708090a0b0c0d0e0f'
"""
        check(valid, 0)
        for mode in (
            'auto', 'gpon', 'gpon-2g5', 'xgpon', 'xg-pon', 'xgspon', 'xgs-pon',
            'epon', 'epon-1g', '10gepon_asym', '10gepon-asym', '10g-epon-asym',
            '10gepon_sym', '10gepon-sym', '10g-epon-sym',
        ):
            check(valid.replace("option pon_mode 'xgpon'", f"option pon_mode '{mode}'"), 0)
        for before, after in [
            ('TEST01020304', '5445535401020304'),
            ("option enabled '1'", "option enabled '0'"),
            ("option oam_mode 'auto'", "option oam_mode 'ctc'"),
            ("option oam_mode 'auto'", "option oam_mode 'ieee'"),
            ("option oam_mode 'auto'", "option oam_mode 'off'"),
            ("option ctc_version '30'", "option ctc_version '21'"),
            ("option gpon_password '1234567890'", "option gpon_password '0102030405060708090a'"),
            ("option registration_id 'fixture-registration'", "option registration_id ''"),
            ("option equipment_id 'SK-D840N'", "option equipment_id '设备'"),
        ]:
            check(valid.replace(before, after), 0)
        for before, after in [
            ('TEST01020304', 'TEST0102030x'),
            ("config pon 'pon'", "config wrong 'pon'"),
            ("option enabled '1'", "option enabled '2'"),
            ("option pon_mode 'xgpon'", "option pon_mode 'invalid_pon'"),
            ("option oam_mode 'auto'", "option oam_mode 'bogus'"),
            ("option ctc_version '30'", "option ctc_version '99'"),
            ("option gpon_password '1234567890'", "option gpon_password '12345678901'"),
            ("option registration_id_format 'text'", "option registration_id_format 'hex'"),
            ('fixture-registration', 'x' * 37),
            ("option equipment_id 'SK-D840N'", "option equipment_id '设备设备设备设备'"),
            ('000102030405060708090a0b0c0d0e0f', '0001'),
            ("option mac_address 'd0:45:8d:84:09:00'", "option mac_address '00:00:00:00:00:00'"),
            ("option mac_address 'd0:45:8d:84:09:00'", "option mac_address 'ff:ff:ff:ff:ff:ff'"),
            ("option mac_address 'd0:45:8d:84:09:00'", "option mac_address '01:22:33:44:55:66'"),
        ]:
            check(valid.replace(before, after), 1)
        # /etc/config/network device(name='eth0').macaddr is primary MAC source of truth
        (directory / 'network').write_text(
            "config device\n\toption name 'eth0'\n\toption macaddr '02:11:22:33:44:55'\n",
            encoding='utf-8',
        )
        check(valid.replace("    option mac_address 'd0:45:8d:84:09:00'\n", ''), 0)
        (directory / 'network').write_text(
            "config device\n\toption name 'eth0'\n\toption macaddr '01:22:33:44:55:66'\n",
            encoding='utf-8',
        )
        check(valid.replace("    option mac_address 'd0:45:8d:84:09:00'\n", ''), 1)
        (directory / 'network').unlink()
        assert not (directory / 'zxpond-status.json').exists()

        # Run full offline C/Rust FFI self-test under QEMU AArch64/musl
        selftest = subprocess.run([qemu, '-L', str(root), str(root / 'usr/sbin/zxpond'), '--self-test'],
                                  cwd=tmp, env={**os.environ, 'QEMU_LD_PREFIX': str(root)},
                                  capture_output=True, text=True, timeout=20)
        assert selftest.returncode == 0, (selftest.returncode, selftest.stdout, selftest.stderr)
        assert 'PASS:' in selftest.stdout, selftest.stdout
    print('PASS: shipped AArch64 daemon, all 6 PON modes + auto, OMCI + IEEE/CTC OAM self-test, musl/libuci validation')


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('root', type=Path)
    parser.add_argument('--qemu', default='qemu-aarch64')
    args = parser.parse_args()
    run(args.root.resolve(), args.qemu)
