#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Offline, unprivileged tests. No real sysfs or firmware access."""
from pathlib import Path
import json
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
LAB = ROOT / 'tools/sk-npu-tun'
ZTE = Path('drivers/net/ethernet/zte')
API = ZTE / 'zx279133-offload-api.c'


def rebuild(tree):
    """Rebuild just the affected driver and Kconfig from the pinned series."""
    subprocess.run(['git', 'init', '-q'], cwd=tree, check=True)
    (tree / ZTE).mkdir(parents=True)
    # The vendor 410 hunk only needs the tail of vanilla ZTE Kconfig.
    (tree / ZTE / 'Kconfig').write_text(
        '#\n' * 15 + 'if NET_VENDOR_ZTE\n\nsource "drivers/net/ethernet/zte/dinghai/Kconfig"\n\n'
        'endif # NET_VENDOR_ZTE\n')
    for line in ('7.3', '7.3-local'):
        series = ROOT / 'kernel-patches' / line
        for item in json.loads((series / 'MANIFEST.json').read_text())['patches']:
            patch = series / item['file']
            payload = patch.read_bytes()
            if any(f'+++ b/{f}\n'.encode() in payload
                   for f in (API, ZTE / 'Kconfig')):
                subprocess.run(['git', 'apply', f'--include={API}',
                                f'--include={ZTE}/Kconfig', patch], cwd=tree, check=True)


class Control(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tree = Path(tmp.name)
        self.attr = self.tree / 'bus/platform/devices/19000000.ethernet/npu_tun'
        self.net = self.tree / 'class/net/lab_tun0'
        self.attr.parent.mkdir(parents=True)
        self.net.mkdir(parents=True)
        self.off = 'abi=sk-tun-v0 backend=none enabled=0 active=0 ppu_armed=0 tun_xdp=0\n'
        self.attr.write_text(self.off)
        for f, v in [('type', '65534'), ('tun_flags', '0x1001'), ('carrier', '1')]:
            (self.net / f).write_text(v + '\n')
        src = (LAB / 'sk-npu-tun.sh').read_text()
        self.assertEqual(src.count('sys=/sys\n'), 1)
        self.assertEqual(src.count('$(id -u)'), 1)
        # Substitute literals in a temporary script, not through production knobs.
        self.script = src.replace('sys=/sys\n', 'sys="$PWD"\n')

    def cli(self, expected, *args, uid=0):
        before = self.attr.read_bytes() if self.attr.exists() else None
        p = subprocess.run(['/bin/sh', '-c', self.script.replace('$(id -u)', str(uid)),
                            'sk-npu-tun.sh', *args], cwd=self.tree,
                           capture_output=True, text=True)
        self.assertEqual(p.returncode, expected, (args, p.stdout, p.stderr))
        self.assertEqual(before, self.attr.read_bytes() if self.attr.exists() else None)
        return p.stdout

    def test_diagnostic(self):
        self.assertEqual(self.cli(0, 'status'), self.off)
        self.assertEqual(self.cli(0, 'disable'), 'already disabled\n')
        for mode in ('check', 'enable'):
            for flag in '01':
                self.attr.write_text(self.off.replace('tun_xdp=0', 'tun_xdp=' + flag))
                for cidr in ('198.18.0.0/24', '198.19.255.0/24'):
                    self.assertIn('input valid only', self.cli(6, mode, 'lab_tun0', cidr))

    def test_bad_input(self):
        for dev in ('', 'auto', 'none', 'dae0', 'a'*16, '../lo', 'x y', 'a=b', 'a\n', 'a;id'):
            self.cli(2, 'enable', dev, '198.18.9.0/24')
        for cidr in ('0.0.0.0/0', '198.18.00.0/24', '198.18.256.0/24', '198.19.4.1/24',
                     '198.19.3.0/23', '198.20.0.0/24', 'fc00::/18', '198.18.4.0/24 route=1'):
            self.cli(2, 'check', 'lab_tun0', cidr)
        self.cli(2, 'enable')
        self.cli(2, 'disable', 'extra')

    def test_wrong_device(self):
        self.cli(5, 'check', 'absent', '198.18.1.0/24')
        for name, val in [('type', '1'), ('tun_flags', '0x1002'),
                          ('tun_flags', '0x1'), ('tun_flags', '0x1101'), ('carrier', '0')]:
            p = self.net / name
            old = p.read_bytes()
            p.write_text(val + '\n')
            self.cli(5, 'enable', 'lab_tun0', '198.18.1.0/24')
            p.write_bytes(old)

    def test_no_fallback(self):
        self.cli(3, 'status', uid=1000)
        for state in ('enabled=1 active=1', self.off.replace('active=0', 'active=1'),
                      self.off.replace('backend=none', 'backend=ppu'), self.off + 'route=1'):
            self.attr.write_text(state)
            self.cli(4, 'disable')
            self.cli(4, 'enable', 'lab_tun0', '198.18.1.0/24')
        self.attr.unlink()
        self.cli(4, 'status')

    def test_patch_and_store(self):
        rebuild(self.tree)
        patch = LAB / 'npu-tun-diag.patch'
        for flags in ([], ['--reverse', '--check']):
            subprocess.run(['git', 'apply', '--whitespace=error-all', *flags, patch],
                           cwd=self.tree, check=True)
        kconfig = (self.tree / ZTE / 'Kconfig').read_text()
        self.assertIn('default n', kconfig.split('config ZTE_ZX279133_TUN_DIAG')[1]
                      .split('config ZTE_ZX279133_PON_HW')[0])
        code = (self.tree / API).read_text()
        self.assertIn('static DEVICE_ATTR(npu_tun, 0600, npu_tun_show, npu_tun_store);', code)
        # Compile the actual callbacks, no other driver code or hardware access.
        callbacks = code[code.index('static ssize_t npu_tun_show('):
                         code.index('static DEVICE_ATTR(npu_tun,')]
        harness = r"""
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
struct device;
struct device_attribute;
static int board = 1, admin = 1;
#define capable(cap) admin
#define of_machine_is_compatible(name) board
#define sysfs_emit sprintf
#define IS_ENABLED(config) 0
#define sysfs_streq(s, v) (!strcmp(s, v) || !strcmp(s, v "\n"))
""" + callbacks + r"""
#define send(s) npu_tun_store(NULL, NULL, (s), sizeof(s) - 1)
int main(void) {
    char buf[256];
    assert(send("enable=0") == 8 && send("enable=0\n") == 9);
    assert(send("enable=0\0dev=eth0") == -EINVAL);
    assert(send("") == -EINVAL);
    assert(npu_tun_store(NULL, NULL, buf, sizeof(buf)) == -EINVAL);
    assert(send("enable=1 dev=lab_tun0 prefix=198.18.0.0/24") == -EOPNOTSUPP);
    assert(send("enable=0 route=1") == -EOPNOTSUPP);
    admin = 0;
    assert(send("enable=0") == -EPERM);
    admin = 1;
    board = 0;
    assert(send("enable=0") == -ENODEV);
    assert(npu_tun_show(NULL, NULL, buf) == -ENODEV);
    board = 1;
    assert(npu_tun_show(NULL, NULL, buf) > 0);
    fputs(buf, stdout);
}
"""
        exe = self.tree / 'probe'
        subprocess.run(['cc', '-std=c11', '-Wall', '-Werror', '-x', 'c', '-', '-o', exe],
                       input=harness, check=True, text=True)
        self.assertEqual(subprocess.check_output([exe], text=True), self.off)


if __name__ == '__main__':
    unittest.main()
