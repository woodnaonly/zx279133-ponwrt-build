#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Offline checks for dev flash Honk integration and dev CI pre-release config."""
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import unittest
import yaml

ROOT = Path(__file__).resolve().parents[1]
PKG = ROOT / 'overlays-73/package/network/services/pon-honk-flash'
HELPER = ROOT / 'scripts/sk-d840n-honk.sh'
WORKFLOW = ROOT / '.github/workflows/build-sk-d840n-73.yml'
CHECK_FLASH = ROOT / 'tools/check-sk-honk-flash.py'

HONK_ARCHIVE = 'honk-core-v0.1.0-beta.7-aarch64-unknown-linux-musl-stock-native-api.tar.gz'
HONK_DIGEST = 'ca14eb70689aa14c2928e1d7b73454b35005bc2f9581695e2062e3f0c4b5b4ef'
HONK_CORE_DIGEST = '1a0ba0c5c9711e7c2f559a258795bedb001720c66c2ab98692e9850b726f7935'
DOONA_ARCHIVE = 'doona-0.1.0-rc.7.tar.gz'
DOONA_DIGEST = '5e59bef470c70b1cdd304b211ff1e127f8216ea45993cf4ec21d3b7f6ef630e3'


def make_fake_btf(include_types=True) -> bytes:
    strtab = b'\x00sk_buff\x00task_struct\x00net_device\x00bpf_sock\x00sock\x00' if include_types else b'\x00other\x00'
    hdr = struct.pack('<HBBIIIII', 0xEB9F, 1, 0, 24, 0, 0, 0, len(strtab))
    return hdr + strtab


class TestHonkFlash(unittest.TestCase):
    def test_package_pins_and_static_assets(self):
        mk = (PKG / 'Makefile').read_text(encoding='utf-8')
        self.assertIn('PKG_NAME:=pon-honk-flash', mk)
        self.assertIn('DEFAULT:=n', mk)
        self.assertIn('CONFLICTS:=honk pon-honk', mk)
        self.assertIn(HONK_DIGEST, mk)
        self.assertIn(HONK_CORE_DIGEST, mk)
        self.assertIn(DOONA_ARCHIVE.replace('0.1.0-rc.7', '$(DOONA_VERSION)'), mk)
        self.assertIn('DOONA_VERSION:=0.1.0-rc.7', mk)
        self.assertIn(DOONA_DIGEST, mk)
        self.assertIn('$(eval $(call Download,doona))', mk)

        menu = json.loads((PKG / 'files/usr/share/luci/menu.d/luci-app-honk.json').read_text(encoding='utf-8'))
        self.assertIn('admin/services/honk', menu)
        self.assertEqual(menu['admin/services/honk']['action']['path'], 'honk/index')

        acl = json.loads((PKG / 'files/usr/share/rpcd/acl.d/luci-app-honk.json').read_text(encoding='utf-8'))
        self.assertIn('luci-app-honk', acl)
        self.assertIn('luci.honk', acl['luci-app-honk']['read']['ubus'])

        cfg = (PKG / 'files/etc/honk/config.dae').read_text(encoding='utf-8')
        self.assertIn('nfqueue_enable: false', cfg)
        self.assertIn("ui: '/usr/share/doona'", cfg)
        self.assertIn('direct(must)', cfg)

        view_js = (PKG / 'files/www/luci-static/resources/view/honk/index.js').read_text(encoding='utf-8')
        self.assertIn("'require view';", view_js)
        self.assertIn('return view.extend({', view_js)

    def test_workflow_dev_prerelease_and_btf_wiring(self):
        doc = yaml.load(WORKFLOW.read_text(encoding='utf-8'), Loader=yaml.BaseLoader)
        build = doc['jobs']['build']
        steps = {s.get('name'): s for s in build['steps']}

        cfg_step = steps['Configure']
        self.assertIn('SK_HONK_FLASH', cfg_step.get('env', {}))
        self.assertIn("github.ref_name == 'dev'", cfg_step['env']['SK_HONK_FLASH'])
        self.assertIn("matrix.mode == 'flash'", cfg_step['env']['SK_HONK_FLASH'])

        self.assertIn('Stage external raw BTF for dev flash Honk', steps)
        self.assertIn('Gate: the dev flash image carries Honk, doona, LuCI and external BTF', steps)

        for pub_name in ('Publish the flash release', 'Publish the initramfs release'):
            pub = steps[pub_name]
            w = pub['with']
            self.assertEqual(w.get('prerelease'), "${{ github.ref_name == 'dev' }}")
            self.assertEqual(w.get('make_latest'), "${{ github.ref_name == 'dev' && 'false' || 'true' }}")
            self.assertIn("github.ref_name == 'dev'", w.get('tag_name', ''))
            self.assertIn("github.ref_name == 'dev'", w.get('name', ''))

    def test_flash_selection_helper_and_gate_controls(self):
        # Verify configure-sk-d840n.sh wires the flash helper around make defconfig.
        script = (ROOT / 'scripts/configure-sk-d840n.sh').read_text(encoding='utf-8')
        self.assertLess(script.index('skd840n_honk_flash_select'), script.index('skd840n_honk_flash_seed'))
        self.assertLess(script.index('skd840n_honk_flash_seed'), script.index('\nmake defconfig\n'))
        self.assertLess(script.index('\nmake defconfig\n'), script.index('skd840n_honk_flash_resolved'))

        # Negative and positive controls for tools/stage-sk-honk-btf.py validate_btf.
        import importlib.util
        spec = importlib.util.spec_from_file_location('stage_btf', ROOT / 'tools/stage-sk-honk-btf.py')
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        with tempfile.TemporaryDirectory(prefix='sk-btf-test-') as td:
            d = Path(td)
            good = d / 'good.btf'
            good.write_bytes(make_fake_btf(True))
            total, _, _ = mod.validate_btf(good)
            self.assertGreater(total, 24)

            bad_magic = d / 'bad.btf'
            bad_magic.write_bytes(b'\x7fELF' + b'\x00' * 40)
            with self.assertRaises(ValueError):
                mod.validate_btf(bad_magic)

            missing_types = d / 'missing.btf'
            missing_types.write_bytes(make_fake_btf(False))
            with self.assertRaises(ValueError):
                mod.validate_btf(missing_types)


if __name__ == '__main__':
    unittest.main(verbosity=2)
