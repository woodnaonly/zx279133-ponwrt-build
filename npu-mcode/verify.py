# SPDX-License-Identifier: GPL-2.0-only
"""Static safety verifier for assembled ZX279133 PPU microcode."""

from __future__ import annotations

from dataclasses import dataclass, field
import struct
from typing import Any

from . import npisa
from .ir import (
    EXPECTED_INST_NUM,
    EXPECTED_MAGIC,
    EXPECTED_SIZE,
    HIGH_WORDS,
    IDLE_FILL,
    MAX_MAIN_WORDS,
    Program,
    TAG_DUP,
    TAG_PKT_TYPE,
    TAG_PORT_FLOW,
    TAG_SKIP,
    TAG_VERSION,
)

# Implicit register bits read by memory/control instructions that npisa._reads()
# does not model directly (verified 0 adjacent occurrences across all 5,166
# instructions of stock mcode_133.bin).
_H1_BITS = set(range(6 * 32, 6 * 32 + 9))
_H5_BITS = set(range(6 * 32 + 16, 6 * 32 + 25))
_H2_BITS = set(range(7 * 32, 7 * 32 + 32))
_R1_LO_BITS = set(range(32, 48))
_R1_CNT_BITS = set(range(48, 56))

# Stock mcode_133.bin contains exactly one adjacent ld->csum RAW pair at
# original PC 2693 (SFU path). Any pass-modified site or any other PC is
# strictly forbidden from introducing a hazard.
STOCK_ALLOWED_HAZARD_ORIG_PCS = frozenset({2693})


@dataclass
class VerificationResult:
    ok: bool
    errors: list[str] = field(default_factory=list)
    warnings: list[str] = field(default_factory=list)
    stats: dict[str, Any] = field(default_factory=dict)


def _implicit_reads(fmt: Any, fields: dict[str, Any] | None) -> set[int]:
    if fmt is None or fields is None:
        return set()
    rd: set[int] = set()
    if fmt in (npisa.Ld, npisa.St, npisa.Sti, npisa.Kld, npisa.Xld):
        base = fields.get("base")
        if base == 1:
            rd |= _H1_BITS
        elif base == 5:
            rd |= _H5_BITS
        elif base == 2:
            rd |= _H2_BITS
    elif fmt is npisa.Cp:
        for key in ("base", "sbase"):
            base = fields.get(key)
            if base == 1:
                rd |= _H1_BITS
            elif base == 5:
                rd |= _H5_BITS
            elif base == 2:
                rd |= _H2_BITS
    elif fmt is npisa.Op510:
        rd |= _R1_LO_BITS
    elif fmt is npisa.Loop:
        rd |= _R1_CNT_BITS
    return rd


def _is_legal_jr(fmt: Any, fields: dict[str, Any]) -> bool:
    return (
        fmt is npisa.Mov
        and fields.get("dst") == 1024
        and fields.get("width") == 1
        and fields.get("x", 0) == 0
        and fields.get("src", -1) % 32 == 0
        and 0 <= fields.get("src", -1) < 1024
    )


def verify_program(
    prog: Program,
    blob: bytes,
    *,
    baseline_high_words: list[int] | None = None,
    strict_zero_hazards: bool = False,
) -> VerificationResult:
    """Run all static hardware-safety checks on an assembled microcode image."""
    errors: list[str] = []
    warnings: list[str] = []

    if len(blob) != EXPECTED_SIZE:
        errors.append(f"blob size {len(blob)} != {EXPECTED_SIZE}")
        return VerificationResult(ok=False, errors=errors)

    magic, _w4, inst_num, first = struct.unpack_from(">4I", blob, 0)
    if magic != EXPECTED_MAGIC:
        errors.append(f"bad magic {magic:#010x}")
    if inst_num != EXPECTED_INST_NUM:
        errors.append(f"bad inst_num {inst_num} != {EXPECTED_INST_NUM}")
    if not (0 < first <= MAX_MAIN_WORDS):
        errors.append(f"invalid first={first} (max {MAX_MAIN_WORDS})")
        return VerificationResult(ok=False, errors=errors)
    if first != len(prog.insns):
        errors.append(f"header first={first} != program insn count {len(prog.insns)}")

    words = list(struct.unpack_from(f">{first}Q", blob, 16))
    gap_count = MAX_MAIN_WORDS - first
    gap = struct.unpack_from(f">{gap_count}Q", blob, 16 + first * 8)
    bad_gap = [first + i for i, w in enumerate(gap) if w != IDLE_FILL]
    if bad_gap:
        errors.append(f"non-idle fill in gap at PCs {bad_gap[:4]}")

    high = list(
        struct.unpack_from(f">{HIGH_WORDS}Q", blob, 16 + MAX_MAIN_WORDS * 8)
    )
    if baseline_high_words is not None and high != baseline_high_words:
        errors.append("80-word high segment differs from immutable baseline")

    # Instruction decode, register write safety, and target bounds.
    decoded: list[tuple[Any, dict[str, Any] | None]] = []
    for pc, word in enumerate(words):
        fmt, fields = npisa.decode(word, pc)
        decoded.append((fmt, fields))
        if fmt is None or fields is None:
            errors.append(f"PC {pc}: undecodable word {word:#018x}")
            continue
        if fmt.encode(fields) != word:
            errors.append(f"PC {pc}: non-canonical encoding {word:#018x}")
        # Reject any illegal write into read-only r32..r63 (bits >= 1024).
        if fmt is npisa.Mov and fields["dst"] >= 1024 and not _is_legal_jr(fmt, fields):
            errors.append(f"PC {pc}: illegal Mov write to r32+ ({fmt.text(fields, str)})")
        elif fmt in (
            npisa.Movi,
            npisa.Movw,
            npisa.Addi,
            npisa.Subi,
            npisa.Add,
            npisa.Sub,
            npisa.LogicImm,
            npisa.LogicReg,
            npisa.Shli,
            npisa.Shl,
            npisa.Shri,
            npisa.Shr,
            npisa.Rotli,
            npisa.Rotl,
            npisa.Maski,
            npisa.Mask,
            npisa.Clr,
            npisa.Csum,
        ):
            if fields["dst"] >= 1024:
                errors.append(
                    f"PC {pc}: illegal write to r32+ ({fmt.text(fields, str)})"
                )
        for bit in npisa._writes(fmt, fields):
            if bit >= 1024:
                errors.append(f"PC {pc}: write bit {bit} >= 1024 (r32+)")
                break
        for target in npisa.code_targets(fmt, fields):
            if not (0 <= target < first):
                errors.append(f"PC {pc}: branch/call target {target} out of range 0..{first - 1}")
        reloc_lbl = prog.insns[pc].reloc_imm_label
        if reloc_lbl is not None:
            lmap = prog.label_map()
            if reloc_lbl not in lmap:
                errors.append(f"PC {pc}: reloc_imm_label {reloc_lbl!r} missing")
            elif fields.get("imm") != lmap[reloc_lbl]:
                errors.append(
                    f"PC {pc}: reloc_imm_label {reloc_lbl!r} imm={fields.get('imm')} "
                    f"!= label PC {lmap[reloc_lbl]}"
                )

    # Jump-table dispatcher shape integrity.
    dispatchers = npisa.dispatch_bases(words)
    if len(dispatchers) < prog.baseline_dispatch_count:
        errors.append(
            f"dispatcher count shrank from {prog.baseline_dispatch_count} to "
            f"{len(dispatchers)} (found bases={dispatchers})"
        )
    for base in dispatchers:
        if not npisa.dispatch_shape(words, base):
            errors.append(f"broken dispatcher jump table at base PC {base}")

    # RAW hazard verification (explicit + implicit r6/r7/r1).
    explicit_hazards = npisa.hazards(words, base=0)
    implicit_hazards: list[int] = []
    prev_pair = (None, None)
    for pc, cur_pair in enumerate(decoded):
        wr = npisa._writes(*prev_pair)
        rd = _implicit_reads(*cur_pair)
        if wr & rd:
            implicit_hazards.append(pc)
        prev_pair = cur_pair

    all_hazards = sorted(set(explicit_hazards) | set(implicit_hazards))
    disallowed_hazards: list[int] = []
    allowed_baseline_hazards: list[int] = []

    for pc in all_hazards:
        cur_insn = prog.insns[pc] if pc < len(prog.insns) else None
        prev_insn = prog.insns[pc - 1] if 0 < pc <= len(prog.insns) else None
        is_allowed_stock = (
            not strict_zero_hazards
            and pc not in implicit_hazards
            and cur_insn is not None
            and prev_insn is not None
            and cur_insn.origin_pass == "baseline"
            and prev_insn.origin_pass == "baseline"
            and cur_insn.orig_pc in STOCK_ALLOWED_HAZARD_ORIG_PCS
        )
        if is_allowed_stock:
            allowed_baseline_hazards.append(pc)
        else:
            disallowed_hazards.append(pc)

    for pc in disallowed_hazards:
        p_txt = prog.insns[pc - 1].text if pc > 0 else "<start>"
        c_txt = prog.insns[pc].text if pc < len(prog.insns) else "<end>"
        kind = "implicit(r6/r7/r1)" if pc in implicit_hazards else "explicit"
        errors.append(
            f"RAW {kind} hazard at PC {pc}: [{pc - 1}] {p_txt!r} -> [{pc}] {c_txt!r}"
        )

    if allowed_baseline_hazards:
        warnings.append(
            f"retained unmodified stock SFU baseline hazard at PC {allowed_baseline_hazards}"
        )

    # Trailer validation.
    trailer = blob[16 + inst_num * 8 :]
    if len(trailer) != 5136:
        errors.append(f"trailer length {len(trailer)} != 5136")
    else:
        pos = 0
        version_found = False
        active_entries = 0
        while pos + 8 <= len(trailer):
            tag, val = struct.unpack_from(">2I", trailer, pos)
            if tag == TAG_SKIP:
                pos += 24
                continue
            if tag == TAG_VERSION:
                version_found = True
                pos += 16
                continue
            if tag in (TAG_PKT_TYPE, TAG_PORT_FLOW) and (val & (1 << 25)):
                entry_pc = val & 0x3FFF
                active_entries += 1
                if not (0 <= entry_pc < first):
                    errors.append(
                        f"trailer tag {tag:#x} entry PC {entry_pc} outside 0..{first - 1}"
                    )
            elif tag == TAG_DUP and (val & (1 << 23)):
                entry_pc = val & 0xFFFF
                active_entries += 1
                if not (0 <= entry_pc < first):
                    errors.append(
                        f"trailer DUP entry PC {entry_pc} outside 0..{first - 1}"
                    )
            pos += 8
        if pos != len(trailer):
            errors.append(f"trailer parse ended at {pos} != {len(trailer)}")
        if not version_found:
            errors.append("trailer missing VERSION tag")
        if active_entries == 0:
            errors.append("trailer has zero active entry PCs")

    stats = {
        "main_words": first,
        "aligned_words": (first + 3) & ~3,
        "free_words": MAX_MAIN_WORDS - first,
        "nop_count": sum(1 for w in words if w == 0),
        "dispatcher_bases": dispatchers,
        "explicit_hazards": explicit_hazards,
        "implicit_hazards": implicit_hazards,
        "allowed_baseline_hazards": allowed_baseline_hazards,
        "disallowed_hazards": disallowed_hazards,
    }
    return VerificationResult(
        ok=len(errors) == 0,
        errors=errors,
        warnings=warnings,
        stats=stats,
    )
