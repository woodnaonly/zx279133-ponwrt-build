#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Positive and negative controls for tools/check-sk-npu-hardening.py.

Every control breaks one hardening invariant (C-01..C-20, B-1, R1-H1) and
verifies that tools/check-sk-npu-hardening.py turns red specifically on the
check that guards that invariant.

Modes:
  * --tree TREE: copies the real files out of the prepared kernel tree and
    runs the positive check plus all targeted negative mutations against the
    tree that is about to be compiled.
  * No arguments: reconstructs the real ZTE NPU/PON/Switch/DTS tree directly
    from kernel-patches/7.3, kernel-patches/7.3-local and kernel-overlays-73
    (no synthetic stub driver) and runs the exact same controls offline in
    the check-gates job.
"""
import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
GATE = ROOT / "tools/check-sk-npu-hardening.py"

ZTE_ETH = "drivers/net/ethernet/zte"
PON_SERDES_C = "drivers/phy/zte/phy-zx279133-pon-serdes.c"
PON_SERDES_H = "include/linux/phy/phy-zx279133-pon.h"
BOARD_DTS = "arch/arm64/boot/dts/zte/zx279133-sk-d840n.dts"

REQUIRED_FILES = [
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

OPTIONAL_HEADERS = [
    f"{ZTE_ETH}/zx279133.h",
    f"{ZTE_ETH}/zx279133-9132.h",
]

ZTE_73_PATCHES = [
    "240-phy-zx279133-serdes.patch",
    "290-net-dsa-zx279133-tagging.patch",
    "320-net-zx279133-npu-interfaces.patch",
    "330-net-zx279133-npu-datapath.patch",
    "340-net-zx279133-npu-tables.patch",
    "350-net-zx279133-npu-host.patch",
    "360-net-zx279133-npu-qos.patch",
    "370-net-zx279133-npu-rule-api.patch",
    "380-net-zx279133-fnoffload.patch",
    "390-net-zx279133-lan-conduit.patch",
    "400-net-zx279133-rtl8372n.patch",
    "415-net-zx279133-native-debug.patch",
]

ALLOW_PATCH_RE = re.compile(
    r"^(drivers/net/ethernet/zte/zx279133"
    r"|drivers/phy/zte/(phy-)?zx279133"
    r"|include/linux/(phy/phy-)?zx279133"
    r"|include/net/dsa_zx279133"
    r"|net/dsa/tag_zx279133"
    r"|include/linux/zte[_-]nppt)"
)

# (name, rel_file, pattern_regex, replacement, expected_failed_check)
MUTATIONS = [
    (
        "C-01a: drop zx279133_dev_has_ppp_rcu helper",
        f"{ZTE_ETH}/zx279133-offload.c",
        r"(if\s*\(\s*dev->type\s*==\s*)ARPHRD_PPP(\s*\))",
        r"\1ARPHRD_NONE\2",
        "C-01a: zx279133_dev_has_ppp_rcu detects PPP interfaces and upper devices",
    ),
    (
        "C-01b: drop downstream peer->pppoe check in ACL #164 replace",
        f"{ZTE_ETH}/zx279133-offload.c",
        r"(static\s+int\s+zx279133_acl164_flow_replace\s*\([\s\S]*?zx279133_flow_peer_validate\([\s\S]*?if\s*\([^)]*?)peer->pppoe",
        r"\1false",
        "C-01b: zx279133_acl164_flow_replace guards downstream PPPoE via peer validation and ERAM #116 decap",
    ),
    (
        "C-02: drop ZX279133_SPA_IPV6_CRC_BIT set in ONU mode",
        f"{ZTE_ETH}/zx279133-np.c",
        r"\b(\w+)\s*\|=\s*ZX279133_SPA_IPV6_CRC_BIT\s*;",
        r"\1 &= ~ZX279133_SPA_IPV6_CRC_BIT;",
        "C-02: zx279133_nppu_late_prepare sets ZX279133_SPA_IPV6_CRC_BIT in ONU mode",
    ),
    (
        "C-03: drop src_slots refcount deduplication",
        f"{ZTE_ETH}/zx279133-acl164.c",
        r"st->src_slots\[\w+\]\.refcount\+\+;",
        "/* dedup removed */",
        "C-03: ACL #164 ERAM #112/#113/#114 slots use refcounted deduplication",
    ),
    (
        "C-04: regress STAT #49 wraparound back to -EIO on smaller packet count",
        f"{ZTE_ETH}/zx279133-offload.c",
        r"u32\s+dpkt\s*=\s*\(u32\)raw_packets\s*-\s*\(u32\)entry->packets\s*;",
        "u32 dpkt = 0; if (raw_packets < entry->packets) return -EIO;",
        "C-04: ACL #164 STAT #49 handles 32-bit packet counter wraparound",
    ),
    (
        "C-05a: revert PON SerDes configure_pon_pll MUX back to ETH_SEL",
        PON_SERDES_C,
        r"(zx279133_pon_serdes_configure_pon_pll[\s\S]*?ZX279133_TOPCRM_PON_MUX_CTRL,\s*ZX279133_TOPCRM_PON_MODE_MASK,\s*)0(\s*\))",
        r"\1ZX279133_TOPCRM_PON_ETH_SEL\2",
        "C-05a: PON SerDes configure_pon_pll selects PON MUX=0 instead of ETH_SEL",
    ),
    (
        "C-05b: revert phy-zx279133-pon.h from IS_REACHABLE to ifdef",
        PON_SERDES_H,
        r"#if IS_REACHABLE\(CONFIG_PHY_ZX279133_PON_SERDES\)",
        "#ifdef CONFIG_PHY_ZX279133_PON_SERDES",
        "C-05b: phy-zx279133-pon.h uses IS_REACHABLE(CONFIG_PHY_ZX279133_PON_SERDES)",
    ),
    (
        "C-06a: drop port_isolate_set from zx279133-lan.h",
        f"{ZTE_ETH}/zx279133-lan.h",
        r"int \(\*port_isolate_set\)",
        "int (*removed_isolate_set)",
        "C-06a: 9132 port isolation matrix is implemented and wired through lan service",
    ),
    (
        "C-06b: allow vlan_filtering(true) instead of returning -EOPNOTSUPP",
        f"{ZTE_ETH}/zx279133-switch.c",
        r"(if\s*\(\s*vlan_filtering\s*\)\s*\{[^}]*return\s+)-EOPNOTSUPP(\s*;)",
        r"\g<1>0\2",
        "C-06b: DSA bridge_join/bridge_leave update 9132 isolation and vlan_filtering(true) returns -EOPNOTSUPP",
    ),
    (
        "B-1: re-introduce datapath_lock deadlock in zx279133_lan_port_isolate_set",
        f"{ZTE_ETH}/zx279133-netdev.c",
        r"(zx279133_lan_port_isolate_set\s*\([^)]*\)\s*\{)",
        r"\1\n\tmutex_lock(&eth->datapath_lock);",
        "B-1: zx279133_lan_port_isolate_set delegates without re-locking datapath_lock",
    ),
    (
        "R1-H1: drop BIT(27) isolate enable in zx279133_9132_isolate_apply",
        f"{ZTE_ETH}/zx279133-np.c",
        None,
        "drop_r1h1_bit27",
        "R1-H1: zx279133_9132_isolate_apply enables per-port isolation BIT(27)",
    ),
    (
        "C-09: re-enable &pwm in board DTS",
        BOARD_DTS,
        r'(&pwm\s*\{\s*status\s*=\s*)"disabled"(\s*;)',
        r'\1"okay"\2',
        "C-09: board DTS disables &pwm and &cpu_regulator to prevent LED GPIO conflict",
    ),
    (
        "C-10: remove early transport_vid return in zx279133_idm_rx_prepare_dsa",
        f"{ZTE_ETH}/zx279133-idm.c",
        r"if\s*\(\s*transport_vid\s*\)\s*\{[^}]*return\s*;\s*\}",
        "/* early transport_vid return removed */",
        "C-10: LAN RX prepare_dsa tags non-zero transport_vid early without preserve_dsa_vlan",
    ),
    (
        "C-11: drop np_ind_lock from zx279133_se_parser_write",
        f"{ZTE_ETH}/zx279133-np.c",
        r"(zx279133_se_parser_write\s*\([^)]*\)\s*\{[^}]*?)mutex_lock\(&eth->np_ind_lock\);",
        r"\1/* np_ind_lock removed */",
        "C-11: ZCAM and SE parser indirect writes serialize on np_ind_lock",
    ),
    (
        "C-12a: revert ONU invlan bit back to BIT(27)",
        f"{ZTE_ETH}/zx279133-native.c",
        r"zx279133_is_board_onu_mcode\(eth\)\s*\?\s*BIT\(18\)\s*:\s*BIT\(27\)",
        "BIT(27)",
        "C-12a: native invlan uses BIT(18) in ONU mode",
    ),
    (
        "C-12b: drop ONU guard from zx279133_native_ssch_global_set",
        f"{ZTE_ETH}/zx279133-native.c",
        r"(zx279133_native_ssch_global_set\s*\([^)]*\)\s*\{[^}]*?)if\s*\(\s*zx279133_is_board_onu_mcode\(eth\)\s*\)\s*return\s+-EOPNOTSUPP\s*;",
        r"\1/* onu guard removed */",
        "C-12b: native ssch_*_set functions reject ONU microcode mode",
    ),
    (
        "C-14: drop zx279133_acl164_has_mac from zx279133_hosts_fdb_event",
        f"{ZTE_ETH}/zx279133-host.c",
        r"zx279133_acl164_has_mac\s*\([^)]*\)",
        "false",
        "C-14: hosts FDB event checks zx279133_acl164_has_mac",
    ),
    (
        "C-16: regress spec.vlan_outer_en back to 1 in zx279133_acl164_flow_replace",
        f"{ZTE_ETH}/zx279133-offload.c",
        r"spec\.vlan_outer_en\s*=\s*ZX279133_ACL164_VLAN_EN_OUTER_ALL\s*;",
        "spec.vlan_outer_en = 1;",
        "C-16: ACL #164 VLAN replace/push sets spec.vlan_outer_en = 0xb8",
    ),
    (
        "C-17: drop ONU rejection in FLOW_CLS_STATS_AGGREGATE",
        f"{ZTE_ETH}/zx279133-offload.c",
        r"if\s*\(\s*zx279133_acl164_active\(offload->np\)\s*\)\s*\{[^}]*-EOPNOTSUPP\s*;\s*\}",
        "if (false) {}",
        "C-17: FLOW_CLS_STATS_AGGREGATE is rejected in ONU ACL #164 mode",
    ),
    (
        "C-18: drop CAP_SYS_RAWIO check in zx279133_9132_write",
        f"{ZTE_ETH}/zx279133-np.c",
        r"capable\(CAP_SYS_RAWIO\)",
        "true",
        "C-18: zx279133_9132_write holds datapath_lock and enforces hardware_prepared + CAP_SYS_RAWIO",
    ),
    (
        "C-19: remove queue != 7 exclusion from IDM RX lan_source",
        f"{ZTE_ETH}/zx279133-idm.c",
        r"&&\s*queue\s*!=\s*7",
        "",
        "C-19: IDM RX lan_source excludes queue 7 (PON management queue)",
    ),
    (
        "C-20a: drop ONU -EOPNOTSUPP guard in zx279133_set_rxfh_common",
        f"{ZTE_ETH}/zx279133-netdev.c",
        r"(zx279133_set_rxfh_common\s*\([^)]*\)\s*\{[\s\S]*?)if\s*\(\s*!ZX279133_MCODE_FEAT_RX_HASH_INDIR\s*\)\s*\{[^}]*\}",
        r"\1/* onu rxfh guard removed */",
        "C-20a: zx279133_set_rxfh_common guards ONU mode and writes ERAM #34 RSS map",
    ),
    (
        "C-20b: drop !eth->hardware_prepared check in zx279133_lan_control_begin",
        f"{ZTE_ETH}/zx279133-netdev.c",
        r"(zx279133_lan_control_begin\s*\([^)]*\)\s*\{[^}]*?)!eth->hardware_prepared\s*\|\|\s*",
        r"\1",
        "C-20b: zx279133_lan_control_begin checks hardware_prepared under datapath_lock",
    ),
    (
        "C-21: re-introduce spec.snat_port overwrite on entry->snat in ACL #164",
        f"{ZTE_ETH}/zx279133-offload.c",
        r"(entry->wan_vlan\s*=\s*data->vlan\.tagged\s*;)",
        r"entry->snat = spec.snat_ip || spec.snat_port;\n\t\1",
        "C-21: ACL #164 preserves IPv4-address-only entry->snat without port-rewrite overwrite",
    ),
    (
        "C-22: revert IPv6 reply key back to untranslated data->dst_v6",
        f"{ZTE_ETH}/zx279133-offload.c",
        r"reply\.src_v6\s*=\s*xlate->dst_v6\s*;",
        "reply.src_v6 = data->dst_v6;",
        "C-22: ACL #164 NAT66 parses IPv6 mangles and builds translated IPv6 reply keys",
    ),
    (
        "C-23: drop baked ACL164 isolate-bypass check in zx279133_ppu_mcode_prepare",
        f"{ZTE_ETH}/zx279133-np.c",
        r"ZX279133_MCODE_FEAT_ACL164_ISO_BYPASS",
        "0U",
        "C-23: Custom SK-D840N microcode contract binds generated CRC and baked RX-hash/ACL164 bypass without cold-load stub",
    ),
    (
        "C-24: drop vlan_slots refcount deduplication in zx279133-acl164.c",
        f"{ZTE_ETH}/zx279133-acl164.c",
        r"st->vlan_slots\[\w+\]\.refcount\+\+;",
        "/* vlan dedup removed */",
        "C-24: ACL #164 ERAM #111 uses refcounted dedup and 4-subtable VLAN SE masks",
    ),
    (
        "C-25: drop pppoe_slots refcount deduplication in zx279133-acl164.c",
        f"{ZTE_ETH}/zx279133-acl164.c",
        r"st->pppoe_slots\[\w+\]\.refcount\+\+;",
        "/* pppoe dedup removed */",
        "C-25: ACL #164 ERAM #116 PPPoE uses locked 64-bit RMW, refcounted dedup, and decap key isolation",
    ),
    (
        "C-26: drop QinQ inner VID mask in zx279133_acl164_program_parser",
        f"{ZTE_ETH}/zx279133-acl164.c",
        r"0x015f0fffU",
        "0x015f0000U",
        "C-26: ACL #164 QinQ configures 6-subtable SE inner VID masks, CVLAN actions, and PPPoE encap guards",
    ),
    (
        "C-27: drop ACL #164 policer BIT(24) enable in zx279133_acl164_entry_build",
        f"{ZTE_ETH}/zx279133-acl164.c",
        r"spec->meter_en\s*\?\s*BIT\(24\)\s*:\s*0",
        "0",
        "C-27: ACL #164 hardware policer (PLCR 64..127) and QoS queue override pack bits cleanly and release meter leases",
    ),
    (
        "C-28: drop entry->users guard in zx279133_acl164_has_mac",
        f"{ZTE_ETH}/zx279133-acl164.c",
        r"ether_addr_equal\(entry->mac,\s*mac\)\s*&&\s*entry->users",
        "ether_addr_equal(entry->mac, mac)",
        "C-28: L2 UNI<->UNI hardware bridge isolates #50 FDB ownership from ACL #164 and enforces DSA/STP FDB sync",
    ),
    (
        "C-29: drop DS-Lite INNER_IP key bit in zx279133_acl164_subkey_build",
        f"{ZTE_ETH}/zx279133-acl164.c",
        r"sub_key\[18\]\s*\|=\s*ZX279133_ACL164_KEY_INNER_IP;",
        "/* dslite inner-ip bit dropped */",
        "C-29: Phase 4A DSCP/ECN (r32.8), DS-Lite (#116..#119 + INNER_IP key + MTU), and DUP 1 port mirroring enforce hardware bounds",
    ),
    (
        "C-30: drop VxLAN key bit in zx279133_acl164_subkey_build",
        f"{ZTE_ETH}/zx279133-acl164.c",
        r"sub_key\[19\]\s*\|=\s*ZX279133_ACL164_KEY_VXLAN;",
        "/* vxlan key bit dropped */",
        "C-30: Phase 4B 6rd, VxLAN (#112 slot reservation + k_vxlan_flag mask), and Multicast #53 DUP 2 enforce fail-closed guards",
    ),
]


def split_file_patches(txt: str):
    lines = txt.splitlines(keepends=True)
    blocks, cur = [], []
    for i, line in enumerate(lines):
        is_new = line.startswith("diff --git ") or (
            line.startswith("--- ")
            and i + 1 < len(lines)
            and lines[i + 1].startswith("+++ ")
            and (not cur or not any(l.startswith("diff --git ") for l in cur[-5:]))
        )
        if is_new and cur:
            blocks.append("".join(cur))
            cur = []
        cur.append(line)
    if cur:
        blocks.append("".join(cur))
    return blocks


def filter_zte_patch(txt: str) -> str:
    kept = []
    for block in split_file_patches(txt):
        match = re.search(r"^\+\+\+ b/(\S+)", block, re.M)
        if match and ALLOW_PATCH_RE.match(match.group(1)):
            kept.append(block)
    return "".join(kept)


def materialize_real_tree(dest: Path) -> Path:
    """Reconstruct the real ZTE NPU/PON/Switch/DTS tree from repo patches + overlay."""
    dest.mkdir(parents=True, exist_ok=True)
    subprocess.run(["git", "init", "-q"], cwd=dest, check=True)
    subprocess.run(["git", "config", "core.autocrlf", "false"], cwd=dest, check=True)

    for name in ZTE_73_PATCHES:
        pf = ROOT / "kernel-patches/7.3" / name
        txt = filter_zte_patch(pf.read_text(encoding="utf-8"))
        if not txt.strip():
            continue
        res = subprocess.run(
            ["git", "apply", "--whitespace=nowarn"],
            input=txt.encode("utf-8"),
            cwd=dest,
            capture_output=True,
        )
        if res.returncode != 0:
            raise SystemExit(f"failed to apply 7.3/{name}: {res.stderr.decode(errors='replace')}")

    manifest = json.loads(
        (ROOT / "kernel-patches/7.3-local/MANIFEST.json").read_text(encoding="utf-8")
    )
    for entry in manifest["patches"]:
        pf = ROOT / "kernel-patches/7.3-local" / entry["file"]
        txt = filter_zte_patch(pf.read_text(encoding="utf-8"))
        if not txt.strip():
            continue
        res = subprocess.run(
            ["git", "apply", "--whitespace=nowarn"],
            input=txt.encode("utf-8"),
            cwd=dest,
            capture_output=True,
        )
        if res.returncode != 0:
            raise SystemExit(
                f"failed to apply 7.3-local/{entry['file']}: {res.stderr.decode(errors='replace')}"
            )

    ovl = ROOT / "kernel-overlays-73"
    for src in ovl.rglob("*"):
        if src.is_file():
            dst = dest / src.relative_to(ovl)
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(src, dst)

    # Dynamically assemble the custom microcode header and firmware matching
    # tools/apply-sk-overlay-73.sh.
    res = subprocess.run(
        [
            sys.executable,
            str(ROOT / "npu-mcode/build_mcode.py"),
            "--out-bin",
            str(dest / "firmware/zte/zx279133/mcode_intel.bin"),
            "--out-header",
            str(dest / f"{ZTE_ETH}/zx279133-mcode-gen.h"),
        ],
        capture_output=True,
        text=True,
    )
    if res.returncode != 0:
        raise SystemExit(f"failed to assemble custom microcode: {res.stderr}")

    (dest / "Makefile").write_text("# reconstructed 7.3 tree from repo patches\n",
                                   encoding="utf-8", newline="\n")
    return dest


def copy_tree(source_tree: Path, dest: Path) -> Path:
    """Copy the files the gate inspects out of source_tree into dest."""
    dest.mkdir(parents=True, exist_ok=True)
    (dest / "Makefile").write_text("# controls tree copy\n",
                                   encoding="utf-8", newline="\n")
    for rel in REQUIRED_FILES:
        src = source_tree / rel
        if not src.is_file():
            raise SystemExit(f"the tree is missing {src}")
        dst = dest / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src, dst)
    for opt_rel in OPTIONAL_HEADERS:
        src = source_tree / opt_rel
        if src.is_file():
            dst = dest / opt_rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(src, dst)
    return dest


def drop_r1h1_bit27(text: str, tree: Path):
    """Strip BIT(27) and any *ISOLAT* BIT(27) macro inside isolate_apply / isolate_en_set."""
    sources = [text]
    for hdr_rel in OPTIONAL_HEADERS:
        hdr_path = tree / hdr_rel
        if hdr_path.is_file():
            sources.append(hdr_path.read_text(encoding="utf-8", errors="replace"))
    macros = []
    for src in sources:
        for m in re.findall(
            r"#\s*define\s+([A-Za-z_][A-Za-z0-9_]*)\s+(?:\(\s*)?BIT\s*\(\s*27\s*\)(?:\s*\))?",
            src,
        ):
            if "ISOLAT" in m.upper():
                macros.append(m)

    total = 0
    for fn_name in ("zx279133_9132_isolate_apply", "zx279133_9132_port_isolate_en_set"):
        match = re.search(rf"\b{fn_name}\s*\([^)]*\)\s*\{{", text)
        if not match:
            continue
        start = match.end() - 1
        depth = 0
        end = None
        for i in range(start, len(text)):
            if text[i] == "{":
                depth += 1
            elif text[i] == "}":
                depth -= 1
                if depth == 0:
                    end = i + 1
                    break
        if end is None:
            continue
        body = text[start:end]
        mutated, count = re.subn(r"\bBIT\s*\(\s*27\s*\)", "0", body)
        for m in macros:
            mutated, c = re.subn(rf"\b{re.escape(m)}\b", "0", mutated)
            count += c
        if count:
            text = text[:start] + mutated + text[end:]
            total += count
    return text, total


def run_gate(tree: Path, summary_path: Path = None):
    env = dict(os.environ)
    if summary_path is None:
        env.pop("GITHUB_STEP_SUMMARY", None)
    else:
        env["GITHUB_STEP_SUMMARY"] = str(summary_path)
    result = subprocess.run(
        [sys.executable, str(GATE), "--tree", str(tree)],
        capture_output=True,
        text=True,
        env=env,
        encoding="utf-8",
        errors="replace",
    )
    failed = set()
    for line in (result.stdout + result.stderr).splitlines():
        match = re.match(r"^\s*\[FAIL\]\s+(.+?)(?:\s+-\s+.*)?$", line)
        if match:
            failed.add(match.group(1))
    return failed, result.returncode, result.stdout + result.stderr


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--tree",
        type=Path,
        default=None,
        help="prepared kernel tree; omit to reconstruct directly from repo patches",
    )
    args = parser.parse_args(argv)

    checks = 0
    failures = []

    def check(ok, what, detail=""):
        nonlocal checks
        checks += 1
        if ok:
            print(f"  ok   {what}")
        else:
            print(f"  FAIL {what}" + (f" - {detail}" if detail else ""))
            failures.append(what)

    mode = f"real tree {args.tree}" if args.tree is not None else "reconstructed repo patch tree"
    print(f"NPU hardening gate controls ({mode})")

    with tempfile.TemporaryDirectory(prefix="sk-npu-hardening-") as tmp:
        work = Path(tmp)
        base_tree = args.tree if args.tree is not None else materialize_real_tree(work / "base")

        good = copy_tree(base_tree, work / "good")
        failed, rc, out = run_gate(good)
        check(rc == 0 and not failed, "positive control passes all gate checks",
              ", ".join(sorted(failed)[:3]) or out.strip().splitlines()[-1])

        # Verify write_summary() appends instead of clobbering existing content.
        summary = work / "step-summary.md"
        summary.write_text("### Prior step\n\nkept\n\n", encoding="utf-8", newline="\n")
        s_failed, s_rc, _ = run_gate(good, summary_path=summary)
        summary_text = summary.read_text(encoding="utf-8")
        check(
            s_rc == 0 and not s_failed
            and "### Prior step" in summary_text
            and "### ZX279133 NPU hardening invariants" in summary_text,
            "write_summary appends to GITHUB_STEP_SUMMARY without clobbering",
        )

        for idx, (name, rel, pattern, repl, expected) in enumerate(MUTATIONS, 1):
            bad = copy_tree(base_tree, work / f"bad-{idx:02d}")
            target = bad / rel
            text = target.read_text(encoding="utf-8")
            if pattern is None and repl == "drop_r1h1_bit27":
                mutated, count = drop_r1h1_bit27(text, bad)
            else:
                mutated, count = re.subn(pattern, repl, text, count=1)
            if count == 0:
                check(False, f"{name} - mutation pattern did not match {rel}")
                continue
            target.write_text(mutated, encoding="utf-8", newline="\n")
            failed, rc, _ = run_gate(bad)
            if rc != 0 and expected in failed:
                check(True, f"{name} -> red on '{expected}'")
            else:
                check(False, f"{name} -> expected red on '{expected}'",
                      f"rc={rc}, failed={sorted(failed)[:3]}")

    print(f"\n{checks} control(s), {len(failures)} failed")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
