#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Controls for the offline ESP capability gate.

The gate must fail when it cannot classify the instruction set, and it must
stop reporting a blocker once the blocker is gone, so it cannot rot into a
pass by accident.
"""

import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import unittest


TOOL = runpy.run_path(str(Path(__file__).resolve().parents[1] /
                          "tools/check-sk-ppu-esp-capability.py"))


class CapabilityTest(unittest.TestCase):
    def test_no_bus_write_and_no_cipher_in_the_documented_isa(self):
        inventory = TOOL["isa_inventory"]()
        domains = inventory["write_domains"]
        self.assertEqual(domains["arbitrary_bus_address"], [])
        self.assertIsNone(inventory["bus_write_instruction"])
        self.assertIsNone(inventory["crypto_instruction"])
        self.assertEqual(sorted(domains["packet_buffer_window"]),
                         ["Cp", "St", "Sti"])
        self.assertEqual(sorted(domains["lookup_key_area"]),
                         ["Kld", "Kmov", "Kmovi"])
        self.assertEqual(sorted(domains["lookup_index_buffer"]),
                         ["Xld", "Xmov", "Xmovi"])

    def test_an_unclassified_decoder_format_fails_the_run(self):
        class Unknown:
            pass

        class Fake:
            FORMATS = (Unknown,)

        with self.assertRaises(ValueError) as caught:
            TOOL["isa_inventory"](Fake())
        self.assertIn("Unknown", str(caught.exception))

    def test_the_payload_does_not_fit_one_window(self):
        reach = TOOL["payload_reach"]()
        self.assertEqual(reach["packet_buffer_bytes"], 256)
        self.assertEqual(reach["esp_payload_bytes"], 1472)
        self.assertFalse(reach["esp_payload_fully_reachable"])
        self.assertLess(reach["payload_blocks_reachable_in_one_window"],
                        reach["esp_payload_blocks"])

    def test_the_ghash_budget_is_out_of_reach(self):
        report = TOOL["budget"]()
        self.assertFalse(report["fits"])
        self.assertGreater(report["demand_over_budget"], 10)
        self.assertGreater(report["modeled_instructions_per_esp_packet"],
                           report["free_words_for_custom_code"])

    def test_the_verdict_names_every_blocker(self):
        inventory = TOOL["isa_inventory"]()
        reach = TOOL["payload_reach"]()
        report = TOOL["budget"]()
        result = TOOL["verdict"](inventory, reach, report)
        self.assertFalse(result["np_can_carry_esp"])
        self.assertEqual(len(result["blockers"]), 3)

    def test_the_scheduler_channels_are_read_from_the_module(self):
        blob = (b"\x00 ppu2smct_dpi_rsp_rdy   : %x \n"
                b"\x00 smct2ppu_wb_rdy        : %x \n"
                b"\x00 smct2se_dpi_cmd_rdy    : %x \n"
                b"\x00 smct2spa_rdy           : %x \n")
        channels = TOOL["smct_channels"](blob)
        self.assertIn("smct2ppu_wb_rdy", channels)
        self.assertIn("smct2se_dpi_cmd_rdy", channels)
        self.assertEqual(TOOL["crypto_destinations"](channels), [])

    def test_a_crypto_channel_would_be_reported(self):
        blob = b"\x00 smct2sec_desc_rdy     : %x \n"
        channels = TOOL["smct_channels"](blob)
        self.assertEqual(TOOL["crypto_destinations"](channels),
                         ["smct2sec_desc_rdy"])

    def test_the_channel_evidence_adds_a_blocker(self):
        inventory = TOOL["isa_inventory"]()
        reach = TOOL["payload_reach"]()
        report = TOOL["budget"]()
        channels = TOOL["smct_channels"](
            b"\x00 smct2ppu_wb_rdy : %x \n\x00 smct2spa_rdy : %x \n")
        result = TOOL["verdict"](inventory, reach, report, channels)
        self.assertEqual(len(result["blockers"]), 4)
        self.assertIn("crypto destination", result["blockers"][0])

    def test_each_blocker_disappears_when_it_is_removed(self):
        reach = TOOL["payload_reach"]()
        report = TOOL["budget"]()
        inventory = TOOL["isa_inventory"]()

        wide = dict(reach, esp_payload_fully_reachable=True)
        self.assertEqual(len(TOOL["verdict"](inventory, wide, report)["blockers"]), 2)

        cheap = dict(report, fits=True)
        self.assertEqual(len(TOOL["verdict"](inventory, reach, cheap)["blockers"]), 2)

        with_bus = dict(inventory, bus_write_instruction="stabs")
        self.assertEqual(len(TOOL["verdict"](with_bus, reach, report)["blockers"]), 2)

        self.assertTrue(TOOL["verdict"](with_bus, wide, cheap)["np_can_carry_esp"])

    def test_the_stock_mix_has_no_submission_lookup(self):
        ops = TOOL["SUBMISSION_OPS"]
        self.assertIn("dpi", ops)
        self.assertIn("ptr", ops)

    def test_the_factory_ipsec_path_is_software(self):
        blob = (b"crypto_ft_tab\x00idm_net_cpu_raw_send\x00"
                b"driver_ipsec_up_send\x00idm_ipsec_dn_send\x00")
        factory = TOOL["factory_ipsec_path"](blob)
        self.assertTrue(factory["np_ipsec_encrypt_is_software"])
        self.assertTrue(factory["np_ipsec_submit_is_cpu_tx"])
        self.assertEqual(factory["np_ipsec_send_functions"],
                         ["driver_ipsec_up_send", "idm_ipsec_dn_send"])
        self.assertFalse(factory["engine_carries_sa_context"])
        inventory = TOOL["isa_inventory"]()
        reach = TOOL["payload_reach"]()
        report = TOOL["budget"]()
        result = TOOL["verdict"](inventory, reach, report, None, factory)
        self.assertEqual(len(result["blockers"]), 4)
        self.assertIn("table lookup AES", result["blockers"][-1])

    def test_the_engine_descriptor_carries_the_sa_context(self):
        blob = (b"qc_pd->spi0= 0x%x\x00qc_pd->spi1= 0x%x\x00"
                b"qc_pd->decrypt_sn= 0x%x\x00qc_pd->khb_addr= 0x%x\x00")
        factory = TOOL["factory_ipsec_path"](blob)
        self.assertTrue(factory["engine_carries_sa_context"])
        self.assertIn("spi0", factory["engine_packet_descriptor_fields"])
        self.assertIn("spi1", factory["engine_packet_descriptor_fields"])
        self.assertIn("decrypt_sn", factory["engine_packet_descriptor_fields"])
        # An engine that can hold a security association is not an NP
        # blocker, so the blocker count must not move.
        inventory = TOOL["isa_inventory"]()
        reach = TOOL["payload_reach"]()
        report = TOOL["budget"]()
        result = TOOL["verdict"](inventory, reach, report, None, factory)
        self.assertEqual(len(result["blockers"]), 3)

    def test_the_switch_port_id_lead_is_reported(self):
        blob = b"DN_PORTID_TABLE\x00PORT_ID_AES_EN\x00"
        factory = TOOL["factory_ipsec_path"](blob)
        self.assertTrue(factory["switch_port_id_table_named"])
        self.assertTrue(factory["switch_port_id_aes_field_named"])
        inventory = TOOL["isa_inventory"]()
        reach = TOOL["payload_reach"]()
        report = TOOL["budget"]()
        result = TOOL["verdict"](inventory, reach, report, None, factory)
        self.assertEqual(len(result["open_leads"]), 1)
        self.assertIn("AES", result["open_leads"][0])

    def test_the_after_decrypt_reason_is_separate_from_the_port_id_name(self):
        blob = b"USDF_ACTION_REASON_IPSEC_LOOKUP_MISS_AFTER_DECRYPT\x00"
        factory = TOOL["factory_ipsec_path"](blob)
        self.assertTrue(factory["switch_after_decrypt_reason_named"])
        self.assertFalse(factory["switch_port_id_aes_field_named"])

    def test_the_committed_digest_agrees_with_the_factory_module(self):
        digest = (Path(__file__).resolve().parents[1] / "pon" /
                  "np-133-ipsec-strings.txt")
        blob = digest.read_bytes()
        factory = TOOL["factory_ipsec_path"](blob)
        self.assertTrue(factory["engine_carries_sa_context"])
        self.assertTrue(factory["np_ipsec_encrypt_is_software"])
        self.assertTrue(factory["np_ipsec_submit_is_cpu_tx"])
        self.assertTrue(factory["switch_port_id_aes_field_named"])
        self.assertTrue(factory["switch_after_decrypt_reason_named"])
        channels = TOOL["smct_channels"](blob)
        self.assertEqual(len(channels), 29)
        self.assertEqual(TOOL["crypto_destinations"](channels), [])
        inventory = TOOL["isa_inventory"]()
        reach = TOOL["payload_reach"]()
        report = TOOL["budget"]()
        result = TOOL["verdict"](inventory, reach, report, channels, factory)
        self.assertEqual(len(result["blockers"]), 5)
        self.assertEqual(len(result["open_leads"]), 1)
        self.assertFalse(result["np_can_carry_esp"])

    def test_the_factory_module_agrees_when_the_checkout_has_it(self):
        module = (Path(__file__).resolve().parents[2] / "pon" /
                  "vendor-modules" / "np_133.ko")
        if not module.exists():
            self.skipTest("the factory module is not part of this checkout")
        blob = module.read_bytes()
        factory = TOOL["factory_ipsec_path"](blob)
        self.assertTrue(factory["engine_carries_sa_context"])
        self.assertTrue(factory["np_ipsec_encrypt_is_software"])
        self.assertTrue(factory["np_ipsec_submit_is_cpu_tx"])
        self.assertTrue(factory["switch_port_id_aes_field_named"])
        channels = TOOL["smct_channels"](blob)
        self.assertEqual(len(channels), 29)
        self.assertEqual(TOOL["crypto_destinations"](channels), [])


    def test_the_port_namespace_is_parsed_out_of_the_board_text(self):
        text = ("-----------MEMID------------------\n"
                "\n"
                "PON0_MEMID=0\n"
                "\n"
                "CPU_MEMID=15\n"
                "\n"
                "VIR_ERR_PORT=63\n"
                "\n"
                "PKT_TYPE_TABLE_MEMID=64\n"
                "\n"
                "------------port_attr_id------------------\n"
                "\n"
                "TLB_VLD=0PC=1OUTPUT_PORT=2=>\n")
        board = TOOL["board_port_namespace"](text)
        self.assertEqual(board["named_port_ids"], [0, 15, 63])
        self.assertEqual(board["port_id_domain"], 64)
        self.assertEqual(board["tables"], {"64": "PKT_TYPE_TABLE_MEMID"})
        self.assertEqual(board["attributes"]["0"], "TLB_VLD")
        self.assertEqual(board["attributes"]["2"], "OUTPUT_PORT")
        self.assertEqual(len(board["unnamed_port_ids"]), 61)

    def test_a_name_that_ends_in_a_digit_is_not_cut_short(self):
        # The board prints the attribute list without a separator, so a
        # name that ends in a digit and a name that starts with one run
        # together.  The id sequence is what tells them apart.
        attributes = TOOL["_parse_attribute_ids"]("A=0MAC_INFO=11_TPID=2")
        self.assertEqual(attributes[0], "A")
        self.assertEqual(attributes[1], "MAC_INFO")
        self.assertEqual(attributes[2], "1_TPID")

    def test_an_attribute_list_that_jumps_fails_the_parse(self):
        with self.assertRaises(ValueError):
            TOOL["_parse_attribute_ids"]("A=0B=2")

    def test_a_port_line_the_parser_does_not_understand_fails(self):
        text = ("-----------MEMID------------------\n"
                "\n"
                "PON0_MEMID=0\n"
                "\n"
                "this line is not a port\n"
                "\n"
                "------------port_attr_id------------------\n"
                "\n"
                "TLB_VLD=0=>\n")
        with self.assertRaises(ValueError):
            TOOL["board_port_namespace"](text)

    def test_a_crypto_port_in_the_board_text_would_be_reported(self):
        text = ("-----------MEMID------------------\n"
                "\n"
                "PON0_MEMID=0\n"
                "\n"
                "AES_EN_MEMID=17\n"
                "\n"
                "------------port_attr_id------------------\n"
                "\n"
                "TLB_VLD=0=>\n")
        board = TOOL["board_port_namespace"](text)
        self.assertEqual(board["crypto_ports"], ["AES_EN_MEMID"])
        inventory = TOOL["isa_inventory"]()
        reach = TOOL["payload_reach"]()
        report = TOOL["budget"]()
        result = TOOL["verdict"](inventory, reach, report, None, None, board)
        self.assertEqual(len(result["blockers"]), 3)

    def test_the_committed_board_evidence_has_no_crypto_port(self):
        path = (Path(__file__).resolve().parents[1] / "pon" /
                "uboot-port-namespace-20261129.txt")
        board = TOOL["board_port_namespace"](
            path.read_text(encoding="utf-8"))
        self.assertEqual(board["named_port_ids"],
                         [0, 1, 2, 3, 4, 5, 6, 7, 8, 10, 12, 14, 15, 16,
                          48, 49, 50, 51, 52, 53, 54, 63])
        self.assertEqual(board["port_id_domain"], 64)
        self.assertEqual(len(board["unnamed_port_ids"]), 42)
        self.assertEqual(board["attributes"]["47"], "MAC_INFO")
        self.assertEqual(board["attributes"]["48"], "1_TPID_SEL0")
        self.assertEqual(len(board["attribute_names"]), 74)
        self.assertEqual(board["crypto_ports"], [])
        self.assertEqual(board["crypto_attributes"], [])
        self.assertIn("CPU_MEMID", board["port_names"])
        inventory = TOOL["isa_inventory"]()
        reach = TOOL["payload_reach"]()
        report = TOOL["budget"]()
        result = TOOL["verdict"](inventory, reach, report, None, None, board)
        self.assertEqual(len(result["blockers"]), 4)
        self.assertIn("crypto engine", result["blockers"][-1])
        self.assertEqual(len(result["open_leads"]), 1)
        self.assertIn("unnamed", result["open_leads"][0])

    def test_the_register_description_locates_the_aes_field(self):
        path = (Path(__file__).resolve().parents[1] / "pon" /
                "np-133-register-description.txt")
        description = TOOL["register_description"](
            path.read_text(encoding="utf-8"))
        self.assertEqual(description["table_records"], 2)
        self.assertEqual(description["field_records"], 2)
        self.assertEqual(description["field_width_bits"], 1)
        # The description says where the field is, never which value
        # means the AES engine.
        self.assertFalse(description["carries_a_value"])
        bases = [place["base"]
                 for place in description["aes_field_placements"]]
        self.assertEqual(bases, [0x1000, 0x08000000])
        offsets = [place["offset"]
                   for place in description["aes_field_placements"]]
        self.assertEqual(offsets, [0x1000, 0x10000])

    def test_the_nppt_reads_are_parsed_out_of_the_loader_dump(self):
        path = (Path(__file__).resolve().parents[1] / "pon" /
                "uboot-nppt-window-20261129.txt")
        reads = TOOL["nppt_window_reads"](
            path.read_text(encoding="utf-8"))
        self.assertIn(0x19001000, reads)
        self.assertIn(0x19002000, reads)
        self.assertIn(0x19008000, reads)
        # The candidate the description points at reads as a pointer
        # table at reset, and the next one reads as zeros.
        self.assertTrue(any(reads[0x19001000]))
        self.assertFalse(any(reads[0x19002000]))
        self.assertFalse(any(reads[0x19001100]))
        self.assertEqual(reads[0x19008000][0], 0x68000000)

    def test_the_console_session_is_parsed_out_of_the_board_reading(self):
        path = (Path(__file__).resolve().parents[1] / "pon" /
                "sk-d840n-9132-console-20261129.txt")
        session = TOOL["console_session"](path.read_text(encoding="utf-8"))
        # The table list the console prints when the file is read.
        self.assertEqual(len(session["eram_tables"]), 41)
        self.assertEqual(session["eram_tables"][0x00],
                         {"base": 25089, "bits": 128})
        self.assertEqual(session["eram_tables"][0x1f],
                         {"base": 19975, "bits": 32})
        # The AES port id field's one reachable placement reads zero in a
        # live system, and the reset state said nothing about it.
        self.assertEqual(session["nppt_reads"][0x2000], 0)
        self.assertNotEqual(session["nppt_reads"][0x1000], 0)
        # The port attribute words, read back from the switch.
        attributes = {(read["mem"], read["addr"]): read["value"]
                      for read in session["spa_reads"]}
        self.assertEqual(attributes[(1, 19)], 0x96040001)
        self.assertEqual(attributes[(15, 19)], 0)
        # The ERAM read side works on the board: the flood group table is
        # allocated and empty, and the two-bit table carries entries.
        entries = {(entry["table"], entry["index"]): entry["value"]
                   for entry in session["eram_entries"]}
        self.assertEqual(entries[(0x1f, 0)], 0)
        self.assertEqual(entries[(0x18, 0)], 2)

    def test_the_whole_evidence_set_reports_seven_blockers(self):
        root = Path(__file__).resolve().parents[1] / "pon"
        blob = (root / "np-133-ipsec-strings.txt").read_bytes()
        factory = TOOL["factory_ipsec_path"](blob)
        channels = TOOL["smct_channels"](blob)
        board = TOOL["board_port_namespace"](
            (root / "uboot-port-namespace-20261129.txt").read_text(
                encoding="utf-8"))
        description = TOOL["register_description"](
            (root / "np-133-register-description.txt").read_text(
                encoding="utf-8"))
        nppt = TOOL["nppt_window_reads"](
            (root / "uboot-nppt-window-20261129.txt").read_text(
                encoding="utf-8"))
        console = TOOL["console_session"](
            (root / "sk-d840n-9132-console-20261129.txt").read_text(
                encoding="utf-8"))
        inventory = TOOL["isa_inventory"]()
        reach = TOOL["payload_reach"]()
        report = TOOL["budget"]()
        result = TOOL["verdict"](inventory, reach, report, channels, factory,
                                board, description, nppt, console)
        self.assertEqual(len(result["blockers"]), 7)
        self.assertEqual(len(result["open_leads"]), 3)
        self.assertFalse(result["np_can_carry_esp"])

    def test_the_gate_runs_without_the_pinned_decoder(self):
        # The decoder lives outside this repository, so a checkout that
        # does not carry it must still get a verdict instead of a crash.
        root = Path(__file__).resolve().parents[1]
        env = {key: value for key, value in os.environ.items()
               if key != "PYTHONPATH"}
        result = subprocess.run(
            [sys.executable,
             str(root / "tools/check-sk-ppu-esp-capability.py"),
             str(root / "overlays-73/target/linux/zte/zx279133/firmware/"
                      "zte/zx279133/mcode_intel.bin"),
             "--factory-strings",
             str(root / "pon/np-133-ipsec-strings.txt"),
             "--board-ports",
             str(root / "pon/uboot-port-namespace-20261129.txt")],
            capture_output=True, text=True, env=env, cwd=str(root))
        self.assertEqual(result.returncode, 0, result.stderr)
        report = json.loads(result.stdout)
        self.assertIn("skipped", report["isa"]["decoder_cross_check"])
        self.assertEqual(len(report["verdict"]["blockers"]), 6)
        self.assertEqual(len(report["verdict"]["open_leads"]), 2)
        self.assertFalse(report["verdict"]["np_can_carry_esp"])


if __name__ == "__main__":
    unittest.main()
