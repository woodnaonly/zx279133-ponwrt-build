#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Extract the pinned SG350H core SDT profile; never apply it to a device."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import struct

from ponelf import Ko


MODULE_SHA256 = "cd847d840fca68e181ccaf1a0b36eaf6f16603b4c0dab543a9ae8eaa99e9351c"
TABLE_START, TABLE_END = 0xAB8, 0xF28
WIDTHS = (1, 32, 64, 128, 2, 4, 8, 16)
ERAM_START = 0x3000


def by_id(rows):
    result = {}
    for row in rows:
        ident, kind, _, _ = row
        if not 0 <= ident <= 255 or not 1 <= kind <= 5 or ident in result:
            raise ValueError(f"invalid or duplicate SDT record: {row}")
        result[ident] = row
    if not result:
        raise ValueError("empty SDT table")
    return result


def sg350h_rows(module):
    ko = Ko(module)
    if hashlib.sha256(ko.d).hexdigest() != MODULE_SHA256:
        raise ValueError("unexpected SG350H npu.ko SHA-256")
    rodata = ko.bytes_of(".rodata")
    if struct.unpack_from("<8I", rodata, TABLE_END) != WIDTHS:
        raise ValueError("unexpected SDT width table")
    rows = list(struct.iter_unpack("<4I", rodata[TABLE_START:TABLE_END]))
    by_id(rows)
    return rows


def sk_rows(source):
    source = re.sub(r"/\*.*?\*/|//[^\n]*", "", source, flags=re.S)
    _, marker, array = source.partition("zx279133_core_sdt_info[][4] = {")
    array, end, _ = array.partition("};")
    if not marker or not end:
        raise ValueError("expected the effective SK-D840N core SDT initializer")
    num = r"(0[xX][0-9a-fA-F]+|[0-9]+)"
    record = re.compile(r"\{\s*" + r"\s*,\s*".join([num] * 4) + r"\s*\}\s*,?")
    if record.sub("", array).strip():
        raise ValueError("unsupported expression in SK-D840N SDT initializer")
    return [tuple(int(value, 0) for value in row) for row in record.findall(array)]


def eram_layout(rows):
    # Both native_sdt128_io implementations advance only for types 1 and 5.
    cursor = ERAM_START
    spans = {}
    for ident, kind, mode, count in rows:
        if kind not in (1, 5):
            continue
        width = WIDTHS[mode & 7]
        end = cursor + (width * count + 127) // 128
        spans[ident] = {"width_bits": width, "base_block": cursor,
                        "end_block_exclusive": end}
        cursor = end
    return spans, cursor


def compare(sg, sk):
    a, b = by_id(sg), by_id(sk)
    shared = sorted(a.keys() & b.keys())
    a_eram, a_end = eram_layout(sg)
    b_eram, b_end = eram_layout(sk)
    return {
        "sg350h_count": len(sg), "sk_d840n_count": len(sk),
        "sg350h_module_sha256": MODULE_SHA256,
        "sg350h_only": [a[i] for i in sorted(a.keys() - b.keys())],
        "sk_d840n_only": [b[i] for i in sorted(b.keys() - a.keys())],
        "identical_descriptors": [a[i] for i in shared if a[i] == b[i]],
        "conflicts": [{"sg350h": a[i], "sk_d840n": b[i]} for i in shared if a[i] != b[i]],
        "eram": {
            "block_bits": 128,
            "start_block": ERAM_START,
            "sg350h_end_block_exclusive": a_end,
            "sk_d840n_end_block_exclusive": b_end,
            "sg350h": a_eram,
            "sk_d840n": b_eram,
            "same_descriptor_different_base": [
                i for i in shared if a[i] == b[i] and i in a_eram and i in b_eram
                and a_eram[i]["base_block"] != b_eram[i]["base_block"]
            ],
        },
        "op19_selectors": [
            {"id": i, "sg350h": a.get(i), "sk_d840n": b.get(i),
             "sg350h_eram": a_eram.get(i), "sk_d840n_eram": b_eram.get(i)}
            for i in (0, 0xc0)
        ],
    }


def c_profile(rows):
    lines = ["/* Offline SG350H reference. Do not merge with the SK-D840N SDT array. */",
             "/* Keep source order: ERAM allocation depends on preceding rows. */",
             "static const unsigned int zx279133_sg350h_core_sdt_info[][4] = {"]
    lines.extend("\t{ %#04x, %d, %#x, %#x }," % row for row in rows)
    lines.extend(["};", ""])
    return "\n".join(lines)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("module", type=Path)
    parser.add_argument("sk_source", type=Path, help="SK-D840N zx279133-np.c after board patches")
    parser.add_argument("--header", type=Path, help="write a new offline C profile")
    args = parser.parse_args()
    try:
        sg = sg350h_rows(args.module)
        result = compare(sg, sk_rows(args.sk_source.read_text(encoding="utf-8")))
        if args.header:
            with args.header.open("x", encoding="ascii", newline="\n") as dest:
                dest.write(c_profile(sg))
    except (ValueError, OSError, struct.error, AssertionError) as exc:
        parser.error(str(exc))
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
