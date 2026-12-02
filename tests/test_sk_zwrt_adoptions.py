#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Offline verification suite for optimizations adopted from fxfall/ZWRT.

Covers:
  - Kernel local patches 380..410 manifest lock and key safety invariants
  - Zero remaining deprecated system_wq / schedule[_delayed]_work in kernel-overlays-73
  - 13_zte-dhcp-duid-ll syntax and sandboxed migration state-machine tests
  - ppp.sh syntax and missing-syncdial silence check
  - netifd init script syntax, stop_service wait loop, and overlay patch checks
  - odhcpd and firewall4 007 overlay patch integrity checks
"""

from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

REPO = Path(__file__).resolve().parents[1]
LOCAL_DIR = REPO / "kernel-patches/7.3-local"
OVERLAY_ZTE = REPO / "kernel-overlays-73/drivers/net/ethernet/zte"


def find_sh() -> str:
    sh = shutil.which("sh")
    if sh:
        return sh
    for cand in (
        r"C:\Program Files\Git\usr\bin\sh.exe",
        r"C:\Program Files\Git\bin\sh.exe",
        r"C:\Program Files (x86)\Git\usr\bin\sh.exe",
        r"C:\Program Files (x86)\Git\bin\sh.exe",
    ):
        if os.path.exists(cand):
            return cand
    raise RuntimeError("POSIX sh not found")


def test_local_manifest_and_patches() -> None:
    manifest = json.loads((LOCAL_DIR / "MANIFEST.json").read_text(encoding="utf-8"))
    by_name = {item["file"]: item for item in manifest["patches"]}
    expected = (
        "380-sk-flowtable-teardown-uaf-fix.patch",
        "390-sk-migrate-system-dfl-wq.patch",
        "400-sk-netfilter-funnel-tuning.patch",
        "410-sk-phy-rtl8221b-skip-mmd30.patch",
    )
    for name in expected:
        assert name in by_name, f"missing {name} in MANIFEST.json"
        payload = (LOCAL_DIR / name).read_bytes()
        assert b"\r\n" not in payload, f"{name} must use LF line endings"
        assert len(payload) == by_name[name]["bytes"], f"byte mismatch for {name}"
        assert (
            hashlib.sha256(payload).hexdigest() == by_name[name]["sha256"]
        ), f"sha256 mismatch for {name}"

    p380 = (LOCAL_DIR / expected[0]).read_text(encoding="utf-8")
    for token in (
        "NF_FLOWTABLE_CLOSING",
        "nf_flowtable_closing(",
        "nf_flow_table_do_count(",
        "nf_flow_table_do_force_del(",
        "zte_nppt_get_info(offload->np, &info);",
        "!info.ready && !entry->refused && !entry->retired",
    ):
        assert token in p380, f"380 missing required guard: {token}"

    p390 = (LOCAL_DIR / expected[1]).read_text(encoding="utf-8")
    assert "system_dfl_wq" in p390
    for added in [
        ln[1:] for ln in p390.splitlines() if ln.startswith("+") and not ln.startswith("+++")
    ]:
        assert not re.search(
            r"\b(system_wq|schedule_work|schedule_delayed_work)\b", added
        ), f"390 added deprecated workqueue call: {added}"

    p400 = (LOCAL_DIR / expected[2]).read_text(encoding="utf-8")
    for token in (
        "u8 ft_admit_pkts;",
        "nf_conntrack_htable_size = 16384;",
        "static_assert(offsetof(struct nf_conn, ext)",
        "IPS_SEEN_REPLY_BIT",
        "admit_pkts",
        "skip_ctrl_udp",
    ):
        assert token in p400, f"400 missing required logic: {token}"
    assert "nf_flow_sqm_" not in p400, "400 must not depend on ZWRT 317 SQM hooks"

    p410 = (LOCAL_DIR / expected[3]).read_text(encoding="utf-8")
    for token in (
        "0x001cc849",
        "0x001cc84a",
        "MDIO_MMD_VEND1",
        "phy_c45_skip_mmd_read(",
    ):
        assert token in p410, f"410 missing required RTL8221B guard: {token}"


def test_kernel_overlay_no_deprecated_system_wq() -> None:
    pat = re.compile(r"\b(system_wq|schedule_work|schedule_delayed_work)\b")
    for src in sorted(OVERLAY_ZTE.glob("*.[ch]")):
        text = src.read_text(encoding="utf-8")
        hit = pat.search(text)
        assert hit is None, f"{src.name} still uses deprecated {hit.group(0)}"


def test_shell_scripts_syntax_and_lf() -> None:
    sh = find_sh()
    scripts = (
        REPO / "overlays/target/linux/zte/zx279133/base-files/etc/uci-defaults/13_zte-dhcp-duid-ll",
        REPO / "overlays/package/network/config/netifd/files/etc/init.d/network",
        REPO / "overlays/package/network/services/ppp/files/ppp.sh",
    )
    for script in scripts:
        raw = script.read_bytes()
        assert b"\r\n" not in raw, f"{script} must use LF line endings"
        res = subprocess.run([sh, "-n", str(script)], capture_output=True, text=True)
        assert res.returncode == 0, f"sh -n failed for {script}: {res.stderr}"


def test_duid_ll_migration_state_machine() -> None:
    sh = find_sh()
    script = (
        REPO
        / "overlays/target/linux/zte/zx279133/base-files/etc/uci-defaults/13_zte-dhcp-duid-ll"
    )
    body = script.read_text(encoding="utf-8")

    # Strip the trailing main invocation so we can exercise helper functions and
    # the decision flow with a mocked uci + discover_hw_mac in a sandbox.
    marker = 'cur="$(uci -q get network.globals.dhcp_default_duid)"'
    assert marker in body, "unexpected 13_zte-dhcp-duid-ll structure"
    prefix, suffix = body.split(marker, 1)

    def run_case(init_duid: str, init_migrated: str) -> tuple[str, str]:
        with tempfile.TemporaryDirectory() as td:
            tdp = Path(td)
            state_duid = tdp / "duid"
            state_mig = tdp / "migrated"
            if init_duid:
                state_duid.write_text(init_duid + "\n", encoding="utf-8")
            if init_migrated:
                state_mig.write_text(init_migrated + "\n", encoding="utf-8")

            harness = tdp / "harness.sh"
            harness.write_text(
                "#!/bin/sh\n"
                f'STATE_DUID="{state_duid.as_posix()}"\n'
                f'STATE_MIG="{state_mig.as_posix()}"\n'
                "uci() {\n"
                '  if [ "$1" = "-q" ]; then shift; fi\n'
                '  cmd="$1"; shift\n'
                '  case "$cmd" in\n'
                '    get)\n'
                '      case "$1" in\n'
                '        network.globals) return 0 ;;\n'
                '        system.@system\\[0\\]) return 0 ;;\n'
                '        network.globals.dhcp_default_duid) [ -f "$STATE_DUID" ] && cat "$STATE_DUID" || return 1 ;;\n'
                '        system.@system\\[0\\].zte_duid_ll_migrated) [ -f "$STATE_MIG" ] && cat "$STATE_MIG" || return 1 ;;\n'
                '        *) return 1 ;;\n'
                '      esac ;;\n'
                '    set)\n'
                '      case "$1" in\n'
                '        network.globals.dhcp_default_duid=*) printf "%s\\n" "${1#*=}" > "$STATE_DUID" ;;\n'
                '        system.@system\\[0\\].zte_duid_ll_migrated=*) printf "%s\\n" "${1#*=}" > "$STATE_MIG" ;;\n'
                '      esac ;;\n'
                '    commit) : ;;\n'
                '  esac\n'
                "}\n"
                + prefix
                + '\ndiscover_hw_mac() { printf "d0:45:8d:84:09:00"; }\n'
                + marker
                + suffix,
                encoding="utf-8",
                newline="\n",
            )
            env = os.environ.copy()
            sh_dir = str(Path(sh).parent)
            env["PATH"] = sh_dir + os.pathsep + env.get("PATH", "")
            r = subprocess.run([sh, str(harness)], capture_output=True, text=True, env=env)
            assert r.returncode == 0, f"duid-ll harness failed: {r.stderr}"
            duid_out = state_duid.read_text(encoding="utf-8").strip() if state_duid.exists() else ""
            mig_out = state_mig.read_text(encoding="utf-8").strip() if state_mig.exists() else ""
            return duid_out, mig_out

    # 1. Fresh boot (unset) -> sets 00030001 + MAC and marks migrated
    duid, mig = run_case("", "")
    assert duid == "00030001d0458d840900", f"unexpected fresh DUID: {duid}"
    assert mig == "1"

    # 2. Auto-generated Type 4 DUID-UUID -> migrated once to DUID-LL
    duid, mig = run_case("00040123456789abcdef0123456789abcdef", "")
    assert duid == "00030001d0458d840900", f"failed to migrate auto UUID: {duid}"
    assert mig == "1"

    # 3. User-customized DUID -> preserved untouched
    duid, mig = run_case("000100012a2b2c2d112233445566", "")
    assert duid == "000100012a2b2c2d112233445566", f"clobbered custom DUID: {duid}"
    assert mig == "1"

    # 4. Already migrated with user-reverted Type 4 UUID -> preserved (idempotent)
    duid, mig = run_case("0004aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "1")
    assert duid == "0004aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", f"re-migrated after flag set: {duid}"


def test_ppp_syncdial_silence() -> None:
    sh = find_sh()
    ppp = (REPO / "overlays/package/network/services/ppp/files/ppp.sh").read_text(
        encoding="utf-8"
    )
    assert '[ "$(uci -q get syncdial.config.enabled)" = "1" ]' in ppp
    assert '-eq "1"' not in ppp

    # Execute the exact guard with a failing uci stub; expect zero stderr noise.
    r = subprocess.run(
        [
            sh,
            "-c",
            'uci() { return 1; }; syncppp_option=""; '
            '[ "$(uci -q get syncdial.config.enabled)" = "1" ] && syncppp_option=bad; '
            'printf "%s" "$syncppp_option"',
        ],
        capture_output=True,
        text=True,
    )
    assert r.returncode == 0
    assert r.stdout == ""
    assert r.stderr == ""


def test_network_init_and_package_patches() -> None:
    net_init = (
        REPO / "overlays/package/network/config/netifd/files/etc/init.d/network"
    ).read_text(encoding="utf-8")
    assert 'ubus call network.device status 2>/dev/null | grep -q \'"up": true\'' in net_init

    netifd_patch = (
        REPO
        / "overlays/package/network/config/netifd/patches/001-vlandev-macvlan-cleanup-stale-device.patch"
    ).read_text(encoding="utf-8")
    assert "system_vlandev_del" in netifd_patch
    assert "system_macvlan_del" in netifd_patch

    odhcpd_patch = (
        REPO
        / "overlays/package/network/services/odhcpd/patches/001-router-ratelimit-no-default-route-warn.patch"
    ).read_text(encoding="utf-8")
    assert "RA_WARN_INTERVAL" in odhcpd_patch
    assert "300" in odhcpd_patch

    fw4_patch = (
        REPO
        / "overlays/package/network/config/firewall4/sk-patches/007-fw4-resolve-pon-vlan-and-sw-flowtable-devices.patch"
    ).read_text(encoding="utf-8")
    assert "devstatus ? devstatus[devname] : null" in fw4_patch
    assert "'VLAN', '8021q', '8021ad'" in fw4_patch


def main() -> int:
    tests = (
        test_local_manifest_and_patches,
        test_kernel_overlay_no_deprecated_system_wq,
        test_shell_scripts_syntax_and_lf,
        test_duid_ll_migration_state_machine,
        test_ppp_syncdial_silence,
        test_network_init_and_package_patches,
    )
    for fn in tests:
        fn()
    print(f"test_sk_zwrt_adoptions: {len(tests)} checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
