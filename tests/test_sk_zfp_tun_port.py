#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parent.parent
TOOL = ROOT / "tools/check-sk-zfp-tun-port.py"


class ZfpTunPreflightTest(unittest.TestCase):
    def check_tool(self, *args):
        result = subprocess.run(
            [sys.executable, str(TOOL), *args],
            cwd="/",
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(result.stderr, "")
        return result.returncode, json.loads(result.stdout)

    def test_known_layout_is_blocked_and_default_refuses(self):
        code, info = self.check_tool()
        self.assertEqual(code, 2)
        self.assertEqual(info["result"], "BLOCKED")
        self.assertIs(info["can_arm"], False)
        self.assertTrue(info["target"]["verified"])
        self.assertEqual(info["target"]["legacy_hook_word"], "0x0018000000000040")
        self.assertEqual(info["target"]["l3_hash_consumer_bit"], 30)
        self.assertEqual(info["foreign_zwrt"]["tun_hint_bit"], 30)
        self.assertIn("metadata3-bit30-collision", info["blockers"])

    def test_regression_mode_only_proves_negative_and_keeps_baseline(self):
        blob = ROOT / "npu-mcode/baseline/mcode_133.bin"
        before = hashlib.sha256(blob.read_bytes()).hexdigest()
        code, info = self.check_tool("--expect-blocked")
        self.assertEqual(code, 0)
        self.assertFalse(info["can_arm"])
        self.assertEqual(len(info["blockers"]), 3)
        self.assertEqual(hashlib.sha256(blob.read_bytes()).hexdigest(), before)


if __name__ == "__main__":
    unittest.main()
