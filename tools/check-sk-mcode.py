#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Is the PPU microcode in this tree the one the tree's own driver will take?

The NPU's PPU runs a microcode blob that the driver hands to the hardware.
The microcode is a *built-in* firmware (CONFIG_EXTRA_FIRMWARE), so the blob
that reaches the board is the one embedded in the kernel image - and the
rootfs carries none: the file the driver asks for is not in the jffs2 image
at all.

Two blobs exist with the same name and the same size (103,456 B) and
different bytes:

  * 0xc839b946 is this board's own SK-D840N ONU blob (the vendor's
    /etc/mcode/mcode_133.bin, read out of this board's flash).  It forwards
    frames on this board and carries the guarded 2-queue IPv4/IPv6 ONU
    RX-hash stub (zx279133-rx-hash-onu.h): hook at PC 4196 (expected
    instruction word 0x0290822a00068007 at byte offset 16 + 4196 * 8,
    big-endian), 40-instruction stub placed in free idle-fill space at
    PC 6000..6039, and header first-free PC == 5166.
  * 0xef1d7647 is the SR1010's blob - the same SoC on a different board,
    targeted by the legacy SR1010 RX-hash hook (zx279133-rx-hash.h).  A PPU
    running the SR1010's blob does not forward this board's frames: they
    stall inside the PPU and no netdev ever counts a byte (docs/75, measured
    with a 7500-frame flood on this board).

This asks the driver instead of the reader: the CRC values the tree's own
driver compares the blob against are read out of the driver source, and the
blob that is actually in the tree is checked against them.  The header the
driver parses (magic, instruction count, first-free PC) and the ONU RX-hash
hook/stub layout (PC 4196 instruction word and PC 6000..6039 idle-fill space)
are checked the same way.

The driver knows both blobs - this board's own (0xc839b946, ONU 2-queue
RX-hash stub) and the SR1010's (0xef1d7647, legacy SR1010 RX-hash hook) - so
the check that reads the driver cannot tell them apart.  The check that can
is the one against this board's own CRC and ONU hook layout, which does not
ask the driver at all: a tree that carries the SR1010's blob with a driver
written for it is self-consistent and still wrong.

Usage:
  python3 tools/check-sk-mcode.py --tree TREE [--blob FILE]
"""
import argparse
import re
import sys
import zlib
from pathlib import Path

DRIVER = 'drivers/net/ethernet/zte/zx279133-np.c'
HEADER = 'drivers/net/ethernet/zte/zx279133.h'
ONU_HASH_HEADER = 'drivers/net/ethernet/zte/zx279133-rx-hash-onu.h'
BLOB_IN_TREE = 'firmware/zte/zx279133/mcode_intel.bin'
EXPECT_SIZE = 103456
EXPECT_MAGIC = 0xffffaaaa
EXPECT_INST_NUM = 12288

# The microcode that belongs to THIS board.
#
# Two blobs carry the name zte/zx279133/mcode_intel.bin and the size
# 103,456 B and differ in bytes:
#   - 0xc839b946 (BOARD_CRC): SK-D840N ONU firmware (mcode_133.bin), paired
#     with the guarded 2-queue IPv4/IPv6 ONU RX-hash stub
#     (zx279133-rx-hash-onu.h, hook at PC 4196 = 0x0290822a00068007, stub at
#     PC 6000..6039, first == 5166).
#   - 0xef1d7647 (SR1010_CRC): SR1010 firmware, paired with the legacy SR1010
#     RX-hash hook.  A PPU running it does not forward this board's frames:
#     they stall inside the PPU and no netdev ever counts a byte (docs/75).
#
# The check below is the one that does not depend on the driver: the driver
# recognises both crc32 values, so a tree that carries the SR1010's blob with
# a driver written for it is self-consistent and still wrong.  This value is
# the board's, not the driver's.
BOARD_CRC = 0xc839b946
SR1010_CRC = 0xef1d7647

# Hard invariants required by 310-sk-9132-onu-rx-hash.patch (zx279133-rx-hash-onu.h).
# PPU instructions are stored big-endian 64-bit words starting at byte offset 16
# (matching get_unaligned_be64(fw->data + 16 + pc * 8) in zx279133-np.c).
ONU_EXPECT_FIRST = 5166
ONU_HOOK_PC = 4196
ONU_HOOK_OFFSET = 16 + ONU_HOOK_PC * 8
ONU_HOOK_EXPECTED = 0x0290822a00068007
ONU_STUB_START = 6000
ONU_STUB_LEN = 40
ONU_IDLE_FILL = 0x0018000000000040
ONU_RESERVED_TAIL = 80
ONU_ISO_BYPASS_PC = 857
ONU_ISO_BYPASS_OFFSET = 16 + ONU_ISO_BYPASS_PC * 8
ONU_ISO_BYPASS_EXPECTED = 0x010801ad0a0c0520
ONU_ISO_BYPASS_PATCHED = 0x010801ad04f98520


def crc32_le(data):
    """The value the driver compares against.

    The driver computes crc32_le(~0U, fw->data, fw->size) ^ ~0U.  zlib.crc32
    is the reflected CRC-32 with the standard init and the standard final
    xor, so the driver's value is zlib.crc32(data) itself: the init the
    kernel uses is zlib's, and the two final xors cancel.
    """
    return zlib.crc32(data) & 0xffffffff


def demanded_crcs(tree):
    """The CRC values the tree's driver compares the microcode against.

    Two shapes are read: a literal in the driver and a named constant resolved
    in the header (the driver knows both this board's ONU blob 0xc839b946 and
    the SR1010 legacy RX-hash blob 0xef1d7647).
    """
    driver = tree / DRIVER
    if not driver.is_file():
        raise RuntimeError('the tree has no %s' % DRIVER)
    text = driver.read_text(encoding='utf-8', errors='replace')

    values = set()
    for match in re.finditer(r'fw_crc\s*[!=]=\s*(0x[0-9a-fA-F]{8})', text):
        values.add(int(match.group(1), 16))

    header = tree / HEADER
    if header.is_file():
        head = header.read_text(encoding='utf-8', errors='replace')
        constants = dict(re.findall(
            r'#define\s+(ZX279133_MCODE_\w*CRC\w*)\s+(0x[0-9a-fA-F]{8})', head))
        for name in re.findall(r'(ZX279133_MCODE_\w*CRC\w*)', text):
            if name in constants:
                values.add(int(constants[name], 16))
    return values


def onu_hash_header_constants(tree):
    """Parse ONU RX-hash hook constants from zx279133-rx-hash-onu.h if present."""
    header = tree / ONU_HASH_HEADER
    if not header.is_file():
        return None
    text = header.read_text(encoding='utf-8', errors='replace')
    found = {}
    for name in ('ZX279133_RX_HASH_ONU_HOOK',
                 'ZX279133_RX_HASH_ONU_START',
                 'ZX279133_RX_HASH_ONU_EXPECTED',
                 'ZX279133_ACL164_ISO_BYPASS_PC',
                 'ZX279133_ACL164_ISO_BYPASS_EXPECTED',
                 'ZX279133_ACL164_ISO_BYPASS_PATCHED'):
        m = re.search(
            r'#define\s+%s\s+(0x[0-9a-fA-F]+|\d+)(?:ULL|UL|U|LL|L)?\b' % name,
            text)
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
          'crc32 0x%08x is not this board\'s 0x%08x'
          % (digest, BOARD_CRC))
    if len(data) >= 16:
        magic = int.from_bytes(data[0:4], 'big')
        inst = int.from_bytes(data[8:12], 'big')
        first = int.from_bytes(data[12:16], 'big')
        check(magic == EXPECT_MAGIC, 'the microcode starts with the magic',
              '0x%08x' % magic)
        check(inst == EXPECT_INST_NUM, 'the microcode carries %d instructions'
              % EXPECT_INST_NUM, '%d' % inst)
        check(first == ONU_EXPECT_FIRST,
              'the microcode first-free PC is %d' % ONU_EXPECT_FIRST,
              '%d' % first)

        if len(data) >= 16 + EXPECT_INST_NUM * 8:
            hook_word = int.from_bytes(
                data[ONU_HOOK_OFFSET:ONU_HOOK_OFFSET + 8], 'big')
            check(hook_word == ONU_HOOK_EXPECTED,
                  'the ONU RX-hash hook at PC %d holds 0x%016x'
                  % (ONU_HOOK_PC, ONU_HOOK_EXPECTED),
                  'got 0x%016x at offset %d' % (hook_word, ONU_HOOK_OFFSET))

            iso_word = int.from_bytes(
                data[ONU_ISO_BYPASS_OFFSET:ONU_ISO_BYPASS_OFFSET + 8], 'big')
            check(iso_word == ONU_ISO_BYPASS_EXPECTED,
                  'the ONU ACL164 isolate-bypass site at PC %d holds 0x%016x'
                  % (ONU_ISO_BYPASS_PC, ONU_ISO_BYPASS_EXPECTED),
                  'got 0x%016x at offset %d' % (iso_word, ONU_ISO_BYPASS_OFFSET))

            in_free = (
                first <= ONU_STUB_START
                and ONU_STUB_START + ONU_STUB_LEN <= inst - ONU_RESERVED_TAIL
            )
            non_idle = [
                pc for pc in range(ONU_STUB_START, ONU_STUB_START + ONU_STUB_LEN)
                if int.from_bytes(
                    data[16 + pc * 8:16 + (pc + 1) * 8], 'big') != ONU_IDLE_FILL
            ]
            check(in_free and not non_idle,
                  'the ONU RX-hash stub range PC %d..%d lies in free idle-fill space'
                  % (ONU_STUB_START, ONU_STUB_START + ONU_STUB_LEN - 1),
                  ('first=%d inst=%d' % (first, inst)) if not in_free
                  else ('non-idle instruction at PC %s'
                        % ', '.join(str(pc) for pc in non_idle[:4])))

    onu_hdr = onu_hash_header_constants(args.tree)
    if onu_hdr is not None:
        check(onu_hdr.get('ZX279133_RX_HASH_ONU_HOOK') == ONU_HOOK_PC
              and onu_hdr.get('ZX279133_RX_HASH_ONU_START') == ONU_STUB_START
              and onu_hdr.get('ZX279133_RX_HASH_ONU_EXPECTED') == ONU_HOOK_EXPECTED,
              'the tree ONU RX-hash header matches PC %d / stub %d / 0x%016x'
              % (ONU_HOOK_PC, ONU_STUB_START, ONU_HOOK_EXPECTED),
              str(onu_hdr))

        if 'ZX279133_ACL164_ISO_BYPASS_PC' in onu_hdr:
            check(onu_hdr.get('ZX279133_ACL164_ISO_BYPASS_PC') == ONU_ISO_BYPASS_PC
                  and onu_hdr.get('ZX279133_ACL164_ISO_BYPASS_EXPECTED') == ONU_ISO_BYPASS_EXPECTED
                  and onu_hdr.get('ZX279133_ACL164_ISO_BYPASS_PATCHED') == ONU_ISO_BYPASS_PATCHED,
                  'the tree ONU ACL164 isolate-bypass header matches PC %d / 0x%016x -> 0x%016x'
                  % (ONU_ISO_BYPASS_PC, ONU_ISO_BYPASS_EXPECTED, ONU_ISO_BYPASS_PATCHED),
                  str(onu_hdr))

    if failures:
        print('%d check(s) failed' % len(failures))
        return 1
    print('OK: the microcode in the tree is the one this driver will take')
    return 0


if __name__ == '__main__':
    sys.exit(main())
