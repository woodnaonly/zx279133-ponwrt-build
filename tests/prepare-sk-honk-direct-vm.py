#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Prepare test files only. Never install rules on the build machine."""
from pathlib import Path
import os
import shutil
import subprocess
import sys

root = Path(__file__).resolve().parents[1]
src = root / 'tests/fixtures/sk-honk-direct'
if len(sys.argv) != 2:
    sys.exit('usage: prepare-sk-honk-direct-vm.py NEW_GUEST_DIRECTORY')
dst = Path(sys.argv[1])
dst.mkdir()
shutil.copyfile(src / 'test.sh', dst / 'test.sh')
subprocess.run([os.getenv('CC', 'cc'), '-static', '-Os', '-Wall', '-Werror',
                '-o', dst / 'skudp', src / 'skudp.c'], check=True)


def generate(mode):
    return subprocess.check_output([sys.executable, root / 'tools/sk-honk-direct.py', mode,
                                    root / 'configs/sk-honk-direct.example.json'], text=True)


cfg = (src / 'base.dae').read_text()
(dst / 'config.dae').write_text(cfg.replace('    # SK_DIRECT_RULES', generate('rules')))
# No hardware exists in the guest. Install exactly the generated chain against
# a software-only test flowtable and a sentinel deny chain, not the HW profile.
chain = '\n'.join(line for line in generate('chain').splitlines() if not line.startswith('{%'))
(dst / 'check.nft').write_text('''table inet direct_smoke {
 flowtable ft { hook ingress priority 0; devices = { "br-lan", "eth0" }; counter; }
 chain filter0 { type filter hook forward priority 0; policy accept; iifname "br-lan" udp sport 20005 drop; }
''' + chain + '\n}\n')
