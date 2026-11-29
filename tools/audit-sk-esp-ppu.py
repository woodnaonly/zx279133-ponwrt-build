#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Inventory the stock SK-D840N PPU code; never emulate or edit it.

Use the npisa.py decoder from cnjn/zx279133_npu@65436a3383e5.
Decoded mnemonics are evidence of encoding, not of peripheral semantics.
"""

import argparse
from collections import Counter, defaultdict
import hashlib
import json
from pathlib import Path
import struct


BOARD_SHA256 = "251acd2858aa1486dac66386842285a3e4aef55a5335891da5d595b937084db0"
SG350H_SHA256 = "056da8ecb66d8aa13248eb974a87b81ad97d96507fc5c526edbe2b98cc992b40"
SG350H_BLOB_OFFSET = 0xB238C0
SG350H_BLOB_SIZE = 103456
HIGH_WORDS = 80


def words(blob, offset, count):
    return struct.unpack_from(f">{count}Q", blob, offset)


def inventory(block, base, isa):
    classes = Counter()
    lookups = defaultdict(list)
    commands = defaultdict(list)
    raw = {}
    outside = set()
    for pc, word in enumerate(block, base):
        fmt, fields = isa.decode(word, pc)
        if fmt is None:
            raw[pc] = f"{word:016x}"
            continue
        classes[fmt.__name__] += 1
        if fmt is isa.Lkup:
            op = fields["fam"] & 31
            name = isa.LKUP_OPS.get(op, f"op{op}")
            lookups[f"{name}:{fields['id']:#04x}"].append(pc)
        if fmt is isa.Cmd:
            commands[fields["op"]].append(pc)
        outside.update((pc, t) for t in isa.code_targets(fmt, fields) if not base <= t < base + len(block))
    return {"pc_start": base, "word_count": len(block), "classes": classes,
            "lookup_pcs": lookups, "command_pcs": commands, "raw_words": raw,
            "outside_block_direct_targets": sorted(outside)}


def audit(blob, isa, expected_sha256=BOARD_SHA256):
    digest = hashlib.sha256(blob).hexdigest()
    if digest != expected_sha256:
        raise ValueError(f"unexpected PPU blob SHA256: {digest}")
    _, _, ram, main = struct.unpack_from(">4I", blob)
    padded_main = (main + 3) & ~3
    # The factory loop's first high-segment block write is at its fourth iteration.
    high = ram - HIGH_WORDS
    trailer = 16 + ram * 8
    return {"board_sha256": digest, "instruction_ram_words": ram,
            "unloaded_pc_range": [padded_main, high],
            "pc_range_end_is_exclusive": True,
            "main": inventory(words(blob, 16, main), 0, isa),
            "main_alignment": inventory(words(blob, 16 + main * 8, padded_main - main), main, isa),
            "high": inventory(words(blob, trailer - HIGH_WORDS * 8, HIGH_WORDS), high, isa)}


def compare_sg350h(board, kernel, isa, reference=None):
    sg = kernel[SG350H_BLOB_OFFSET:SG350H_BLOB_OFFSET + SG350H_BLOB_SIZE]
    report = audit(sg, isa, SG350H_SHA256)
    if reference is not None:
        report["reference"] = {"sha256": hashlib.sha256(reference).hexdigest(),
                               "exact_container_match": sg == reference}
    sk_ram, = struct.unpack_from(">I", board, 8)
    sg_ram = report["instruction_ram_words"]
    report["high_matches_sk_d840n"] = (
        words(board, 16 + (sk_ram - HIGH_WORDS) * 8, HIGH_WORDS)
        == words(sg, 16 + (sg_ram - HIGH_WORDS) * 8, HIGH_WORDS)
    )
    _, _, _, sk_count = struct.unpack_from(">4I", board)
    sk_main = words(board, 16, sk_count)
    sg_main = words(sg, 16, report["main"]["word_count"])
    report["op19_relocation"] = op19_relocation(sk_main, sg_main, isa)
    report["dpi_packet_path"] = dpi_packet_path(sg_main, isa)
    report["descriptor_inmf_compare"] = descriptor_inmf_compare(sg_main, isa)
    return report


def checked_instructions(program, isa, expected, label):
    evidence = []
    for pc, kind, operands in expected:
        fmt, fields = isa.decode(program[pc], pc)
        if fmt is not kind or any(fields.get(k) != v for k, v in operands.items()):
            raise ValueError(f"unexpected SG350H {label} at PC {pc}")
        evidence.append({"pc": pc, "word": f"{program[pc]:016x}",
                         "instruction": fmt.text(fields, str)})
    return evidence


def dpi_packet_path(program, isa):
    expected = (
        (3285, isa.Ld, dict(d=20, base=3, off=64, n=8, cond=41, x=0)),
        (3292, isa.Ld, dict(d=20, base=1, off=16, n=6, cond=41, x=0)),
        (3310, isa.Br, dict(target=3333, cond=323)),
        (3332, isa.Br, dict(target=3398, cond=41)),
        (3333, isa.Ld, dict(d=12, base=3, off=28, n=4)),
        (3335, isa.Mov, dict(dst=144, src=114, width=14, x=0)),
        (3336, isa.Movi, dict(dst=128, imm=0, width=9, x=0)),
        (3337, isa.Bcmpr, dict(target=3444, src=144, src2=160, mode=0, o=0)),
        (3338, isa.Kmov, dict(d=0, src=128, n=4)),
        (3339, isa.Lkup, dict(id=0, fam=6, slot=2)),
        (3359, isa.St, dict(a=164, base=1, off=0, n=8, x=1)),
        (3362, isa.St, dict(a=172, base=1, off=0, n=8, x=1)),
        (3365, isa.St, dict(a=176, base=1, off=0, n=4, x=1)),
    )
    return {"evidence": checked_instructions(program, isa, expected, "DPI path"),
            "key_word_0_writes": {"descriptor_offset": 28, "descriptor_bits": [31, 18],
                                  "copied_to_bits": [29, 16], "zeroed_bits": [8, 0],
                                  "retained_bit_mask": "0xc000fe00",
                                  "pc_3310_path_retained_sources": ["h3+64 bits 31:30",
                                                                    "h1+16 BE16 bits 15:9"]},
            "nominal_result_words_stored": [40, 41, 42, 43],
            "additional_word_stored": 44,
            "qc_submit_or_payload_writeback_verified": False}


def descriptor_inmf_compare(program, isa):
    expected = (
        (4519, isa.Ld, dict(d=120, base=3, off=28, n=4)),
        (4520, isa.Ld, dict(d=124, base=3, off=36, n=4)),
        (4530, isa.Lkup, dict(id=46, fam=2, slot=0)),
        (4531, isa.Bcmpr, dict(target=4382, src=978, width=14, src2=1138, width2=14, mode=1, o=0)),
        (4535, isa.Lkup, dict(id=46, fam=2, slot=0)),
        (4536, isa.Bcmpr, dict(target=4382, src=1010, width=14, src2=1074, width2=14, mode=1, o=0)),
        (4542, isa.Lkup, dict(id=46, fam=5, slot=0)),
    )
    return {"sdt": 46, "evidence": checked_instructions(program, isa, expected, "SDT 46 compare")}


def op19_relocation(sk_main, sg_main, isa):
    neighbors = defaultdict(list)
    for pc in range(1, len(sk_main) - 1):
        neighbors[sk_main[pc - 1], sk_main[pc + 1]].append(pc)
    sites = []
    for pc, word in enumerate(sg_main):
        fmt, fields = isa.decode(word, pc)
        if fmt is not isa.Lkup or (fields["fam"] & 31) != 19:
            continue
        if fmt.encode(fields) != word:
            raise ValueError(f"op19 failed its exact round trip at PC {pc}")
        matches = neighbors.get((sg_main[pc - 1], sg_main[pc + 1]), []) if 0 < pc < len(sg_main) - 1 else []
        sites.append({
            "sg350h_pc": pc,
            "word": f"{word:016x}",
            "id": fields["id"],
            "slot": fields["slot"],
            "family_bits": f"{fields['fam']:#08x}",
            "family_bits_21_5_raw": (fields["fam"] >> 5) & 0x1ffff,
            "upper_result_half_encoded": bool(fields["fam"] & (1 << 22)),
            # The generic lookup encoding does not prove op19 writeback.
            "nominal_result_word": 32 + 4 * fields["slot"] + 2 * ((fields["fam"] >> 22) & 1),
            "unmodeled_bits": f"{fields['rest']:#018x}",
            "sg350h_context": [f"{w:016x}" for w in sg_main[max(0, pc - 3):pc + 4]],
            "sk_exact_adjacent_word_matches": matches,
        })
    fast_hash_sites = []
    for site in sites:
        pc = site["sg350h_pc"]
        if pc < 4 or pc + 4 >= len(sg_main):
            continue
        before, a = isa.decode(sg_main[pc - 4], pc - 4)
        after, b = isa.decode(sg_main[pc + 4], pc + 4)
        branch, miss = isa.decode(sg_main[pc - 3], pc - 3)
        if (before is isa.Lkup and (a["fam"] & 31, a["id"]) == (4, 43)
                and after is isa.Lkup and (b["fam"] & 31, b["id"]) == (4, 14)
                and branch is isa.Br and miss["target"] == pc + 4
                and miss["cond"] == 0x25f):
            fast_hash_sites.append(pc)
    return {"sites": sites, "between_fast_hash_hit_and_fallback_pcs": fast_hash_sites,
            "loadable_patches_generated": 0}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("blob", type=Path)
    parser.add_argument("--sg350h-kernel", type=Path, help="the audited SG350H kernel.Image")
    parser.add_argument("--sg350h-reference", type=Path, help="compare a reassembled reference container")
    args = parser.parse_args()
    if args.sg350h_reference and not args.sg350h_kernel:
        parser.error("--sg350h-reference requires --sg350h-kernel")
    try:
        import npisa
    except ImportError:
        parser.error("add the pinned decoder's build/npu-re directory to PYTHONPATH")
    try:
        board = args.blob.read_bytes()
        result = audit(board, npisa)
        if args.sg350h_kernel:
            reference = args.sg350h_reference.read_bytes() if args.sg350h_reference else None
            result["sg350h"] = compare_sg350h(board, args.sg350h_kernel.read_bytes(), npisa, reference)
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
    print(json.dumps(result, indent=2, sort_keys=True))


if __name__ == "__main__":
    main()
