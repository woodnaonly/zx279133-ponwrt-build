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
OVERLAY_ROOT = REPO / "kernel-overlays-73"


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
    checked = 0
    for src in sorted(OVERLAY_ROOT.rglob("*.[ch]")):
        checked += 1
        text = src.read_text(encoding="utf-8")
        hit = pat.search(text)
        rel = src.relative_to(OVERLAY_ROOT).as_posix()
        assert hit is None, f"{rel} still uses deprecated {hit.group(0)}"
    assert checked >= 5, f"expected recursive scan of kernel-overlays-73, found only {checked}"


def test_shell_scripts_syntax_and_lf() -> None:
    sh = find_sh()
    scripts = (
        REPO / "overlays/target/linux/zte/zx279133/base-files/etc/uci-defaults/13_zte-dhcp-duid-ll",
        REPO / "overlays/package/network/config/netifd/files/etc/init.d/network",
        REPO / "overlays/package/network/services/ppp/files/ppp.sh",
        REPO / "overlays/package/network/services/ppp/files/lib/netifd/ppp6-up",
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


def test_ppp6_up_static_dhcpv6_guard() -> None:
    sh = find_sh()
    script = REPO / "overlays/package/network/services/ppp/files/lib/netifd/ppp6-up"
    body = script.read_text(encoding="utf-8")
    assert "check_static_dhcpv6()" in body
    assert 'Skip dynamic ${PPP_IPPARAM}_6' in body

    def run_case(sections: list[tuple[str, dict[str, str]]]) -> tuple[str, str]:
        with tempfile.TemporaryDirectory() as td:
            tdp = Path(td)
            fake_funcs = tdp / "functions.sh"
            fake_proto = tdp / "netifd-proto.sh"
            fake_net = tdp / "network"
            ubus_log = tdp / "ubus.log"
            logger_log = tdp / "logger.log"
            fake_net.write_text("# mocked uci network\n", encoding="utf-8", newline="\n")

            fake_proto.write_text(
                "proto_init_update() { :; }\n"
                "proto_set_keep() { :; }\n"
                "proto_add_ipv6_address() { :; }\n"
                "proto_send_update() { :; }\n"
                "json_init() { JSON_OUT=''; }\n"
                'json_add_string() { JSON_OUT="$JSON_OUT $1=$2"; }\n'
                'json_add_boolean() { JSON_OUT="$JSON_OUT $1=$2"; }\n'
                "json_close_object() { :; }\n"
                'json_dump() { printf "%s" "$JSON_OUT"; }\n',
                encoding="utf-8",
                newline="\n",
            )
            sec_names = " ".join(name for name, _ in sections)
            assigns = []
            for name, opts in sections:
                for k, v in opts.items():
                    assigns.append(f"CFG_{name}_{k}='{v}'")
            fake_funcs.write_text(
                "config_load() {\n"
                f"  SECS='{sec_names}'\n"
                + "".join(f"  {line}\n" for line in assigns)
                + "}\n"
                'config_foreach() { fn="$1"; for s in $SECS; do "$fn" "$s"; done; }\n'
                'config_get() { eval "$1=\\${CFG_${2}_${3}:-}"; }\n'
                'config_get_bool() { eval "_v=\\${CFG_${2}_${3}:-}"; [ -z "$_v" ] && _v="$4"; eval "$1=\\"$_v\\""; }\n',
                encoding="utf-8",
                newline="\n",
            )

            patched = (
                body.replace("/lib/netifd/netifd-proto.sh", fake_proto.as_posix())
                .replace("/lib/functions.sh", fake_funcs.as_posix())
                .replace("/etc/config/network", fake_net.as_posix())
                .replace("/etc/ppp/ip-up.d", (tdp / "no-ip-up.d").as_posix())
            )
            harness = tdp / "run.sh"
            harness.write_text(
                "#!/bin/sh\n"
                "fw3() { return 1; }\n"
                f'logger() {{ printf "%s\\n" "$*" >> "{logger_log.as_posix()}"; }}\n'
                f'ubus() {{ printf "%s\\n" "$*" >> "{ubus_log.as_posix()}"; }}\n'
                "IFNAME=pppoe-wan\n"
                "AUTOIPV6=1\n"
                "set -- pppoe-wan tty 0 10.0.0.1 10.0.0.2 wan\n"
                + patched.split("\n", 1)[1],
                encoding="utf-8",
                newline="\n",
            )
            env = os.environ.copy()
            env["PATH"] = str(Path(sh).parent) + os.pathsep + env.get("PATH", "")
            r = subprocess.run([sh, str(harness)], capture_output=True, text=True, env=env)
            assert r.returncode == 0, f"ppp6-up harness failed: {r.stderr}"
            u = ubus_log.read_text(encoding="utf-8").strip() if ubus_log.exists() else ""
            lg = logger_log.read_text(encoding="utf-8").strip() if logger_log.exists() else ""
            return u, lg

    # 1. Active static wan6 bound to @wan -> skips dynamic wan_6
    u, lg = run_case([("wan6", {"proto": "dhcpv6", "device": "@wan"})])
    assert u == "", f"expected no dynamic wan_6, got: {u}"
    assert "Skip dynamic wan_6: static dhcpv6 interface 'wan6' already bound to @wan" in lg

    # 2. Active static wan6 using legacy ifname='@wan' -> skips dynamic wan_6
    u, lg = run_case([("wan6", {"proto": "dhcpv6", "ifname": "@wan"})])
    assert u == "", f"expected no dynamic wan_6 for legacy ifname, got: {u}"
    assert "Skip dynamic wan_6: static dhcpv6 interface 'wan6' already bound to @wan" in lg

    # 3. Disabled static wan6 -> still creates dynamic wan_6
    u, _ = run_case([("wan6", {"proto": "dhcpv6", "device": "@wan", "disabled": "1"})])
    assert "add_dynamic" in u and "name=wan_6" in u

    # 4. auto='0' static wan6 -> still creates dynamic wan_6
    u, _ = run_case([("wan6", {"proto": "dhcpv6", "device": "@wan", "auto": "0"})])
    assert "add_dynamic" in u and "name=wan_6" in u

    # 5. No static dhcpv6 on @wan -> creates dynamic wan_6
    u, _ = run_case([("wan", {"proto": "pppoe", "device": "eth0"})])
    assert "add_dynamic" in u and "name=wan_6" in u


def test_new_zwrt_adoptions_round2() -> None:
    manifest = json.loads(
        (REPO / "kernel-patches/7.3-local/MANIFEST.json").read_text(encoding="utf-8")
    )
    by_file = {entry["file"]: entry for entry in manifest["patches"]}
    for name in (
        "340-sk-zx279133-bosa-optical.patch",
        "420-sk-offload-inetaddr-evict.patch",
        "430-sk-idm-works-devm-cancel.patch",
    ):
        assert name in by_file, f"missing {name} in MANIFEST.json"
        path = REPO / "kernel-patches/7.3-local" / name
        raw = path.read_bytes()
        assert by_file[name]["bytes"] == len(raw), f"bytes mismatch for {name}"
        assert by_file[name]["sha256"] == hashlib.sha256(raw).hexdigest(), (
            f"sha256 mismatch for {name}"
        )

    p420 = (REPO / "kernel-patches/7.3-local/420-sk-offload-inetaddr-evict.patch").read_text(
        encoding="utf-8"
    )
    for tok in (
        "register_inetaddr_notifier",
        "unregister_inetaddr_notifier",
        "zx279133_ipv4_local_active",
        "zx279133_offload_addr_work",
        "system_dfl_wq",
        "ONU ACL164 IPv4 SNAT source address is not active",
    ):
        assert tok in p420, f"missing {tok} in 420-sk-offload-inetaddr-evict.patch"
    assert "system_wq" not in p420

    p430 = (REPO / "kernel-patches/7.3-local/430-sk-idm-works-devm-cancel.patch").read_text(
        encoding="utf-8"
    )
    assert "zx279133_idm_works_cancel" in p430
    assert "tx_reclaim_work" in p430 and "rx_refill_work" in p430

    assert (
        REPO / "overlays/target/linux/zte/zx279133/base-files/etc/hotplug.d/iface/15-zx279133-wan-ports"
    ).is_file()
    assert not (
        REPO / "overlays/target/linux/zte/zx279133/base-files/etc/hotplug.d/iface/90-zx279133-wan-ports"
    ).exists()

    dts = (REPO / "kernel-overlays-73/arch/arm64/boot/dts/zte/zx279133-sk-d840n.dts").read_text(
        encoding="utf-8"
    )
    for tok in (
        'compatible = "gpio-keys";',
        "button-reset {",
        "gpios = <&gpio0 0 GPIO_ACTIVE_LOW>;",
        "linux,code = <KEY_RESTART>;",
        "led-boot = &led_power;",
        "led-failsafe = &led_power;",
        "led-running = &led_power;",
        "led-upgrade = &led_power;",
        "secmon_reserved: buffer@9ff70000 {",
        "/delete-property/ cpu-supply;",
    ):
        assert tok in dts, f"missing {tok} in zx279133-sk-d840n.dts"

    zte_pond = (REPO / "tools/zte-pon-tools/src/main.c").read_text(encoding="utf-8")
    assert 'openlog("zte-pond"' in zte_pond and "syslog(" in zte_pond and "closelog();" in zte_pond

    prepush = (REPO / "tools/prepush.py").read_text(encoding="utf-8")
    assert '"/lib/netifd/"' in prepush

    cfg = (REPO / "scripts/configure-sk-d840n.sh").read_text(encoding="utf-8")
    assert "CONFIG_PACKAGE_kmod-gpio-button-hotplug=y" in cfg

    mgmt = (REPO / "scripts/check-sk-d840n-management.sh").read_text(encoding="utf-8")
    for tok in ("13_zte-dhcp-duid-ll", "15-zx279133-wan-ports", "check_static_dhcpv6"):
        assert tok in mgmt, f"missing {tok} in check-sk-d840n-management.sh"


def test_new_zwrt_adoptions_round3() -> None:
    sh = find_sh()
    manifest = json.loads(
        (REPO / "kernel-patches/7.3-local/MANIFEST.json").read_text(encoding="utf-8")
    )
    by_file = {entry["file"]: entry for entry in manifest["patches"]}
    p440_name = "440-sk-mtd-spinand-extra-ids.patch"
    assert p440_name in by_file, f"missing {p440_name} in MANIFEST.json"
    p440_path = REPO / "kernel-patches/7.3-local" / p440_name
    raw = p440_path.read_bytes()
    assert by_file[p440_name]["bytes"] == len(raw)
    assert by_file[p440_name]["sha256"] == hashlib.sha256(raw).hexdigest()

    p440 = p440_path.read_text(encoding="utf-8")
    for tok in (
        "DS35Q2GA",
        "DS35Q2GB",
        "DS35Q2GBS",
        "FS35ND02G",
        "HYF2GQ4UDACAE",
        "F50L2G41LB",
        "FM25S02A",
        "XT26G02C",
    ):
        assert tok in p440, f"missing {tok} in {p440_name}"
    assert "+++ b/drivers/mtd/nand/spi/unim.c" not in p440, (
        "440 patch must not touch board-verified unim.c"
    )
    assert "+++ b/drivers/mtd/nand/spi/Makefile" not in p440, (
        "440 patch must not touch drivers/mtd/nand/spi/Makefile"
    )

    # Guard board-verified unim.c against ZWRT planes_per_lun=2 regression
    unim = (REPO / "kernel-overlays-73/drivers/mtd/nand/spi/unim.c").read_text(encoding="utf-8")
    assert "NAND_MEMORG(1, 2048, 128, 64, 2048, 40, 1, 1, 1)" in unim

    # Verify idempotent Linux 7.3 crypto.mk/lib.mk crc32/libcrc32c kmod fix in configure-sk-d840n.sh
    cfg = (REPO / "scripts/configure-sk-d840n.sh").read_text(encoding="utf-8")
    assert "skd840n_fix_linux73_crc32_kmods()" in cfg
    fn_start = cfg.index("skd840n_fix_linux73_crc32_kmods() {")
    fn_end = cfg.index("\n}\n", fn_start) + 3
    fn_body = cfg[fn_start:fn_end]

    with tempfile.TemporaryDirectory() as td:
        tdp = Path(td)
        mods = tdp / "package/kernel/linux/modules"
        mods.mkdir(parents=True)
        crypto_mk = mods / "crypto.mk"
        lib_mk = mods / "lib.mk"
        crypto_mk.write_text(
            "define KernelPackage/crypto-crc32\n"
            "  FILES:=$(LINUX_DIR)/crypto/crc32_generic.ko\n"
            "  AUTOLOAD:=$(call AutoLoad,04,crc32_generic,1)\n"
            "endef\n",
            encoding="utf-8",
            newline="\n",
        )
        lib_mk.write_text(
            "define KernelPackage/lib-crc32c\n"
            "  SUBMENU:=$(LIB_MENU)\n"
            "  KCONFIG:=CONFIG_LIBCRC32C\n"
            "  FILES:=$(LINUX_DIR)/lib/libcrc32c.ko\n"
            "  AUTOLOAD:=$(call AutoProbe,libcrc32c)\n"
            "endef\n",
            encoding="utf-8",
            newline="\n",
        )
        runner = tdp / "run.sh"
        runner.write_text(
            "#!/bin/sh\nset -eu\n"
            + fn_body
            + f'skd840n_fix_linux73_crc32_kmods "{tdp.as_posix()}"\n'
            + f'skd840n_fix_linux73_crc32_kmods "{tdp.as_posix()}"\n',
            encoding="utf-8",
            newline="\n",
        )
        env = os.environ.copy()
        env["PATH"] = str(Path(sh).parent) + os.pathsep + env.get("PATH", "")
        r = subprocess.run([sh, str(runner)], capture_output=True, text=True, env=env)
        assert r.returncode == 0, f"crc32 kmod fixer failed: {r.stderr}"
        c_out = crypto_mk.read_text(encoding="utf-8")
        l_out = lib_mk.read_text(encoding="utf-8")
        assert "$(if $(call kernel_patchver_ge,6.18),crc32-cryptoapi,crc32_generic).ko" in c_out
        assert "AutoLoad,04,$(if $(call kernel_patchver_ge,6.18),crc32-cryptoapi,crc32_generic),1" in c_out
        assert "KCONFIG:=CONFIG_LIBCRC32C@lt6.18" in l_out
        assert "FILES:=$(if $(call kernel_patchver_ge,6.18),,$(LINUX_DIR)/lib/libcrc32c.ko)" in l_out
        assert "AUTOLOAD:=$(if $(call kernel_patchver_ge,6.18),,$(call AutoProbe,libcrc32c))" in l_out

    for doc in ("README.md", "README.en.md"):
        text = (REPO / doc).read_text(encoding="utf-8")
        assert "JM01" in text and "native241" in text and "zxboot" in text


def test_new_zwrt_adoptions_round4() -> None:
    sh = find_sh()
    manifest = json.loads(
        (REPO / "kernel-patches/7.3-local/MANIFEST.json").read_text(encoding="utf-8")
    )
    by_file = {entry["file"]: entry for entry in manifest["patches"]}
    for name in (
        "340-sk-zx279133-bosa-optical.patch",
        "450-sk-flow-indr-cleanup.patch",
    ):
        assert name in by_file, f"missing {name} in MANIFEST.json"
        path = REPO / "kernel-patches/7.3-local" / name
        raw = path.read_bytes()
        assert b"\r\n" not in raw, f"{name} must use LF line endings"
        assert by_file[name]["bytes"] == len(raw), f"bytes mismatch for {name}"
        assert by_file[name]["sha256"] == hashlib.sha256(raw).hexdigest(), (
            f"sha256 mismatch for {name}"
        )

    p450 = (REPO / "kernel-patches/7.3-local/450-sk-flow-indr-cleanup.patch").read_text(
        encoding="utf-8"
    )
    for tok in (
        "net/core/flow_offload.c",
        "cur->data == data && cur->dev == dev",
        "indir_dev_remove(void *data, struct net_device *dev)",
        "if (added && bo && list_empty(&bo->cb_list) && type == TC_SETUP_FT)",
        "indir_dev_remove(data, dev);",
    ):
        assert tok in p450, f"missing {tok} in 450-sk-flow-indr-cleanup.patch"

    wf = (REPO / ".github/workflows/build-sk-d840n-73.yml").read_text(encoding="utf-8")
    assert "--file net/core/flow_offload.c" in wf

    p340 = (REPO / "kernel-patches/7.3-local/340-sk-zx279133-bosa-optical.patch").read_text(
        encoding="utf-8"
    )
    for tok in (
        "#include <linux/delay.h>",
        "BOSA_A2_PW_START",
        "BOSA_GN95_DEFAULT_PAGE",
        "BOSA_PW_DELAY_MIN_US",
        "BOSA_PAGE_DELAY_MIN_US",
        "zx_bosa_unlock_ff",
        "zx_bosa_select_page",
        "usleep_range(BOSA_PAGE_DELAY_MIN_US, BOSA_PAGE_DELAY_MAX_US)",
    ):
        assert tok in p340, f"missing {tok} in 340-sk-zx279133-bosa-optical.patch"

    base = REPO / "overlays/target/linux/zte/zx279133/base-files"
    for rel in (
        "usr/libexec/zx279133-wan-ports",
        "etc/hotplug.d/iface/15-zx279133-wan-ports",
        "usr/libexec/sk-wan-adapt",
    ):
        script = base / rel
        raw = script.read_bytes()
        assert b"\r\n" not in raw, f"{rel} must use LF line endings"
        res = subprocess.run([sh, "-n", str(script)], capture_output=True, text=True)
        assert res.returncode == 0, f"sh -n failed for {rel}: {res.stderr}"

    hp = (base / "etc/hotplug.d/iface/15-zx279133-wan-ports").read_text(encoding="utf-8")
    assert "/usr/libexec/zx279133-wan-ports || true" in hp

    adapt = (base / "usr/libexec/sk-wan-adapt").read_text(encoding="utf-8")
    assert "network.wan2.disabled" in adapt


def test_new_zwrt_adoptions_round5() -> None:
    sh = find_sh()

    # 1. Retired legacy zx279133-pon.c (oam dummy netdev) is gone; unified
    #    zx279133-pon-hw.c copies the WAN MAC from eth0 (ops.ndev->dev_addr)
    #    under SRCU protection instead of leaking a raw net_device pointer.
    assert not (
        REPO / "kernel-overlays-73/drivers/net/ethernet/zte/zx279133-pon.c"
    ).exists(), "retired legacy zx279133-pon.c must not exist"
    pon_hw_c = (
        REPO / "kernel-overlays-73/drivers/net/ethernet/zte/zx279133-pon-hw.c"
    ).read_text(encoding="utf-8")
    for tok in (
        "zx279133_pon_ops_copy_mac(",
        "memcpy(mac, ops.ndev->dev_addr, ETH_ALEN)",
        "is_valid_ether_addr(mac)",
        "zx279133_pon_epon_write_mac(pon, 0, mac)",
    ):
        assert tok in pon_hw_c, f"missing {tok} in zx279133-pon-hw.c"
    assert "zx279133_pon_ops_ndev" not in pon_hw_c, (
        "zx279133-pon-hw.c must not leak raw ndev via zx279133_pon_ops_ndev()"
    )

    # 2. zte-pond.init syntax, network reload trigger, and sandboxed legacy MAC migration
    init_path = REPO / "overlays/package/utils/zte-pon-tools/files/zte-pond.init"
    init_raw = init_path.read_bytes()
    assert b"\r\n" not in init_raw, "zte-pond.init must use LF line endings"
    res = subprocess.run([sh, "-n", str(init_path)], capture_output=True, text=True)
    assert res.returncode == 0, f"sh -n failed for zte-pond.init: {res.stderr}"
    init_txt = init_raw.decode("utf-8")
    assert "procd_add_reload_trigger pon network" in init_txt
    assert "procd_set_param file /etc/config/pon /etc/config/network" in init_txt
    assert "migrate_legacy_pon_mac" in init_txt

    helper_start = init_txt.index("is_valid_unicast_mac() {")
    helper_end = init_txt.index("\nstart_service() {", helper_start)
    helper_body = init_txt[helper_start:helper_end]

    def run_mig(pon_mac: str, net_mac: str) -> tuple[str, str]:
        with tempfile.TemporaryDirectory() as td:
            tdp = Path(td)
            pon_f = tdp / "pon_mac"
            net_f = tdp / "net_mac"
            if pon_mac:
                pon_f.write_text(pon_mac + "\n", encoding="utf-8", newline="\n")
            if net_mac:
                net_f.write_text(net_mac + "\n", encoding="utf-8", newline="\n")
            harness = tdp / "mig.sh"
            harness.write_text(
                "#!/bin/sh\n"
                f'PON_F="{pon_f.as_posix()}"\n'
                f'NET_F="{net_f.as_posix()}"\n'
                "HAS_DEV=0\n"
                '[ -f "$NET_F" ] && HAS_DEV=1\n'
                "uci() {\n"
                '  if [ "$1" = "-q" ]; then shift; fi\n'
                '  cmd="$1"; shift\n'
                '  case "$cmd" in\n'
                "    get)\n"
                '      case "$1" in\n'
                '        pon.pon.mac_address) [ -f "$PON_F" ] && cat "$PON_F" || return 1 ;;\n'
                '        network.@device\\[0\\]) [ "$HAS_DEV" = 1 ] && echo device || return 1 ;;\n'
                '        network.@device\\[0\\].name) [ "$HAS_DEV" = 1 ] && echo eth0 || return 1 ;;\n'
                '        network.@device\\[0\\].macaddr) [ -f "$NET_F" ] && cat "$NET_F" || return 1 ;;\n'
                "        *) return 1 ;;\n"
                "      esac ;;\n"
                "    add)\n"
                '      HAS_DEV=1; echo "@device[0]" ;;\n'
                "    set)\n"
                '      case "$1" in\n'
                '        network.*.macaddr=*) printf "%s\\n" "${1#*=}" > "$NET_F" ;;\n'
                "      esac ;;\n"
                "    delete)\n"
                '      [ "$1" = "pon.pon.mac_address" ] && rm -f "$PON_F" ;;\n'
                "    commit) : ;;\n"
                "  esac\n"
                "}\n"
                + helper_body
                + "\nmigrate_legacy_pon_mac\n",
                encoding="utf-8",
                newline="\n",
            )
            env = os.environ.copy()
            env["PATH"] = str(Path(sh).parent) + os.pathsep + env.get("PATH", "")
            r = subprocess.run([sh, str(harness)], capture_output=True, text=True, env=env)
            assert r.returncode == 0, f"migrate_legacy_pon_mac failed: {r.stderr}"
            p_out = pon_f.read_text(encoding="utf-8").strip() if pon_f.exists() else ""
            n_out = net_f.read_text(encoding="utf-8").strip() if net_f.exists() else ""
            return p_out, n_out

    # 2a. Valid legacy pon.pon.mac_address migrates normalized to network and clears pon
    assert run_mig("02-11-22-33-44-55", "") == ("", "02:11:22:33:44:55")
    # 2b. Existing network eth0 macaddr is preserved, legacy pon option cleaned
    assert run_mig("02:11:22:33:44:55", "02:aa:bb:cc:dd:ee") == ("", "02:aa:bb:cc:dd:ee")
    # 2c. Invalid multicast legacy MAC is never copied into network
    assert run_mig("01:22:33:44:55:66", "") == ("01:22:33:44:55:66", "")

    # 3. P2-A: Idempotent Linux 7.3 include/kernel.mk collect_module_symvers fix
    cfg = (REPO / "scripts/configure-sk-d840n.sh").read_text(encoding="utf-8")
    assert "skd840n_fix_linux73_symvers()" in cfg
    fn_start = cfg.index("skd840n_fix_linux73_symvers() {")
    fn_end = cfg.index("\n}\n", fn_start) + 3
    fn_body = cfg[fn_start:fn_end]
    with tempfile.TemporaryDirectory() as td:
        tdp = Path(td)
        inc = tdp / "include"
        inc.mkdir(parents=True)
        kmk = inc / "kernel.mk"
        kmk.write_text(
            "PKG_SYMVERS_DIR = $(KERNEL_BUILD_DIR)/symvers\n\n"
            "define collect_module_symvers\n"
            "\tfor subdir in $(PKG_EXTMOD_SUBDIRS); do \\\n"
            "\t\trealdir=$$$$(readlink -f $(PKG_BUILD_DIR)); \\\n"
            "\t\tgrep -F $(PKG_BUILD_DIR) $(PKG_BUILD_DIR)/$$$$subdir/Module.symvers >> $(PKG_BUILD_DIR)/Module.symvers.tmp; \\\n"
            "\tdone; \\\n"
            "\tsort -u $(PKG_BUILD_DIR)/Module.symvers.tmp > $(PKG_BUILD_DIR)/Module.symvers; \\\n"
            "\tmkdir -p $(PKG_SYMVERS_DIR); \\\n"
            "\tmv $(PKG_BUILD_DIR)/Module.symvers $(PKG_SYMVERS_DIR)/$(PKG_NAME).symvers\n"
            "endef\n",
            encoding="utf-8",
            newline="\n",
        )
        runner = tdp / "sym.sh"
        runner.write_text(
            "#!/bin/sh\nset -eu\n"
            + fn_body
            + f'skd840n_fix_linux73_symvers "{tdp.as_posix()}"\n'
            + f'skd840n_fix_linux73_symvers "{tdp.as_posix()}"\n',
            encoding="utf-8",
            newline="\n",
        )
        env = os.environ.copy()
        env["PATH"] = str(Path(sh).parent) + os.pathsep + env.get("PATH", "")
        r = subprocess.run([sh, str(runner)], capture_output=True, text=True, env=env)
        assert r.returncode == 0, f"symvers fixer failed: {r.stderr}"
        out = kmk.read_text(encoding="utf-8")
        assert "symfile=$(PKG_BUILD_DIR)/$$$$subdir/Module.symvers;" in out
        assert "grep -Ev '^[^[:blank:]]+[[:blank:]]+[^[:blank:]]+[[:blank:]]+/'" in out
        assert "2>/dev/null || : > $(PKG_BUILD_DIR)/Module.symvers;" in out
        assert out.count("define collect_module_symvers") == 1

    # 4. P2-B: Background child FD hygiene and shell syntax
    for rel, needle in (
        ("overlays/package/utils/zrec/files/usr/libexec/zrec-bringup", ") </dev/null >/dev/null 2>&1 &"),
        ("overlays/target/linux/zte/zx279133/base-files/usr/libexec/sk-wan-adapt", "</dev/null >/dev/null 2>&1 &"),
        ("overlays/target/linux/zte/zx279133/base-files/usr/libexec/sk-wan-switch", "9>&- </dev/null >/dev/null 2>&1 &"),
    ):
        p = REPO / rel
        raw = p.read_bytes()
        assert b"\r\n" not in raw, f"{rel} must use LF line endings"
        r = subprocess.run([sh, "-n", str(p)], capture_output=True, text=True)
        assert r.returncode == 0, f"sh -n failed for {rel}: {r.stderr}"
        assert needle in raw.decode("utf-8"), f"missing FD guard {needle} in {rel}"

    # 5. P2-C: README RAM trial saveenv safety note
    for doc in ("README.md", "README.en.md"):
        assert "saveenv" in (REPO / doc).read_text(encoding="utf-8")


def test_new_zwrt_adoptions_round6() -> None:
    sh = find_sh()
    manifest = json.loads(
        (REPO / "kernel-patches/7.3-local/MANIFEST.json").read_text(encoding="utf-8")
    )
    by_file = {entry["file"]: entry for entry in manifest["patches"]}
    round6_patches = (
        "330-sk-pon-serdes-all-modes.patch",
        "460-sk-tx-completion-reclaim.patch",
        "470-sk-mdio-c45-and-mdio1-pins.patch",
        "480-sk-xhci-cold-boot-usb-bringup.patch",
    )
    for name in round6_patches:
        assert name in by_file, f"missing {name} in MANIFEST.json"
        path = REPO / "kernel-patches/7.3-local" / name
        raw = path.read_bytes()
        assert b"\r\n" not in raw, f"{name} must use LF line endings"
        assert by_file[name]["bytes"] == len(raw), f"bytes mismatch for {name}"
        assert by_file[name]["sha256"] == hashlib.sha256(raw).hexdigest(), (
            f"sha256 mismatch for {name}"
        )

    p330 = (LOCAL_DIR / "330-sk-pon-serdes-all-modes.patch").read_text(encoding="utf-8")
    for tok in ("#include <linux/delay.h>", "udelay(20)", "udelay(50)"):
        assert tok in p330, f"missing {tok} in 330-sk-pon-serdes-all-modes.patch"

    p460 = (LOCAL_DIR / "460-sk-tx-completion-reclaim.patch").read_text(encoding="utf-8")
    for tok in ("likely(tx->pending)", "queue_delayed_work"):
        assert tok in p460, f"missing {tok} in 460-sk-tx-completion-reclaim.patch"

    p470 = (LOCAL_DIR / "470-sk-mdio-c45-and-mdio1-pins.patch").read_text(encoding="utf-8")
    for tok in ("FACTORY_BIT12", "mdio1", "zx279133_mdio1_groups"):
        assert tok in p470, f"missing {tok} in 470-sk-mdio-c45-and-mdio1-pins.patch"

    p480 = (LOCAL_DIR / "480-sk-xhci-cold-boot-usb-bringup.patch").read_text(encoding="utf-8")
    p480_diff = p480.split("diff --git ", 1)[1]
    for tok in ("ZX279133_TOP_RESET_USB", "is_warm", "usb3@15010000"):
        assert tok in p480_diff, f"missing {tok} in 480-sk-xhci-cold-boot-usb-bringup.patch"
    assert "zx279132" not in p480_diff.lower(), "480 patch diff must stay ZX279133-only"
    assert "usb2@15008000" not in p480_diff, "480 patch diff must not add usb2@15008000"

    # Workflow kcheck --file coverage
    wf = (REPO / ".github/workflows/build-sk-d840n-73.yml").read_text(encoding="utf-8")
    assert "--file drivers/net/mdio/mdio-zx279133.c" in wf
    assert "--file drivers/usb/host/xhci-plat.c" in wf

    # Board DTS mdio1 pinctrl binding
    dts = (REPO / "kernel-overlays-73/arch/arm64/boot/dts/zte/zx279133-sk-d840n.dts").read_text(
        encoding="utf-8"
    )
    assert "mdio1_pins" in dts
    assert "pinctrl-0 = <&mdio1_pins>" in dts

    # platform.sh syntax + skd840n_part_writeable() sandboxed tests
    plat = REPO / "overlays/target/linux/zte/zx279133/base-files/lib/upgrade/platform.sh"
    plat_raw = plat.read_bytes()
    assert b"\r\n" not in plat_raw, "platform.sh must use LF line endings"
    res = subprocess.run([sh, "-n", str(plat)], capture_output=True, text=True)
    assert res.returncode == 0, f"sh -n failed for platform.sh: {res.stderr}"
    plat_txt = plat_raw.decode("utf-8")
    fn_start = plat_txt.index("skd840n_part_writeable() {")
    fn_end = plat_txt.index("\n}\n", fn_start) + 3
    pw_fn = plat_txt[fn_start:fn_end]

    with tempfile.TemporaryDirectory() as td:
        tdp = Path(td)
        proc_mtd = tdp / "proc_mtd"
        sys_mtd = tdp / "sys_mtd"
        (sys_mtd / "mtd1").mkdir(parents=True)
        (sys_mtd / "mtd2").mkdir(parents=True)
        (sys_mtd / "mtd3").mkdir(parents=True)
        (sys_mtd / "mtd4").mkdir(parents=True)
        proc_mtd.write_text(
            'dev:    size   erasesize  name\n'
            'mtd1: 00800000 00020000 "kernel"\n'
            'mtd2: 00100000 00020000 "dtb"\n'
            'mtd3: 02000000 00020000 "root"\n'
            'mtd4: 00100000 00020000 "bad"\n',
            encoding="utf-8",
            newline="\n",
        )
        (sys_mtd / "mtd1" / "flags").write_text("0x400\n", encoding="utf-8", newline="\n")
        (sys_mtd / "mtd2" / "flags").write_text("0x0\n", encoding="utf-8", newline="\n")
        # mtd3 intentionally omits flags file (must fail closed)
        (sys_mtd / "mtd4" / "flags").write_text("0xzz\n", encoding="utf-8", newline="\n")

        patched_pw = pw_fn.replace("/proc/mtd", proc_mtd.as_posix()).replace(
            "/sys/class/mtd", sys_mtd.as_posix()
        )
        runner = tdp / "pw.sh"
        runner.write_text(
            "#!/bin/sh\n"
            + patched_pw
            + 'skd840n_part_writeable kernel || exit 11\n'
            + 'skd840n_part_writeable dtb && exit 12\n'
            + 'skd840n_part_writeable root && exit 13\n'
            + 'skd840n_part_writeable bad && exit 14\n'
            + 'skd840n_part_writeable missing && exit 15\n'
            + "exit 0\n",
            encoding="utf-8",
            newline="\n",
        )
        env = os.environ.copy()
        env["PATH"] = str(Path(sh).parent) + os.pathsep + env.get("PATH", "")
        r = subprocess.run([sh, str(runner)], capture_output=True, text=True, env=env)
        assert r.returncode == 0, f"skd840n_part_writeable sandbox failed (rc={r.returncode}): {r.stderr}"

    # configure-sk-d840n.sh skd840n_fix_netifd_utils_eof() idempotent sandbox test
    cfg_path = REPO / "scripts/configure-sk-d840n.sh"
    cfg_raw = cfg_path.read_bytes()
    assert b"\r\n" not in cfg_raw, "configure-sk-d840n.sh must use LF line endings"
    res = subprocess.run([sh, "-n", str(cfg_path)], capture_output=True, text=True)
    assert res.returncode == 0, f"sh -n failed for configure-sk-d840n.sh: {res.stderr}"
    cfg = cfg_raw.decode("utf-8")
    assert "skd840n_fix_netifd_utils_eof()" in cfg
    fn_start = cfg.index("skd840n_fix_netifd_utils_eof() {")
    fn_end = cfg.index("\n}\n", fn_start) + 3
    eof_fn = cfg[fn_start:fn_end]

    for var_name, expected_trim in (
        ("data", "let data = trim(line);"),
        ("line", "line = trim(line);"),
    ):
        with tempfile.TemporaryDirectory() as td:
            tdp = Path(td)
            uc_dir = tdp / "package/network/config/netifd/files/lib/netifd"
            uc_dir.mkdir(parents=True)
            utils_uc = uc_dir / "utils.uc"
            utils_uc.write_text(
                "function handler_load(path) {\n"
                "\twhile (!f.error()) {\n"
                f'\t\tlet {var_name} = trim(f.read("line"));\n'
                "\t}\n"
                "}\n",
                encoding="utf-8",
                newline="\n",
            )
            runner = tdp / "eof.sh"
            runner.write_text(
                "#!/bin/sh\nset -eu\n"
                + eof_fn
                + f'skd840n_fix_netifd_utils_eof "{tdp.as_posix()}"\n'
                + f'skd840n_fix_netifd_utils_eof "{tdp.as_posix()}"\n',
                encoding="utf-8",
                newline="\n",
            )
            env = os.environ.copy()
            env["PATH"] = str(Path(sh).parent) + os.pathsep + env.get("PATH", "")
            r = subprocess.run([sh, str(runner)], capture_output=True, text=True, env=env)
            assert r.returncode == 0, f"skd840n_fix_netifd_utils_eof failed: {r.stderr}"
            out = utils_uc.read_text(encoding="utf-8")
            assert out.count("if (!line)") == 1, f"not idempotent for {var_name}: {out}"
            assert 'let line = f.read("line");' in out
            assert expected_trim in out


def test_new_zwrt_adoptions_round7() -> None:
    sh = find_sh()

    # 1. rpcd ACL grants write.ubus.uci = ["commit"] without widening write.uci
    acl_path = (
        REPO
        / "overlays/package/luci-app-sk-d840n-pon/root/usr/share/rpcd/acl.d/luci-app-sk-d840n-pon.json"
    )
    acl = json.loads(acl_path.read_text(encoding="utf-8"))
    pon_write = acl["luci-app-sk-d840n-pon"]["write"]
    assert pon_write["ubus"]["uci"] == ["commit"], f"unexpected write.ubus.uci: {pon_write}"
    assert pon_write["uci"] == ["pon", "network", "sk_wan"]

    # 2. zte-pon-tools.keep uses LF and preserves both /etc/config/pon and /etc/pon/identity
    keep_path = REPO / "overlays/package/utils/zte-pon-tools/files/zte-pon-tools.keep"
    keep_raw = keep_path.read_bytes()
    assert not keep_raw.startswith(b"\xef\xbb\xbf"), "zte-pon-tools.keep must not have UTF-8 BOM"
    assert b"\r" not in keep_raw, "zte-pon-tools.keep must use LF line endings"
    keep_lines = [ln.strip() for ln in keep_raw.decode("utf-8").splitlines() if ln.strip()]
    assert "/etc/config/pon" in keep_lines, f"missing /etc/config/pon in {keep_lines}"
    assert "/etc/pon/identity" in keep_lines, f"missing /etc/pon/identity in {keep_lines}"

    # 3. zte-pon-tools/Makefile declares Package/zte-pon-tools/conffiles and installs /lib/upgrade/keep.d/zte-pon-tools
    mk_path = REPO / "overlays/package/utils/zte-pon-tools/Makefile"
    mk_txt = mk_path.read_text(encoding="utf-8")
    assert "define Package/zte-pon-tools/conffiles" in mk_txt
    assert "/etc/pon/identity" in mk_txt
    assert "$(1)/lib/upgrade/keep.d" in mk_txt
    assert "$(1)/lib/upgrade/keep.d/zte-pon-tools" in mk_txt

    # 4. check-sk-d840n-management.sh checks lib/upgrade/keep.d/zte-pon-tools and passes sh -n
    mgmt_path = REPO / "scripts/check-sk-d840n-management.sh"
    mgmt_raw = mgmt_path.read_bytes()
    assert b"\r" not in mgmt_raw, "check-sk-d840n-management.sh must use LF line endings"
    res = subprocess.run([sh, "-n", str(mgmt_path)], capture_output=True, text=True)
    assert res.returncode == 0, f"sh -n failed for check-sk-d840n-management.sh: {res.stderr}"
    assert "lib/upgrade/keep.d/zte-pon-tools" in mgmt_raw.decode("utf-8")

    # 5. zte-pond.init syntax and sandboxed migration failure rollback
    init_path = REPO / "overlays/package/utils/zte-pon-tools/files/zte-pond.init"
    init_raw = init_path.read_bytes()
    assert b"\r" not in init_raw, "zte-pond.init must use LF line endings"
    res = subprocess.run([sh, "-n", str(init_path)], capture_output=True, text=True)
    assert res.returncode == 0, f"sh -n failed for zte-pond.init: {res.stderr}"
    init_txt = init_raw.decode("utf-8")

    helper_start = init_txt.index("is_valid_unicast_mac() {")
    helper_end = init_txt.index("\nstart_service() {", helper_start)
    helper_body = init_txt[helper_start:helper_end]

    def run_mig_failure(fail_on: str, pre_existing_eth0: bool = False) -> tuple[str, str, list[str]]:
        with tempfile.TemporaryDirectory() as td:
            tdp = Path(td)
            pon_f = tdp / "pon_mac"
            sec_f = tdp / "sections"
            log_f = tdp / "uci.log"
            pon_f.write_text("02:11:22:33:44:55\n", encoding="utf-8", newline="\n")
            if pre_existing_eth0:
                sec_f.write_text("@device[0]:eth0\n", encoding="utf-8", newline="\n")
            else:
                sec_f.write_text("", encoding="utf-8", newline="\n")
            harness = tdp / "mig_fail.sh"
            harness.write_text(
                "#!/bin/sh\n"
                f'PON_F="{pon_f.as_posix()}"\n'
                f'SEC_F="{sec_f.as_posix()}"\n'
                f'LOG_F="{log_f.as_posix()}"\n'
                f'FAIL_ON="{fail_on}"\n'
                "uci() {\n"
                '  if [ "$1" = "-q" ]; then shift; fi\n'
                '  cmd="$1"; shift\n'
                '  printf "%s %s\\n" "$cmd" "$*" >> "$LOG_F"\n'
                '  case "$cmd" in\n'
                "    get)\n"
                '      case "$1" in\n'
                '        pon.pon.mac_address) [ -f "$PON_F" ] && cat "$PON_F" || return 1 ;;\n'
                '        network.@device\\[0\\]) grep -Fq "@device[0]:" "$SEC_F" && echo device || return 1 ;;\n'
                '        network.@device\\[0\\].name) grep -Fqx "@device[0]:eth0" "$SEC_F" && echo eth0 || return 1 ;;\n'
                '        network.@device\\[0\\].macaddr) return 1 ;;\n'
                "        *) return 1 ;;\n"
                "      esac ;;\n"
                "    add)\n"
                '      printf "cfg_new:\\n" >> "$SEC_F"\n'
                '      echo "cfg_new"\n'
                "      ;;\n"
                "    set)\n"
                '      case "$1" in\n'
                '        network.*.name=eth0)\n'
                '          [ "$FAIL_ON" = "set_name" ] && return 1\n'
                '          sec="${1#network.}"; sec="${sec%.name=eth0}"\n'
                '          grep -Fv "${sec}:" "$SEC_F" > "${SEC_F}.tmp" || true\n'
                '          printf "%s:eth0\\n" "$sec" >> "${SEC_F}.tmp"\n'
                '          mv "${SEC_F}.tmp" "$SEC_F"\n'
                "          ;;\n"
                '        network.*.macaddr=*)\n'
                '          [ "$FAIL_ON" = "set_mac" ] && return 1\n'
                "          ;;\n"
                "      esac ;;\n"
                "    delete)\n"
                '      if [ "$1" = "pon.pon.mac_address" ]; then\n'
                '        rm -f "$PON_F"\n'
                "      else\n"
                '        sec="${1#network.}"\n'
                '        grep -Fv "${sec}:" "$SEC_F" > "${SEC_F}.tmp" || true\n'
                '        mv "${SEC_F}.tmp" "$SEC_F"\n'
                "      fi ;;\n"
                "    commit)\n"
                '      [ "$1" = "network" ] && [ "$FAIL_ON" = "commit" ] && return 1\n'
                "      return 0 ;;\n"
                "  esac\n"
                "}\n"
                + helper_body
                + "\nmigrate_legacy_pon_mac\n",
                encoding="utf-8",
                newline="\n",
            )
            env = os.environ.copy()
            env["PATH"] = str(Path(sh).parent) + os.pathsep + env.get("PATH", "")
            r = subprocess.run([sh, str(harness)], capture_output=True, text=True, env=env)
            assert r.returncode == 0, f"migrate_legacy_pon_mac ({fail_on}) failed: {r.stderr}"
            pon_out = pon_f.read_text(encoding="utf-8").strip() if pon_f.exists() else ""
            sec_out = sec_f.read_text(encoding="utf-8").strip() if sec_f.exists() else ""
            log_lines = log_f.read_text(encoding="utf-8").splitlines() if log_f.exists() else []
            return pon_out, sec_out, log_lines

    # 5a. Failing uci set network.$sec.name=eth0 on a newly created device section
    #     must preserve pon.pon.mac_address and delete the newly created unnamed section.
    pon_out, sec_out, log_lines = run_mig_failure("set_name", pre_existing_eth0=False)
    assert pon_out == "02:11:22:33:44:55", f"pon.pon.mac_address was deleted on set_name failure: {log_lines}"
    assert sec_out == "", f"unnamed device section leaked on set_name failure: {sec_out!r} ({log_lines})"
    assert "delete network.cfg_new" in log_lines, f"expected cleanup of network.cfg_new: {log_lines}"

    # 5b. Failing uci commit network on a newly created device section also rolls back cleanly.
    pon_out, sec_out, log_lines = run_mig_failure("commit", pre_existing_eth0=False)
    assert pon_out == "02:11:22:33:44:55", f"pon.pon.mac_address was deleted on commit failure: {log_lines}"
    assert sec_out == "", f"device section leaked on commit failure: {sec_out!r}"
    assert "delete network.cfg_new" in log_lines

    # 5c. Pre-existing eth0 section must NOT be deleted if a subsequent uci set fails.
    pon_out, sec_out, log_lines = run_mig_failure("set_mac", pre_existing_eth0=True)
    assert pon_out == "02:11:22:33:44:55"
    assert sec_out == "@device[0]:eth0", f"pre-existing eth0 section was deleted: {sec_out!r}"


def main() -> int:
    tests = (
        test_local_manifest_and_patches,
        test_kernel_overlay_no_deprecated_system_wq,
        test_shell_scripts_syntax_and_lf,
        test_duid_ll_migration_state_machine,
        test_ppp_syncdial_silence,
        test_ppp6_up_static_dhcpv6_guard,
        test_network_init_and_package_patches,
        test_new_zwrt_adoptions_round2,
        test_new_zwrt_adoptions_round3,
        test_new_zwrt_adoptions_round4,
        test_new_zwrt_adoptions_round5,
        test_new_zwrt_adoptions_round6,
        test_new_zwrt_adoptions_round7,
    )
    for fn in tests:
        fn()
    print(f"test_sk_zwrt_adoptions: {len(tests)} checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
