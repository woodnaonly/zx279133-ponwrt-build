#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Unprivileged coverage of the exact C packet gate and OpenWrt package recipes."""
import ctypes
import ipaddress
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest

BASE = Path(__file__).resolve().parents[1]
PKG = BASE / 'overlays-73/package/network/services/pon-honk-tun'
CLIENT, REMOTE = '10.81.0.2', '1.1.1.1'
TUPLE = (CLIENT, '45123', REMOTE, '443', 'hrlan0')
HARNESS = '''
include Makefile
stage:
	$(Build/Prepare)
	$(Build/Configure)
	$(Build/Compile)
	$(call Package/pon-honk-tun/install,$(TOPDIR)/out)
'''
WRAP = '''#include "packet.h"
int check(const unsigned char *b, size_t n, uint64_t now, uint64_t until) {
    struct flow flow;
    if (!parse_flow(&flow, "10.81.0.2", "45123", "1.1.1.1", "443"))
        return -1;
    return classify(&flow, b, n, now, until);
}
'''


def csum(data):
    if len(data) % 2:
        data += b'\0'
    total = sum(int.from_bytes(data[i:i+2], 'big') for i in range(0, len(data), 2))
    while total > 65535:
        total = (total & 65535) + (total >> 16)
    return (~total) & 65535


def packet(src=CLIENT, dst=REMOTE, sport=45123, dport=443, size=1200, ttl=64,
           frag=0x4000, proto=17, vihl=0x45, ulen=None):
    ip = ipaddress.IPv4Address(src).packed + ipaddress.IPv4Address(dst).packed
    h = struct.pack('!BBHHHBBH', vihl, 0, 28+size, 0, frag, ttl, proto, 0) + ip
    h = h[:10] + struct.pack('!H', csum(h)) + h[12:]
    u = struct.pack('!4H', sport, dport, ulen or size+8, 0) + b'z' * size
    check = csum(ip + struct.pack('!BBH', 0, proto, len(u)) + u) or 65535
    return h + u[:6] + struct.pack('!H', check) + u[8:]


class TunTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        d = Path(cls.tmp.name)
        (d / 'rules.mk').write_text(
            'INCLUDE_DIR:=$(TOPDIR)\nPKG_BUILD_DIR:=$(TOPDIR)/build\n'
            'INSTALL_DIR:=install -d -m0755\nINSTALL_BIN:=install -m0755\n'
            'TARGET_CC:=cc\nTARGET_CFLAGS:=-O2 -Werror\nCP:=cp -r\n')
        (d / 'package.mk').touch()
        (d / 'stage.mk').write_text(HARNESS)
        subprocess.run(['make', '-f', d / 'stage.mk', f'TOPDIR={d}', 'stage'], cwd=PKG, check=True)
        cls.binary = d / 'out/usr/sbin/sk-honk-tun'
        (d / 'gate.c').write_text(WRAP)
        subprocess.run(['cc', '-Wall', '-Wextra', '-Werror', '-O2', '-shared', '-fPIC',
                        '-I', PKG / 'src', d / 'gate.c', '-o', d / 'gate.so'], check=True)
        cls.gate = ctypes.CDLL(str(d / 'gate.so')).check
        cls.gate.argtypes = (ctypes.c_char_p, ctypes.c_size_t, ctypes.c_uint64, ctypes.c_uint64)
        cls.gate.restype = ctypes.c_int

    def test_package_only_installs_cli(self):
        out = Path(self.tmp.name) / 'out'
        self.assertEqual([x for x in out.rglob('*') if x.is_file()], [self.binary])
        self.assertIn('DEFAULT:=n', (PKG / 'Makefile').read_text())
        r = subprocess.run([self.binary, '--check', *TUPLE], capture_output=True, text=True, check=True)
        self.assertIn('iifname "skhonk0" drop', r.stdout)
        self.assertIn('oifname "skhonk0" drop', r.stdout)
        self.assertIn('iifname "skhret0" oifname "hrlan0"', r.stdout)
        self.assertNotIn('flush', r.stdout)
        self.assertNotIn('redirect', r.stdout)

    def test_scope(self):
        for index, values in enumerate([
            ['127.0.0.1', REMOTE, '100.64.0.3', '0.0.0.0', '::1'],
            ['0', '53', '1900', '5353', '5355', '99999', '-1', ' 443', '01025'],
            ['198.18.0.1', '198.19.255.255', '100.64.1.1', '10.3.4.5', '192.168.1.1',
             '172.31.0.1', '127.0.0.1', '203.0.113.7', '192.0.2.1', '198.51.100.1',
             '255.255.255.255', '169.254.0.1', '224.0.0.7', '::1', '192.0.0.1'],
            ['53', '8443', 'udp', '0443'],
            ['lo', 'skhret0', 'skhonk0', 'dae0', '', 'x;cmd', 'a/b', 'x' * 16],
        ]):
            for value in values:
                args = list(TUPLE)
                args[index] = value
                with self.subTest(index=index, value=value):
                    r = subprocess.run([self.binary, '--check', *args], capture_output=True)
                    self.assertEqual(r.returncode, 2)

    def test_forward_and_reverse_tuple(self):
        for n in [1, 3, 31, 1200, 1472]:
            b = packet(size=n)
            self.assertEqual(self.gate(b, len(b), 1000, 0), 1)
        b = packet(src=REMOTE, dst=CLIENT, sport=443, dport=45123)
        for now, expiry, verdict in [(1, 0, 0), (4, 5, 2), (5, 5, 0), (6, 5, 0)]:
            self.assertEqual(self.gate(b, len(b), now, expiry), verdict)

    def test_unsupported_input(self):
        for kw in (dict(src='10.81.0.3'), dict(dst='8.8.8.8'), dict(sport=45124),
                   dict(dport=53), dict(size=0), dict(size=1473), dict(ttl=1),
                   dict(frag=0x2000), dict(frag=1), dict(frag=0x8000), dict(proto=6),
                   dict(vihl=0x46), dict(vihl=0x60), dict(ulen=8)):
            b = packet(**kw)
            self.assertEqual(self.gate(b, len(b), 1, 99), 0, kw)
        b = packet()
        for i in range(len(b)):
            self.assertEqual(self.gate(b, i, 1, 99), 0)
        for changed in [b + b'x', b[:26] + b'\0\0' + b[28:], b[:-1] + b'x',
                        b[:10] + b'\0\0' + b[12:]]:
            self.assertEqual(self.gate(changed, len(changed), 1, 99), 0)


if __name__ == '__main__':
    unittest.main()
