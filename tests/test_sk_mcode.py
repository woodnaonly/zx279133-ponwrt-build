#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Negative controls for the dynamically assembled PPU microcode gate.

tools/check-sk-mcode.py verifies that the microcode in the prepared kernel tree
(or OpenWrt firmware dir) is accepted by the tree's driver, matches the exact
byte output of npu-mcode/build_mcode.py, has a valid header and idle gap, and
has no retired cold-load stub (zx279133-rx-hash-onu.h).

Usage:
  python3 tests/test_sk_mcode.py --tree TREE
"""
import argparse
import importlib.util
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CHECK = ROOT / 'tools/check-sk-mcode.py'
BLOB_BASELINE = ROOT / 'npu-mcode/baseline/mcode_133.bin'
BLOB_SR1010 = ROOT / 'tests/fixtures/mcode_intel.sr1010.bin'

ACCEPTS = 'the microcode is one the driver accepts'
OWNS = "the microcode is this board's own"
MATCHES_ASM = 'the microcode matches npu-mcode dynamic assembly byte-for-byte'


def load(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def run_checker(tree, blob):
    """Run the gate against one blob; return (rc, output)."""
    result = subprocess.run(
        [sys.executable, str(CHECK), '--tree', str(tree), '--blob', str(blob)],
        capture_output=True, text=True, encoding='utf-8', errors='replace')
    return result.returncode, result.stdout + result.stderr


def red_checks(output):
    """The names of the checks that turned red."""
    names = []
    for line in output.splitlines():
        if line.startswith('[FAIL]'):
            name = line[len('[FAIL]'):].split(':', 1)[0].strip()
            names.append(name)
    return names


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--tree', type=Path, required=True,
                        help='the prepared kernel tree')
    args = parser.parse_args(argv)

    failures = []

    def check(ok, what, detail=''):
        print('PASS: %s' % what if ok else 'FAIL: %s: %s' % (what, detail))
        if not ok:
            failures.append(what)

    gate = load(CHECK, 'sk_mcode_tree_gate')
    expect_first_msg = 'the microcode first-free PC is %d' % gate.EXPECT_FIRST

    if not BLOB_BASELINE.is_file():
        print('FAIL: the stock baseline microcode is missing: %s' % BLOB_BASELINE)
        return 1
    if not BLOB_SR1010.is_file():
        print('FAIL: the SR1010 fixture is missing: %s' % BLOB_SR1010)
        return 1

    tree_blob = args.tree / gate.BLOB_IN_TREE
    if not tree_blob.is_file():
        print('FAIL: the prepared tree has no assembled microcode: %s' % tree_blob)
        return 1

    rc, output = run_checker(args.tree, tree_blob)
    check(rc == 0, 'the dynamically assembled microcode in the tree is accepted', output)

    own_crc = gate.crc32_le(tree_blob.read_bytes())
    baseline_crc = gate.crc32_le(BLOB_BASELINE.read_bytes())
    other_crc = gate.crc32_le(BLOB_SR1010.read_bytes())
    check(own_crc == gate.BOARD_CRC,
          'the tree microcode CRC matches npu-mcode dynamic assembly',
          'got 0x%08x expected 0x%08x' % (own_crc, gate.BOARD_CRC))
    check(own_crc != baseline_crc,
          'the custom microcode differs from unpatched stock baseline',
          'both have crc32 0x%08x' % own_crc)
    check(other_crc != gate.BOARD_CRC,
          "the SR1010 fixture is not this board's own blob",
          'fixture 0x%08x board 0x%08x' % (other_crc, gate.BOARD_CRC))

    with tempfile.TemporaryDirectory(prefix='sk-mcode-') as tmp:
        work = Path(tmp)
        good_bytes = tree_blob.read_bytes()

        # 1. One byte changed in main instruction stream -> CRC + exact match red.
        broken = work / 'one-byte-changed.bin'
        data = bytearray(good_bytes)
        data[len(data) // 4] ^= 0x01
        broken.write_bytes(bytes(data))
        rc, output = run_checker(args.tree, broken)
        reds = red_checks(output)
        check(rc != 0, 'a microcode with one byte changed is refused', output)
        check(ACCEPTS in reds and OWNS in reds and MATCHES_ASM in reds,
              'it is the crc32 and byte-match checks that turn red',
              'red checks: %s' % (reds or 'none'))
        check(expect_first_msg not in reds,
              'unrelated byte change keeps header first check green',
              'red checks: %s' % (reds or 'none'))

        # 2. Idle gap mutated -> idle-gap check turns red.
        gap_bad = work / 'gap-mutated.bin'
        mut = bytearray(good_bytes)
        mut[16 + (gate.EXPECT_FIRST + 10) * 8] ^= 0x01
        gap_bad.write_bytes(bytes(mut))
        rc, output = run_checker(args.tree, gap_bad)
        reds = red_checks(output)
        check(rc != 0, 'a microcode with idle-gap corruption is refused', output)
        check(any('idle gap' in name for name in reds),
              'it is the idle-gap check that turns red',
              'red checks: %s' % (reds or 'none'))

        # 3. Header `first` mutated -> first check turns red.
        first_bad = work / 'first-mutated.bin'
        mut = bytearray(good_bytes)
        mut[12:16] = struct.pack('>I', gate.EXPECT_FIRST + 4)
        first_bad.write_bytes(bytes(mut))
        rc, output = run_checker(args.tree, first_bad)
        reds = red_checks(output)
        check(rc != 0, 'a microcode with mutated header first is refused', output)
        check(expect_first_msg in reds,
              'it is the first-free PC check that turns red',
              'red checks: %s' % (reds or 'none'))

        # 4. Truncated blob -> size check turns red.
        short = work / 'too-short.bin'
        short.write_bytes(good_bytes[:1000])
        rc, output = run_checker(args.tree, short)
        reds = red_checks(output)
        check(rc != 0, 'a microcode of the wrong size is refused', output)
        check(any('bytes' in name for name in reds),
              'it is the size check that turns red',
              'red checks: %s' % (reds or 'none'))

        # 5. Unpatched stock baseline blob (0xc839b946) -> refused on single-track
        #    custom build (driver, board-own, and assembly match all turn red).
        rc, output = run_checker(args.tree, BLOB_BASELINE)
        reds = red_checks(output)
        check(rc != 0, 'unpatched stock mcode_133.bin is refused on custom single-track build', output)
        check(ACCEPTS in reds and OWNS in reds and MATCHES_ASM in reds,
              'stock baseline fails driver, board-own, and dynamic assembly checks',
              'red checks: %s' % (reds or 'none'))

        # 6. SR1010 blob (0xef1d7647) -> driver knows SR1010 CRC constant for
        #    gating legacy paths, so board-own and dynamic assembly checks must
        #    still turn red.
        rc, output = run_checker(args.tree, BLOB_SR1010)
        reds = red_checks(output)
        check(rc != 0, "the SR1010's microcode is refused", output)
        check(OWNS in reds and MATCHES_ASM in reds,
              "SR1010 blob turns board's-own and dynamic-assembly checks red",
              'red checks: %s' % (reds or 'none'))

    if failures:
        print('%d control(s) failed' % len(failures))
        return 1
    print('PASS: the microcode gate still notices')
    return 0


if __name__ == '__main__':
    sys.exit(main())
