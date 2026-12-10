#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Unit tests for the npu-mcode symbolic IR, relocator, verifier, and pass pipeline."""

from __future__ import annotations

import hashlib
import importlib.util
import json
from pathlib import Path
import struct
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parent.parent


def _load_build_mcode():
    spec = importlib.util.spec_from_file_location(
        "build_mcode_mod", REPO / "npu-mcode" / "build_mcode.py"
    )
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


BM = _load_build_mcode()
IR = BM.mcode_ir
VER = BM.mcode_verify
PASSES = BM.mcode_passes
NPISA = IR.npisa


class NpuMcodeToolchainTest(unittest.TestCase):
    def test_baseline_exact_byte_roundtrip(self):
        baseline_bytes = BM.DEFAULT_BASELINE.read_bytes()
        prog, out_blob, result = BM.build_microcode(no_passes=True)
        self.assertTrue(result.ok)
        self.assertEqual(len(out_blob), IR.EXPECTED_SIZE)
        self.assertEqual(out_blob, baseline_bytes)
        self.assertEqual(IR.crc32_mcode(out_blob), IR.BASELINE_CRC32)
        self.assertEqual(
            hashlib.sha256(out_blob).hexdigest(), IR.BASELINE_SHA256
        )
        self.assertEqual(len(prog.insns), IR.BASELINE_FIRST)
        self.assertEqual(result.stats["implicit_hazards"], [])
        self.assertEqual(result.stats["disallowed_hazards"], [])

    def test_phase2_default_build_and_determinism(self):
        prog1, blob1, res1 = BM.build_microcode(strict_zero_hazards=True)
        prog2, blob2, res2 = BM.build_microcode(strict_zero_hazards=True)
        self.assertTrue(res1.ok and res2.ok)
        self.assertEqual(blob1, blob2)
        self.assertNotEqual(IR.crc32_mcode(blob1), IR.BASELINE_CRC32)
        self.assertEqual(
            prog1.applied_passes,
            [
                "acl164_l2_isolate_bypass",
                "fix_sfu_hazard",
                "fix_qinq_pppoe_offsets",
                "fix_ipv6_dmac_eram114",
                "acl164_tcp_ctrl_and_inline",
                "rx_hash_v2",
                "trim_woe_fttr_dead",
                "schedule_hot_paths",
                "l2_uni_bridge",
                "acl164_dscp_ecn",
                "dup_mirror_safe",
                "fix_6rd_decap_l4_off",
                "mcast_dup2_snooping",
                "version_tag",
            ],
        )
        self.assertEqual(prog1.version_major, 0x20408)
        self.assertEqual(res1.stats["explicit_hazards"], [])
        self.assertEqual(res1.stats["disallowed_hazards"], [])
        self.assertEqual(res1.stats["implicit_hazards"], [])
        self.assertEqual(len(res1.stats["dispatcher_bases"]), 2)
        self.assertLess(len(prog1.insns), IR.BASELINE_FIRST)
        self.assertGreater(prog1.features["dead_words_removed"], 800)
        self.assertEqual(prog1.features["nops_scheduled"], 11)
        self.assertTrue(prog1.features["l2_uni_bridge"])
        self.assertTrue(prog1.features["acl164_dscp_ecn"])
        self.assertTrue(prog1.features["dup_mirror_safe"])
        self.assertTrue(prog1.features["fix_6rd_decap_l4_off"])
        self.assertTrue(prog1.features["mcast_dup2_snooping"])

        # Verify key Phase 1 + Phase 2 + Phase 3 transformations in the IR.
        idx857 = prog1.find_orig_pc(857)
        self.assertEqual(prog1.insns[idx857].text, "br L2547")
        idx4196 = prog1.find_orig_pc(4196)
        self.assertEqual(prog1.insns[idx4196].text, "br L_rx_hash_v2")
        idx2440 = prog1.find_orig_pc(2440)
        self.assertEqual(prog1.insns[idx2440].text, "addi r14[23:16], r14[23:16], 0x8")
        idx909 = prog1.find_label("L909")
        self.assertEqual(prog1.insns[idx909].text, "b.ntst r32[15:12], 0x5, L915")
        idx5144 = prog1.find_label("L5144")
        # Unconditional ERAM #27 isolation + diagonal check (no [!r10.27] bypass)
        l5144_slice = [prog1.insns[idx5144 + k].text for k in range(9)]
        self.assertNotIn("[!r10.27] br L2547", l5144_slice)
        self.assertIn("lkup.idx s1, #27", l5144_slice)
        self.assertIn("[r36.31] br L5157", l5144_slice)
        # Phase 4A: DSCP/ECN branch on r32.8, DUP 1 CPU queue init, and loopback PC relocation
        idx2318 = prog1.find_label("L2318")
        self.assertIn("[r32.8] br L_acl164_dscp_v4_full", [prog1.insns[idx2318 + k].text for k in range(5)])
        idx2341 = prog1.find_label("L2341")
        self.assertIn("[r32.8] br L_acl164_dscp_v6_full", [prog1.insns[idx2341 + k].text for k in range(4)])
        idx3166 = prog1.find_label("L3166")
        self.assertIn("b.eq r5[31:24], 0xf, L_dup1_cpu", [prog1.insns[idx3166 + k].text for k in range(16)])
        # Phase 4B: 6rd decap L4 offset fix (orig PC 1099) and L2 multicast DUP 2 snooping
        idx1099 = prog1.find_orig_pc(1099)
        self.assertEqual(prog1.insns[idx1099].text, "add r6[23:16], r15[23:16], r14[7:0]")
        idx_mcast = prog1.find_label("L0")
        mcast_slice = [prog1.insns[idx_mcast + k].text for k in range(17)]
        self.assertIn("kld key[0..5], h1+0", mcast_slice)
        self.assertIn("[r32.31] br L129", mcast_slice)
        self.assertNotIn("[r32.31] br L59", mcast_slice)
        self.assertIn("b.eq r4[7:0], r5[31:24], L5157", mcast_slice)
        self.assertIn("b.eq r5[31:24], 0xf, L_mcast_cpu", mcast_slice)
        idx_l139 = prog1.find_label("L139")
        self.assertEqual(prog1.insns[idx_l139].text, "b.eq r5[31:24], 0xf, L_mcast_cpu")
        idx_mcpu = prog1.find_label("L_mcast_cpu")
        self.assertEqual(prog1.insns[idx_mcpu].text, "movi r16[15:0], 0x1")
        self.assertEqual(prog1.insns[idx_mcpu + 1].text, "br L4170")
        labels_p4 = prog1.label_map()
        words_p4 = struct.unpack_from(f">{len(prog1.insns)}Q", blob1, 16)
        for orig_pc, lbl in ((3184, "L3439"), (3241, "L3464")):
            rel_idx = prog1.find_orig_pc(orig_pc)
            fmt, fields = NPISA.decode(words_p4[rel_idx], rel_idx)
            self.assertIs(fmt, NPISA.Movi)
            self.assertEqual(fields["imm"], labels_p4[lbl])

        # Verify generated C header matches blob CRC32, version, and all Phase 2/3 feature macros.
        hdr = BM.render_c_header(prog1, blob1, res1)
        self.assertIn(f"0x{IR.crc32_mcode(blob1):08x}U", hdr)
        labels = prog1.label_map()
        want_port_word = 0x8000 | (labels["L4946"] << 1) | 1
        want_cpu_word = 0x8000 | (labels["L5043"] << 1) | 1
        self.assertIn(f"ZX279133_MCODE_PORT_ENTRY_WORD\t\t0x{want_port_word:08x}U", hdr)
        self.assertIn(f"ZX279133_MCODE_CPU_ENTRY_WORD\t\t0x{want_cpu_word:08x}U", hdr)
        for macro in (
            "ZX279133_MCODE_FEAT_RX_HASH\t\t1U",
            "ZX279133_MCODE_FEAT_RX_HASH_IPV6\t1U",
            "ZX279133_MCODE_FEAT_RX_HASH_META\t1U",
            "ZX279133_MCODE_FEAT_RX_HASH_INDIR\t1U",
            "ZX279133_MCODE_FEAT_ACL164_ISO_BYPASS\t1U",
            "ZX279133_MCODE_FEAT_QINQ_PPPOE_FIX\t1U",
            "ZX279133_MCODE_FEAT_IPV6_DMAC_FIX\t1U",
            "ZX279133_MCODE_FEAT_TCP_CTRL_GUARD\t1U",
            "ZX279133_MCODE_FEAT_ZERO_HAZARDS\t1U",
            "ZX279133_MCODE_FEAT_STRIP_DEBUG_STATS\t0U",
            "ZX279133_MCODE_FEAT_L2_UNI_BRIDGE\t1U",
            "ZX279133_MCODE_FEAT_ACL164_DSCP_ECN\t1U",
            "ZX279133_MCODE_FEAT_DUP_MIRROR_SAFE\t1U",
            "ZX279133_MCODE_FEAT_6RD_DECAP_FIX\t1U",
            "ZX279133_MCODE_FEAT_MCAST_DUP2_SNOOPING\t1U",
        ):
            self.assertIn(macro, hdr)

    def test_opt_in_strip_debug_stats_and_phase1_fallback(self):
        prog_def, _, _ = BM.build_microcode(strict_zero_hazards=True)
        prog_strip, blob_strip, res_strip = BM.build_microcode(
            enable={"strip_debug_stats"}, strict_zero_hazards=True
        )
        self.assertTrue(res_strip.ok)
        self.assertTrue(prog_strip.features["strip_debug_stats"])
        self.assertLess(len(prog_strip.insns), len(prog_def.insns))
        # L3379 (`cp h3+48, h3+108, 4`) must stay intact for RX-Hash metadata[3].
        self.assertEqual(
            prog_strip.insns[prog_strip.find_label("L3379")].text,
            "cp h3+48, h3+108, 4",
        )
        hdr_strip = BM.render_c_header(prog_strip, blob_strip, res_strip)
        self.assertIn("ZX279133_MCODE_FEAT_STRIP_DEBUG_STATS\t1U", hdr_strip)

        # Phase 1 A/B parity fallback via --without rx_hash_v2 --enable-pass rx_hash_onu_baseline
        prog_p1, _, res_p1 = BM.build_microcode(
            without={"rx_hash_v2"}, enable={"rx_hash_onu_baseline"}
        )
        self.assertTrue(res_p1.ok)
        self.assertTrue(prog_p1.features["rx_hash_baked"])
        self.assertFalse(prog_p1.features["rx_hash_metadata"])
        self.assertFalse(prog_p1.features["rx_hash_rxfh_indir"])

    def test_symbolic_relocation_shifts_branches_dispatchers_and_trailer(self):
        prog = IR.Program.from_file(BM.DEFAULT_BASELINE)
        baseline_high = list(prog.high_words)
        orig_map = prog.label_map()
        orig_p4946 = orig_map["L4946"]
        orig_p5043 = orig_map["L5043"]

        # Insert 3 NOPs right at PC 0 (shifting every single instruction,
        # dispatcher jump table, call, loop, and trailer entry PC by +3).
        prog.insert_before(
            0,
            [
                IR.Insn(text="nop", origin_pass="test_shift"),
                IR.Insn(text="nop", origin_pass="test_shift"),
                IR.Insn(text="nop", origin_pass="test_shift"),
            ],
            move_labels=False,
        )
        blob = prog.to_blob()
        res = VER.verify_program(prog, blob, baseline_high_words=baseline_high)
        self.assertTrue(res.ok, f"relocation verification failed: {res.errors}")
        self.assertEqual(res.stats["dispatcher_bases"], [819 + 3, 2698 + 3])

        smap = prog.render_map(blob)
        self.assertEqual(smap["trailer_entries"]["port_flow"]["0"]["pc"], orig_p4946 + 3)
        self.assertEqual(smap["trailer_entries"]["port_flow"]["15"]["pc"], orig_p5043 + 3)
        self.assertEqual(smap["trailer_entries"]["pkt_type"]["0"]["pc"], 3964 + 3)
        self.assertEqual(smap["trailer_entries"]["dup"]["1"]["pc"], 3166 + 3)

        # Verify Br encodes shifted (pc+1) and shifted target cleanly.
        words = struct.unpack_from(f">{len(prog.insns)}Q", blob, 16)
        pc_857_new = prog.find_orig_pc(857)
        self.assertEqual(pc_857_new, 860)
        fmt, fields = NPISA.decode(words[pc_857_new], pc_857_new)
        self.assertIs(fmt, NPISA.Br)
        self.assertEqual(fields["target"], 5144 + 3)

    def test_verifier_rejects_explicit_raw_hazard(self):
        prog = IR.Program.from_file(BM.DEFAULT_BASELINE)
        prog.append_insns(
            [
                IR.Insn(
                    text="movi r25[7:0], 0x1",
                    labels=["L_bad_raw"],
                    origin_pass="test_bad",
                ),
                IR.Insn(
                    text="addi r25[7:0], r25[7:0], 0x1",
                    origin_pass="test_bad",
                ),
            ]
        )
        blob = prog.to_blob()
        res = VER.verify_program(prog, blob)
        self.assertFalse(res.ok)
        self.assertTrue(any("RAW explicit hazard" in e for e in res.errors))

    def test_verifier_rejects_implicit_r6_h5_hazard(self):
        prog = IR.Program.from_file(BM.DEFAULT_BASELINE)
        prog.append_insns(
            [
                IR.Insn(
                    text="add r6[23:16], r15[23:16], r14[7:0]",
                    labels=["L_bad_r6"],
                    origin_pass="test_bad",
                ),
                IR.Insn(
                    text="ld r26, h5+0",
                    origin_pass="test_bad",
                ),
            ]
        )
        blob = prog.to_blob()
        res = VER.verify_program(prog, blob)
        self.assertFalse(res.ok)
        self.assertTrue(any("RAW implicit(r6/r7/r1) hazard" in e for e in res.errors))

    def test_verifier_rejects_broken_dispatcher_jump_table(self):
        prog = IR.Program.from_file(BM.DEFAULT_BASELINE)
        # Inserting a NOP inside dispatcher 818..840 breaks the +6 delta!
        idx = prog.find_orig_pc(822)
        prog.insert_before(
            idx,
            [IR.Insn(text="nop", origin_pass="test_break_jt")],
            move_labels=False,
        )
        blob = prog.to_blob()
        res = VER.verify_program(prog, blob)
        self.assertFalse(res.ok)
        self.assertTrue(any("dispatcher count shrank" in e for e in res.errors))

    def test_verifier_rejects_illegal_r32_write(self):
        prog = IR.Program.from_file(BM.DEFAULT_BASELINE)
        # Synthesize a raw Mov targeting r33 (dst=33*32=1056, illegal write to r32+)
        bad_word = NPISA.Mov.encode(
            {"cond": NPISA.ALWAYS, "rest": 0, "x": 0, "dst": 33 * 32, "src": 0, "width": 8}
        )
        prog.append_insns(
            [IR.Insn(text=f".word {bad_word:#018x}", origin_pass="test_r32")]
        )
        blob = prog.to_blob()
        res = VER.verify_program(prog, blob)
        self.assertFalse(res.ok)

    def test_without_bisection_and_cli_outputs(self):
        # Every single default pass must be independently removable via --without.
        for spec in PASSES.list_passes():
            if not spec.default_enabled:
                continue
            prog_sub, blob_sub, res_sub = BM.build_microcode(without={spec.name})
            self.assertTrue(res_sub.ok, f"--without {spec.name} failed")
            self.assertNotIn(spec.name, prog_sub.applied_passes)
            self.assertEqual(len(blob_sub), IR.EXPECTED_SIZE)

        prog_no_rx, _, res_no_rx = BM.build_microcode(without={"rx_hash_v2"})
        self.assertTrue(res_no_rx.ok)
        self.assertFalse(prog_no_rx.features.get("rx_hash_baked", False))

        with tempfile.TemporaryDirectory() as tmp:
            td = Path(tmp)
            rc = BM.main(
                [
                    "--strict-zero-hazards",
                    "--out-bin",
                    str(td / "mcode_intel.bin"),
                    "--out-header",
                    str(td / "zx279133-mcode-gen.h"),
                    "--out-asm",
                    str(td / "mcode.s"),
                    "--out-map",
                    str(td / "mcode.map.json"),
                    "--out-report",
                    str(td / "mcode.report.json"),
                ]
            )
            self.assertEqual(rc, 0)
            self.assertEqual((td / "mcode_intel.bin").stat().st_size, IR.EXPECTED_SIZE)
            report = json.loads((td / "mcode.report.json").read_text(encoding="utf-8"))
            self.assertEqual(report["stats"]["explicit_hazards"], [])
            self.assertEqual(report["stats"]["disallowed_hazards"], [])
            asm_text = (td / "mcode.s").read_text(encoding="utf-8")
            self.assertIn("L_rx_hash_v2:", asm_text)


if __name__ == "__main__":
    unittest.main()
