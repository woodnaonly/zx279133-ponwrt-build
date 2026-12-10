# SPDX-License-Identifier: GPL-2.0-only
"""Phase 4 passes: ACL #164 DSCP/ECN fidelity, DUP 1 mirror safety, 6rd decap
L4 offset fix, and hardened L2 multicast DUP 2 snooping."""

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


@register_pass(
    "fix_6rd_decap_l4_off",
    phase=4,
    description=(
        "Fix stock 6rd (IPv6-in-IPv4) decap L4 offset bug at orig PC 1099: "
        "add pkt_off (r15[23:16]) to r14[7:0] before loading inner IPv6 L4 "
        "ports into the ACL #164 lookup key."
    ),
)
def pass_fix_6rd_decap_l4_off(prog: Program) -> None:
    """Fix missing r15[23:16] base addition at orig PC 1099 (6rd decap).

    Stock orig PC 1098..1101:
        1098 kld key[16..17], h3+52
        1099 mov r6[23:16], r14[7:0]         ; BUG: omits pkt_off (r15[23:16])!
        1100 movi.x r11[2], 0x1
        1101 movi r11[1], 0x1

    At L1110 (`kld key[20..23], h5+0`), h5 uses r6[23:16] as the absolute
    packet-buffer offset. Stock PC 1099 wrote only relative L4 offset r14[7:0]
    (~0x4a inside h3 metadata) instead of r15[23:16] + r14[7:0] (~0xca),
    corrupting the extracted L4 sport/dport for every 6rd decapsulated packet.
    Replacing it with `add r6[23:16], r15[23:16], r14[7:0]` matches L710 and
    L1076 with zero size or hazard impact.
    """
    idx = _find_contiguous_orig(
        prog,
        1098,
        [
            "kld key[16..17], h3+52",
            "mov r6[23:16], r14[7:0]",
            "movi.x r11[2], 0x1",
            "movi r11[1], 0x1",
        ],
    )
    prog.replace_insn(
        idx + 1,
        [
            Insn(
                text="add r6[23:16], r15[23:16], r14[7:0]",
                orig_pc=1099,
                origin_pass="fix_6rd_decap_l4_off",
                comment="fix 6rd decap h5 = pkt_off + inner_l4_off",
            ),
        ],
    )
    prog.features["fix_6rd_decap_l4_off"] = True


@register_pass(
    "mcast_dup2_snooping",
    phase=4,
    description=(
        "Enable safe Linux-DSA L2 multicast hardware replication via Hash #53 "
        "(keyed by {dmac[0..5], vid}) and DUP 2 / ERAM #31: unregistered groups "
        "fall back to L129 flood-to-CPU instead of dropping, and every "
        "replicated branch enforces hairpin drop, CPU L701 delivery, and ERAM #27."
    ),
)
def pass_mcast_dup2_snooping(prog: Program) -> None:
    """Re-key Hash #53 to L2 {dmac[0..5], vid} and harden DUP 2 replication.

    Stock L0..L16 problems on a general-purpose Linux DSA router:
      1. Stock L1..L6 builds a 32-bit L3 IP key ({ver, vid, h3+56}), whereas
         Linux bridge/DSA switchdev_obj_port_mdb supplies L2 multicast DMAC +
         VID (6B DMAC + 2B VID = 8B, matching #50).
      2. Stock L8 (`[r32.31] br L59`) and L11 (`b.eq r27[7:0], 0x0, L59`)
         DROP unregistered multicast (mDNS, SSDP, IGMP/MLD, NDP, OSPF) whenever
         port snooping (r10.26 == 0) is enabled.
      3. Stock L16 and L3336 branch into unused #54 source-filter/VLAN table
         (`L17`), bypassing CPU port 15 routing (`L701`) and CPU hairpin checks.

    Fix:
      - Key #53 by {dmac[0..5], vid[15:0]} (using r17[27:16] when r8.0 == 1).
      - Route #53 miss and empty port-count to L129 (normal flood-to-CPU).
      - Route all #53 hits (single-port L16, DUP 2 clone L3336, and loopback
        recirculated L3534) to L_mcast_dup2_out:
            b.eq r4[7:0], r5[31:24], L5157   ; drop src == dst hairpin
            b.eq r5[31:24], r17[15:8], L701  ; CPU port 15 -> L701 -> L4170
            br L5144                         ; UNI/PON -> #27 isolation + HW TX
    """
    idx_mcast = _find_contiguous_orig(
        prog,
        0,
        [
            "[r10.26] br L129",
            "clr r30",
            "[r8.0] mov r30[27:16], r17[27:16]",
            "[r8.27] movi r30[31:28], 0x4",
            "[r8.26] movi r30[31:28], 0x6",
            "kld key[4..7], h3+56",
            "kmov key[0..3], r30",
            "lkup.hash s0, #53",
            "[r32.31] br L59",
            "mov.x r27[5:0], r32[8:3]",
            "mov.x r28[15:0], r32[24:9]",
            "b.eq r27[7:0], 0x0, L59",
            "b.eq r27[7:0], 0x1, L15",
            "[r8.31] br L3236",
            "b.lt r15[23:16], 0x80, L3236",
            "call L3211",
            "br L17",
        ],
    )
    prog.replace_range(
        idx_mcast,
        idx_mcast + 15,
        _make_insns(
            [
                (None, "[r10.26] br L129", "snooping disabled -> normal flood-to-CPU"),
                (None, "clr r30", "zero VID register"),
                (None, "[r8.0] mov r30[11:0], r17[27:16]", "12-bit outer VID (0 when untagged)"),
                (None, "kld key[0..5], h1+0", "6-byte L2 multicast DMAC (fills r30 RAW gap)"),
                (None, "kmov key[6..7], r30[15:0]", "2-byte VID (matches #50 key layout)"),
                (None, "lkup.hash s0, #53", "lookup L2 multicast group in ZCAM #53"),
                (None, "[r32.31] br L129", "miss -> flood-to-CPU (never drop unknown MC)"),
                (None, "mov.x r27[5:0], r32[8:3]", "member port count (1..63)"),
                (None, "mov.x r28[15:0], r32[24:9]", "ERAM #31 group_id base (8192 + idx*64)"),
                (None, "b.eq r27[7:0], 0x0, L129", "empty group -> flood-to-CPU"),
                (None, "b.eq r27[7:0], 0x1, L15", "single member: skip dup 2"),
                (None, "[r8.31] br L3236", "recirculate if already in dup context"),
                (None, "b.lt r15[23:16], 0x80, L3236", "recirculate if headroom < 128B"),
            ],
            origin_pass="mcast_dup2_snooping",
            first_orig_pc=0,
        ),
    )

    idx_l15 = prog.find_label("L15")
    prog.replace_range(
        idx_l15,
        idx_l15 + 2,
        _make_insns(
            [
                (None, "call L3211", "fetch member 0 from #31; trigger dup 2 if N>=2"),
                ("L_mcast_dup2_out", "b.eq r4[7:0], r5[31:24], L5157", "drop src==dst hairpin"),
                (None, "b.eq r5[31:24], 0xf, L_mcast_cpu", "CPU port 15 -> queue 0x194 + rx_hash_v2"),
                (None, "br L5144", "UNI/PON port -> #27 isolation + HW TX"),
            ],
            origin_pass="mcast_dup2_snooping",
            first_orig_pc=15,
        ),
    )

    # #53 miss -> L129 flood-to-CPU tail (orig PC 139): route CPU port 15 via
    # L_mcast_cpu so unregistered multicast (mDNS/SSDP/NDP/OSPF) gets valid
    # CPU queue 0x194 and rx_hash_v2 instead of falling into L5144 queue 0.
    idx_l139 = _find_contiguous_orig(
        prog,
        139,
        [
            "b.eq r4[7:0], r17[15:8], L701",
            "b.eq r5[31:24], r17[15:8], L701",
            "br L5144",
        ],
    )
    prog.insert_before(
        idx_l139,
        _make_insns(
            [
                (None, "b.eq r5[31:24], 0xf, L_mcast_cpu", "flood-to-CPU port 15 -> queue 0x194 + rx_hash_v2"),
            ],
            origin_pass="mcast_dup2_snooping",
        ),
        move_labels=True,
    )

    # DUP 2 clone entry tail (orig PC 3335..3337): skip unused #54 (L17).
    idx_dup2 = _find_contiguous_orig(
        prog,
        3335,
        [
            "b.ne r14[31:24], 0x1, L689",
            "[!r10.26] call L17",
            "br L689",
        ],
    )
    prog.replace_range(
        idx_dup2,
        idx_dup2 + 3,
        _make_insns(
            [
                (None, "b.ne r14[31:24], 0x1, L689", "non-multicast flood clone -> L689"),
                (None, "[!r10.26] br L_mcast_dup2_out", "snooped MC clone -> hairpin/CPU/#27"),
                (None, "br L689", "unsnooped MC flood clone -> L689"),
            ],
            origin_pass="mcast_dup2_snooping",
            first_orig_pc=3335,
        ),
    )

    # Loopback-recirculated DUP 2 entry tail (orig PC 3533..3534).
    idx_loop = _find_contiguous_orig(
        prog,
        3533,
        [
            "call L3211",
            "br L689",
        ],
    )
    prog.replace_range(
        idx_loop,
        idx_loop + 2,
        _make_insns(
            [
                (None, "call L3211", "fetch member 0 from #31; trigger dup 2 if N>=2"),
                (None, "b.ne r14[31:24], 0x1, L689", "non-multicast flood -> L689"),
                (None, "[!r10.26] br L_mcast_dup2_out", "snooped MC -> hairpin/CPU/#27"),
                (None, "br L689", "unsnooped MC flood -> L689"),
            ],
            origin_pass="mcast_dup2_snooping",
            first_orig_pc=3533,
        ),
    )

    # Out-of-line CPU delivery stub: select CPU data queue offset 1 (0x193 + 1
    # = 0x194) and enter L4170 so rx_hash_v2 computes metadata[2..3] and steers
    # to 0x194/0x198 via ERAM #34 RSS table.  L4170 writes r18[15:0] before
    # L4171 reads r16[8:0], giving 2-cycle spacing (0 RAW hazard).
    prog.append_insns(
        _make_insns(
            [
                ("L_mcast_cpu", "movi r16[15:0], 0x1", "CPU data queue offset 1 -> 0x194"),
                (None, "br L4170", "enter L4170 -> rx_hash_v2 -> L604 -> IDM"),
            ],
            origin_pass="mcast_dup2_snooping",
        )
    )

    prog.features["mcast_dup2_snooping"] = True
