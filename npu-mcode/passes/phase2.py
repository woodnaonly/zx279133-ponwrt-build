# SPDX-License-Identifier: GPL-2.0-only
"""Phase 2 microcode passes: stock bugfixes, RX-Hash v2, trimming & scheduling."""

from __future__ import annotations

from .. import npisa
from ..ir import Insn, Program
from . import register_pass


def _find_contiguous_orig(prog: Program, start_pc: int, expected: list[str]) -> int:
    """Locate a contiguous sequence of baseline instructions and assert exact text."""
    idx = prog.find_orig_pc(start_pc)
    if idx + len(expected) > len(prog.insns):
        raise ValueError(f"truncated sequence at orig PC {start_pc}")
    for offset, exp in enumerate(expected):
        got = prog.insns[idx + offset].text
        if got != exp:
            raise ValueError(
                f"mismatch at orig PC {start_pc + offset} (idx={idx + offset}): "
                f"{got!r} != {exp!r}"
            )
    return idx


def _make_insns(
    lines: list[tuple[str | None, str, str]],
    *,
    origin_pass: str,
    first_orig_pc: int | None = None,
) -> list[Insn]:
    out: list[Insn] = []
    for i, (lbl, text, comment) in enumerate(lines):
        out.append(
            Insn(
                text=text,
                labels=[lbl] if lbl else [],
                orig_pc=first_orig_pc if i == 0 else None,
                comment=comment,
                origin_pass=origin_pass,
            )
        )
    return out


@register_pass(
    "fix_sfu_hazard",
    phase=2,
    description=(
        "Fix stock SFU DSCP incremental checksum RAW hazard (orig PC 2692->2693 "
        "ld r22 -> csum r22) so the full image satisfies strict zero RAW hazards."
    ),
)
def pass_fix_sfu_hazard(prog: Program) -> None:
    expected = [
        "ld r20[31:16], h5+0",
        "ld r20[15:0], h5+0",
        "mov r20[23:18], r34[30:25]",
        "ld r22[15:0], h5+10",
        "csum r22[15:0], r22[15:0], r20[15:0], r20[31:16]",
        "st h5+1, r20[23:16]",
        "st h5+10, r22[15:0]",
    ]
    idx = _find_contiguous_orig(prog, 2689, expected)
    replacement = _make_insns(
        [
            (None, "ld r20[31:16], h5+0", "load old IPv4 Ver/IHL/DSCP"),
            (None, "ld r20[15:0], h5+0", "duplicate old halfword for RFC1624 csum"),
            (None, "ld r22[15:0], h5+10", "preload IPv4 header checksum early"),
            (None, "mov r20[23:18], r34[30:25]", "patch new DSCP in high halfword"),
            (None, "nop", "RAW spacing for r20 before csum"),
            (None, "csum r22[15:0], r22[15:0], r20[15:0], r20[31:16]", "update IPv4 csum"),
            (None, "st h5+1, r20[23:16]", "store DSCP (also spaces r22 before csum store)"),
            (None, "st h5+10, r22[15:0]", "store updated IPv4 checksum"),
        ],
        origin_pass="fix_sfu_hazard",
        first_orig_pc=2689,
    )
    prog.replace_range(idx, idx + len(expected), replacement)
    prog.features["zero_hazards"] = True


@register_pass(
    "fix_qinq_pppoe_offsets",
    phase=2,
    description=(
        "Fix ACL #164 QinQ+PPPoE encap L2/L3/L4 offset updates: PUSH2 +4 -> +8 "
        "(orig PC 2440..2442), PUSH1_MOD_INNER +4 (orig PC 2469), and "
        "POP1_MOD_INNER -4 (orig PC 2546)."
    ),
)
def pass_fix_qinq_pppoe_offsets(prog: Program) -> None:
    # 1. PUSH2 (L2422): pushed 2 VLAN tags (8 bytes), stock erroneously added 0x4.
    idx_push2 = _find_contiguous_orig(
        prog,
        2440,
        [
            "addi r14[23:16], r14[23:16], 0x4",
            "addi r14[15:8], r14[15:8], 0x4",
            "addi r14[7:0], r14[7:0], 0x4",
        ],
    )
    prog.replace_range(
        idx_push2,
        idx_push2 + 3,
        _make_insns(
            [
                (None, "addi r14[23:16], r14[23:16], 0x8", "PUSH2 +8B ethertype offset"),
                (None, "addi r14[15:8], r14[15:8], 0x8", "PUSH2 +8B L3 offset"),
                (None, "addi r14[7:0], r14[7:0], 0x8", "PUSH2 +8B L4 offset"),
            ],
            origin_pass="fix_qinq_pppoe_offsets",
            first_orig_pc=2440,
        ),
    )

    # 2. PUSH1_MOD_INNER (L2444): pushed 1 VLAN tag (+4 bytes), stock skipped r12.31 update.
    idx_p1m = _find_contiguous_orig(prog, 2469, ["br L841"])
    prog.replace_range(
        idx_p1m,
        idx_p1m + 1,
        _make_insns(
            [
                (None, "[!r12.31] br L841", "skip PPPoE offset shift if not encap"),
                (None, "addi r14[23:16], r14[23:16], 0x4", "PUSH1_MOD_INNER +4B ethertype"),
                (None, "addi r14[15:8], r14[15:8], 0x4", "PUSH1_MOD_INNER +4B L3"),
                (None, "addi r14[7:0], r14[7:0], 0x4", "PUSH1_MOD_INNER +4B L4"),
                (None, "br L841", "continue to PPPoE encap"),
            ],
            origin_pass="fix_qinq_pppoe_offsets",
            first_orig_pc=2469,
        ),
    )

    # 3. POP1_MOD_INNER (L2520): popped 1 VLAN tag (-4 bytes), stock skipped r12.31 update.
    idx_pop1m = _find_contiguous_orig(prog, 2546, ["br L841"])
    prog.replace_range(
        idx_pop1m,
        idx_pop1m + 1,
        _make_insns(
            [
                (None, "[!r12.31] br L841", "skip PPPoE offset shift if not encap"),
                (None, "subi r14[23:16], r14[23:16], 0x4", "POP1_MOD_INNER -4B ethertype"),
                (None, "subi r14[15:8], r14[15:8], 0x4", "POP1_MOD_INNER -4B L3"),
                (None, "subi r14[7:0], r14[7:0], 0x4", "POP1_MOD_INNER -4B L4"),
                (None, "br L841", "continue to PPPoE encap"),
            ],
            origin_pass="fix_qinq_pppoe_offsets",
            first_orig_pc=2546,
        ),
    )
    prog.features["qinq_pppoe_fix"] = True


@register_pass(
    "fix_ipv6_dmac_eram114",
    phase=2,
    description=(
        "Fix ACL #164 IPv6 DMAC-only ERAM #114 lookup bug (orig PC 877/909): "
        "look up ERAM #114 whenever rewrite_smac (r32.14) OR rewrite_dmac (r32.12) is set."
    ),
)
def pass_fix_ipv6_dmac_eram114(prog: Program) -> None:
    idx_877 = _find_contiguous_orig(
        prog,
        877,
        [
            "b.eq r32[15:14], 0x0, L915",
            "[!r32.15] br L909",
        ],
    )
    prog.replace_range(
        idx_877,
        idx_877 + 2,
        _make_insns(
            [
                (
                    None,
                    "[!r32.15] br L909",
                    "skip IPv6 SNAT #112 only; always check SMAC/DMAC #114 at L909",
                )
            ],
            origin_pass="fix_ipv6_dmac_eram114",
            first_orig_pc=877,
        ),
    )

    idx_909 = _find_contiguous_orig(prog, 909, ["mov.x r29[8:0], r38[15:7]"])
    # Bit 14 (0x4) = rewrite_smac, bit 12 (0x1) = rewrite_dmac inside r32[15:12].
    prog.insert_before(
        idx_909,
        [
            Insn(
                text="b.ntst r32[15:12], 0x5, L915",
                comment="skip ERAM #114 lookup iff neither rewrite_smac nor rewrite_dmac is set",
                origin_pass="fix_ipv6_dmac_eram114",
            )
        ],
        move_labels=True,
    )
    prog.features["ipv6_dmac_fix"] = True


@register_pass(
    "acl164_tcp_ctrl_and_inline",
    phase=2,
    description=(
        "Inline ACL #164 IPv4/IPv6 TCP/UDP L4 checksum load/store (retiring out-of-line "
        "L858..861 and L962..965) and trap TCP FIN/SYN/RST (flags & 0x7) to CPU before "
        "any header mutation."
    ),
)
def pass_acl164_tcp_ctrl_and_inline(prog: Program) -> None:
    # 1. IPv4 L4 checksum load + TCP FIN/SYN/RST guard (orig PC 756..761)
    idx_v4_ld = _find_contiguous_orig(
        prog,
        756,
        [
            "movi r6[24:16], 0x0",
            "add r6[23:16], r15[23:16], r14[7:0]",
            "[r8.24] br L858",
            "ld r23[31:16], h5+6",
            "nop",
            "cset.eq r12[30], r23[31:16], 0x0",
        ],
    )
    prog.replace_range(
        idx_v4_ld,
        idx_v4_ld + 6,
        _make_insns(
            [
                (None, "movi r6[24:16], 0x0", "clear h5 high bit"),
                (None, "add r6[23:16], r15[23:16], r14[7:0]", "h5 = L4 header"),
                (None, "clr r20[7:0]", "zero TCP flags scratch (fills r6->h5 gap)"),
                (None, "[r8.24] ld r20[7:0], h5+13", "load TCP flags byte"),
                (None, "[r8.24] ld r23[31:16], h5+16", "inline TCP checksum load"),
                (None, "[!r8.24] ld r23[31:16], h5+6", "inline UDP checksum load"),
                (None, "b.tst r20[7:0], 0x7, L2021", "trap TCP FIN/SYN/RST to CPU before mutation"),
                (None, "[r8.24] br L762", "TCP skips UDP zero-checksum check"),
                (None, "cset.eq r12[30], r23[31:16], 0x0", "preserve RFC768 UDP zero checksum"),
            ],
            origin_pass="acl164_tcp_ctrl_and_inline",
            first_orig_pc=756,
        ),
    )

    # 2. IPv4 L4 checksum store (orig PC 812..816)
    idx_v4_st = _find_contiguous_orig(
        prog,
        812,
        [
            "[r12.30] br L817",
            "movi r6[24:16], 0x0",
            "add r6[23:16], r15[23:16], r14[7:0]",
            "[r8.24] br L860",
            "st h5+6, r23[31:16]",
        ],
    )
    prog.replace_range(
        idx_v4_st,
        idx_v4_st + 5,
        _make_insns(
            [
                (None, "movi r6[24:16], 0x0", "clear h5 high bit"),
                (None, "add r6[23:16], r15[23:16], r14[7:0]", "h5 = L4 header"),
                (None, "[r12.30] br L817", "skip UDP zero-csum store (fills r6->h5 gap)"),
                (None, "[r8.24] br L_acl164_v4_st_tcp", "branch to inline TCP csum store"),
                (None, "st h5+6, r23[31:16]", "store updated UDP checksum"),
                (None, "br L817", "continue to VLAN/egress"),
                ("L_acl164_v4_st_tcp", "st h5+16, r23[31:16]", "store updated TCP checksum (fallthrough to L817)"),
            ],
            origin_pass="acl164_tcp_ctrl_and_inline",
            first_orig_pc=812,
        ),
    )

    # 3. IPv6 L4 checksum load + TCP FIN/SYN/RST guard (orig PC 867..872)
    idx_v6_ld = _find_contiguous_orig(
        prog,
        867,
        [
            "movi r6[24:16], 0x0",
            "add r6[23:16], r15[23:16], r14[7:0]",
            "[r8.24] br L962",
            "ld r23[31:16], h5+6",
            "nop",
            "cset.eq r12[30], r23[31:16], 0x0",
        ],
    )
    prog.replace_range(
        idx_v6_ld,
        idx_v6_ld + 6,
        _make_insns(
            [
                (None, "movi r6[24:16], 0x0", "clear h5 high bit"),
                (None, "add r6[23:16], r15[23:16], r14[7:0]", "h5 = L4 header"),
                (None, "clr r20[7:0]", "zero TCP flags scratch (fills r6->h5 gap)"),
                (None, "[r8.24] ld r20[7:0], h5+13", "load TCP flags byte"),
                (None, "[r8.24] ld r23[31:16], h5+16", "inline TCP checksum load"),
                (None, "[!r8.24] ld r23[31:16], h5+6", "inline UDP checksum load"),
                (None, "b.tst r20[7:0], 0x7, L2021", "trap TCP FIN/SYN/RST to CPU before mutation"),
                (None, "[r8.24] br L873", "TCP skips UDP zero-checksum check"),
                (None, "cset.eq r12[30], r23[31:16], 0x0", "preserve UDP zero checksum"),
            ],
            origin_pass="acl164_tcp_ctrl_and_inline",
            first_orig_pc=867,
        ),
    )

    # 4. IPv6 L4 checksum store (orig PC 956..961)
    idx_v6_st = _find_contiguous_orig(
        prog,
        956,
        [
            "movi r6[24:16], 0x0",
            "add r6[23:16], r15[23:16], r14[7:0]",
            "[r12.30] br L961",
            "[r8.24] br L964",
            "st h5+6, r23[31:16]",
            "br L817",
        ],
    )
    # Remove interior label L961 before replacing range since nothing outside 956..961 targets it.
    prog.insns[idx_v6_st + 5].labels = [
        lbl for lbl in prog.insns[idx_v6_st + 5].labels if lbl != "L961"
    ]
    prog.replace_range(
        idx_v6_st,
        idx_v6_st + 6,
        _make_insns(
            [
                (None, "movi r6[24:16], 0x0", "clear h5 high bit"),
                (None, "add r6[23:16], r15[23:16], r14[7:0]", "h5 = L4 header"),
                (None, "[r12.30] br L817", "skip UDP zero-csum store (fills r6->h5 gap)"),
                (None, "[r8.24] br L_acl164_v6_st_tcp", "branch to inline TCP csum store"),
                (None, "st h5+6, r23[31:16]", "store updated UDP checksum"),
                (None, "br L817", "continue to VLAN/egress"),
                ("L_acl164_v6_st_tcp", "st h5+16, r23[31:16]", "store updated TCP checksum"),
                (None, "br L817", "continue to VLAN/egress"),
            ],
            origin_pass="acl164_tcp_ctrl_and_inline",
            first_orig_pc=956,
        ),
    )

    # 5. Delete retired out-of-line helpers L858..861 and L962..965.
    for start_pc, seq in [
        (
            858,
            [
                "ld r23[31:16], h5+16",
                "br L762",
                "st h5+16, r23[31:16]",
                "br L817",
            ],
        ),
        (
            962,
            [
                "ld r23[31:16], h5+16",
                "br L873",
                "st h5+16, r23[31:16]",
                "br L817",
            ],
        ),
    ]:
        idx = _find_contiguous_orig(prog, start_pc, seq)
        for k in range(idx, idx + len(seq)):
            prog.insns[k].labels = []
        prog.replace_range(idx, idx + len(seq), [], preserve_start_labels=False)

    prog.features["acl164_tcp_ctrl_guard"] = True


@register_pass(
    "rx_hash_v2",
    phase=2,
    description=(
        "Full 32-bit symmetric ARX RX-Hash (IPv4/IPv6 L4 TCP/UDP + L3 fallback for "
        "ESP/GRE/ICMP/fragments), writing desc->metadata[2..3] via h3+52 and "
        "h3+108->h3+48, and steering via dynamic 8-bucket ERAM #34[16..31] RSS table."
    ),
)
def pass_rx_hash_v2(prog: Program) -> None:
    if prog.features.get("rx_hash_baked"):
        raise ValueError("cannot combine rx_hash_v2 with another RX-hash pass")

    hook_idx = prog.find_orig_pc(4196)
    expected = "b.eq r5[15:8], 0x0, L4212"
    if prog.insns[hook_idx].text != expected:
        raise ValueError(
            f"unexpected instruction at orig PC 4196: {prog.insns[hook_idx].text!r}"
        )
    ret_idx = prog.find_orig_pc(4197)
    ret_label = prog.ensure_label(ret_idx, "L4197")

    prog.replace_insn(
        hook_idx,
        [
            Insn(
                text="br L_rx_hash_v2",
                orig_pc=4196,
                comment="hook CPU-trap convergence to RX-Hash v2",
                origin_pass="rx_hash_v2",
            )
        ],
    )

    # Scratch registers r25..r31 and s0 (r32..r35) are dead at orig PC 4196.
    # h3+52 -> IDM desc->metadata[2] (32-bit flow hash)
    # h3+108 -> copied to h3+48 at L3379 -> IDM desc->metadata[3]:
    #   BIT(31)=1, BIT(30)=0 (0x2): L4 hash valid (TCP/UDP non-fragment)
    #   BIT(31)=0, BIT(30)=1 (0x1): L3 hash valid (ESP/GRE/ICMP/fragment)
    #   BIT(31)=0, BIT(30)=0 (0x0): no hash (ARP/L2)
    # ERAM #34 (0x22) dynamic 8-bucket RSS table:
    #   indices 16..23 -> WAN (in_port == 0) buckets 0..7
    #   indices 24..31 -> LAN (in_port != 0) buckets 0..7
    #   word 3 (r32): bit 31 = valid, bits 8:0 = target PPU CPU queue (0x194 / 0x198)
    stub_lines: list[tuple[str | None, str, str]] = [
        ("L_rx_hash_v2", "b.ne r16[8:0], 0x194, L_rx_hash_v2_ret", "only normal CPU data queue 1 (skip OMCI 0x19a)"),
        (None, "ld r28, h3+108", "preload h3+108 (copied to h3+48 = metadata[3] at L3379)"),
        (None, "b.eq r8[27:26], 0x0, L_rx_hash_v2_nohash", "non-IP: clear hash-valid bits"),
        (None, "ld r25, h3+56", "DIP / IPv6 dip32"),
        (None, "ld r26, h3+60", "SIP / IPv6 sip32"),
        (None, "movi r6[24:16], 0x0", "clear h5 high bit"),
        (None, "add r6[23:16], r15[23:16], r14[14:8]", "h5 = L3 header"),
        (None, "clr r31", "zero proto scratch (fills r6->h5 gap)"),
        (None, "add r27, r25, r26", "symmetric DIP + SIP"),
        (None, "xor r25, r25, r26", "symmetric DIP ^ SIP"),
        (None, "[r8.27] ld r31[7:0], h5+9", "IPv4 protocol"),
        (None, "[r8.26] ld r31[7:0], h5+6", "IPv6 next header"),
        (None, "rotli r27, r27, 0xb", "rotl32(DIP + SIP, 11)"),
        (None, "movi r6[24:16], 0x0", "prep h5 for L4"),
        (None, "add r6[23:16], r15[23:16], r14[7:0]", "h5 = L4 header"),
        (None, "xor r25, r25, r27", "symmetric L3 mix (fills r6->h5 gap)"),
        (None, "b.eq r8[24:23], 0x0, L_rx_hash_v2_l3", "non-TCP/UDP -> L3 hash"),
        (None, "add r25, r25, r31", "mix IP protocol"),
        (None, "b.eq r14[7:0], 0x0, L_rx_hash_v2_l3_done", "zero L4 offset -> L3 hash"),
        (None, "b.ne r8[15:14], 0x0, L_rx_hash_v2_l3_done", "IP frag/options -> L3 hash"),
        (None, "ld r26, h5+0", "L4 {sport[31:16], dport[15:0]}"),
        (None, "movi r28[31:30], 0x2", "mark L4 hash valid BIT(31)=1 (fills ld r26 gap)"),
        (None, "mov.x r29[15:0], r26[31:16]", "sport"),
        (None, "mov.x r30[15:0], r26[15:0]", "dport"),
        (None, "nop", "RAW spacing for r30"),
        (None, "xor r31[15:0], r29[15:0], r30[15:0]", "symmetric sport ^ dport"),
        (None, "add r29[15:0], r29[15:0], r30[15:0]", "symmetric sport + dport"),
        (None, "mov r29[31:16], r31[15:0]", "pack {sport^dport, sport+dport}"),
        (None, "nop", "RAW spacing for r29"),
        (None, "xor r25, r25, r29", "mix symmetric L4 ports"),
        (None, "br L_rx_hash_v2_mix", "branch fills r25 gap before ARX mix"),
        ("L_rx_hash_v2_l3", "add r25, r25, r31", "mix IP protocol on L3 path"),
        ("L_rx_hash_v2_l3_done", "movi r28[31:30], 0x1", "mark L3 hash valid BIT(30)=1 (fills r25 gap)"),
        ("L_rx_hash_v2_mix", "rotli r26, r25, 0xd", "ARX step 1: rotl32(h, 13)"),
        (None, "nop", "RAW spacing for r26"),
        (None, "xor r25, r25, r26", "h ^= rotl32(h, 13)"),
        (None, "nop", "RAW spacing for r25"),
        (None, "rotli r26, r25, 0x5", "ARX step 2: rotl32(h, 5)"),
        (None, "nop", "RAW spacing for r26"),
        (None, "add r25, r25, r26", "h += rotl32(h, 5)"),
        (None, "nop", "RAW spacing for r25"),
        (None, "rotli r26, r25, 0x11", "ARX step 3: rotl32(h, 17)"),
        (None, "st h3+108, r28", "commit metadata[3] hash valid flags (fills r26 gap)"),
        (None, "xor r25, r25, r26", "h ^= rotl32(h, 17)"),
        (None, "clr r26", "zero ERAM #34 index scratch (fills r25 gap)"),
        (None, "b.ne r25, 0x0, L_rx_hash_v2_nz", "avoid literal zero hash"),
        (None, "movi r25[0], 0x1", "map 0 -> 1"),
        (None, "nop", "RAW spacing for r25"),
        ("L_rx_hash_v2_nz", "st h3+52, r25", "commit 32-bit flow hash -> desc->metadata[2]"),
        (None, "mov r26[2:0], r25[2:0]", "bucket fold bits [2:0]"),
        (None, "mov.x r27[2:0], r25[10:8]", "bucket fold bits [10:8]"),
        (None, "mov.x r29[2:0], r25[18:16]", "bucket fold bits [18:16] (fills r27 gap)"),
        (None, "xor r26[2:0], r26[2:0], r27[2:0]", "fold b0 ^ b1"),
        (None, "nop", "RAW spacing for r26"),
        (None, "xor r26[2:0], r26[2:0], r29[2:0]", "3-bit bucket 0..7"),
        (None, "b.eq r4[5:0], 0x0, L_rx_hash_v2_wan", "WAN (port 0) vs LAN (ports 1..5) (fills r26 gap)"),
        (None, "addi r26[5:0], r26[5:0], 0x18", "LAN ERAM #34 index 24..31"),
        (None, "br L_rx_hash_v2_lkup", "branch fills r26 gap before xmov"),
        ("L_rx_hash_v2_wan", "addi r26[5:0], r26[5:0], 0x10", "WAN ERAM #34 index 16..23"),
        (None, "nop", "RAW spacing for r26"),
        ("L_rx_hash_v2_lkup", "xmov idx[0..3], r26", "select ERAM #34 RSS slot"),
        (None, "lkup.idx s0, #34", "read 8-bucket RSS target CPU queue"),
        (None, "[!r32.31] br L_rx_hash_v2_fallback", "uninitialized slot -> parity fallback"),
        (None, "mov r16[8:0], r32[8:0]", "apply driver-configured CPU queue"),
        (None, "br L_rx_hash_v2_ret", "done"),
        ("L_rx_hash_v2_fallback", "b.eq r25[0], 0x0, L_rx_hash_v2_ret", "fallback parity 0 -> queue 1"),
        (None, "movi r16[8:0], 0x198", "fallback parity 1 -> queue 5"),
        (None, "br L_rx_hash_v2_ret", "done"),
        ("L_rx_hash_v2_nohash", "movi r28[31:30], 0x0", "clear L4/L3 hash valid bits on non-IP"),
        (None, "nop", "RAW spacing for r28"),
        (None, "st h3+108, r28", "commit cleared hash flags"),
        ("L_rx_hash_v2_ret", "b.eq r5[15:8], 0x0, L4212", "replayed orig PC 4196"),
        (None, f"br {ret_label}", "return to orig PC 4197"),
    ]
    prog.append_insns(_make_insns(stub_lines, origin_pass="rx_hash_v2"))
    prog.features["rx_hash_baked"] = True
    prog.features["rx_hash_ipv6_baked"] = True
    prog.features["rx_hash_metadata"] = True
    prog.features["rx_hash_rxfh_indir"] = True


def _prune_unreachable(prog: Program) -> int:
    """Compute exact CFG reachability from PC 0 + all trailer roots and delete dead words."""
    words, labels = prog.assemble()
    n = len(words)
    disp = set(npisa.dispatch_bases(words))

    roots: set[int] = {0}
    for rec in prog.trailer:
        if rec.target_label is not None:
            roots.add(labels[rec.target_label])

    visited: set[int] = set()
    stack = list(roots)
    while stack:
        pc = stack.pop()
        if pc in visited or not (0 <= pc < n):
            continue
        visited.add(pc)
        fmt, fields = npisa.decode(words[pc], pc)
        if fmt is None:
            continue
        for target in npisa.code_targets(fmt, fields):
            stack.append(target)
        reloc_lbl = prog.insns[pc].reloc_imm_label
        if reloc_lbl is not None and reloc_lbl in labels:
            stack.append(labels[reloc_lbl])
        if pc in disp:
            for slot in range(16):
                stack.append(pc + 6 + slot)
        txt = prog.insns[pc].text
        is_uncond_term = (
            txt.startswith("br ")
            or txt.startswith("loop ")
            or txt in ("ret", "send", "drop", "end")
            or txt.startswith("drop.err")
            or txt.startswith("jr ")
        )
        if not is_uncond_term:
            stack.append(pc + 1)

    dead = set(range(n)) - visited
    return prog.delete_indices(dead)


@register_pass(
    "trim_woe_fttr_dead",
    phase=2,
    description=(
        "Trim SK-D840N-absent WOE/FTTR ingress/egress checks, duplicate ingress mov/"
        "addi-0 no-ops, and all statically unreachable dead code via exact CFG DCE."
    ),
)
def pass_trim_woe_fttr_dead(prog: Program) -> None:
    # 1. Wire ingress: duplicate mov r8[0]/r8[2] (orig PC 4993..4994)
    idx_dup_rx = _find_contiguous_orig(
        prog,
        4993,
        [
            "mov r8[0], r32[13]",
            "mov r8[2], r32[12]",
        ],
    )
    prog.replace_range(idx_dup_rx, idx_dup_rx + 2, [])

    # 2. Wire ingress: no-op addi r0, 0x0 on unicast (orig PC 5002 & 5008)
    idx_5002 = _find_contiguous_orig(prog, 5002, ["b.eq r14[25:24], 0x0, L5008"])
    prog.insns[idx_5002].text = "b.eq r14[25:24], 0x0, L5009"
    prog.insns[idx_5002].origin_pass = "trim_woe_fttr_dead"
    idx_5008 = _find_contiguous_orig(prog, 5008, ["addi r0[15:0], r0[15:0], 0x0"])
    prog.insns[idx_5008].labels = [
        lbl for lbl in prog.insns[idx_5008].labels if lbl != "L5008"
    ]
    prog.replace_range(idx_5008, idx_5008 + 1, [])

    # 3. Wire ingress: FTTR check (orig PC 5030..5031) & WOE check (orig PC 5033..5034)
    idx_fttr_rx = _find_contiguous_orig(
        prog,
        5030,
        [
            "b.ne r4, r2[10:8], L5032",
            "[r8.3] br L303",
        ],
    )
    prog.replace_range(idx_fttr_rx, idx_fttr_rx + 2, [])

    idx_woe_rx = _find_contiguous_orig(
        prog,
        5033,
        [
            "b.lt r4[5:0], 0x10, L5035",
            "[r8.6] br L4769",
        ],
    )
    prog.replace_range(idx_woe_rx, idx_woe_rx + 2, [])

    # 4. CPU ingress: duplicate mov r8[0]/r8[2] (orig PC 5090..5091)
    idx_dup_tx = _find_contiguous_orig(
        prog,
        5090,
        [
            "mov r8[0], r32[13]",
            "mov r8[2], r32[12]",
        ],
    )
    prog.replace_range(idx_dup_tx, idx_dup_tx + 2, [])

    # 5. CPU ingress: WOE CPU-to-WiFi port > 0xf check (orig PC 5097..5118)
    idx_woe_tx = _find_contiguous_orig(
        prog,
        5097,
        [
            "nop",
            "clr r30",
            "nop",
            "ld r30, h3+108",
            "nop",
            "mov r31[5:0], r30[30:25]",
            "nop",
            "b.le r31[7:0], 0xf, L5119",
            "mov r4[5:0], r30[30:25]",
            "nop",
            "xmov idx[0..3], r4",
            "nop",
            "lkup.idx s0, #125",
            "mov r10, r35",
            "st h3+96, r34",
            "st h3+100, r33",
            "ld r20, h3+44",
            "nop",
            "mov r20[31:26], r4[5:0]",
            "nop",
            "st h3+44, r20",
            "br L5000",
        ],
    )
    prog.replace_range(idx_woe_tx, idx_woe_tx + 22, [])

    # 6. CPU ingress: no-op addi r0, 0x0 on unicast (orig PC 5121 & 5127)
    idx_5121 = _find_contiguous_orig(prog, 5121, ["b.eq r14[25:24], 0x0, L5127"])
    prog.insns[idx_5121].text = "b.eq r14[25:24], 0x0, L5128"
    prog.insns[idx_5121].origin_pass = "trim_woe_fttr_dead"
    idx_5127 = _find_contiguous_orig(prog, 5127, ["addi r0[15:0], r0[15:0], 0x0"])
    prog.insns[idx_5127].labels = [
        lbl for lbl in prog.insns[idx_5127].labels if lbl != "L5127"
    ]
    prog.replace_range(idx_5127, idx_5127 + 1, [])

    # 7. CPU ingress: FTTR check (orig PC 5136)
    idx_fttr_tx = _find_contiguous_orig(prog, 5136, ["[r8.3] br L297"])
    prog.replace_range(idx_fttr_tx, idx_fttr_tx + 1, [])

    # 8. Common egress: WOE ports 49 (0x31) / 50 (0x32) dispatch (orig PC 3429..3430)
    idx_woe_eg = _find_contiguous_orig(
        prog,
        3429,
        [
            "b.eq r20[7:0], 0x31, L142",
            "b.eq r20[7:0], 0x32, L142",
        ],
    )
    prog.replace_range(idx_woe_eg, idx_woe_eg + 2, [])

    # 9. Redirect WOE trailer PORT_FLOW ports 49 and 50 to standard ingress L4946.
    for rec in prog.trailer:
        if rec.kind == "port_flow" and rec.entry_index in (49, 50):
            rec.target_label = "L4946"

    # 10. Exact CFG dead-code elimination.
    removed = _prune_unreachable(prog)
    prog.features["woe_fttr_trimmed"] = True
    prog.features["dead_words_removed"] = removed


@register_pass(
    "schedule_hot_paths",
    phase=2,
    description=(
        "Eliminate RAW-hazard NOPs in ACL #164 IPv6 NAT (8 NOPs) and CPU-trap "
        "egress (3 NOPs) via provably-equivalent local instruction scheduling."
    ),
)
def pass_schedule_hot_paths(prog: Program) -> None:
    nops_saved = 0

    # 1. ACL #164 IPv6 SNAT (orig PC 883..908) & IPv6 DNAT (orig PC 921..946):
    # Interleave independent mov/st instructions into the 1-cycle csum->csum RAW bubbles.
    for start_pc, off0, off1 in [(883, 8, 16), (921, 24, 32)]:
        expected = [
            f"ld {{r20, r21}}, h5+{off0}",
            "mov r29, r41 {r=0x10000}",
            "mov r28[15:0], r20[31:16]",
            "mov r20[31:16], r40[15:0]",
            "csum r23[31:16], r23[31:16], r28[15:0], r28[31:16]",
            "nop",
            "csum r23[31:16], r23[31:16], r20[15:0], r20[31:16]",
            "mov r29[15:0], r21[31:16]",
            "mov r21[31:16], r41[15:0]",
            "csum r23[31:16], r23[31:16], r29[15:0], r29[31:16]",
            "nop",
            "csum r23[31:16], r23[31:16], r21[15:0], r21[31:16]",
            f"ld {{r20, r21}}, h5+{off1}",
            "mov r29, r43 {r=0x10000}",
            "mov r28[15:0], r20[31:16]",
            "mov r20[31:16], r42[15:0]",
            "csum r23[31:16], r23[31:16], r28[15:0], r28[31:16]",
            "nop",
            "csum r23[31:16], r23[31:16], r20[15:0], r20[31:16]",
            "mov r29[15:0], r21[31:16]",
            "mov r21[31:16], r43[15:0]",
            "csum r23[31:16], r23[31:16], r29[15:0], r29[31:16]",
            "nop",
            "csum r23[31:16], r23[31:16], r21[15:0], r21[31:16]",
            f"st h5+{off0}, {{r40, r41}}",
            f"st h5+{off1}, {{r42, r43}}",
        ]
        idx = _find_contiguous_orig(prog, start_pc, expected)
        scheduled = [
            f"ld {{r20, r21}}, h5+{off0}",
            "mov r29, r41 {r=0x10000}",
            "mov r28[15:0], r20[31:16]",
            "mov r20[31:16], r40[15:0]",
            "csum r23[31:16], r23[31:16], r28[15:0], r28[31:16]",
            "mov r29[15:0], r21[31:16]",
            "csum r23[31:16], r23[31:16], r20[15:0], r20[31:16]",
            "mov r21[31:16], r41[15:0]",
            "csum r23[31:16], r23[31:16], r29[15:0], r29[31:16]",
            f"st h5+{off0}, {{r40, r41}}",
            "csum r23[31:16], r23[31:16], r21[15:0], r21[31:16]",
            f"ld {{r20, r21}}, h5+{off1}",
            "mov r29, r43 {r=0x10000}",
            "mov r28[15:0], r20[31:16]",
            "mov r20[31:16], r42[15:0]",
            "csum r23[31:16], r23[31:16], r28[15:0], r28[31:16]",
            "mov r29[15:0], r21[31:16]",
            "csum r23[31:16], r23[31:16], r20[15:0], r20[31:16]",
            "mov r21[31:16], r43[15:0]",
            "csum r23[31:16], r23[31:16], r29[15:0], r29[31:16]",
            f"st h5+{off1}, {{r42, r43}}",
            "csum r23[31:16], r23[31:16], r21[15:0], r21[31:16]",
        ]
        prog.replace_range(
            idx,
            idx + len(expected),
            _make_insns(
                [(None, t, "scheduled IPv6 NAT") for t in scheduled],
                origin_pass="schedule_hot_paths",
                first_orig_pc=start_pc,
            ),
        )
        nops_saved += 4

    # 2. CPU-trap convergence blocks (orig PC 4206..4210, 4217..4221, 4230..4234):
    # Move independent descriptor store into the 1-cycle r25 RAW bubble before st h3+60.
    for start_pc, store_insn in [
        (4206, "st h3+32, r27"),
        (4217, "st h3+20, r26"),
        (4230, "st h3+20, r26"),
    ]:
        expected = [
            store_insn,
            "mov.x r25[15:0], r16[31:16]",
            "[r8.5] mov r25[16], r8[5]",
            "nop",
            "st h3+60, r25",
        ]
        idx = _find_contiguous_orig(prog, start_pc, expected)
        scheduled = [
            "mov.x r25[15:0], r16[31:16]",
            "[r8.5] mov r25[16], r8[5]",
            store_insn,
            "st h3+60, r25",
        ]
        prog.replace_range(
            idx,
            idx + len(expected),
            _make_insns(
                [(None, t, "scheduled CPU-trap h3 store") for t in scheduled],
                origin_pass="schedule_hot_paths",
                first_orig_pc=start_pc,
            ),
        )
        nops_saved += 1

    prog.features["nops_scheduled"] = nops_saved


@register_pass(
    "strip_debug_stats",
    phase=2,
    default_enabled=False,
    description=(
        "Opt-in A/B benchmark pass: skip normal-path #48/#47/#46 port statistics on "
        "wire ingress, CPU ingress, and common egress while keeping #49 flowtable "
        "stats, #252 policers, and h3+48 metadata copy intact."
    ),
)
def pass_strip_debug_stats(prog: Program) -> None:
    # 1. Wire ingress port stats: L5000 .. L5029 -> branch directly to L5030 (or L5032 if trimmed).
    idx_5000 = prog.find_label("L5000")
    target_after_rx = "L5030" if "L5030" in prog.label_map() else "L5032"
    prog.insert_before(
        idx_5000,
        [
            Insn(
                text=f"br {target_after_rx}",
                comment="strip_debug_stats: skip wire ingress #48/#46 stats",
                origin_pass="strip_debug_stats",
            )
        ],
        move_labels=True,
    )

    # 2. CPU ingress port stats: L5119 .. L5135 -> branch directly to orig PC 5136 or 5137.
    idx_5119 = prog.find_label("L5119")
    try:
        idx_tx_next = prog.find_orig_pc(5136)
    except KeyError:
        idx_tx_next = prog.find_orig_pc(5137)
    lbl_tx_next = prog.ensure_label(idx_tx_next, "L_strip_tx_after_stat")
    prog.insert_before(
        idx_5119,
        [
            Insn(
                text=f"br {lbl_tx_next}",
                comment="strip_debug_stats: skip CPU ingress #48 stats",
                origin_pass="strip_debug_stats",
            )
        ],
        move_labels=True,
    )

    # 3. Common egress PON mux #47 (orig PC 3365..3378 -> L3379) and #48/#46 (orig PC 3380..3409 -> L3410).
    # Keep L3379 (`cp h3+48, h3+108, 4`) intact so RX-Hash metadata[3] and CPU TX metadata work!
    idx_3365 = prog.find_orig_pc(3365)
    prog.insert_before(
        idx_3365,
        [
            Insn(
                text="br L3379",
                comment="strip_debug_stats: skip egress PON mux #47 stats",
                origin_pass="strip_debug_stats",
            )
        ],
        move_labels=True,
    )

    idx_3380 = prog.find_orig_pc(3380)
    prog.insert_before(
        idx_3380,
        [
            Insn(
                text="br L3410",
                comment="strip_debug_stats: skip egress #48/#46 port stats (preserve L3379 cp)",
                origin_pass="strip_debug_stats",
            )
        ],
        move_labels=True,
    )

    # Prune the now-unreachable stat blocks cleanly.
    _prune_unreachable(prog)
    prog.features["strip_debug_stats"] = True
