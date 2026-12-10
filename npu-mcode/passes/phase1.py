# SPDX-License-Identifier: GPL-2.0-only
"""Phase 1 microcode passes: baseline parity baked into custom dynamic build."""

from __future__ import annotations

import zlib

from ..ir import Insn, Program
from . import register_pass

# Phase 1 custom version major: bumps high nibble from stock 0x10108 to 0x20108
# so boot logs immediately distinguish custom-assembled microcode from stock.
CUSTOM_VERSION_MAJOR = 0x20108


@register_pass(
    "acl164_l2_isolate_bypass",
    phase=1,
    description=(
        "Bake ACL #164 L2-isolation bypass directly into main program "
        "(orig PC 857: br L5144 -> br L2547), retiring cold-load hot-patching."
    ),
)
def pass_acl164_l2_isolate_bypass(prog: Program) -> None:
    idx = prog.find_orig_pc(857)
    insn = prog.insns[idx]
    if insn.text != "br L5144":
        raise ValueError(
            f"unexpected instruction at orig PC 857: {insn.text!r} != 'br L5144'"
        )
    target_idx = prog.find_orig_pc(2547)
    target_label = prog.ensure_label(target_idx, "L2547")
    prog.replace_insn(
        idx,
        [
            Insn(
                text=f"br {target_label}",
                orig_pc=857,
                comment="ACL #164 L3 hit bypasses L2 ERAM 0x1b port isolation",
                origin_pass="acl164_l2_isolate_bypass",
            )
        ],
    )
    prog.features["acl164_l2_isolate_bypass"] = True


@register_pass(
    "rx_hash_onu_baseline",
    phase=1,
    description=(
        "Bake guarded 2-queue IPv4/IPv6 TCP/UDP ONU RX-hash subroutine into "
        "the assembled main stream (hooking orig PC 4196), retiring cold-load "
        "zx279133-rx-hash-onu.h injection while preserving Phase 1 parity."
    ),
)
def pass_rx_hash_onu_baseline(prog: Program) -> None:
    hook_idx = prog.find_orig_pc(4196)
    hook_insn = prog.insns[hook_idx]
    expected = "b.eq r5[15:8], 0x0, L4212"
    if hook_insn.text != expected:
        raise ValueError(
            f"unexpected instruction at orig PC 4196: {hook_insn.text!r} != {expected!r}"
        )

    # Ensure the fallthrough instruction right after orig PC 4196 has a label so
    # the subroutine can branch back regardless of PC relocation.
    ret_idx = prog.find_orig_pc(4197)
    ret_label = prog.ensure_label(ret_idx, "L4197")

    # Replace orig PC 4196 with an unconditional branch to our appended stub.
    prog.replace_insn(
        hook_idx,
        [
            Insn(
                text="br L_rx_hash_onu",
                orig_pc=4196,
                comment="hook CPU-trap convergence to baked ONU RX-hash stub",
                origin_pass="rx_hash_onu_baseline",
            )
        ],
    )

    # Guarded 2-queue symmetric IPv4/IPv6 TCP/UDP RX-hash subroutine (queues
    # 1=0x194 / 5=0x198). Uses only dead scratch r25/r26 and h5 (r6[24:16]).
    stub_lines = [
        ("L_rx_hash_onu", "b.eq r8[27:26], 0x0, L_rx_hash_onu_done", "IPv4 or IPv6 only"),
        (None, "b.eq r8[24:23], 0x0, L_rx_hash_onu_done", "TCP or UDP only"),
        (None, "b.ne r16[8:0], 0x194, L_rx_hash_onu_done", "normal CPU queue 1 only"),
        (None, "b.eq r14[7:0], 0x0, L_rx_hash_onu_done", "non-zero L4 offset"),
        (None, "movi r6[24:16], 0x0", "clear h5 high bit"),
        (None, "ld r25, h3+56", "DIP / IPv6 dip32"),
        (None, "add r6[23:16], r15[23:16], r14[7:0]", "h5 = L4 header"),
        (None, "ld r26, h3+60", "SIP / IPv6 sip32"),
        (None, "nop", "RAW spacing for r26"),
        (None, "xor r25, r25, r26", "symmetric DIP ^ SIP"),
        (None, "nop", "RAW spacing"),
        (None, "ld r26, h5+0", "L4 sport:dport"),
        (None, "nop", "RAW spacing for r26"),
        (None, "xor r25, r25, r26", "mix L4 ports"),
        (None, "nop", "RAW spacing"),
        (None, "mov.x r26[15:0], r25[31:16]", "fold 32 -> 16"),
        (None, "nop", ""),
        (None, "xor r25, r25, r26", ""),
        (None, "nop", ""),
        (None, "mov.x r26[7:0], r25[15:8]", "fold 16 -> 8"),
        (None, "nop", ""),
        (None, "xor r25, r25, r26", ""),
        (None, "nop", ""),
        (None, "mov.x r26[3:0], r25[7:4]", "fold 8 -> 4"),
        (None, "nop", ""),
        (None, "xor r25, r25, r26", ""),
        (None, "nop", ""),
        (None, "mov.x r26[1:0], r25[3:2]", "fold 4 -> 2"),
        (None, "nop", ""),
        (None, "xor r25, r25, r26", ""),
        (None, "nop", ""),
        (None, "mov.x r26[0], r25[1]", "fold 2 -> 1"),
        (None, "nop", ""),
        (None, "xor r25, r25, r26", ""),
        (None, "nop", ""),
        (None, "b.eq r25[0], 0x0, L_rx_hash_onu_done", "parity 0 -> queue 1 (CPU0)"),
        (None, "movi r16[8:0], 0x198", "parity 1 -> queue 5 (CPU1)"),
        ("L_rx_hash_onu_done", "b.eq r5[15:8], 0x0, L4212", "replayed orig PC 4196"),
        (None, f"br {ret_label}", "return to orig PC 4197"),
    ]
    prog.append_insns(
        [
            Insn(
                text=text,
                labels=[lbl] if lbl else [],
                comment=comment,
                origin_pass="rx_hash_onu_baseline",
            )
            for lbl, text, comment in stub_lines
        ]
    )
    prog.features["rx_hash_baked"] = True
    prog.features["rx_hash_ipv6_baked"] = True
    prog.features["rx_hash_metadata"] = False
    prog.features["rx_hash_rxfh_indir"] = False


@register_pass(
    "version_tag",
    phase=1,
    description=(
        "Stamp custom microcode version tag (0x20108.<deterministic-minor>) "
        "in trailer 0xaaaaaaaa so dmesg distinguishes custom builds from stock."
    ),
)
def pass_version_tag(prog: Program) -> None:
    prog.version_major = CUSTOM_VERSION_MAJOR
    # Deterministic minor derived from the ordered list of previously applied passes.
    sig = ",".join(prog.applied_passes).encode("utf-8")
    prog.version_minor = (zlib.crc32(sig) & 0xFFFFFFFF) or 1
    prog.features["custom_version_major"] = prog.version_major
    prog.features["custom_version_minor"] = prog.version_minor
