# SPDX-License-Identifier: GPL-2.0-only
"""Phase 3 PPU microcode passes: L2 UNI<->UNI hardware bridging safety & cleanup.

Notes on Phase 3B (RX/TX hardware checksum offload):
  Empirical verification on live SK-D840N silicon + vendor np_133.ko
  (dump_desc_rx / dump_desc_tx / idm_init / idm_net_lan_tx_direct) proved:
    - Full 128B h3[0..127] diff across good vs corrupted UDP checksums (100B
      and 400B) shows zero checksum-status bits in SPA pre-header h3.
    - IDM RX descriptor length_flags BIT(22) (checksum_correct) stays 0 on
      both valid and corrupted frames, with IDM+0x0000 bit 13 both 0 and 1.
    - IDM TX descriptor sweep across all combinations of BIT(15) checksum_en,
      BIT(30) ipv4_ipv6_flag, BIT(31) tcp_udp_flag, l3/l4 offset shifts,
      zero vs pseudo-header seed, tx_selector 0x0f vs 0x00, and IDM+0x0000
      bit 13 produced 0/36 valid wire checksums (field untouched).
  Therefore, RX CHECKSUM_NONE and TX zx279133_tx_hw_csum=0 MUST remain intact
  for zero-false-positive packet integrity, and no bogus csum flags are emitted.
"""

from __future__ import annotations

from .. import ir
from ..ir import Insn, Program
from . import register_pass
from .phase2 import _find_contiguous_orig, _make_insns


@register_pass(
    "l2_uni_bridge",
    phase=3,
    description=(
        "Unconditionally enforce ERAM #27 port-isolation and same-port hairpin "
        "matrix on the L2 UNI<->UNI forwarding path (orig PC 5144..5156), "
        "removing the stock [!r10.27] bypass and 3 RAW-hazard NOPs."
    ),
)
def pass_l2_uni_bridge(prog: Program) -> None:
    """Harden and schedule the L2 UNI<->UNI forwarding tail at L5144.

    Stock L5144..L5156:
        5144 L5144    ld r21, h3+20
        5145          nop
        5146          mov r21[7:2], r5[29:24]
        5147          nop
        5148          st h3+20, r21
        5149          [!r10.27] br L2547          ; BUG: skips #27 diagonal!
        5150          mov.x r20[11:6], r5[29:24]
        5151          mov r20[5:0], r4[5:0]
        5152          nop
        5153          xmov idx[0..3], r20
        5154          lkup.idx s1, #27
        5155          [r36.31] br L5157
        5156          br L2547

    When no ports are isolated (isolated_ppu_mask == 0 && br_isolated == 0),
    r10.27 is 0, so stock PC 5149 skipped ERAM #27 altogether -- including its
    initialized diagonal (src == dst = 1), permitting same-port L2 hairpin
    reflection once #50 holds active DSA bridge FDB entries.

    Removing PC 5149 makes ERAM #27 enforcement unconditional for every L2
    UNI<->UNI frame (dropping src == dst hairpins, BR_ISOLATED pairs, and
    standalone/WAN2 cross-domain frames) while interleaving r20 construction
    into the two h3+20 RAW slots to save 3 NOPs. ACL #164 L3 routed flows
    continue to bypass L5144..L5165 via Phase 1 acl164_l2_isolate_bypass.
    """
    idx = _find_contiguous_orig(
        prog,
        5144,
        [
            "ld r21, h3+20",
            "nop",
            "mov r21[7:2], r5[29:24]",
            "nop",
            "st h3+20, r21",
            "[!r10.27] br L2547",
            "mov.x r20[11:6], r5[29:24]",
            "mov r20[5:0], r4[5:0]",
            "nop",
            "xmov idx[0..3], r20",
            "lkup.idx s1, #27",
            "[r36.31] br L5157",
            "br L2547",
        ],
    )
    prog.replace_range(
        idx,
        idx + 13,
        _make_insns(
            [
                (None, "ld r21, h3+20", "load output-port descriptor word"),
                (None, "mov.x r20[11:6], r5[29:24]", "ERAM #27 dst_port (fills r21 RAW gap)"),
                (None, "mov r21[7:2], r5[29:24]", "write L2 out_port into h3+20[7:2]"),
                (None, "mov r20[5:0], r4[5:0]", "ERAM #27 src_port (fills r21 RAW gap)"),
                (None, "st h3+20, r21", "commit out_port (fills r20 RAW gap)"),
                (None, "xmov idx[0..3], r20", "index = (dst_port << 6) | src_port"),
                (None, "lkup.idx s1, #27", "unconditionally enforce #27 isolation + diagonal"),
                (None, "[r36.31] br L5157", "drop isolated pair or same-port hairpin"),
                (None, "br L2547", "hardware L2 UNI<->UNI forward"),
            ],
            origin_pass="l2_uni_bridge",
            first_orig_pc=5144,
        ),
    )
    prog.features["l2_uni_bridge"] = True
