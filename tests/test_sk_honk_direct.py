#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
TOOL = ROOT / 'tools/sk-honk-direct.py'
CHECK = ROOT / 'tools/check-sk-honk-direct.py'
POLICY = ROOT / 'configs/sk-honk-direct.example.json'
RECIPE = Path('package/network/config/firewall4')
PATCH = RECIPE / 'sk-patches/008-sk-honk-direct-only.patch'


class Direct(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.build = Path(temp.name)
        shutil.copytree(ROOT / 'overlays' / RECIPE, self.build / RECIPE)
        self.patch = self.build / PATCH

    def run_tool(self, *args, env=None, success=True, tool=TOOL):
        options = {k: v for k, v in os.environ.items() if not k.startswith('SK_HONK_DIRECT')}
        options.update(env or {})
        p = subprocess.run([sys.executable, tool, *args], cwd=self.build,
                           env=options, text=True, capture_output=True, timeout=10)
        self.assertEqual(p.returncode == 0, success, p.stdout + p.stderr)
        return p.stdout

    def stage(self, series='7.3', mode='initramfs', honk='1', enabled='1', policy=POLICY, success=True):
        env = {'SK_HONK_DIRECT': enabled, 'SK_HONK_DIRECT_POLICY': str(policy)}
        self.run_tool('stage', series, mode, honk, env=env, success=success)

    def test_guard_and_cleanup(self):
        for kwargs in ({'mode': 'flash'}, {'series': '6.6'}, {'honk': '0'},
                       {'enabled': ''}, {'enabled': '2'}, {'enabled': '0'},
                       {'policy': 'relative.json'}):
            self.stage(success=False, **kwargs)
            self.assertFalse(self.patch.exists())
        self.stage()
        content = self.patch.read_bytes()
        self.stage()
        self.assertEqual(content, self.patch.read_bytes())
        self.run_tool('stage', '7.3', 'flash', '0')
        self.assertFalse(self.patch.exists())
        self.patch.write_bytes(content + b'changed')
        self.run_tool('stage', '7.3', 'flash', '0', success=False)
        self.assertTrue(self.patch.read_bytes().endswith(b'changed'))

    def test_reject_unknown_inputs(self):
        sample = json.loads(POLICY.read_text())[0]
        path = self.build / 'test.json'
        for key, value in [('client', '127.0.0.1'), ('client', '192.168.9.0/24'),
                           ('mac', 'ff:ff:ff:ff:ff:ff'), ('mac', '*'), ('peer', '198.18.0.10'),
                           ('peer', '224.0.0.1'), ('peer', 'fd00::1'), ('peer', '127.0.0.1'),
                           ('peer', '0.0.0.0/0'), ('proto', 'icmp'), ('dport', True),
                           ('dport', 53), ('dport', 853), ('dport', 12345), ('dport', 65536),
                           ('wan', 'br-lan'), ('wan', 'eth0.4095'), ('wan', 'eth0" accept'),
                           ('extra', 'not allowed')]:
            path.write_text(json.dumps([{**sample, key: value}]))
            self.stage(policy=path, success=False)
            self.assertFalse(self.patch.exists())
        for raw in ['[]', '{"duplicate":1,"duplicate":2}', json.dumps([sample] * 2)]:
            path.write_text(raw)
            self.stage(policy=path, success=False)

    def test_exact_mark_separate_from_classifier(self):
        self.stage()
        added = [line for line in self.patch.read_text().splitlines() if line.startswith('+')]
        guards = [line for line in added if 'flow offload' in line]
        self.assertEqual(len(guards), 3)
        for line in guards:
            for token in ('iifname "br-lan"', 'oifname', 'ether saddr',
                          'meta mark 0x40190000 ct mark 0 ct direction original',
                          'ct state established ct status seen-reply', 'sport 1024-65535',
                          'dport ', 'counter flow offload @ft'):
                self.assertIn(token, line)
            self.assertNotIn('mark set', line)
        self.assertEqual(self.run_tool('rules', POLICY).count('direct(mark: 0x00190000, must)'), 3)

    @unittest.skipUnless(os.getenv('SK_FW4_TEST_ROOT'), 'supply fw4 checkout patched 002..007')
    def test_pinned_fw4(self):
        self.stage()
        src = self.build / 'fw4'
        shutil.copytree(os.environ['SK_FW4_TEST_ROOT'], src)
        cli = ['ucode', '-S', '-T,', '-L./tests/lib', '-L./root/usr/share/ucode',
               '-D', 'MOCK_SEARCH_PATH=["./tests/mocks"]', '-l', 'mocklib', '-l', 'fw4', '-']
        text = (src / 'tests/01_configuration/01_ruleset').read_text()
        body = text.split('-- Testcase --\n', 1)[1].split('-- End --', 1)[0]
        def render():
            proc = subprocess.run(cli, cwd=src, input=body, capture_output=True, text=True, timeout=10)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            return proc.stdout
        baseline = render()
        self.assertEqual(baseline.count('flow offload @ft'), 2)
        subprocess.run(['patch', '--fuzz=0', '-p1', '-i', self.patch], cwd=src, check=True)
        result = render()
        self.assertEqual(result.count('flow offload @ft'), 3)
        self.assertIn('flags offload;', result)
        self.assertIn('type filter hook forward priority 300;', result)
        self.assertNotIn('meta l4proto { tcp, udp } ip daddr !=', result)
        self.assertIn('!fw4: Handle forwarded flows', result)
        path = src / 'tests/mocks/uci/firewall.json'
        obj = json.loads(path.read_text())
        for key in ('flow_offloading_hw', 'flow_offloading'):
            obj['defaults'][key] = '0'
            path.write_text(json.dumps(obj))
            disabled = render()
            self.assertNotIn('flow offload @ft', disabled)
            self.assertNotIn('chain sk_honk_direct', disabled)
            self.assertNotIn('flags offload;', disabled)

    def test_acl_witness(self):
        direct = ['udp', '192.168.9.10', '20001', '192.0.2.80', '5201']
        proxy = direct.copy()
        proxy[2] = '20008'
        a, b, c = (self.build / name for name in 'abc')
        header = 'onu_active: 1\n[acl164_rules]\n'
        row = ('  id=3 v4 proto=17 192.168.9.10:20001->192.0.2.80:5201 out=1 '
               'ddr=9 #112=3 #49=2 age=4 pkts=32 bytes=1024\n')
        a.write_text(header + row)
        b.write_text(header + row.replace('32 bytes=1024', '33 bytes=1090'))
        c.write_text(header)
        def check(ok):
            for path in (a, b, c):
                content = path.read_text()
                if not content.endswith('# end\n'):
                    path.write_text(content + '# end\n')
            return self.run_tool(a, b, c, '--direct', *direct, '--proxy', *proxy,
                                 tool=CHECK, success=ok)
        self.assertIn('+1 packets', check(True))
        c.write_text(header + row)
        check(False)
        c.write_text(header)
        for invalid in ('', header, header + row, header + row * 2, header + 'truncated\n',
                        b.read_text().replace('#49=2', '#49=7'),
                        b.read_text() + row.replace(':20001', ':20008')):
            b.write_text(invalid)
            check(False)


if __name__ == '__main__':
    unittest.main()
