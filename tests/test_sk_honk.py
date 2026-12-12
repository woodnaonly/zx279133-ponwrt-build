#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Offline Honk checks. HONK_ARCHIVE=...tar.gz also stages the real ARM ELF."""
import gzip
import hashlib
import os
import re
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
PKG = ROOT / 'overlays-73/package/network/services/pon-honk'
CHECK = PKG / 'files/honk-preflight'
HELPER = ROOT / 'scripts/sk-d840n-honk.sh'
ARCHIVE = 'honk-core-v0.1.0-beta.7-aarch64-unknown-linux-musl-stock-native-api.tar.gz'
DIGEST = 'ca14eb70689aa14c2928e1d7b73454b35005bc2f9581695e2062e3f0c4b5b4ef'
CORE = '1a0ba0c5c9711e7c2f559a258795bedb001720c66c2ab98692e9850b726f7935'
SYMBOLS = ('BPF BPF_SYSCALL BPF_JIT CGROUPS CGROUP_BPF NET_SCHED NET_CLS_ACT '
           'NET_XGRESS NET_NS VETH NF_TABLES NF_TABLES_INET NFT_CT NFT_QUEUE '
           'NETFILTER_NETLINK_QUEUE').split()
GOOD = ''.join(f'CONFIG_{sym}=y\n' for sym in SYMBOLS)

# Use the actual prepare, compile and install recipes with a minimal host
# substitute for OpenWrt's macro layer. No cross compilation or target execution.
HARNESS = """
include Makefile
$(eval $(Package/pon-honk))
metadata:
	@echo "Package: $(PKG_NAME)"
	@echo "Kernel-Config: $(KCONFIG)"
	@echo "Source: $(PKG_SOURCE_URL)/$(PKG_SOURCE)"
	@echo "Default: $(DEFAULT)"
stage:
	$(Build/Prepare)
	$(Build/Configure)
	$(Build/Compile)
	$(call Package/pon-honk/install,$(TOPDIR)/root)
"""

class TestHonk(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix='sk-honk-')
        self.addCleanup(tmp.cleanup)
        self.d = Path(tmp.name)
        (self.d / 'rules.mk').write_text(
            'INCLUDE_DIR:=$(TOPDIR)\nPKG_BUILD_DIR:=$(TOPDIR)/build\nDL_DIR:=$(TOPDIR)\n'
            'INSTALL_DIR:=install -d -m0755\nINSTALL_BIN:=install -m0755\n'
            'INSTALL_DATA:=install -m0644\n')
        (self.d / 'package.mk').touch()
        (self.d / 'stage.mk').write_text(HARNESS)
        self.config = self.d / '.config'
        self.config.write_text(GOOD)

    def run_cmd(self, *cmd, cwd=None, ok=True, **env):
        p = subprocess.run(cmd, cwd=cwd or self.d, env=dict(os.environ, **env),
                           capture_output=True, text=True, timeout=30)
        self.assertEqual(p.returncode == 0, ok, p.stdout + p.stderr)
        return p.stdout + p.stderr

    def make(self, target, **kw):
        return self.run_cmd('make', '-f', self.d / 'stage.mk', f'TOPDIR={self.d}',
                            target, cwd=PKG, **kw)

    def test_package_pins_and_bad_archive(self):
        metadata = self.make('metadata')
        self.assertIn('Default: n', metadata)
        self.assertIn('https://github.com/daeuniverse/honk/releases/download/v0.1.0-beta.7/'
                      + ARCHIVE, metadata)
        self.assertIn(DIGEST, (PKG / 'Makefile').read_text())
        self.assertIn('+ca-bundle', (PKG / 'Makefile').read_text())
        self.assertIn(CORE, (PKG / 'Makefile').read_text())
        for key in ('NFT_QUEUE', 'NETFILTER_NETLINK_QUEUE', 'BPF_JIT', 'CGROUP_BPF'):
            self.assertIn('CONFIG_' + key + '=y', metadata)
        (self.d / ARCHIVE).write_bytes(b'not the release')
        self.assertIn('FAILED', self.make('stage', ok=False, LC_ALL='C'))
        self.assertFalse((self.d / 'root').exists())

    @unittest.skipUnless(os.environ.get('HONK_ARCHIVE'), 'set HONK_ARCHIVE for real staging')
    def test_release_staged_verbatim(self):
        archive = Path(os.environ['HONK_ARCHIVE']).resolve(strict=True)
        self.assertEqual(hashlib.sha256(archive.read_bytes()).hexdigest(), DIGEST)
        (self.d / ARCHIVE).symlink_to(archive)
        self.make('stage')
        out = self.d / 'root'
        self.assertEqual({str(p.relative_to(out)) for p in out.rglob('*') if p.is_file()},
                         {'usr/bin/honk-core', 'usr/sbin/honk-preflight',
                          'usr/share/licenses/pon-honk/LICENSE'})
        core = out / 'usr/bin/honk-core'
        self.assertTrue(os.access(core, os.X_OK))
        data = core.read_bytes()
        self.assertEqual(hashlib.sha256(data).hexdigest(), CORE)
        self.assertEqual(data[:6], b'\x7fELF\x02\x01')
        self.assertEqual(data[16:20], b'\x02\x00\xb7\x00')  # ET_EXEC, EM_AARCH64
        bpf = data.index(b'\x7fELF', 4)
        self.assertEqual(data[bpf+16:bpf+20], b'\x01\x00\xf7\x00')  # ET_REL, EM_BPF
        self.run_cmd(out / 'usr/sbin/honk-preflight', '--kernel-config', self.config)
        gate = [sys.executable, ROOT / 'tools/check-sk-honk.py', '--root', out,
                '--kernel-config', self.config]
        self.assertIn('CONFIG_DEBUG_INFO_BTF=y', self.run_cmd(*gate, ok=False))
        self.config.write_text(GOOD + 'CONFIG_DEBUG_INFO_BTF=y\n')
        self.assertIn('ca-certificates.crt', self.run_cmd(*gate, ok=False))
        ca = out / 'etc/ssl/certs/ca-certificates.crt'
        ca.parent.mkdir(parents=True)
        ca.write_bytes(b'-----BEGIN CERTIFICATE-----\n')  # presence gate only
        self.run_cmd(*gate)
        (out / 'etc/init.d').mkdir(parents=True)
        (out / 'etc/init.d/honk').touch()
        self.assertIn('startup hook', self.run_cmd(*gate, ok=False))
        core.write_bytes(b'mismatched')
        self.assertIn('pinned release', self.run_cmd(*gate, ok=False))

    def test_default_ram_only(self):
        def seed(value=None, series='7.3', mode='initramfs', **kw):
            return self.run_cmd('sh', '-ec', '. "$1"; if [ "$4" = unset ]; then unset SK_HONK; fi; '
                                'selection=$(skd840n_honk_select "$2" "$3"); '
                                'skd840n_honk_seed "$selection"; skd840n_honk_resolved "$selection"',
                                'seed', HELPER, series, mode, 'unset' if value is None else 'set',
                                SK_HONK='' if value is None else value, **kw)

        disabled = GOOD + '# CONFIG_PACKAGE_pon-honk-tun is not set\n# CONFIG_PACKAGE_pon-honk is not set\n'
        seed('0')
        self.assertEqual(self.config.read_text(), disabled)
        seed('yes', ok=False)
        seed('', ok=False)
        self.assertIn('Missing pon-honk', seed(ok=False))
        self.assertIn('Missing pon-honk', seed('1', ok=False))
        (self.d / 'package').symlink_to(ROOT / 'overlays-73/package')
        for series, mode in [('7.3', 'flash'), ('6.18', 'initramfs'), ('7.30', 'initramfs')]:
            with self.subTest(series=series, mode=mode):
                seed(series=series, mode=mode)
                seed('0', series=series, mode=mode)
                self.assertIn('7.3 initramfs only', seed('1', series=series, mode=mode, ok=False))
                self.assertEqual(self.config.read_text(), disabled)
        seed()
        self.assertIn('CONFIG_PACKAGE_pon-honk=y', self.config.read_text())
        seed('1')
        text = self.config.read_text()
        self.assertEqual(text.count('CONFIG_PACKAGE_pon-honk=y'), 1)
        self.assertIn('CONFIG_KERNEL_DEBUG_INFO_BTF=y', text)
        self.assertIn('Unexpected pon-honk', self.run_cmd(
            'sh', '-ec', '. "$1"; skd840n_honk_resolved 0', 'check', HELPER, ok=False))
        seed('0')
        self.assertEqual(self.config.read_text(), text.replace('CONFIG_PACKAGE_pon-honk=y\n', '')
                         .replace('# CONFIG_PACKAGE_pon-honk-tun is not set\n', '')
                         + '# CONFIG_PACKAGE_pon-honk-tun is not set\n# CONFIG_PACKAGE_pon-honk is not set\n')
        seed('0', SK_HONK_TUN='1', ok=False)
        seed(mode='flash', SK_HONK_TUN='1', ok=False)
        seed(series='6.18', SK_HONK_TUN='1', ok=False)
        seed(SK_HONK_TUN='invalid', ok=False)
        seed(SK_HONK_TUN='1')
        self.assertIn('CONFIG_PACKAGE_pon-honk-tun=y', self.config.read_text())
        seed(SK_HONK_TUN='0')
        self.assertNotIn('CONFIG_PACKAGE_pon-honk-tun=y', self.config.read_text())
        self.config.write_text(text.replace('CONFIG_PACKAGE_pon-honk=y', ''))
        self.assertIn('Missing CONFIG_PACKAGE_pon-honk', self.run_cmd(
            'sh', '-ec', '. "$1"; skd840n_honk_resolved 1', 'check', HELPER, ok=False))
        script = (ROOT / 'scripts/configure-sk-d840n.sh').read_text()
        self.assertLess(script.index('skd840n_honk_select'), script.index('skd840n_honk_seed'))
        self.assertLess(script.index('skd840n_honk_seed'), script.index('\nmake defconfig\n'))
        self.assertLess(script.index('\nmake defconfig\n'), script.index('skd840n_honk_resolved'))

    def test_final_kernel_not_just_fragments(self):
        def check(*args, **kw):
            return self.run_cmd(CHECK, '--kernel-config', self.config, *args, **kw)
        self.assertIn('external raw BTF required', check())
        for sym in SYMBOLS:
            with self.subTest(sym=sym):
                self.config.write_text(GOOD + f'# CONFIG_{sym} is not set\n')
                self.assertIn(f'missing CONFIG_{sym}=y', check(ok=False))
        self.config.write_text(GOOD.replace('NFT_QUEUE=y', 'NFT_QUEUE=m'))
        check(ok=False)
        check('--without-nfqueue')
        check('--bogus', ok=False)

    def test_read_only_live_checks_in_fixture(self):
        # Redirect absolute paths only in this private fixture; never test a real gateway.
        src = CHECK.read_text().replace('uname -m', 'echo aarch64').replace('uname -r', 'echo 7.3.8')
        src = re.sub(r'/(proc|sys|usr|boot|etc)/', lambda m: str(self.d) + m[0], src)
        probe = self.d / 'probe'
        probe.write_text(src)
        for sub in ('proc/self', 'sys/kernel/btf', 'usr/bin', 'proc/sys/net/core'):
            (self.d / sub).mkdir(parents=True, exist_ok=True)
        core = self.d / 'usr/bin/honk-core'
        core.write_text('#!/bin/sh\ntouch ran-honk\nexit 1\n')
        core.chmod(0o755)
        self.assertIn('missing system CA bundle', self.run_cmd('sh', probe, ok=False))
        ca = self.d / 'etc/ssl/certs/ca-certificates.crt'
        ca.parent.mkdir(parents=True)
        ca.write_bytes(b'-----BEGIN CERTIFICATE-----\n')
        (self.d / 'proc/config.gz').write_bytes(gzip.compress(GOOD.encode()))
        mounts = self.d / 'proc/self/mounts'
        mounts.write_text(f'bpf {self.d}/sys/fs/bpf bpf rw 0 0\n')
        def probe_check(**kw):
            return self.run_cmd('sh', probe, HONK_VMLINUX_BTF='', **kw)
        self.assertIn('cgroup v2', probe_check(ok=False))
        mounts.write_text(mounts.read_text() + f'cgroup {self.d}/sys/fs/cgroup cgroup2 rw 0 0\n')
        self.assertIn('missing raw BTF', probe_check(ok=False))
        btf = self.d / 'sys/kernel/btf/vmlinux'
        btf.write_bytes(b'\x7fELF' + bytes(24))
        self.assertIn('raw BTF header', probe_check(ok=False))
        btf.write_bytes(b'\x9f\xeb\x01' + bytes(21))
        jit = self.d / 'proc/sys/net/core/bpf_jit_enable'
        jit.write_text('0\n')
        self.assertIn('JIT disabled', probe_check(ok=False))
        jit.write_text('1\n')
        self.assertIn('No program loaded', probe_check())
        self.assertFalse((self.d / 'ran-honk').exists())

if __name__ == '__main__':
    unittest.main()
