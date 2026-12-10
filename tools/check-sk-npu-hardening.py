#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check the ZX279133 NPU hardening invariants (C-01..C-27) on a kernel tree.

Every check reads the prepared kernel tree that is about to be compiled and
verifies a specific datapath, ACL #164, PON SerDes, 9132 switch, DTS or
debugfs hardening invariant inside the target C function body (after
stripping comments so commented-out code cannot satisfy a check).

Usage:
  check-sk-npu-hardening.py --tree TREE [--repo REPO]
"""
import argparse
import hashlib
import os
import re
import sys
from pathlib import Path

ZTE_ETH = "drivers/net/ethernet/zte"
PON_SERDES_C = "drivers/phy/zte/phy-zx279133-pon-serdes.c"
PON_SERDES_H = "include/linux/phy/phy-zx279133-pon.h"
BOARD_DTS = "arch/arm64/boot/dts/zte/zx279133-sk-d840n.dts"

TREE_FILES = [
    f"{ZTE_ETH}/zx279133-offload.c",
    f"{ZTE_ETH}/zx279133-offload-api.c",
    f"{ZTE_ETH}/zx279133-np.c",
    f"{ZTE_ETH}/zx279133-acl164.c",
    f"{ZTE_ETH}/zx279133-acl164.h",
    f"{ZTE_ETH}/zx279133-mcode-gen.h",
    f"{ZTE_ETH}/zx279133-lan.h",
    f"{ZTE_ETH}/zx279133-switch.c",
    f"{ZTE_ETH}/zx279133-idm.c",
    f"{ZTE_ETH}/zx279133-meter.c",
    f"{ZTE_ETH}/zx279133-native.c",
    f"{ZTE_ETH}/zx279133-host.c",
    f"{ZTE_ETH}/zx279133-netdev.c",
    PON_SERDES_C,
    PON_SERDES_H,
    BOARD_DTS,
]

OVERLAY_ROOT = "kernel-overlays-73"


class Report:
    def __init__(self):
        self.failures = []
        self.checks = 0
        self.results = []

    def require(self, ok, message, detail=""):
        self.checks += 1
        self.results.append((ok, message, detail))
        print(f"  [{'OK ' if ok else 'FAIL'}] {message}"
              + (f" - {detail}" if detail and not ok else ""))
        if not ok:
            self.failures.append(message)
        return ok


def strip_c_comments(text: str) -> str:
    """Remove C block and line comments while preserving string/char literals."""
    out = []
    i = 0
    n = len(text)
    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if ch in ('"', "'"):
            quote = ch
            out.append(ch)
            i += 1
            while i < n:
                c = text[i]
                out.append(c)
                if c == "\\" and i + 1 < n:
                    i += 1
                    out.append(text[i])
                elif c == quote:
                    i += 1
                    break
                i += 1
            continue
        if ch == "/" and nxt == "*":
            i += 2
            while i + 1 < n and not (text[i] == "*" and text[i + 1] == "/"):
                if text[i] == "\n":
                    out.append("\n")
                i += 1
            i = min(n, i + 2)
            continue
        if ch == "/" and nxt == "/":
            i += 2
            while i < n and text[i] != "\n":
                i += 1
            continue
        out.append(ch)
        i += 1
    return "".join(out)


def extract_function(text: str, name: str):
    """Return the comment-stripped body (including braces) of C function `name`."""
    code = strip_c_comments(text)
    pattern = re.compile(rf"\b{re.escape(name)}\s*\(")
    for match in pattern.finditer(code):
        # Walk past balanced parameter parentheses.
        i = match.end() - 1
        depth = 0
        n = len(code)
        while i < n:
            if code[i] == "(":
                depth += 1
            elif code[i] == ")":
                depth -= 1
                if depth == 0:
                    i += 1
                    break
            i += 1
        if depth != 0:
            continue
        # Skip whitespace / attributes between ')' and '{' or ';'.
        while i < n and code[i] in " \t\r\n":
            i += 1
        if i >= n or code[i] != "{":
            continue
        start = i
        brace = 0
        while i < n:
            c = code[i]
            if c in ('"', "'"):
                q = c
                i += 1
                while i < n:
                    if code[i] == "\\" and i + 1 < n:
                        i += 2
                        continue
                    if code[i] == q:
                        i += 1
                        break
                    i += 1
                continue
            if c == "{":
                brace += 1
            elif c == "}":
                brace -= 1
                if brace == 0:
                    return code[start:i + 1]
            i += 1
    return None


def extract_dts_node(text: str, ref: str):
    """Return the comment-stripped body of DTS phandle override `&ref { ... };`."""
    code = strip_c_comments(text)
    pattern = re.compile(rf"(?<![\w&])&{re.escape(ref)}\s*\{{")
    match = pattern.search(code)
    if not match:
        return None
    i = match.end() - 1
    depth = 0
    n = len(code)
    while i < n:
        if code[i] == "{":
            depth += 1
        elif code[i] == "}":
            depth -= 1
            if depth == 0:
                return code[match.end() - 1:i + 1]
        i += 1
    return None


def tree_fingerprint(tree: Path, rels):
    out = []
    for rel in rels:
        path = tree / rel
        if not path.is_file():
            out.append((rel, "missing", 0, 0))
            continue
        data = path.read_bytes()
        out.append((rel, hashlib.sha256(data).hexdigest(),
                    len(data), data.count(b"\n")))
    return out


def write_summary(report: Report, title: str, files=None):
    path = os.environ.get("GITHUB_STEP_SUMMARY")
    if not path:
        return
    lines = [f"### {title}", ""]
    for ok, message, detail in report.results:
        mark = "PASS" if ok else "FAIL"
        lines.append(f"- **{mark}** {message}")
        if detail and not ok:
            lines.append(f"  - {detail}")
    lines.append("")
    if files:
        lines.append("| file | sha256 | bytes | lines |")
        lines.append("|---|---|---|---|")
        for name, digest, size, count in files:
            lines.append(f"| {name} | {digest} | {size} | {count} |")
        lines.append("")
    lines.append(f"{report.checks} check(s), {len(report.failures)} failed.")
    try:
        with open(path, "a", encoding="utf-8") as fh:
            fh.write("\n".join(lines) + "\n\n")
    except OSError as error:
        print(f"  [note] the step summary could not be written: {error}")


def check_dts_pwm_disabled(dts_text: str):
    pwm = extract_dts_node(dts_text, "pwm")
    cpu_reg = extract_dts_node(dts_text, "cpu_regulator")
    status_re = re.compile(r'status\s*=\s*"disabled"\s*;')
    pwm_ok = pwm is not None and status_re.search(pwm) is not None
    reg_ok = cpu_reg is not None and status_re.search(cpu_reg) is not None
    return pwm_ok, reg_ok


def check_switch_isolation_and_vlan(switch_text: str):
    apply_fn = extract_function(switch_text, "zx279133_switch_port_isolate_apply")
    sync_fn = extract_function(switch_text, "zx279133_switch_port_isolate_sync")
    join_fn = extract_function(switch_text, "zx279133_switch_port_bridge_join")
    leave_fn = extract_function(switch_text, "zx279133_switch_port_bridge_leave")
    vlan_fn = extract_function(switch_text, "zx279133_switch_port_vlan_filtering")

    apply_ok = (apply_fn is not None and
                "zx279133_lan_service_port_isolate_set(" in apply_fn)
    join_ok = (join_fn is not None and (
        ("zx279133_switch_port_isolate_sync(" in join_fn and
         sync_fn is not None and
         "zx279133_switch_port_isolate_apply(" in sync_fn and
         apply_ok)
        or "zx279133_lan_service_port_isolate_set(" in join_fn
    ))
    leave_ok = (leave_fn is not None and (
        (re.search(r"zx279133_switch_port_isolate_apply\s*\([^;]*,\s*true\s*\)",
                   leave_fn) is not None and apply_ok)
        or re.search(r"zx279133_lan_service_port_isolate_set\s*\([^;]*,\s*true\s*\)",
                     leave_fn) is not None
    ))
    vlan_ok = (vlan_fn is not None and
               re.search(r"if\s*\(\s*vlan_filtering\s*\)[\s\S]*?return\s+-EOPNOTSUPP\s*;",
                         vlan_fn) is not None)
    return apply_ok, join_ok, leave_ok, vlan_ok


def check_tree(tree: Path, report: Report):
    missing = [rel for rel in TREE_FILES if not (tree / rel).is_file()]
    if missing:
        for rel in missing:
            report.require(False, f"tree has required file {rel}",
                           "cannot verify hardening invariant without this file")
        return

    def load(rel):
        return (tree / rel).read_text(encoding="utf-8", errors="replace")

    offload = load(f"{ZTE_ETH}/zx279133-offload.c")
    offload_api = load(f"{ZTE_ETH}/zx279133-offload-api.c")
    np_c = load(f"{ZTE_ETH}/zx279133-np.c")
    acl164 = load(f"{ZTE_ETH}/zx279133-acl164.c")
    acl164_h = load(f"{ZTE_ETH}/zx279133-acl164.h")
    mcode_gen_h = load(f"{ZTE_ETH}/zx279133-mcode-gen.h")
    lan_h = load(f"{ZTE_ETH}/zx279133-lan.h")
    switch_c = load(f"{ZTE_ETH}/zx279133-switch.c")
    idm_c = load(f"{ZTE_ETH}/zx279133-idm.c")
    meter_c = load(f"{ZTE_ETH}/zx279133-meter.c")
    native_c = load(f"{ZTE_ETH}/zx279133-native.c")
    host_c = load(f"{ZTE_ETH}/zx279133-host.c")
    netdev_c = load(f"{ZTE_ETH}/zx279133-netdev.c")
    pon_serdes_c = load(PON_SERDES_C)
    pon_serdes_h = load(PON_SERDES_H)
    board_dts = load(BOARD_DTS)

    offload_code = strip_c_comments(offload)
    acl164_code = strip_c_comments(acl164)
    acl164_h_code = strip_c_comments(acl164_h)
    mcode_gen_h_code = strip_c_comments(mcode_gen_h)
    lan_h_code = strip_c_comments(lan_h)
    idm_code = strip_c_comments(idm_c)
    meter_code = strip_c_comments(meter_c)
    netdev_code = strip_c_comments(netdev_c)
    pon_h_code = strip_c_comments(pon_serdes_h)

    # C-01a: PPPoE helper detection
    ppp_fn = extract_function(offload, "zx279133_dev_has_ppp_rcu")
    ppp_calls = len(re.findall(r"\bzx279133_dev_has_ppp_rcu\s*\(", offload_code))
    report.require(
        ppp_fn is not None
        and "ARPHRD_PPP" in ppp_fn
        and "netdev_walk_all_upper_dev_rcu" in ppp_fn
        and ppp_calls >= 3,  # 1 definition + >=2 call sites (idev/odev)
        "C-01a: zx279133_dev_has_ppp_rcu detects PPP interfaces and upper devices",
        "zx279133_dev_has_ppp_rcu is missing or does not inspect ARPHRD_PPP/uppers on ingress+egress",
    )

    # C-01b: ACL164 downstream PPPoE peer validation & decap pairing
    replace_fn = extract_function(offload, "zx279133_acl164_flow_replace")
    pv_pos = replace_fn.find("zx279133_flow_peer_validate(") if replace_fn else -1
    c01b_tail = replace_fn[pv_pos:] if pv_pos >= 0 else ""
    report.require(
        replace_fn is not None
        and pv_pos >= 0
        and re.search(r"if\s*\([^)]*\bpeer->pppoe\b[^)]*\)[\s\S]*?-EOPNOTSUPP",
                      c01b_tail) is not None
        and re.search(r"if\s*\([^)]*\bpeer->pppoe\b[^)]*\)[\s\S]*?spec\.pppoe_decap\s*=\s*true\s*;",
                      c01b_tail) is not None,
        "C-01b: zx279133_acl164_flow_replace guards downstream PPPoE via peer validation and ERAM #116 decap",
        "zx279133_acl164_flow_replace must validate upstream peer and attach spec.pppoe_decap or reject peer->pppoe",
    )

    # C-02: IPv6 SPA CRC Mode-1
    nppu_late_fn = extract_function(np_c, "zx279133_nppu_late_prepare")
    c02_ok = False
    if nppu_late_fn is not None:
        onu_pos = nppu_late_fn.find("zx279133_is_board_onu_mcode(eth)")
        set_match = re.search(r"\b\w+\s*\|=\s*ZX279133_SPA_IPV6_CRC_BIT\s*;", nppu_late_fn)
        wr_match = re.search(r"writel\s*\([^;]*ZX279133_SPA_IPV6_CRC_MODE\s*\)", nppu_late_fn)
        c02_ok = (onu_pos >= 0 and set_match is not None and wr_match is not None
                  and wr_match.start() > set_match.start() > onu_pos)
    report.require(
        c02_ok,
        "C-02: zx279133_nppu_late_prepare sets ZX279133_SPA_IPV6_CRC_BIT in ONU mode",
        "ONU mode must preserve/set ZX279133_SPA_IPV6_CRC_BIT before writing SPA_IPV6_CRC_MODE",
    )

    # C-03: ERAM #112/#113/#114 refcounted deduplication
    c03_slots_ok = all(
        f"{slot}[" in acl164_code
        and re.search(rf"{slot}\[[^\]]+\]\.refcount\+\+", acl164_code) is not None
        and re.search(rf"--\w*->?{slot}\[[^\]]+\]\.refcount", acl164_code) is not None
        for slot in ("src_slots", "nh_slots", "v6mac_slots")
    )
    c03_eq_ok = all(
        fn in acl164_code
        for fn in ("zx279133_acl164_src_key_equal",
                   "zx279133_acl164_nh_key_equal",
                   "zx279133_acl164_v6mac_key_equal")
    )
    report.require(
        c03_slots_ok and c03_eq_ok,
        "C-03: ACL #164 ERAM #112/#113/#114 slots use refcounted deduplication",
        "src_slots/nh_slots/v6mac_slots must use refcounted deduplication instead of per-flow allocation",
    )

    # C-04: STAT #49 32-bit wraparound
    stat_fn = extract_function(offload, "zx279133_acl164_counter_apply")
    c04_ok = (
        stat_fn is not None
        and re.search(r"\(\s*u32\s*\)\s*raw_packets\s*-\s*\(\s*u32\s*\)\s*entry->packets",
                      stat_fn) is not None
        and re.search(r"packets\s*<\s*entry->packets", stat_fn) is None
        and "entry->packets +=" in stat_fn
    )
    report.require(
        c04_ok,
        "C-04: ACL #164 STAT #49 handles 32-bit packet counter wraparound",
        "zx279133_acl164_counter_apply must compute 32-bit unsigned delta and not return -EIO on packet wrap",
    )

    # C-05a: PON SerDes MUX=0
    pon_pll_fn = extract_function(pon_serdes_c, "zx279133_pon_serdes_configure_pon_pll")
    c05a_ok = (
        pon_pll_fn is not None
        and re.search(
            r"regmap_update_bits\s*\([^;]*ZX279133_TOPCRM_PON_MUX_CTRL\s*,"
            r"\s*ZX279133_TOPCRM_PON_MODE_MASK\s*,\s*0\s*\)",
            pon_pll_fn,
        ) is not None
        and "ZX279133_TOPCRM_PON_ETH_SEL" not in pon_pll_fn
    )
    report.require(
        c05a_ok,
        "C-05a: PON SerDes configure_pon_pll selects PON MUX=0 instead of ETH_SEL",
        "zx279133_pon_serdes_configure_pon_pll must write 0 (not ETH_SEL) to ZX279133_TOPCRM_PON_MUX_CTRL",
    )

    # C-05b: phy-zx279133-pon.h IS_REACHABLE
    c05b_ok = (
        re.search(r"#\s*if\s+IS_REACHABLE\s*\(\s*CONFIG_PHY_ZX279133_PON_SERDES\s*\)",
                  pon_h_code) is not None
        and re.search(r"#\s*ifdef\s+CONFIG_PHY_ZX279133_PON_SERDES\b", pon_h_code) is None
    )
    report.require(
        c05b_ok,
        "C-05b: phy-zx279133-pon.h uses IS_REACHABLE(CONFIG_PHY_ZX279133_PON_SERDES)",
        "phy-zx279133-pon.h must guard declarations with IS_REACHABLE(CONFIG_PHY_ZX279133_PON_SERDES)",
    )

    # C-06a: 9132 isolation implementation & lan service wiring
    iso_np_fn = extract_function(np_c, "zx279133_9132_port_isolate_set")
    iso_netdev_fn = extract_function(netdev_c, "zx279133_lan_port_isolate_set")
    c06a_ok = (
        iso_np_fn is not None
        and re.search(r"int\s*\(\s*\*\s*port_isolate_set\s*\)", lan_h_code) is not None
        and "zx279133_lan_service_port_isolate_set(" in lan_h_code
        and iso_netdev_fn is not None
        and "zx279133_9132_port_isolate_set(" in iso_netdev_fn
        and ".port_isolate_set" in netdev_code
    )
    report.require(
        c06a_ok,
        "C-06a: 9132 port isolation matrix is implemented and wired through lan service",
        "zx279133_9132_port_isolate_set must be implemented in np.c, declared in lan.h, and wired in netdev.c",
    )

    # C-06b: DSA switch bridge_join/bridge_leave + vlan_filtering
    apply_ok, join_ok, leave_ok, vlan_ok = check_switch_isolation_and_vlan(switch_c)
    report.require(
        apply_ok and join_ok and leave_ok and vlan_ok,
        "C-06b: DSA bridge_join/bridge_leave update 9132 isolation and vlan_filtering(true) returns -EOPNOTSUPP",
        f"apply={apply_ok} join={join_ok} leave={leave_ok} vlan_filtering={vlan_ok}",
    )

    # B-1: zx279133_lan_port_isolate_set must not re-lock datapath_lock
    b1_ok = (
        iso_netdev_fn is not None
        and "datapath_lock" not in iso_netdev_fn
        and iso_np_fn is not None
        and "mutex_lock(&eth->datapath_lock)" in iso_np_fn
    )
    report.require(
        b1_ok,
        "B-1: zx279133_lan_port_isolate_set delegates without re-locking datapath_lock",
        "zx279133_lan_port_isolate_set must not acquire datapath_lock (already held by zx279133_9132_port_isolate_set)",
    )

    # R1-H1: zx279133_9132_isolate_apply enables per-port isolation BIT(27)
    iso_apply_fn = extract_function(np_c, "zx279133_9132_isolate_apply")
    iso_en_fn = extract_function(np_c, "zx279133_9132_port_isolate_en_set")
    bit27_sources = [strip_c_comments(np_c)]
    for hdr_rel in (f"{ZTE_ETH}/zx279133.h", f"{ZTE_ETH}/zx279133-9132.h"):
        hdr_path = tree / hdr_rel
        if hdr_path.is_file():
            bit27_sources.append(strip_c_comments(
                hdr_path.read_text(encoding="utf-8", errors="replace")))
    bit27_macros = []
    for src in bit27_sources:
        for macro in re.findall(
            r"#\s*define\s+([A-Za-z_][A-Za-z0-9_]*)\s+(?:\(\s*)?BIT\s*\(\s*27\s*\)(?:\s*\))?",
            src,
        ):
            if "ISOLAT" in macro.upper():
                bit27_macros.append(macro)
    def has_bit27_isolate(fn_body):
        if fn_body is None:
            return False
        return (
            re.search(r"\bBIT\s*\(\s*27\s*\)", fn_body) is not None
            or any(re.search(rf"\b{re.escape(m)}\b", fn_body)
                   for m in bit27_macros)
        )
    r1h1_ok = False
    if iso_apply_fn is not None:
        r1h1_ok = has_bit27_isolate(iso_apply_fn) or (
            iso_en_fn is not None
            and "zx279133_9132_port_isolate_en_set(" in iso_apply_fn
            and has_bit27_isolate(iso_en_fn)
        )
    report.require(
        r1h1_ok,
        "R1-H1: zx279133_9132_isolate_apply enables per-port isolation BIT(27)",
        "zx279133_9132_isolate_apply must set port isolate enable BIT(27) alongside ERAM 0x1b",
    )

    # C-09: Board DTS disables &pwm and &cpu_regulator
    pwm_ok, reg_ok = check_dts_pwm_disabled(board_dts)
    report.require(
        pwm_ok and reg_ok,
        "C-09: board DTS disables &pwm and &cpu_regulator to prevent LED GPIO conflict",
        f"&pwm disabled={pwm_ok}, &cpu_regulator disabled={reg_ok}",
    )

    # C-10: LAN RX customer VLAN 59..63 preservation
    prep_dsa_fn = extract_function(idm_c, "zx279133_idm_rx_prepare_dsa")
    c10_ok = False
    if prep_dsa_fn is not None:
        early = re.search(
            r"if\s*\(\s*transport_vid\s*\)\s*\{[^}]*zx279133_idm_rx_put_vlan\s*\(\s*skb\s*,\s*transport_vid\s*\)\s*;[^}]*return\s*;\s*\}",
            prep_dsa_fn,
        )
        preserve_pos = prep_dsa_fn.find("zx279133_idm_rx_preserve_dsa_vlan")
        c10_ok = early is not None and (preserve_pos < 0 or early.end() < preserve_pos)
    report.require(
        c10_ok,
        "C-10: LAN RX prepare_dsa tags non-zero transport_vid early without preserve_dsa_vlan",
        "zx279133_idm_rx_prepare_dsa must push transport_vid and return before preserve_dsa_vlan",
    )

    # C-11: ZCAM & SE parser indirect writes lock np_ind_lock
    def holds_np_ind_lock(fn_body):
        return (fn_body is not None
                and "mutex_lock(&eth->np_ind_lock)" in fn_body
                and "mutex_unlock(&eth->np_ind_lock)" in fn_body)

    zcam_acl_ok = holds_np_ind_lock(extract_function(acl164, "zx279133_acl164_zcam_write"))
    zcam_api_ok = holds_np_ind_lock(extract_function(offload_api, "zte_nppt_zcam_write"))
    se_parser_ok = holds_np_ind_lock(extract_function(np_c, "zx279133_se_parser_write"))
    report.require(
        zcam_acl_ok and zcam_api_ok and se_parser_ok,
        "C-11: ZCAM and SE parser indirect writes serialize on np_ind_lock",
        f"acl164_zcam={zcam_acl_ok} nppt_zcam={zcam_api_ok} se_parser={se_parser_ok}",
    )

    # C-12a: native invlan BIT(18) in ONU mode
    invlan_bit_fn = extract_function(native_c, "zx279133_native_invlan_bit")
    invlan_get_fn = extract_function(native_c, "zx279133_native_invlan_get")
    invlan_set_fn = extract_function(native_c, "zx279133_native_invlan_set")
    c12a_ok = (
        invlan_bit_fn is not None
        and re.search(r"zx279133_is_board_onu_mcode\s*\(\s*eth\s*\)\s*\?\s*BIT\s*\(\s*18\s*\)\s*:\s*BIT\s*\(\s*27\s*\)",
                      invlan_bit_fn) is not None
        and invlan_get_fn is not None and "zx279133_native_invlan_bit(" in invlan_get_fn
        and invlan_set_fn is not None and "zx279133_native_invlan_bit(" in invlan_set_fn
    )
    report.require(
        c12a_ok,
        "C-12a: native invlan uses BIT(18) in ONU mode",
        "zx279133_native_invlan_bit must select BIT(18) on ONU microcode and be used by get/set",
    )

    # C-12b: native ssch_*_set functions guard ONU mode
    ssch_set_fns = (
        "zx279133_native_ssch_global_set",
        "zx279133_native_ssch_mode_set",
        "zx279133_native_ssch_weight_set",
        "zx279133_native_ssch_queue_set",
        "zx279133_native_ssch_port_set",
    )
    ssch_missing = []
    for name in ssch_set_fns:
        fn = extract_function(native_c, name)
        if not fn or re.search(
            r"if\s*\(\s*zx279133_is_board_onu_mcode\s*\(\s*eth\s*\)\s*\)[\s\S]*?return\s+-EOPNOTSUPP\s*;",
            fn,
        ) is None:
            ssch_missing.append(name)
    report.require(
        not ssch_missing,
        "C-12b: native ssch_*_set functions reject ONU microcode mode",
        "missing ONU -EOPNOTSUPP guard in: " + ", ".join(ssch_missing),
    )

    # C-14: hosts FDB event checks ACL164 MAC
    fdb_fn = extract_function(host_c, "zx279133_hosts_fdb_event")
    report.require(
        fdb_fn is not None and "zx279133_acl164_has_mac(" in fdb_fn,
        "C-14: hosts FDB event checks zx279133_acl164_has_mac",
        "zx279133_hosts_fdb_event must call zx279133_acl164_has_mac()",
    )

    # C-16: ACL164 flow replace sets spec.vlan_outer_en = 0xb8 (TPID|PCP|DEI|VID)
    vlan_en_macro_ok = re.search(
        r"#\s*define\s+ZX279133_ACL164_VLAN_EN_OUTER_ALL\s+0xb8U?\b",
        acl164_h_code,
    ) is not None
    vlan_en_count = (
        len(re.findall(
            r"spec\.vlan_outer_en\s*=\s*(?:ZX279133_ACL164_VLAN_EN_OUTER_ALL|0xb8U?)\s*;",
            replace_fn,
        ))
        if replace_fn is not None else 0
    )
    report.require(
        replace_fn is not None and vlan_en_macro_ok and vlan_en_count >= 2,
        "C-16: ACL #164 VLAN replace/push sets spec.vlan_outer_en = 0xb8",
        f"macro_ok={vlan_en_macro_ok} count={vlan_en_count}",
    )

    # C-17: FLOW_CLS_STATS_AGGREGATE rejected in ONU mode
    agg_match = re.search(
        r"case\s+FLOW_CLS_STATS_AGGREGATE\s*:[\s\S]*?break\s*;",
        offload_code,
    )
    c17_ok = (
        agg_match is not None
        and "zx279133_acl164_active(offload->np)" in agg_match.group(0)
        and "aggregate_stats_supported = false" in agg_match.group(0)
        and "-EOPNOTSUPP" in agg_match.group(0)
    )
    report.require(
        c17_ok,
        "C-17: FLOW_CLS_STATS_AGGREGATE is rejected in ONU ACL #164 mode",
        "FLOW_CLS_STATS_AGGREGATE must reject ONU ACL #164 mode with -EOPNOTSUPP",
    )

    # C-18: 9132 debugfs write locking, hardware_prepared, CAP_SYS_RAWIO
    w9132_fn = extract_function(np_c, "zx279133_9132_write")
    c18_ok = False
    c18_detail = "zx279133_9132_write not found"
    if w9132_fn is not None:
        lock_cnt = w9132_fn.count("mutex_lock(&eth->datapath_lock)")
        unlock_cnt = w9132_fn.count("mutex_unlock(&eth->datapath_lock)")
        prep_cnt = len(re.findall(r"if\s*\(\s*!\s*eth->hardware_prepared\s*\)", w9132_fn))
        cap_cnt = len(re.findall(r"capable\s*\(\s*CAP_SYS_RAWIO\s*\)", w9132_fn))
        c18_ok = lock_cnt >= 3 and unlock_cnt >= 1 and prep_cnt >= 3 and cap_cnt >= 3
        c18_detail = f"datapath_lock={lock_cnt}/{unlock_cnt} hardware_prepared={prep_cnt} CAP_SYS_RAWIO={cap_cnt}"
    report.require(
        c18_ok,
        "C-18: zx279133_9132_write holds datapath_lock and enforces hardware_prepared + CAP_SYS_RAWIO",
        c18_detail,
    )

    # C-19: IDM RX lan_source excludes queue 7
    c19_ok = re.search(
        r"lan_source\s*=[^;]*queue\s*!=\s*7",
        idm_code,
    ) is not None
    report.require(
        c19_ok,
        "C-19: IDM RX lan_source excludes queue 7 (PON management queue)",
        "zx279133-idm.c lan_source classification must exclude queue != 7",
    )

    # C-20a: zx279133_set_rxfh_common handles ONU mode (live ERAM #34 RSS when
    # FEAT_RX_HASH_INDIR=1, -EOPNOTSUPP guard when disabled)
    rxfh_fn = extract_function(netdev_c, "zx279133_set_rxfh_common")
    c20a_ok = (
        rxfh_fn is not None
        and re.search(
            r"if\s*\(\s*zx279133_is_board_onu_mcode\s*\(\s*eth\s*\)\s*\)[\s\S]*?-EOPNOTSUPP",
            rxfh_fn,
        ) is not None
        and "ZX279133_MCODE_FEAT_RX_HASH_INDIR" in rxfh_fn
        and "zx279133_onu_rss_map_write(" in rxfh_fn
    )
    report.require(
        c20a_ok,
        "C-20a: zx279133_set_rxfh_common guards ONU mode and writes ERAM #34 RSS map",
        "zx279133_set_rxfh_common must guard !ZX279133_MCODE_FEAT_RX_HASH_INDIR with -EOPNOTSUPP and write ERAM #34 via zx279133_onu_rss_map_write()",
    )

    # C-20b: zx279133_lan_control_begin checks hardware_prepared
    ctrl_fn = extract_function(netdev_c, "zx279133_lan_control_begin")
    c20b_ok = (
        ctrl_fn is not None
        and "mutex_lock(&eth->datapath_lock)" in ctrl_fn
        and "!eth->hardware_prepared" in ctrl_fn
    )
    report.require(
        c20b_ok,
        "C-20b: zx279133_lan_control_begin checks hardware_prepared under datapath_lock",
        "zx279133_lan_control_begin must lock datapath_lock and verify eth->hardware_prepared",
    )

    # C-21: ACL164 entry->snat must not be overwritten with spec.snat_port
    c21_ok = (
        replace_fn is not None
        and re.search(r"entry->snat\s*=\s*!\s*ipv6\s*&&\s*xlate->src_addr\s*!=\s*data->tuple\.src_addr\s*;",
                      replace_fn) is not None
        and re.search(r"entry->snat\s*=[^;]*spec\.snat_port", replace_fn) is None
    )
    report.require(
        c21_ok,
        "C-21: ACL #164 preserves IPv4-address-only entry->snat without port-rewrite overwrite",
        "zx279133_acl164_flow_replace must not overwrite entry->snat with spec.snat_port",
    )

    # C-22: ACL164 NAT66 parses IPv6 address mangles and reply key uses translated IPv6
    parse_fn = extract_function(offload, "zx279133_flow_parse")
    reply_key_fn = extract_function(offload, "zx279133_fast_reply_key_build")
    c22_ok = (
        parse_fn is not None
        and "zx279133_flow_mangle_ipv6(" in parse_fn
        and reply_key_fn is not None
        and "reply.src_v6 = xlate->dst_v6;" in reply_key_fn
        and "reply.dst_v6 = xlate->src_v6;" in reply_key_fn
        and replace_fn is not None
        and "spec.new_sip6 = xlate->src_v6;" in replace_fn
        and "spec.new_dip6 = xlate->dst_v6;" in replace_fn
    )
    report.require(
        c22_ok,
        "C-22: ACL #164 NAT66 parses IPv6 mangles and builds translated IPv6 reply keys",
        "NAT66 requires zx279133_flow_mangle_ipv6, translated reply_key IPv6, and new_sip6/new_dip6",
    )

    # C-23: Baked SK-D840N custom microcode contract (generated header + driver
    # validation, no retired cold-load zx279133-rx-hash-onu.h stub)
    mcode_fn = extract_function(np_c, "zx279133_ppu_mcode_prepare")
    retired_stub_absent = not (tree / f"{ZTE_ETH}/zx279133-rx-hash-onu.h").exists()
    c23_hdr_ok = (
        re.search(r"#\s*define\s+ZX279133_MCODE_BOARD_CRC\s+0x[0-9a-fA-F]{8}U?\b", mcode_gen_h_code) is not None
        and all(
            re.search(rf"#\s*define\s+{macro}\s+1U?\b", mcode_gen_h_code) is not None
            for macro in (
                "ZX279133_MCODE_FEAT_RX_HASH",
                "ZX279133_MCODE_FEAT_RX_HASH_META",
                "ZX279133_MCODE_FEAT_RX_HASH_INDIR",
                "ZX279133_MCODE_FEAT_ACL164_ISO_BYPASS",
                "ZX279133_MCODE_FEAT_QINQ_PPPOE_FIX",
                "ZX279133_MCODE_FEAT_IPV6_DMAC_FIX",
                "ZX279133_MCODE_FEAT_TCP_CTRL_GUARD",
                "ZX279133_MCODE_FEAT_ZERO_HAZARDS",
            )
        )
    )
    c23_fn_ok = (
        mcode_fn is not None
        and "ZX279133_MCODE_BOARD_CRC" in mcode_fn
        and "ZX279133_MCODE_FEAT_RX_HASH" in mcode_fn
        and "ZX279133_MCODE_FEAT_ACL164_ISO_BYPASS" in mcode_fn
        and "zx279133_rx_hash_onu_inst" not in mcode_fn
    )
    report.require(
        retired_stub_absent and c23_hdr_ok and c23_fn_ok,
        "C-23: Custom SK-D840N microcode contract binds generated CRC and baked RX-hash/ACL164 bypass without cold-load stub",
        f"retired_absent={retired_stub_absent} hdr={c23_hdr_ok} fn={c23_fn_ok}",
    )

    # C-24: ERAM #111 refcounted deduplication and 4-subtable VLAN SE parser masks
    parser_fn = extract_function(acl164, "zx279133_acl164_program_parser")
    c24_dedup_ok = (
        "vlan_slots[" in acl164_code
        and re.search(r"vlan_slots\[[^\]]+\]\.refcount\+\+", acl164_code) is not None
        and re.search(r"--\w*->?vlan_slots\[[^\]]+\]\.refcount", acl164_code) is not None
        and "zx279133_acl164_vlan_key_equal" in acl164_code
    )
    c24_parser_ok = (
        parser_fn is not None
        and "0x015f0000U" in parser_fn
        and "0x013f0000U" in parser_fn
        and "0x0fff00ffU" in parser_fn
        and "ZX279133_ACL164_SUBTBL_V4_VLAN_CFG_CMD" in parser_fn
        and "ZX279133_ACL164_SUBTBL_V6_VLAN_CFG_CMD" in parser_fn
    )
    report.require(
        c24_dedup_ok and c24_parser_ok,
        "C-24: ACL #164 ERAM #111 uses refcounted dedup and 4-subtable VLAN SE masks",
        f"dedup={c24_dedup_ok} parser={c24_parser_ok}",
    )

    # C-25: ERAM #116 64-bit RMW, refcounted dedup, key isolation, and entry packing
    eram64_fn = extract_function(np_c, "zx279133_eram_write64")
    subkey_fn = extract_function(acl164, "zx279133_acl164_subkey_build")
    entry_fn = extract_function(acl164, "zx279133_acl164_entry_build")
    c25_rmw_ok = (
        holds_np_ind_lock(eram64_fn)
        and "__zx279133_smmu0_read(" in eram64_fn
        and "__zx279133_smmu0_write(" in eram64_fn
    )
    c25_dedup_ok = (
        "pppoe_slots[" in acl164_code
        and re.search(r"pppoe_slots\[[^\]]+\]\.refcount\+\+", acl164_code) is not None
        and re.search(r"--\w*->?pppoe_slots\[[^\]]+\]\.refcount", acl164_code) is not None
        and "zx279133_acl164_pppoe_key_equal" in acl164_code
    )
    c25_key_ok = (
        subkey_fn is not None
        and "spec->pppoe_decap" in subkey_fn
        and "ZX279133_ACL164_KEY_PPPOE" in subkey_fn
        and entry_fn is not None
        and "rule->pppoe_idx ? BIT(10)" in entry_fn
        and re.search(r"rule->pppoe_idx\s*&\s*0x3fU?\s*\)+\s*<<\s*26", entry_fn) is not None
    )
    report.require(
        c25_rmw_ok and c25_dedup_ok and c25_key_ok,
        "C-25: ACL #164 ERAM #116 PPPoE uses locked 64-bit RMW, refcounted dedup, and decap key isolation",
        f"rmw={c25_rmw_ok} dedup={c25_dedup_ok} key_pack={c25_key_ok}",
    )

    # C-26: QinQ 6-subtable SE parser, CVLAN dissector, 11 VLAN actions, and PPPoE encap guards
    rule_add_fn = extract_function(acl164, "zx279133_acl164_rule_add_locked")
    c26_parser_ok = (
        parser_fn is not None
        and "0x015f0fffU" in parser_fn
        and "0x013f0fffU" in parser_fn
        and "ZX279133_ACL164_SUBTBL_V4_QINQ_CFG_CMD" in parser_fn
        and "ZX279133_ACL164_SUBTBL_V6_QINQ_CFG_CMD" in parser_fn
        and subkey_fn is not None
        and "ZX279133_ACL164_VLAN_TAG_CNT_QINQ" in subkey_fn
    )
    c26_offload_ok = (
        parse_fn is not None
        and "FLOW_DISSECTOR_KEY_CVLAN" in parse_fn
        and replace_fn is not None
        and all(act in replace_fn for act in (
            "ZX279133_ACL164_VLAN_PUSH2",
            "ZX279133_ACL164_VLAN_POP2",
            "ZX279133_ACL164_VLAN_MOD_BOTH",
            "ZX279133_ACL164_VLAN_POP1_MOD_INNER",
        ))
    )
    c26_pppoe_guard_ok = (
        rule_add_fn is not None
        and "spec->pppoe_encap" in rule_add_fn
        and "ZX279133_ACL164_VLAN_PUSH2" in rule_add_fn
        and "ZX279133_ACL164_VLAN_PUSH1_MOD_INNER" in rule_add_fn
        and "ZX279133_ACL164_VLAN_POP1_MOD_INNER" in rule_add_fn
    )
    report.require(
        c26_parser_ok and c26_offload_ok and c26_pppoe_guard_ok,
        "C-26: ACL #164 QinQ configures 6-subtable SE inner VID masks, CVLAN actions, and PPPoE encap guards",
        f"parser={c26_parser_ok} offload={c26_offload_ok} pppoe_guard={c26_pppoe_guard_ok}",
    )

    # C-27: ACL #164 hardware policer (PLCR flows 64..127), QoS queue override, and meter teardown
    plcr_io_fn = extract_function(native_c, "zx279133_plcr_binding_io")
    remove_fn = extract_function(offload, "zx279133_flow_entry_remove")
    c27_meter_ok = (
        "METER_ACL164_FLOW_BASE" in meter_code
        and "zx279133_meter_acl164_get" in meter_code
        and plcr_io_fn is not None
        and "words[0] = words[1] = words[2] = 0" in plcr_io_fn
    )
    c27_pack_ok = (
        entry_fn is not None
        and "spec->meter_en ? BIT(24)" in entry_fn
        and re.search(r"spec->meter_id\s*&\s*0x3fU?\s*\)+\s*:\s*0\s*\)+\s*<<\s*14", entry_fn) is not None
        and "spec->qos_que_en ? BIT(21)" in entry_fn
        and re.search(r"spec->qos_que\s*&\s*0x1fU?\s*\)+\s*:\s*0\s*\)+\s*<<\s*1", entry_fn) is not None
    )
    acl_rm_pos = remove_fn.find("if (entry->acl164)") if remove_fn else -1
    acl_rm_body = remove_fn[acl_rm_pos:acl_rm_pos + 1600] if acl_rm_pos >= 0 else ""
    c27_offload_ok = (
        replace_fn is not None
        and "zte_nppt_meter_acl164_get(" in replace_fn
        and "spec.qos_que_en = true;" in replace_fn
        and "zte_nppt_meter_put(" in acl_rm_body
    )
    report.require(
        c27_meter_ok and c27_pack_ok and c27_offload_ok,
        "C-27: ACL #164 hardware policer (PLCR 64..127) and QoS queue override pack bits cleanly and release meter leases",
        f"meter={c27_meter_ok} pack={c27_pack_ok} offload={c27_offload_ok}",
    )

    # C-28: Phase 3 L2 UNI<->UNI hardware bridge #50 dual ownership, DSA FDB sync, and STP isolation
    has_mac_fn = extract_function(acl164, "zx279133_acl164_has_mac")
    fdb_add_fn = extract_function(acl164, "zx279133_acl164_mac50_fdb_add")
    sw_fdb_evt_fn = extract_function(switch_c, "zx279133_switch_fdb_event")
    sw_stp_fn = extract_function(switch_c, "zx279133_switch_port_stp_state_set")
    c28_acl_ok = (
        has_mac_fn is not None
        and "entry->users" in has_mac_fn
        and fdb_add_fn is not None
        and "ZX279133_MCODE_FEAT_L2_UNI_BRIDGE" in fdb_add_fn
        and "fdb_owned" in acl164_code
    )
    switch_code = strip_c_comments(switch_c)
    c28_sw_ok = (
        ".port_fdb_add" in switch_code
        and ".port_fdb_del" in switch_code
        and ".port_fdb_dump" in switch_code
        and sw_fdb_evt_fn is not None
        and "SWITCHDEV_FDB_ADD_TO_DEVICE" in sw_fdb_evt_fn
        and sw_stp_fn is not None
        and "BR_STATE_FORWARDING" in sw_stp_fn
        and "zx279133_lan_service_port_fdb_flush(" in sw_stp_fn
    )
    report.require(
        c28_acl_ok and c28_sw_ok,
        "C-28: L2 UNI<->UNI hardware bridge isolates #50 FDB ownership from ACL #164 and enforces DSA/STP FDB sync",
        f"acl_mac50={c28_acl_ok} switch_fdb={c28_sw_ok}",
    )

    # C-29: Phase 4A DSCP/ECN fidelity (r32.8), DUP 1 hardware port mirroring, and DS-Lite encap/decap safety
    mangle_cls_fn = extract_function(offload, "zx279133_flow_mangle_class")
    wan_alloc_fn = extract_function(acl164, "zx279133_acl164_wan_idx_alloc")
    sw_mir_add_fn = extract_function(switch_c, "zx279133_switch_port_mirror_add")
    np_mir_fn = extract_function(np_c, "zx279133_9132_port_mirror_set_locked")
    c29_dscp_ok = (
        mangle_cls_fn is not None
        and "ZX279133_MCODE_FEAT_ACL164_DSCP_ECN" in mangle_cls_fn
        and "traffic_class_ecn" in mangle_cls_fn
        and entry_fn is not None
        and "spec->dscp_ecn_en ? BIT(8)" in entry_fn
    )
    c29_dslite_ok = (
        subkey_fn is not None
        and "spec->dslite_decap" in subkey_fn
        and "ZX279133_ACL164_KEY_INNER_IP" in subkey_fn
        and wan_alloc_fn is not None
        and "ZX279133_ACL164_WAN_TUN_DEPTH" in wan_alloc_fn
        and entry_fn is not None
        and "spec->mtu_en ? BIT(11)" in entry_fn
        and parse_fn is not None
        and "FLOW_ACTION_TUNNEL_ENCAP" in parse_fn
        and "FLOW_ACTION_TUNNEL_DECAP" in parse_fn
    )
    c29_mirror_ok = (
        ".port_mirror_add" in switch_code
        and ".port_mirror_del" in switch_code
        and sw_mir_add_fn is not None
        and "to_port == port" in sw_mir_add_fn
        and "zx279133_lan_service_port_mirror_set(" in sw_mir_add_fn
        and np_mir_fn is not None
        and "dst_ppu == src_ppu" in np_mir_fn
    )
    report.require(
        c29_dscp_ok and c29_dslite_ok and c29_mirror_ok,
        "C-29: Phase 4A DSCP/ECN (r32.8), DS-Lite (#116..#119 + INNER_IP key + MTU), and DUP 1 port mirroring enforce hardware bounds",
        f"dscp={c29_dscp_ok} dslite={c29_dslite_ok} mirror={c29_mirror_ok}",
    )

    # C-30: Phase 4B 6rd, VxLAN (#112 slot reservation + k_vxlan_flag isolation), and Multicast #53 DUP 2 snooping safety
    src_get_fn = extract_function(acl164, "zx279133_acl164_src_get")
    mdb_add_fn = extract_function(acl164, "zx279133_acl164_mdb_add_locked")
    ip4_hdr_fn = extract_function(acl164, "zx279133_acl164_wan_ip4_hdr_build")
    np_snoop_fn = extract_function(np_c, "zx279133_9132_port_mcast_snoop_set_locked")
    sw_mdb_add_fn = extract_function(switch_c, "zx279133_switch_port_mdb_add")
    c30_6rd_ok = (
        rule_add_fn is not None
        and "ZX279133_MCODE_FEAT_6RD_DECAP_FIX" in rule_add_fn
        and ip4_hdr_fn is not None
        and "ip_fast_csum(" in ip4_hdr_fn
        and subkey_fn is not None
        and "spec->v6rd_decap" in subkey_fn
        and parse_fn is not None
        and "ZX279133_MCODE_FEAT_6RD_DECAP_FIX" in parse_fn
    )
    c30_vxlan_ok = (
        src_get_fn is not None
        and "ZX279133_ACL164_SRC_TUN_RESERVED" in src_get_fn
        and subkey_fn is not None
        and "ZX279133_ACL164_KEY_VXLAN" in subkey_fn
        and entry_fn is not None
        and re.search(r"rule->vxlan_encap_idx\s*&\s*0xffU?\s*\)+\s*<<\s*18", entry_fn) is not None
        and parser_fn is not None
        and "0x015f0000U" in parser_fn
        and "0x013f0000U" in parser_fn
    )
    c30_mcast_ok = (
        mdb_add_fn is not None
        and "ZX279133_MCODE_FEAT_MCAST_DUP2_SNOOPING" in mdb_add_fn
        and "ZX279133_ACL164_MCAST53_HASH_TBL_ID" in mdb_add_fn
        and np_snoop_fn is not None
        and "ZX279133_MCODE_FEAT_MCAST_DUP2_SNOOPING" in np_snoop_fn
        and ".port_mdb_add" in switch_code
        and ".port_mdb_del" in switch_code
        and sw_mdb_add_fn is not None
        and "zx279133_lan_service_port_mdb_add(" in sw_mdb_add_fn
    )
    report.require(
        c30_6rd_ok and c30_vxlan_ok and c30_mcast_ok,
        "C-30: Phase 4B 6rd, VxLAN (#112 slot reservation + k_vxlan_flag mask), and Multicast #53 DUP 2 enforce fail-closed guards",
        f"v6rd={c30_6rd_ok} vxlan={c30_vxlan_ok} mcast={c30_mcast_ok}",
    )


def check_repo(repo: Path, report: Report):
    overlay_dts = repo / OVERLAY_ROOT / BOARD_DTS
    overlay_sw = repo / OVERLAY_ROOT / ZTE_ETH / "zx279133-switch.c"

    if overlay_dts.is_file():
        pwm_ok, reg_ok = check_dts_pwm_disabled(
            overlay_dts.read_text(encoding="utf-8", errors="replace"))
        report.require(
            pwm_ok and reg_ok,
            "Repo: board overlay DTS disables &pwm and &cpu_regulator",
            f"&pwm disabled={pwm_ok}, &cpu_regulator disabled={reg_ok}",
        )
    else:
        report.require(False, "Repo: board overlay DTS exists", str(overlay_dts))

    if overlay_sw.is_file():
        apply_ok, join_ok, leave_ok, vlan_ok = check_switch_isolation_and_vlan(
            overlay_sw.read_text(encoding="utf-8", errors="replace"))
        report.require(
            apply_ok and join_ok and leave_ok and vlan_ok,
            "Repo: board overlay switch driver carries 9132 isolation and vlan_filtering guard",
            f"apply={apply_ok} join={join_ok} leave={leave_ok} vlan_filtering={vlan_ok}",
        )
    else:
        report.require(False, "Repo: board overlay switch driver exists", str(overlay_sw))


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", type=Path, required=True,
                        help="the prepared kernel tree")
    parser.add_argument("--repo", type=Path, default=None,
                        help="optional repository root for board overlay cross-checks")
    args = parser.parse_args(argv)

    tree = args.tree
    if not (tree / "Makefile").is_file():
        print(f"not a kernel tree: {tree}")
        return 2

    report = Report()
    print(f"NPU hardening invariants of {tree}")
    check_tree(tree, report)
    if args.repo is not None:
        check_repo(args.repo, report)

    write_summary(report, "ZX279133 NPU hardening invariants (C-01..C-30)",
                  tree_fingerprint(tree, TREE_FILES))

    if report.failures:
        print(f"\nFAILED: {len(report.failures)} of {report.checks} check(s)")
        for item in report.failures:
            print(f"  - {item}")
        return 1
    print(f"\nPASSED: {report.checks} check(s)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
