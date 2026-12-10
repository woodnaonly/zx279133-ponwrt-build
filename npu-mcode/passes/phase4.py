# SPDX-License-Identifier: GPL-2.0-only
"""Phase 4 passes: ACL #164 DSCP/ECN fidelity and hardened DUP 1 mirror entry."""

from __future__ import annotations

from ..ir import Insn, Program
from . import register_pass
from .phase2 import _find_contiguous_orig, _make_insns


@register_pass(
    "acl164_dscp_ecn",
    phase=4,
    description=(
        "Unify ACL #164 IPv4/IPv6 DSCP/ToS remarking using r32.8 (dscp_ecn_en): "
        "r32.8=0 preserves ECN on both IPv4 and IPv6 (6-bit DSCP in r35[13:8]); "
        "r32.8=1 rewrites all 8 ToS/TC bits (r35[13:6]) with exact IPv4 csum update."
    ),
)
def pass_acl164_dscp_ecn(prog: Program) -> None:
    # 1. IPv4 DSCP/ToS remarking (orig PC 2318..2324)
    idx_v4 = _find_contiguous_orig(
        prog,
        2318,
        [
            "ld r20[31:16], h5+0",
            "ld r20[15:0], h5+0",
            "mov r20[23:18], r35[13:8]",
            "nop",
            "csum r22[15:0], r22[15:0], r20[15:0], r20[31:16]",
            "st h5+1, r20[23:16]",
            "br L811",
        ],
    )
    prog.replace_range(
        idx_v4,
        idx_v4 + 7,
        _make_insns(
            [
                (None, "ld r20[31:16], h5+0", "load new-copy ver/ihl/tos"),
                (None, "ld r20[15:0], h5+0", "load old-copy ver/ihl/tos"),
                (None, "[r32.8] br L_acl164_dscp_v4_full", "r32.8=1: full 8-bit ToS (DSCP+ECN)"),
                (None, "mov r20[23:18], r35[13:8]", "r32.8=0: 6-bit DSCP only, preserve ECN"),
                (None, "br L_acl164_dscp_v4_csum", "branch fills r20 RAW gap"),
                ("L_acl164_dscp_v4_full", "mov r20[23:16], r35[13:6]", "rewrite full 8-bit ToS including ECN"),
                (None, "nop", "RAW spacing for r20 before csum"),
                ("L_acl164_dscp_v4_csum", "csum r22[15:0], r22[15:0], r20[15:0], r20[31:16]", "incremental IPv4 hdr checksum"),
                (None, "st h5+1, r20[23:16]", "write updated IPv4 ToS byte"),
                (None, "br L811", "return to IPv4 checksum store"),
            ],
            origin_pass="acl164_dscp_ecn",
            first_orig_pc=2318,
        ),
    )

    # 2. IPv6 DSCP/Traffic-Class remarking (orig PC 2341..2345)
    idx_v6 = _find_contiguous_orig(
        prog,
        2341,
        [
            "ld r20[31:16], h5+0",
            "mov r20[27:20], r35[13:6]",
            "nop",
            "st h5+0, r20[31:16]",
            "br L956",
        ],
    )
    prog.replace_range(
        idx_v6,
        idx_v6 + 5,
        _make_insns(
            [
                (None, "ld r20[31:16], h5+0", "load IPv6 ver/tc/flow[19:16]"),
                (None, "[r32.8] br L_acl164_dscp_v6_full", "r32.8=1: full 8-bit TC (DSCP+ECN)"),
                (None, "mov r20[27:22], r35[13:8]", "r32.8=0: 6-bit DSCP only, preserve ECN"),
                (None, "br L_acl164_dscp_v6_st", "branch fills r20 RAW gap"),
                ("L_acl164_dscp_v6_full", "mov r20[27:20], r35[13:6]", "rewrite full 8-bit TC including ECN"),
                (None, "nop", "RAW spacing for r20 before store"),
                ("L_acl164_dscp_v6_st", "st h5+0, r20[31:16]", "write updated IPv6 TC field"),
                (None, "br L956", "return to IPv6 L4 checksum store"),
            ],
            origin_pass="acl164_dscp_ecn",
            first_orig_pc=2341,
        ),
    )

    prog.features["acl164_dscp_ecn"] = True


@register_pass(
    "dup_mirror_safe",
    phase=4,
    description=(
        "Harden DUP 1 hardware port-mirror clone entry (orig PC 3166..3178): "
        "initialize r5/r8/r14[25:24] deterministically and load CPU base queue "
        "from ERAM #34[0] when mirroring to CPU port 15 (0xf)."
    ),
)
def pass_dup_mirror_safe(prog: Program) -> None:
    idx_dup1 = _find_contiguous_orig(
        prog,
        3166,
        [
            "ld {r20, r21}, h3+20",
            "movi r5[31:24], 0x0",
            "movi r8[7], 0x0",
            "mov r20[7:2], r21[21:16]",
            "mov r5[29:24], r21[21:16]",
            "st h3+20, {r20, r21}",
            "ld r21, h3+8",
            "ld r20, h3+32",
            "movi r21[15:7], 0x0",
            "mov r15[13:0], r20[31:18]",
            "st h3+8, r21",
            "b.eq r5[31:24], 0xf, L4170",
            "br L3356",
        ],
    )
    prog.replace_range(
        idx_dup1,
        idx_dup1 + 13,
        _make_insns(
            [
                (None, "clr r5", "clear r5[31:24] and r5[15:8] for deterministic L3356 direct TX"),
                (None, "clr r8", "clear r8 (r8.7=0; r8[27:26]=0 keeps CPU rx_hash_v2 safe)"),
                (None, "ld {r20, r21}, h3+20", "load out_port word and h3+24 capture_port"),
                (None, "ld r22, h3+36", "load cast flags for accurate #48 egress stats"),
                (None, "mov r20[7:2], r21[21:16]", "set h3+20[7:2] = capture_port"),
                (None, "mov r5[29:24], r21[21:16]", "set r5[29:24] = capture_port"),
                (None, "mov r14[25:24], r22[13:12]", "restore da_cast (0=UC, 1=MC, 2=BC)"),
                (None, "st h3+20, {r20, r21}", "commit capture_port to descriptor"),
                (None, "ld r21, h3+8", "load queue descriptor word"),
                (None, "ld r20, h3+32", "load packet length word"),
                (None, "movi r21[15:7], 0x0", "default physical capture port queue 0"),
                (None, "mov r15[13:0], r20[31:18]", "restore packet length"),
                (None, "st h3+8, r21", "commit default queue"),
                (None, "b.eq r5[31:24], 0xf, L_dup1_cpu", "CPU port 15 mirror needs #34[0] queue base"),
                (None, "br L3356", "direct TX out physical capture port (bypasses L604)"),
                ("L_dup1_cpu", "clr r16", "CPU mirror sub-queue 0"),
                (None, "clr r18", "clear r18 before loading CPU base queue"),
                (None, "xmovi idx[0..3], 0x0", "select ERAM #34[0] global config"),
                (None, "lkup.idx s0, #34", "load CPU base queue ID (0x194)"),
                (None, "mov r18[24:16], r32[25:17]", "seed r18[24:16] = CPU base queue for L4170"),
                (None, "br L4170", "deliver mirrored frame to CPU via L4170"),
            ],
            origin_pass="dup_mirror_safe",
            first_orig_pc=3166,
        ),
    )

    prog.features["dup_mirror_safe"] = True
