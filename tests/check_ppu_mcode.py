#!/usr/bin/env python3
# 本地排演套件（local rehearsal suite）：依赖 staging/ 下的真实构建产物，
# 在只 clone 本仓库的环境里跑不起来，也**没有**接进 CI。
# 为什么、怎么跑、缺的那个夹具从哪来：同目录 README.md。
"""Check the shipped microcode blob against the exact checks the driver performs.

drivers/net/ethernet/zte/zx279133-np.c:zx279133_ppu_mcode_prepare() reads
the blob's header and computes its reflected CRC-32/ISO-HDLC
(crc32_le(~0U, fw->data, fw->size) ^ ~0U), then chooses between two distinct
RX-hash paths:

  * 0xc839b946 is **this board's** SK-D840N ONU PPU microcode - the vendor's
    own /etc/mcode/mcode_133.bin (103,456 B, first == 5166).  It is the blob
    this repository ships and the one the PPU forwards frames with.  The
    driver installs the guarded 2-queue IPv4/IPv6 ONU RX-hash stub
    (zx279133-rx-hash-onu.h) on this blob when PC 4196 (byte offset
    16 + 4196 * 8, big-endian 64-bit) holds 0x0290822a00068007 and the stub
    window PC 6000..6039 lies in free idle-fill space (0x0018000000000040).
  * 0xef1d7647 is the **SR1010's** PPU microcode, targeted by the legacy
    SR1010 RX-hash hook (zx279133-rx-hash.h).  A PPU running the SR1010 blob
    on SK-D840N stalls frames and forwards nothing.

Also parses the header fields the driver reads (magic, inst_num, first) and
verifies the ONU RX-hash hook instruction word at PC 4196 and free idle-fill
stub range PC 6000..6039.
"""
import binascii
import struct
import sys

WANT_SIZE = 103456
# The board's own SK-D840N ONU blob: what this repository ships, paired with
# the guarded 2-queue ONU RX-hash stub (zx279133-rx-hash-onu.h).
BOARD_CRC = 0xc839b946
WANT_CRC = BOARD_CRC
# The SR1010 blob targeted by the legacy SR1010 RX-hash hook (wrong board
# for SK-D840N; stalls frames on this hardware).
SR1010_CRC = 0xef1d7647
HOOK_CRC = SR1010_CRC

# Hard invariants for the SK-D840N ONU 2-queue RX-hash stub
# (kernel-patches/7.3-local/310-sk-9132-onu-rx-hash.patch).
ONU_EXPECT_FIRST = 5166
ONU_HOOK_PC = 4196
ONU_HOOK_OFFSET = 16 + ONU_HOOK_PC * 8
ONU_HOOK_EXPECTED = 0x0290822a00068007
ONU_STUB_START = 6000
ONU_STUB_LEN = 40
ONU_IDLE_FILL = 0x0018000000000040
ONU_RESERVED_TAIL = 80


def crc32_le(data):
    """crc32_le(~0U, data, len) ^ ~0U -- what the kernel computes."""
    return binascii.crc32(data) & 0xffffffff


def main():
    paths = sys.argv[1:]
    if not paths:
        print('usage: check_ppu_mcode.py <blob> [blob...]')
        return 2
    rc = 0
    for p in paths:
        data = open(p, 'rb').read()
        size_ok = len(data) == WANT_SIZE
        got = crc32_le(data)
        crc_ok = got == BOARD_CRC
        sr1010_ok = got == SR1010_CRC
        print('== %s' % p)
        print('   size            %d   expected %d   %s' % (len(data), WANT_SIZE, 'OK' if size_ok else 'MISMATCH'))
        print('   crc32           0x%08x   expected 0x%08x   %s' % (got, BOARD_CRC, 'OK' if crc_ok else 'MISMATCH'))

        hdr_ok = False
        first = None
        inst_num = None
        onu_first_ok = False
        onu_hook_ok = False
        onu_stub_ok = False
        if len(data) >= 16:
            # Offsets come from the driver, not from a guess about the layout:
            #   get_unaligned_be32(fw->data)      -> magic
            #   get_unaligned_be32(fw->data + 8)  -> inst_num
            #   get_unaligned_be32(fw->data + 12) -> first
            # There is an unlabelled word at offset 4; do not pretend to know what
            # it is, just show it.
            magic = struct.unpack('>I', data[0:4])[0]
            word4 = struct.unpack('>I', data[4:8])[0]
            inst_num = struct.unpack('>I', data[8:12])[0]
            first = struct.unpack('>I', data[12:16])[0]
            print('   magic    @0     0x%08x  expected 0xffffaaaa  %s'
                  % (magic, 'OK' if magic == 0xffffaaaa else 'MISMATCH'))
            print('   word4    @4     0x%08x  (driver does not read this)' % word4)
            print('   inst_num @8     %-10d expected 12288  %s'
                  % (inst_num, 'OK' if inst_num == 12288 else 'MISMATCH'))
            onu_first_ok = first == ONU_EXPECT_FIRST
            print('   first    @12    %-10d expected %d (ALIGN4 -> %d)  %s'
                  % (first, ONU_EXPECT_FIRST, (first + 3) & ~3,
                     'OK' if onu_first_ok else 'MISMATCH'))
            hdr_ok = (magic == 0xffffaaaa and inst_num == 12288
                      and 0 < first <= 12288 - ONU_RESERVED_TAIL)
            print('   header check (driver\'s goto err_fw condition): %s'
                  % ('PASS' if hdr_ok else 'FAIL'))
            if not hdr_ok:
                rc = 1

        if len(data) >= 16 + 12288 * 8:
            hook_word = struct.unpack('>Q', data[ONU_HOOK_OFFSET:ONU_HOOK_OFFSET + 8])[0]
            onu_hook_ok = hook_word == ONU_HOOK_EXPECTED
            print('   PC %-4d  @%-5d 0x%016x  expected 0x%016x  %s'
                  % (ONU_HOOK_PC, ONU_HOOK_OFFSET, hook_word, ONU_HOOK_EXPECTED,
                     'OK' if onu_hook_ok else 'MISMATCH'))
            in_free = (first is not None and inst_num is not None
                       and first <= ONU_STUB_START
                       and ONU_STUB_START + ONU_STUB_LEN <= inst_num - ONU_RESERVED_TAIL)
            non_idle = [
                pc for pc in range(ONU_STUB_START, ONU_STUB_START + ONU_STUB_LEN)
                if struct.unpack('>Q', data[16 + pc * 8:16 + (pc + 1) * 8])[0] != ONU_IDLE_FILL
            ]
            onu_stub_ok = in_free and not non_idle
            print('   stub PC %d..%d idle-fill 0x%016x: %s'
                  % (ONU_STUB_START, ONU_STUB_START + ONU_STUB_LEN - 1,
                     ONU_IDLE_FILL, 'OK' if onu_stub_ok else 'MISMATCH'))

        onu_rx_hash_ok = size_ok and crc_ok and onu_first_ok and onu_hook_ok and onu_stub_ok
        if onu_rx_hash_ok:
            print('   rx-hash         SK-D840N ONU 2-queue IPv4/IPv6 stub '
                  '(0x%08x, PC %d = 0x%016x, PC %d..%d free, first=%d)'
                  % (BOARD_CRC, ONU_HOOK_PC, ONU_HOOK_EXPECTED,
                     ONU_STUB_START, ONU_STUB_START + ONU_STUB_LEN - 1,
                     ONU_EXPECT_FIRST))
        elif sr1010_ok:
            print('   rx-hash         SR1010 legacy RX-hash hook '
                  '(0x%08x - wrong board for SK-D840N)' % SR1010_CRC)
        else:
            print('   rx-hash         not eligible (neither SK-D840N ONU stub nor SR1010 hook)')

        print('   first 16 bytes  %s' % data[:16].hex())
        # ASCII-ish sanity: a real instruction blob is mostly not printable text.
        printable = sum(1 for b in data[:4096] if 32 <= b < 127)
        print('   printable ratio of first 4 KiB: %.1f%%' % (100.0 * printable / 4096))
        if onu_rx_hash_ok and hdr_ok:
            print('   VERDICT: this is the SK-D840N ONU PPU firmware (0x%08x); '
                  'the driver will load it, install the 2-queue ONU RX-hash '
                  'stub (PC %d -> PC %d..%d), and the PPU will forward frames'
                  % (BOARD_CRC, ONU_HOOK_PC, ONU_STUB_START,
                     ONU_STUB_START + ONU_STUB_LEN - 1))
        elif size_ok and sr1010_ok:
            print('   VERDICT: this is the SR1010 blob (0x%08x); the driver '
                  'would install the legacy SR1010 RX-hash hook and the PPU '
                  'would drop frames on SK-D840N' % SR1010_CRC)
            rc = 1
        else:
            print('   VERDICT: this blob fails the SK-D840N ONU microcode '
                  'and RX-hash layout checks')
            rc = 1
        print()
    return rc


if __name__ == '__main__':
    sys.exit(main())
