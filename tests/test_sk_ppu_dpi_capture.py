#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Controls for the host-only DPI byte-matching check."""

from pathlib import Path
import runpy
import struct
import tempfile
import unittest


TOOL = runpy.run_path(str(Path(__file__).resolve().parents[1] /
                          "tools/check-sk-ppu-dpi-capture.py"))


def sample(response):
    return [[0, 0, 0, 0], list(struct.unpack(">4I", response))]


def descriptor_sample(frame, index, offset):
    return {"frame_hex": frame.hex(), "h3_word_28": (index << 18) | 0x3ffff,
            "r4_before": 0x8000abff, "key": [0x8000aa00 | index << 16, 0, 0, 0],
            "result": sample(frame[offset:offset+16])[1]}


class DpiCaptureTest(unittest.TestCase):
    def test_in_window_and_beyond_window_even_and_odd_offsets(self):
        frame = TOOL["exp97_pattern"](1400)
        offsets = (64, 128, 129, 1384)
        report = TOOL["score"]([sample(frame[i:i+16]) for i in offsets], frame, 48)
        self.assertEqual([row["exact_frame_offsets"] for row in report["samples"]],
                         [[i] for i in offsets])
        self.assertEqual(report["unique_reads_beyond_window"], 3)

    def test_partial_match_timeout_and_ambiguous_match_do_not_count(self):
        frame = TOOL["exp97_pattern"](1400)
        original = frame[200:216]
        corrupt = bytes([original[0] ^ 0x80]) + original[1:]
        report = TOOL["score"]([sample(corrupt), [[0, 0, 0, 0], None], sample(original)],
                               frame + original, 48)
        self.assertEqual([row["exact_frame_offsets"] for row in report["samples"]],
                         [[], [], [200, 1400]])
        self.assertEqual(report["unique_reads_beyond_window"], 0)

    def test_corroborated_descriptor_reads_need_two_independent_frames(self):
        a = TOOL["exp97_pattern"](1400)
        b = bytes(value ^ 0xff for value in a)
        first, second = descriptor_sample(a, 8, 257), descriptor_sample(b, 9, 257)
        score = TOOL["score_descriptor_captures"]
        self.assertEqual(score([first], 48)["corroborated_offsets"], [])
        self.assertEqual(score([first, second], 48)["corroborated_offsets"], [257])
        self.assertEqual(score([first, descriptor_sample(b, 9, 258)], 48)["corroborated_offsets"], [])
        self.assertEqual(score([first, first], 48)["samples"][0]["status"], "reply_matches_another_frame")

    def test_descriptor_check_rejects_wrong_key_and_skip_branch(self):
        frame = TOOL["exp97_pattern"](1400)
        wrong = descriptor_sample(frame, 9, 257)
        wrong["key"][0] ^= 0x200
        skip = {**descriptor_sample(frame, 0x3fff, 258), "r4_before": 0,
                "key": [0x3fff0000, 0, 0, 0]}
        report = TOOL["score_descriptor_captures"]([wrong, skip], 48)
        self.assertEqual([r["status"] for r in report["samples"]],
                         ["descriptor_key_mismatch", "branch_skips_lookup"])
        self.assertEqual(report["corroborated_offsets"], [])

    def test_reconstruct_key_from_the_two_stock_load_sources(self):
        frame = TOOL["exp97_pattern"](1400)
        row = descriptor_sample(frame, 0x1234, 257)
        row.update(h3_word_64=0x9abcdeff, h1_word_16=0xab12)
        self.assertEqual(TOOL["capture_key"](row), (0x9234aa00, True))
        del row["r4_before"]
        self.assertEqual(TOOL["capture_key"](row), (0x9234aa00, True))
        row["r4_before"] = 0xc000aa00
        report = TOOL["score_descriptor_captures"]([row], 48)
        self.assertEqual(report["samples"][0]["status"], "descriptor_sources_disagree")

    def test_bmu_requires_fresh_unique_whole_frame_in_expected_slot(self):
        frame = TOOL["exp97_pattern"](1400)
        stride, start, count = 0x840, 128, 4
        empty = bytes(stride * count)
        one = bytearray(empty)
        one[stride + start:stride + start + len(frame)] = frame
        duplicate = bytearray(one)
        duplicate[start:start + len(frame)] = frame
        score = TOOL["compare_bmu_pool"]
        for before, after, selector, expected in (
            (empty, one, 1, "selector_matches_slot"),
            (empty, one, 2, "selector_differs_from_slot"),
            (one, one, 1, "frame_already_in_pool"),
            (empty, duplicate, 1, "no_unique_pool_slot"),
            (empty, empty, 1, "no_unique_pool_slot"),
        ):
            self.assertEqual(score(frame, before, after, stride, start, count, selector)["status"], expected)
        with self.assertRaises(ValueError):
            score(frame, empty, one[:-1], stride, start, count, 1)

    def test_bmu_corroboration_rejects_dpi_only_and_one_slot_evidence(self):
        stride, start, count = 0x840, 128, 4
        frames = [TOOL["exp97_pattern"](1400)]
        frames.append(bytes(value ^ 0xff for value in frames[0]))
        with tempfile.TemporaryDirectory() as directory:
            base = Path(directory)
            empty = bytes(stride * count)
            (base / "before.bin").write_bytes(empty)
            observations = []
            for slot, frame in enumerate(frames):
                item = descriptor_sample(frame, slot, 257)
                item["bmu_normal_pool"] = {"before": "before.bin", "after": f"after-{slot}.bin",
                                           "stride": stride, "frame_offset": start, "count": count}
                pool = bytearray(empty)
                offset = slot * stride + start
                pool[offset:offset + len(frame)] = frame
                (base / f"after-{slot}.bin").write_bytes(pool)
                observations.append(item)
            score = TOOL["score_descriptor_captures"]
            self.assertEqual(score(observations, 48, base)["corroborated_bmu_offsets"], [257])
            (base / "smaller-before.bin").write_bytes(empty[:-stride])
            (base / "smaller-after.bin").write_bytes((base / "after-1.bin").read_bytes()[:-stride])
            observations[1]["bmu_normal_pool"].update(before="smaller-before.bin",
                                                      after="smaller-after.bin", count=count - 1)
            self.assertEqual(score(observations, 48, base)["corroborated_bmu_offsets"], [])
            del observations[1]["bmu_normal_pool"]
            report = score(observations, 48, base)
            self.assertEqual(report["corroborated_offsets"], [257])
            self.assertEqual(report["corroborated_bmu_offsets"], [])


if __name__ == "__main__":
    unittest.main()
