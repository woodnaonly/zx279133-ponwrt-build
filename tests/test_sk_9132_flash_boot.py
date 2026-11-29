#!/usr/bin/env python3
# SPDX-2.0-only
"""Controls for the flash-and-boot record of the 9132 console.

The console at /sys/kernel/debug/zx279133-9132 is only useful if the
board carries it.  The record this file reads is the one of the write of
the kernel partition, of the cold boot out of that flash, and of the
console the booted image puts on the filesystem.

The checker that the log went through has to accept the committed
record, and it has to refuse a record that does not hold up: the
assertions here are weaker than the checker on purpose.
"""

import runpy
import unittest
import zlib
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
TOOL = runpy.run_path(str(ROOT / "tools/extract-sk-9132-flash-boot.py"))
CAPABILITY = runpy.run_path(str(ROOT /
                                "tools/check-sk-ppu-esp-capability.py"))

RECORD = ROOT / "pon/sk-d840n-flash-9132-console-r3-20261129.txt"
KIT = ROOT / "pon/sk-d840n-flash-kit-run108.txt"
RAM_SESSION = ROOT / "pon/sk-d840n-9132-console-20261129.txt"


class FlashBootTest(unittest.TestCase):
    def setUp(self):
        self.record = TOOL["parse_evidence"](
            RECORD.read_text(encoding="utf-8"))
        self.facts = self.record["facts"]
        self.expect = TOOL["kit_expectation"](
            KIT.read_text(encoding="utf-8"))

    def test_the_committed_record_passes_the_checker(self):
        # The checker that the serial log went through has to accept the
        # record that was cut out of it.
        TOOL["check"](self.facts, self.expect)
        # A record without a source is not a record.
        self.assertEqual(len(self.record["source_sha256"]), 64)
        self.assertGreater(self.record["source_bytes"], 0)

    def test_the_flash_in_the_board_is_the_one_that_was_expected(self):
        # The board's own read-back and the flash script's expectation
        # are two different sources, and they have to agree.
        image = self.expect["images"]["flash-uImage"]
        self.assertEqual(self.facts["read_back_crc32"], image["padcrc"])
        self.assertEqual(self.facts["written_bytes"], image["padded"])
        self.assertEqual(self.facts["erase_check_crc32"],
                         self.expect["erase_crc32"])
        self.assertEqual(self.record["kit"]["matches_the_board"], "True")

    def test_the_partition_was_erased_before_it_was_written(self):
        facts = self.facts
        # The check on the erased partition is the checksum of 4096
        # bytes of 0xff, and it is recomputed here, not taken on trust.
        self.assertEqual(facts["erase_check_crc32"],
                         "%08x" % (zlib.crc32(b"\xff" * 4096) & 0xFFFFFFFF))
        self.assertTrue(facts["erase_check_is_erased_flash"])
        # What was written is what was read back.
        self.assertEqual(facts["written_bytes"], facts["read_back_length"])
        self.assertEqual(facts["written_bytes"] % 2048, 0)
        self.assertEqual(facts["read_back_crc32"], "8123c714")
        self.assertEqual(facts["partition_marker"], "DONE-kernel")

    def test_the_image_that_booted_is_the_patched_one(self):
        facts = self.facts
        # The name of the image carries the console, and the loader
        # accepted its checksum.
        self.assertIn("9132 consol", facts["image_name"])
        self.assertEqual(facts["image_checksum"], "OK")
        self.assertTrue(facts["kernel_version"].startswith(
            "Linux version 7.3.4"))
        self.assertIn("#13 SMP PREEMPT", facts["kernel_version"])
        # The payload fits in what was written, with the header and the
        # page padding around it.
        self.assertLessEqual(facts["image_data_size"] + 64,
                             facts["written_bytes"])

    def test_the_booted_image_has_the_provider_and_the_rootfs(self):
        facts = self.facts
        self.assertIn("IRQ KAT passed", facts["kat"])
        self.assertIn("registered ecb-aes-zx279133", facts["kat"])
        self.assertEqual(facts["crypto_provider_hits"], 1)
        self.assertIn("root=/dev/mtdblock5", facts["cmdline"])
        self.assertIn("zx279133_ipsec_kat.provider=1", facts["cmdline"])
        self.assertIn("Mounted root (jffs2 filesystem)", facts["rootfs"])
        self.assertEqual(facts["init"], "Run /sbin/init as init process")

    def test_the_console_is_on_the_filesystem_of_the_flashed_image(self):
        facts = self.facts
        self.assertTrue(facts["console_file_listed"])
        self.assertIn("zx279133-9132", facts["console_read_command"])
        self.assertEqual(len(self.record["tables"]), 41)

    def test_the_flashed_image_sees_the_tables_the_diagnostic_image_saw(self):
        # The RAM-only diagnostic image and the flashed image are two
        # different kernels: the switch's own tables have to be the same
        # in both, or the console is reading something else.
        session = CAPABILITY["console_session"](
            RAM_SESSION.read_text(encoding="utf-8"))
        tables = {table_id: (place["base"], place["bits"])
                  for table_id, place in session["eram_tables"].items()}
        flashed = {table_id: (base, bits)
                   for table_id, base, bits in self.record["tables"]}
        self.assertEqual(flashed, tables)
        self.assertEqual(len(flashed), 41)

    def test_the_checker_refuses_a_record_that_does_not_hold(self):
        broken = dict(self.facts)
        broken["read_back_crc32"] = "00000000"
        with self.assertRaises(ValueError):
            TOOL["check"](broken, self.expect)

        broken = dict(self.facts)
        broken["written_bytes"] = 1234
        with self.assertRaises(ValueError):
            TOOL["check"](broken, self.expect)

        broken = dict(self.facts)
        broken["erase_check_is_erased_flash"] = False
        with self.assertRaises(ValueError):
            TOOL["check"](broken)

        broken = dict(self.facts)
        broken["partition_marker"] = "WROTE-kernel"
        with self.assertRaises(ValueError):
            TOOL["check"](broken)

        broken = dict(self.facts)
        broken["kat"] = "nothing to see here"
        with self.assertRaises(ValueError):
            TOOL["check"](broken)

        broken = dict(self.facts)
        broken["crypto_provider_hits"] = 0
        with self.assertRaises(ValueError):
            TOOL["check"](broken)

        broken = dict(self.facts)
        broken["console_file_listed"] = False
        with self.assertRaises(ValueError):
            TOOL["check"](broken)

        broken = dict(self.facts)
        broken["eram_tables"] = broken["eram_tables"][:10]
        with self.assertRaises(ValueError):
            TOOL["check"](broken)


if __name__ == "__main__":
    unittest.main()
