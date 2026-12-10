#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Inspect a PPU microcode blob against the dynamically assembled SK-D840N build."""
import binascii
import importlib.util
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
WANT_SIZE = 103456
BASELINE_CRC = 0xc839b946
SR1010_CRC = 0xef1d7647
IDLE_FILL = 0x0018000000000040
RESERVED_TAIL = 80


def _load_expected():
    spec = importlib.util.spec_from_file_location(
        'sk_npu_build_mcode', ROOT / 'npu-mcode' / 'build_mcode.py')
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    prog, blob, _ = mod.build_microcode()
    return prog, blob, binascii.crc32(blob) & 0xffffffff


def crc32_le(data):
    return binascii.crc32(data) & 0xffffffff


def main():
    paths = sys.argv[1:]
    if not paths:
        print('usage: check_ppu_mcode.py <blob> [blob...]')
        return 2
    prog, expected_blob, custom_crc = _load_expected()
    rc = 0
    for p in paths:
        data = open(p, 'rb').read()
        size_ok = len(data) == WANT_SIZE
        got = crc32_le(data)
        custom_ok = (data == expected_blob)
        baseline_ok = (got == BASELINE_CRC)
        sr1010_ok = (got == SR1010_CRC)
        print('== %s' % p)
        print('   size            %d   expected %d   %s' % (
            len(data), WANT_SIZE, 'OK' if size_ok else 'MISMATCH'))
        print('   crc32           0x%08x   custom 0x%08x (stock 0x%08x)   %s' % (
            got, custom_crc, BASELINE_CRC,
            'CUSTOM-OK' if custom_ok else ('STOCK-BASELINE' if baseline_ok else 'MISMATCH')))
        if len(data) >= 16:
            magic, word4, inst_num, first = struct.unpack('>4I', data[:16])
            print('   magic    @0     0x%08x  inst_num=%d  first=%d (expected custom %d)' % (
                magic, inst_num, first, len(prog.insns)))
        if custom_ok:
            print('   VERDICT: exact match for SK-D840N dynamically assembled custom microcode (%s)'
                  % ','.join(prog.applied_passes))
        elif baseline_ok:
            print('   VERDICT: immutable stock baseline mcode_133.bin (0x%08x); not the custom runtime image'
                  % BASELINE_CRC)
            rc = 1
        elif sr1010_ok:
            print('   VERDICT: SR1010 blob (0x%08x) - wrong board for SK-D840N' % SR1010_CRC)
            rc = 1
        else:
            print('   VERDICT: unrecognized/corrupt microcode blob')
            rc = 1
        print()
    return rc


if __name__ == '__main__':
    sys.exit(main())
