#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Regression for the offline ordered ERAM model, without a firmware dump."""

from pathlib import Path
import runpy
import sys
import unittest


TOOLS = Path(__file__).resolve().parents[1] / "tools"
sys.path.insert(0, str(TOOLS))
TOOL = runpy.run_path(str(TOOLS / "extract-sg350h-core-sdt.py"))


class CoreSdtTest(unittest.TestCase):
    def test_layout_skips_other_banks_and_rounds_each_row(self):
        rows = [(0x32, 3, 3, 100), (5, 5, 1, 5), (6, 1, 0, 1), (0, 1, 3, 4)]
        spans, end = TOOL["eram_layout"](rows)
        self.assertNotIn(0x32, spans)
        self.assertEqual(spans[5], {"width_bits": 32, "base_block": 0x3000,
                                   "end_block_exclusive": 0x3002})
        self.assertEqual(spans[6]["base_block"], 0x3002)
        self.assertEqual(spans[0]["base_block"], 0x3003)
        self.assertEqual(end, 0x3007)

    def test_identical_descriptors_can_move_and_absent_id_stays_unknown(self):
        same = (0, 1, 3, 4096)
        other = (0x32, 1, 2, 128)
        report = TOOL["compare"]([same, other], [other, same])
        self.assertEqual(report["conflicts"], [])
        self.assertEqual(report["eram"]["same_descriptor_different_base"], [0, 0x32])
        first, unknown = report["op19_selectors"]
        self.assertEqual(first["sg350h_eram"]["base_block"], 0x3000)
        self.assertEqual(first["sk_d840n_eram"]["base_block"], 0x3040)
        self.assertEqual(unknown, {"id": 0xc0, "sg350h": None, "sk_d840n": None,
                                   "sg350h_eram": None, "sk_d840n_eram": None})


if __name__ == "__main__":
    unittest.main()
