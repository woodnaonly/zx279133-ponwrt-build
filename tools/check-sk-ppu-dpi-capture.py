#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Score exact 16-byte DPI reads against a patterned test frame. No board I/O."""

import argparse
import json
from pathlib import Path
import struct


def exp97_pattern(length):
    return b"".join(struct.pack(">H", i) for i in range((length + 1) // 2))[:length]


def exact_offsets(response, frame, pattern_start):
    if len(response) != 16 or not 0 <= pattern_start <= len(frame):
        raise ValueError("need 16 response bytes and a valid pattern start")
    return [i for i in range(pattern_start, len(frame) - 15)
            if frame[i:i + 16] == response]


def words(item):
    if not isinstance(item, list) or len(item) != 4 or any(type(v) is not int for v in item):
        raise ValueError("expected four u32 words")
    return struct.pack(">4I", *item)


def score(samples, frame, pattern_start, payload_window=128):
    if not 0 <= pattern_start <= len(frame) or payload_window < 0:
        raise ValueError("invalid pattern start or window boundary")
    rows = []
    for key, result in samples:
        key_bytes = words(key)
        data = words(result) if result is not None else None
        offsets = exact_offsets(data, frame, pattern_start) if data is not None else []
        rows.append({"key": key_bytes.hex(), "response": None if data is None else data.hex(),
                     "exact_frame_offsets": offsets,
                     "unique_match_beyond_window": len(offsets) == 1 and offsets[0] >= payload_window})
    return {"samples": rows, "unique_reads_beyond_window": sum(
        row["unique_match_beyond_window"] for row in rows)}


def descriptor_key(h3_word_28, r4_before):
    if any(type(v) is not int or not 0 <= v <= 0xffffffff for v in (h3_word_28, r4_before)):
        raise ValueError("descriptor word and prior r4 must be u32")
    return (r4_before & 0xc000fe00) | ((h3_word_28 >> 18) << 16)


def capture_key(item):
    has_raw = "h3_word_64" in item or "h1_word_16" in item
    prior = item.get("r4_before")
    if not has_raw:
        return descriptor_key(item["h3_word_28"], prior), True
    h3, h1 = item["h3_word_64"], item["h1_word_16"]
    if type(h3) is not int or not 0 <= h3 <= 0xffffffff or type(h1) is not int or not 0 <= h1 <= 0xffff:
        raise ValueError("h3_word_64 must be u32 and h1_word_16 must be BE16")
    rebuilt = (h3 & 0xffff0000) | h1
    expected = descriptor_key(item["h3_word_28"], rebuilt)
    return expected, prior is None or descriptor_key(item["h3_word_28"], prior) == expected


def compare_bmu_pool(frame, before, after, stride, frame_offset, count, selector):
    if (stride <= 0 or count <= 0 or not 0 <= frame_offset < stride or len(frame) < 144
            or frame_offset + len(frame) > stride or len(before) != stride * count
            or len(after) != stride * count):
        raise ValueError("invalid normal BMU pool geometry or frame length")

    def slots(pool):
        return [i for i in range(count) if pool.startswith(frame, i * stride + frame_offset)]

    old, new = slots(before), slots(after)
    if old:
        status = "frame_already_in_pool"
    elif len(new) != 1:
        status = "no_unique_pool_slot"
    elif new[0] != selector:
        status = "selector_differs_from_slot"
    else:
        status = "selector_matches_slot"
    return {"selector": selector, "before_slots": old, "after_slots": new, "status": status,
            "geometry": {"stride": stride, "frame_offset": frame_offset, "count": count}}


def capture_bmu_pool(item, frame, base):
    pool = item["bmu_normal_pool"]
    return compare_bmu_pool(frame, (base / pool["before"]).read_bytes(),
                            (base / pool["after"]).read_bytes(),
                            pool["stride"], pool["frame_offset"], pool["count"],
                            item["h3_word_28"] >> 18)


def score_descriptor_captures(samples, pattern_start, capture_dir=Path(".")):
    frames = [bytes.fromhex(item["frame_hex"]) for item in samples]
    rows = []
    for i, item in enumerate(samples):
        expected, sources_agree = capture_key(item)
        row, = score([(item["key"], item["result"])], frames[i], pattern_start)["samples"]
        data = bytes.fromhex(row["response"]) if row["response"] is not None else None
        if not sources_agree:
            status = "descriptor_sources_disagree"
        elif expected >> 16 == 0x3fff:
            status = "branch_skips_lookup"
        elif item["key"][0] != expected:
            status = "descriptor_key_mismatch"
        elif not row["unique_match_beyond_window"]:
            status = "no_unique_long_read"
        elif any(exact_offsets(data, frame, pattern_start) for j, frame in enumerate(frames) if j != i):
            status = "reply_matches_another_frame"
        else:
            status = "candidate"
        row.update(expected_key_word_0=f"{expected:08x}", status=status)
        if "bmu_normal_pool" in item:
            row["bmu"] = capture_bmu_pool(item, frames[i], capture_dir)
        rows.append(row)

    seen = {}
    pool_agreement = {}
    for row in rows:
        if row["status"] == "candidate":
            offset, = row["exact_frame_offsets"]
            seen.setdefault(offset, set()).add(row["response"])
            bmu = row.get("bmu")
            if bmu and bmu["status"] == "selector_matches_slot":
                geometry = tuple(bmu["geometry"][key] for key in ("stride", "frame_offset", "count"))
                pool_agreement.setdefault((offset, geometry), set()).add(bmu["selector"])
    return {"samples": rows,
            "corroborated_offsets": sorted(offset for offset, replies in seen.items() if len(replies) >= 2),
            "corroborated_bmu_offsets": sorted({offset for (offset, _), slots in pool_agreement.items()
                                                if len(slots) >= 2})}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", type=Path, help="JSON key/result pairs or descriptor capture objects")
    parser.add_argument("--frame", type=Path, help="exact transmitted frame bytes (default: exp97 pattern)")
    parser.add_argument("--descriptor-captures", action="store_true", help="check descriptor-backed captures")
    parser.add_argument("--pattern-start", type=int, default=48,
                        help="ignore prefix before the known pattern (default: 48)")
    args = parser.parse_args()
    if args.descriptor_captures and args.frame:
        parser.error("descriptor captures include their own frame bytes")
    try:
        samples = json.loads(args.capture.read_text(encoding="utf-8"))
        if args.descriptor_captures:
            report = score_descriptor_captures(samples, args.pattern_start, args.capture.parent)
        else:
            frame = args.frame.read_bytes() if args.frame else exp97_pattern(1400)
            report = score(samples, frame, args.pattern_start)
    except (OSError, ValueError, TypeError, KeyError, struct.error) as exc:
        parser.error(str(exc))
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
