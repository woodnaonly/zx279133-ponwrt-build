#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Read-only preflight for the ZWRT zfp-tun PPU hook on SK-D840N.

No device access, firmware output, or positive enable result. This is a
negative compatibility check, not an admission tool for new PPU code.
"""
from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import re
import runpy
import struct
import sys

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parent.parent

ZWRT_REF = "48b66292dcc1233da2aaecc906ce5a49f3f031dd"
ZWRT_LAYOUT_CRC32 = 0xef1d7647
# Public source: ZWRT 735 patch (BR_INSN and PC8779_ORIG macros).
ZWRT_HOOK_PC = 8779
ZWRT_ORIGINAL = 0x0108000000000000 | (8780 << 31) | (8813 << 15) | 0x2860
ZWRT_TUN_START = 11800
ZWRT_TUN_STOP = 11856  # exclusive
ZWRT_TUN_HINT_BIT = 30
NATIVE_RX_PATCH = "kernel-patches/7.3-local/370-sk-npu-datapath-idm-fixes.patch"


def audit() -> dict:
    # Use the same verified default output as the board build, entirely in RAM.
    build = runpy.run_path(str(ROOT / "npu-mcode/build_mcode.py"))
    ir = build["mcode_ir"]
    prog, blob, verification = build["build_microcode"](strict_zero_hazards=True)
    firmware_crc = ir.crc32_mcode(blob)

    def instruction_word(pc: int) -> int:
        if not 0 <= pc < prog.inst_num:
            raise ValueError(f"PC {pc} outside board PPU instruction SRAM")
        return struct.unpack_from(">Q", blob, 16 + pc * 8)[0]

    hook_word = instruction_word(ZWRT_HOOK_PC)
    region = range(ZWRT_TUN_START, ZWRT_TUN_STOP)
    nonidle_slots = [pc for pc in region if instruction_word(pc) != ir.IDLE_FILL]

    labels = prog.label_map()
    l3_flag_pc = labels.get("L_rx_hash_v2_l3_done")
    l3_flag_instruction = prog.insns[l3_flag_pc].text if l3_flag_pc is not None else ""
    metadata_load_pc = labels.get("L3379")
    metadata_load_instruction = (
        prog.insns[metadata_load_pc].text if metadata_load_pc is not None else ""
    )
    target_driver = (ROOT / NATIVE_RX_PATCH).read_text()
    match = re.search(
        r"onu_meta\s*&&\s*\(hash_flags\s*&\s*BIT\((\d+)\)\)"
        r"(?:(?!\}).)*?PKT_HASH_TYPE_L3",
        target_driver,
        flags=re.S,
    )
    consumer_bit = int(match[1]) if match else None

    failures = []
    if firmware_crc != ZWRT_LAYOUT_CRC32:
        failures.append("different-microcode-layout")
    if hook_word != ZWRT_ORIGINAL:
        failures.append("foreign-hook-pc-mismatch")
    if l3_flag_instruction == "movi r28[31:30], 0x1" and consumer_bit == ZWRT_TUN_HINT_BIT:
        failures.append("metadata3-bit30-collision")

    # Even if known blockers disappear, a source change is _not_ endorsement.
    # The report may be re-used during independent, manually reviewed redesign.
    return {
        "result": "BLOCKED" if failures else "UNREVIEWED",
        "can_arm": False,
        "blockers": failures,
        "target": {
            "board": "SK-D840N",
            "baseline_crc32": f"{ir.BASELINE_CRC32:#010x}",
            "generated_crc32": f"{firmware_crc:#010x}",
            "generated_sha256": hashlib.sha256(blob).hexdigest(),
            "verified": verification.ok,
            "main_words": len(prog.insns),
            "legacy_hook_word": f"{hook_word:#018x}",
            "idle_tail_slots_at_nominal_tun_reservation": len(region) - len(nonidle_slots),
            "nonidle_tail_slots_at_nominal_tun_reservation": nonidle_slots,
            "l3_flag_pc": l3_flag_pc,
            "l3_flag_instruction": l3_flag_instruction,
            "l3_hash_consumer_bit": consumer_bit,
            "metadata_copy_pc": metadata_load_pc,
            "metadata_copy_instruction": metadata_load_instruction,
        },
        "foreign_zwrt": {
            "commit": ZWRT_REF,
            "reference_layout_crc32": f"{ZWRT_LAYOUT_CRC32:#010x}",
            "hook_pc": ZWRT_HOOK_PC,
            "expected_original_hook_word": f"{ZWRT_ORIGINAL:#018x}",
            "reservation": [ZWRT_TUN_START, ZWRT_TUN_STOP - 1],
            "tun_hint_bit": ZWRT_TUN_HINT_BIT,
        },
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--expect-blocked",
        action="store_true",
        help="CI/regression mode: succeed only if all three incompatibilities are reproduced",
    )
    args = parser.parse_args()
    try:
        report = audit()
    except (ImportError, OSError, RuntimeError, ValueError, KeyError) as exc:
        print(json.dumps({"result": "UNREVIEWED", "can_arm": False, "error": str(exc)}))
        return 1

    print(json.dumps(report, indent=2, sort_keys=True))
    if args.expect_blocked:
        return 0 if report["blockers"] == [
            "different-microcode-layout",
            "foreign-hook-pc-mismatch",
            "metadata3-bit30-collision",
        ] else 1
    return 2 if report["result"] == "BLOCKED" else 1


if __name__ == "__main__":
    raise SystemExit(main())
