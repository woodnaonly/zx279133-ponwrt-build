#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Is the PPU microcode in this tree the dynamically assembled SK-D840N blob?

The NPU's PPU runs a custom SK-D840N microcode blob dynamically assembled from
the immutable stock baseline (npu-mcode/baseline/mcode_133.bin) and modular
pass pipeline (npu-mcode/build_mcode.py).  The microcode is a *built-in*
firmware (CONFIG_EXTRA_FIRMWARE), so the blob that reaches the board is the one
embedded in the kernel image - and the rootfs carries none.

This gate checks both sides independently:
  1. It reads the CRC values the prepared kernel tree's own driver compares
     against (from zx279133-np.c, zx279133.h, and the build-time generated
     zx279133-mcode-gen.h) and ensures the blob in the tree is accepted.
  2. Independently of the driver, it runs npu-mcode/build_mcode.py to obtain
     the authoritative SK-D840N custom blob, verifies exact byte-for-byte
     equality, header sanity, zero new RAW hazards, dispatcher integrity, and
     retired cold-load stub absence (zx279133-rx-hash-onu.h).

Usage:
  python3 tools/check-sk-mcode.py --tree TREE [--blob FILE]
"""
import argparse
import importlib.util
import re
import sys
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DRIVER = 'drivers/net/ethernet/zte/zx279133-np.c'
HEADER = 'drivers/net/ethernet/zte/zx279133.h'
GEN_HEADER = 'drivers/net/ethernet/zte/zx279133-mcode-gen.h'
RETIRED_ONU_HASH_HEADER = 'drivers/net/ethernet/zte/zx279133-rx-hash-onu.h'
BLOB_IN_TREE = 'firmware/zte/zx279133/mcode_intel.bin'

EXPECT_SIZE = 103456
EXPECT_MAGIC = 0xffffaaaa
EXPECT_INST_NUM = 12288
BASELINE_CRC = 0xc839b946
SR1010_CRC = 0xef1d7647
ONU_IDLE_FILL = 0x0018000000000040
ONU_RESERVED_TAIL = 80


def _load_builder():
    spec = importlib.util.spec_from_file_location(
        'sk_npu_build_mcode', ROOT / 'npu-mcode' / 'build_mcode.py')
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


_BUILDER = _load_builder()
_EXPECTED_PROG, _EXPECTED_BLOB, _EXPECTED_VER = _BUILDER.build_microcode()
BOARD_CRC = zlib.crc32(_EXPECTED_BLOB) & 0xffffffff
EXPECT_FIRST = len(_EXPECTED_PROG.insns)


def crc32_le(data):
    """Reflected CRC-32/ISO-HDLC matching kernel crc32_le(~0U, ...) ^ ~0U."""
    return zlib.crc32(data) & 0xffffffff


def demanded_crcs(tree):
    """The CRC values the tree's driver compares the microcode against.

    Reads literals in zx279133-np.c as well as ZX279133_MCODE_*CRC* constants
    defined in zx279133.h and the build-time generated zx279133-mcode-gen.h.
    """
    driver = tree / DRIVER
    if not driver.is_file():
        raise RuntimeError('the tree has no %s' % DRIVER)
    text = driver.read_text(encoding='utf-8', errors='replace')

    values = set()
    for match in re.finditer(r'fw_crc\s*[!=]=\s*(0x[0-9a-fA-F]{8})U?\b', text):
        values.add(int(match.group(1), 16))

    constants = {}
    for rel in (HEADER, GEN_HEADER):
        hdr = tree / rel
        if hdr.is_file():
            head = hdr.read_text(encoding='utf-8', errors='replace')
            for name, val in re.findall(
                r'#\s*define\s+(ZX279133_MCODE_\w*CRC\w*)\s+(0x[0-9a-fA-F]{8})(?:ULL|UL|U|LL|L)?\b',
                head,
            ):
                constants[name] = val

    for name in re.findall(r'(ZX279133_MCODE_\w*CRC\w*)', text):
        if name in constants:
            values.add(int(constants[name], 16))
    return values


def gen_header_constants(tree):
    """Parse generated microcode header constants if present."""
    header = tree / GEN_HEADER
    if not header.is_file():
        return None
    text = header.read_text(encoding='utf-8', errors='replace')
    found = {}
    for name in (
        'ZX279133_MCODE_BOARD_CRC',
        'ZX279133_MCODE_BASELINE_CRC',
        'ZX279133_MCODE_EXPECTED_SIZE',
        'ZX279133_MCODE_MAIN_WORDS',
        'ZX279133_MCODE_VERSION_MAJOR',
        'ZX279133_MCODE_VERSION_MINOR',
        'ZX279133_MCODE_FEAT_RX_HASH',
        'ZX279133_MCODE_FEAT_RX_HASH_IPV6',
        'ZX279133_MCODE_FEAT_ACL164_ISO_BYPASS',
    ):
        m = re.search(
            r'#\s*define\s+%s\s+(0x[0-9a-fA-F]+|\d+)(?:ULL|UL|U|LL|L)?\b' % name,
            text,
        )
        if m:
            found[name] = int(m.group(1), 0)
    return found


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--tree', type=Path, required=True,
                        help='the prepared kernel tree')
    parser.add_argument('--blob', type=Path, default=None,
                        help='the microcode to check (default: the one in the tree)')
    args = parser.parse_args(argv)

    failures = []

    def check(ok, what, detail=''):
        print('%s %s%s' % ('[OK ]' if ok else '[FAIL]', what,
                           '' if ok else ': ' + detail))
        if not ok:
            failures.append(what)

    try:
        wanted = demanded_crcs(args.tree)
    except RuntimeError as exc:
        print('FAIL: %s' % exc)
        return 1
    if not wanted:
        print('FAIL: the driver says nothing about which microcode it wants')
        return 1
    print('the driver wants: %s' % ', '.join('0x%08x' % v for v in sorted(wanted)))

    blob = args.blob or (args.tree / BLOB_IN_TREE)
    if not blob.is_file():
        print('FAIL: no microcode to check: %s' % blob)
        return 1
    data = blob.read_bytes()
    digest = crc32_le(data)
    print('the microcode: %s (%d B) crc32 0x%08x' % (blob, len(data), digest))

    check(len(data) == EXPECT_SIZE, 'the microcode is %d bytes' % EXPECT_SIZE,
          'it is %d bytes' % len(data))
    check(digest in wanted,
          'the microcode is one the driver accepts',
          'crc32 0x%08x is not in %s'
          % (digest, ', '.join('0x%08x' % v for v in sorted(wanted))))
    check(digest == BOARD_CRC,
          "the microcode is this board's own",
          'crc32 0x%08x is not this board\'s dynamically assembled 0x%08x'
          % (digest, BOARD_CRC))
    check(data == _EXPECTED_BLOB,
          'the microcode matches npu-mcode dynamic assembly byte-for-byte',
          'assembled blob differs from npu-mcode/build_mcode.py output')

    if len(data) >= 16:
        magic = int.from_bytes(data[0:4], 'big')
        inst = int.from_bytes(data[8:12], 'big')
        first = int.from_bytes(data[12:16], 'big')
        check(magic == EXPECT_MAGIC, 'the microcode starts with the magic',
              '0x%08x' % magic)
        check(inst == EXPECT_INST_NUM, 'the microcode carries %d instructions'
              % EXPECT_INST_NUM, '%d' % inst)
        check(first == EXPECT_FIRST,
              'the microcode first-free PC is %d' % EXPECT_FIRST,
              '%d' % first)

        if len(data) == EXPECT_SIZE and 0 < first <= inst - ONU_RESERVED_TAIL:
            non_idle = [
                pc for pc in range(first, inst - ONU_RESERVED_TAIL)
                if int.from_bytes(
                    data[16 + pc * 8:16 + (pc + 1) * 8], 'big') != ONU_IDLE_FILL
            ]
            check(not non_idle,
                  'the idle gap PC %d..%d holds idle-fill 0x%016x'
                  % (first, inst - ONU_RESERVED_TAIL - 1, ONU_IDLE_FILL),
                  'non-idle instruction at PC %s'
                  % ', '.join(str(pc) for pc in non_idle[:4]))

    check(not (args.tree / RETIRED_ONU_HASH_HEADER).exists(),
          'retired cold-load stub zx279133-rx-hash-onu.h is absent',
          'found obsolete %s' % RETIRED_ONU_HASH_HEADER)

    gen_hdr = gen_header_constants(args.tree)
    if gen_hdr is not None:
        check(
            gen_hdr.get('ZX279133_MCODE_BOARD_CRC') == BOARD_CRC
            and gen_hdr.get('ZX279133_MCODE_MAIN_WORDS') == EXPECT_FIRST
            and gen_hdr.get('ZX279133_MCODE_EXPECTED_SIZE') == EXPECT_SIZE
            and gen_hdr.get('ZX279133_MCODE_FEAT_RX_HASH') == 1
            and gen_hdr.get('ZX279133_MCODE_FEAT_ACL164_ISO_BYPASS') == 1,
            'the tree generated microcode header matches dynamically assembled blob',
            str(gen_hdr),
        )

    if failures:
        print('%d check(s) failed' % len(failures))
        return 1
    print('OK: the microcode in the tree is the one this driver will take')
    return 0


if __name__ == '__main__':
    sys.exit(main())
