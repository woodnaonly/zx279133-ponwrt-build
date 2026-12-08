#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Negative controls for the PPU microcode gate.

tools/check-sk-mcode.py asks the tree's driver which microcode it will take
and checks the blob that is in the tree against it, plus the SK-D840N ONU
2-queue RX-hash stub invariants (PC 4196 = 0x0290822a00068007, PC 6000..6039
idle-fill free space, first == 5166).  A gate that cannot turn red proves
nothing, so this does:

  * the microcode the 7.3 line carries has to be accepted;
  * a microcode with one byte changed in an unrelated instruction has to be
    refused on the crc32 checks, while the PC 4196 / PC 6000..6039 / first
    checks stay green;
  * a microcode that is not the size the driver asks for has to be refused
    on the size check;
  * a microcode with PC 4196 (offset 16 + 4196 * 8) mutated has to turn the
    ONU hook instruction check red;
  * a microcode with PC 6000..6039 mutated out of idle-fill has to turn the
    ONU stub free-space check red;
  * a microcode with header `first` changed from 5166 (e.g. overlapping PC
    6000..6039) has to turn the first-free PC and stub free-space checks red;
  * the SR1010's microcode (0xef1d7647, legacy SR1010 RX-hash hook) has to
    be refused even though the driver knows its crc32 - the board-own check
    and ONU hook/first checks have to turn red while the driver check stays
    green.

The driver takes two blobs: this board's own SK-D840N ONU blob (0xc839b946,
paired with the guarded 2-queue ONU RX-hash stub in zx279133-rx-hash-onu.h)
and the SR1010's blob (0xef1d7647, paired with the legacy SR1010 RX-hash
hook).  The two carry the same name and the same size and differ in bytes,
and the SR1010's is the one that leaves this board with no frames at all
(docs/75): the frames stall inside the PPU and no netdev ever counts a byte.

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
BLOB_73 = ROOT / 'overlays-73/target/linux/zte/zx279133/firmware/zte/zx279133/mcode_intel.bin'
BLOB_618 = ROOT / 'overlays/target/linux/zte/zx279133/firmware/zte/zx279133/mcode_intel.bin'
BLOB_SR1010 = ROOT / 'tests/fixtures/mcode_intel.sr1010.bin'

ACCEPTS = 'the microcode is one the driver accepts'
OWNS = "the microcode is this board's own"
ONU_FIRST = 'the microcode first-free PC is 5166'
ONU_HOOK = 'the ONU RX-hash hook at PC 4196 holds 0x0290822a00068007'
ONU_ISO_BYPASS = 'the ONU ACL164 isolate-bypass site at PC 857 holds 0x010801ad0a0c0520'
ONU_STUB = 'the ONU RX-hash stub range PC 6000..6039 lies in free idle-fill space'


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

    if not BLOB_73.is_file():
        print('FAIL: the 7.3 line carries no microcode: %s' % BLOB_73)
        return 1
    if not BLOB_SR1010.is_file():
        print('FAIL: the SR1010 fixture is missing: %s' % BLOB_SR1010)
        return 1

    rc, output = run_checker(args.tree, BLOB_73)
    check(rc == 0, 'the microcode the 7.3 line carries is accepted', output)

    # The two blobs have to be really different, or the control below would
    # be about one file with two names.
    own_crc = gate.crc32_le(BLOB_73.read_bytes())
    other_crc = gate.crc32_le(BLOB_SR1010.read_bytes())
    check(own_crc != other_crc,
          'the SR1010 fixture is a different blob from the one the 7.3 line carries',
          'both have crc32 0x%08x' % own_crc)
    check(other_crc != gate.BOARD_CRC,
          'the SR1010 fixture is not this board\'s own blob',
          'the fixture has crc32 0x%08x, this board\'s is 0x%08x'
          % (other_crc, gate.BOARD_CRC))

    with tempfile.TemporaryDirectory(prefix='sk-mcode-') as tmp:
        work = Path(tmp)

        # One byte changed in an unrelated instruction: the size, header,
        # PC 4196 hook slot and PC 6000..6039 stub space still look right;
        # only the crc32 checks turn red.
        broken = work / 'one-byte-changed.bin'
        data = bytearray(BLOB_73.read_bytes())
        data[len(data) // 2] ^= 0x01
        broken.write_bytes(bytes(data))
        rc, output = run_checker(args.tree, broken)
        reds = red_checks(output)
        check(rc != 0, 'a microcode with one byte changed is refused', output)
        check(ACCEPTS in reds,
              'it is the crc32 check that turns red',
              'red checks: %s' % (reds or 'none'))
        check(ONU_HOOK not in reds and ONU_ISO_BYPASS not in reds
              and ONU_STUB not in reds and ONU_FIRST not in reds,
              'unrelated byte change keeps ONU hook/bypass/stub/first checks green',
              'red checks: %s' % (reds or 'none'))

        # Mutate PC 857 instruction word (offset 16 + 857 * 8): the ONU ACL164
        # isolate-bypass site check must turn red.
        iso_bad = work / 'iso-pc857-mutated.bin'
        mut = bytearray(BLOB_73.read_bytes())
        mut[gate.ONU_ISO_BYPASS_OFFSET] ^= 0x01
        iso_bad.write_bytes(bytes(mut))
        rc, output = run_checker(args.tree, iso_bad)
        reds = red_checks(output)
        check(rc != 0, 'a microcode with PC 857 mutated is refused', output)
        check(ONU_ISO_BYPASS in reds,
              'it is the PC 857 ONU ACL164 isolate-bypass check that turns red',
              'red checks: %s' % (reds or 'none'))

        # Mutate PC 4196 instruction word (offset 16 + 4196 * 8): the ONU
        # RX-hash hook check must turn red.
        hook_bad = work / 'hook-pc4196-mutated.bin'
        mut = bytearray(BLOB_73.read_bytes())
        mut[gate.ONU_HOOK_OFFSET] ^= 0x01
        hook_bad.write_bytes(bytes(mut))
        rc, output = run_checker(args.tree, hook_bad)
        reds = red_checks(output)
        check(rc != 0, 'a microcode with PC 4196 mutated is refused', output)
        check(ONU_HOOK in reds,
              'it is the PC 4196 ONU RX-hash hook check that turns red',
              'red checks: %s' % (reds or 'none'))

        # Mutate an instruction inside PC 6000..6039: the ONU RX-hash stub
        # free idle-fill check must turn red.
        stub_bad = work / 'stub-pc6010-mutated.bin'
        mut = bytearray(BLOB_73.read_bytes())
        mut[16 + (gate.ONU_STUB_START + 10) * 8] ^= 0x01
        stub_bad.write_bytes(bytes(mut))
        rc, output = run_checker(args.tree, stub_bad)
        reds = red_checks(output)
        check(rc != 0, 'a microcode with PC 6000..6039 mutated is refused', output)
        check(ONU_STUB in reds,
              'it is the PC 6000..6039 idle-fill check that turns red',
              'red checks: %s' % (reds or 'none'))

        # Mutate header `first` from 5166 to 6004 (overlapping PC 6000..6039):
        # both the first-free PC check and the stub free-space check turn red.
        first_bad = work / 'first-pc-mutated.bin'
        mut = bytearray(BLOB_73.read_bytes())
        mut[12:16] = struct.pack('>I', 6004)
        first_bad.write_bytes(bytes(mut))
        rc, output = run_checker(args.tree, first_bad)
        reds = red_checks(output)
        check(rc != 0, 'a microcode with header first != 5166 is refused', output)
        check(ONU_FIRST in reds,
              'it is the first-free PC check that turns red',
              'red checks: %s' % (reds or 'none'))
        check(ONU_STUB in reds,
              'overlapping first also turns the stub free-space check red',
              'red checks: %s' % (reds or 'none'))

        # Truncated: the size is wrong before the crc32 is even looked at.
        short = work / 'too-short.bin'
        short.write_bytes(bytes(data[:1000]))
        rc, output = run_checker(args.tree, short)
        check(rc != 0, 'a microcode of the wrong size is refused', output)
        check(any('bytes' in name for name in red_checks(output)),
              'it is the size check that turns red',
              'red checks: %s' % (red_checks(output) or 'none'))

        # The other board's blob (SR1010, legacy RX-hash hook).  The driver
        # knows its crc32, so the driver check stays green while this board's
        # own CRC check and ONU hook/first checks turn red.
        rc, output = run_checker(args.tree, BLOB_SR1010)
        reds = red_checks(output)
        check(rc != 0, "the SR1010's microcode is refused", output)
        check(ACCEPTS not in reds,
              'the driver takes that crc32, so the driver check stays green',
              'red checks: %s' % (reds or 'none'))
        check(OWNS in reds,
              "it is this board's own check that turns red",
              'red checks: %s' % (reds or 'none'))
        check(ONU_HOOK in reds and ONU_FIRST in reds,
              'SR1010 blob also fails the ONU PC 4196 hook and first == 5166 checks',
              'red checks: %s' % (reds or 'none'))

        # The 6.18 line's copy is the same file as the 7.3 line's now: both
        # carry this board's own blob.  It has to be accepted.
        if BLOB_618.is_file():
            rc, output = run_checker(args.tree, BLOB_618)
            check(rc == 0,
                  "the 6.18 line's microcode is the same one and is accepted",
                  output)

    if failures:
        print('%d control(s) failed' % len(failures))
        return 1
    print('PASS: the microcode gate still notices')
    return 0


if __name__ == '__main__':
    sys.exit(main())
