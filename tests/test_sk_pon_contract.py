#!/usr/bin/env python3
"""Architecture/security contracts that do not need an OpenWrt checkout or device."""
import json
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[1]
PACKAGE = ROOT / "overlays/package/luci-app-sk-d840n-pon"
RUNTIME = PACKAGE / "root"
menu = json.loads((RUNTIME / "usr/share/luci/menu.d/luci-app-sk-d840n-pon.json").read_text(encoding="utf-8"))
acl = json.loads((RUNTIME / "usr/share/rpcd/acl.d/luci-app-sk-d840n-pon.json").read_text(encoding="utf-8"))
assert set(acl) == {"luci-app-sk-d840n-pon", "luci-skd840n-system"}
# The one grant beyond ubus and uci, and it is narrow on purpose.
#
# The WAN page has to run the helper that moves a panel jack out of the
# bridge: the bridge's port list is a LIST option, and the uci channel
# has no add_list, so a list written through that channel is one string
# and the bridge the kernel builds then holds nothing the user asked
# for.  One named program, one method, no wildcard - and the helper
# checks its own arguments (the device has to be one of the panel jacks,
# the primary one of the two WANs).
ALLOWED_EXEC = {
    "/usr/libexec/sk-wan-switch": ["exec"],
    "/usr/libexec/sk-cpu-freq": ["exec"],
}
ROLE_ALLOWED_EXEC = {
    "luci-app-sk-d840n-pon": {"/usr/libexec/sk-wan-switch": ["exec"]},
    "luci-skd840n-system": {"/usr/libexec/sk-cpu-freq": ["exec"]},
}
for role_name, role in acl.items():
    # P1-18: read-only roles must NEVER grant file.exec or execute privileged helpers.
    read_grants = role.get("read", {})
    assert "file" not in read_grants, (role_name, "read must not grant file exec", read_grants)
    assert "file" not in read_grants.get("ubus", {}), (role_name, "read must not grant ubus file.exec", read_grants)
    for access in ("read", "write"):
        grants = role.get(access, {})
        files = grants.get("file", {})
        assert not files or files == ROLE_ALLOWED_EXEC[role_name], (role_name, access, files)
        assert not (set(grants) - {"ubus", "uci", "file"})
        assert "*" not in json.dumps(grants)
assert "wan_status" in acl["luci-app-sk-d840n-pon"]["read"]["ubus"]["luci.skd840n-pon"]
# The write scope: each role owns only its dedicated UCI sections and its single
# allowlisted helper binary. Nothing else: no other section, no other program, no wildcard.
assert acl["luci-app-sk-d840n-pon"]["write"] == {
    "uci": ["pon", "network", "sk_wan"],
    "ubus": {"file": ["exec"], "uci": ["commit"]},
    "file": ROLE_ALLOWED_EXEC["luci-app-sk-d840n-pon"],
}
assert acl["luci-skd840n-system"]["write"] == {
    "uci": ["sk_cpu"],
    "ubus": {"file": ["exec"]},
    "file": ROLE_ALLOWED_EXEC["luci-skd840n-system"],
}
for route, node in menu.items():
    if node["action"]["type"] == "view":
        assert (PACKAGE / "htdocs/luci-static/resources/view" / (node["action"]["path"] + ".js")).is_file(), route
for resource in PACKAGE.rglob("*"):
    if not resource.is_file() or resource.name in ("LICENSE", "UPSTREAM"):
        continue
    source = resource.read_text(encoding="utf-8")
    assert not source.startswith("\ufeff"), resource
    assert b"\r" not in resource.read_bytes(), resource
    assert not re.search(r"TYFZA1|tyfza1|pon0|0x4f[0-9a-f]{7}", source), resource
    if resource.name.startswith("luci.skd840n"):
        assert not re.search(r"\b(system|exec|writefile)\s*\(", source), resource
        if resource.name == "luci.skd840n-pon":
            # Only the single bounded read-only sk-wan-switch status call may use popen().
            popen_calls = re.findall(r"\bpopen\s*\([^)]*\)", source)
            assert len(popen_calls) == 1, (resource, popen_calls)
            assert "'/usr/libexec/sk-wan-switch status'" in source, resource
        else:
            assert not re.search(r"\bpopen\s*\(", source), resource
    # The page may name only the program the ACL allows, so that the two
    # cannot drift apart.  Only the page's own javascript: the ucode
    # plugins have a shebang, and an interpreter is not a program the
    # page runs.
    if resource.suffix == ".js":
        for program in re.findall(r"/usr/(?:s?bin|libexec)/[A-Za-z0-9._-]+", source):
            assert program in ALLOWED_EXEC, (resource, program)

# Static cross-check: every frontend rpc.declare({ object, method }) under htdocs/**/*.js
# must be explicitly granted in luci-app-sk-d840n-pon.json (read.ubus or write.ubus),
# preventing -32002 Access denied regressions when new RPC calls are introduced.
# Exception: view/system/led-trigger/usbport.js is a luci-mod-system LED trigger plugin
# whose ("luci", "getUSBDevices") call is authorized by upstream luci-mod-system.json.
UPSTREAM_ACL_RPC = {
    "htdocs/luci-static/resources/view/system/led-trigger/usbport.js": {("luci", "getUSBDevices")},
}
granted_ubus = {
    (obj, method)
    for role in acl.values()
    for access in ("read", "write")
    for obj, methods in role.get(access, {}).get("ubus", {}).items()
    for method in methods
}


def _iter_rpc_declarations(js_source: str):
    for match in re.finditer(r"rpc\.declare\s*\(\s*\{", js_source):
        idx = match.end() - 1
        depth = 0
        quote = None
        escaped = False
        end = None
        while idx < len(js_source):
            ch = js_source[idx]
            if quote:
                if escaped:
                    escaped = False
                elif ch == "\\":
                    escaped = True
                elif ch == quote:
                    quote = None
            else:
                if ch in ("'", '"'):
                    quote = ch
                elif ch == "{":
                    depth += 1
                elif ch == "}":
                    depth -= 1
                    if depth == 0:
                        end = idx + 1
                        break
            idx += 1
        assert end is not None, "unterminated rpc.declare({...}) literal"
        body = js_source[match.end() - 1 : end]
        obj_m = re.search(r"\bobject\s*:\s*(['\"])([^'\"]+)\1", body)
        meth_m = re.search(r"\bmethod\s*:\s*(['\"])([^'\"]+)\1", body)
        assert obj_m and meth_m, f"rpc.declare missing literal object/method: {body}"
        yield obj_m.group(2), meth_m.group(2)


declared_rpcs = set()
for js_file in sorted((PACKAGE / "htdocs").rglob("*.js")):
    rel_posix = js_file.relative_to(PACKAGE).as_posix()
    exempt = UPSTREAM_ACL_RPC.get(rel_posix, set())
    for obj, method in _iter_rpc_declarations(js_file.read_text(encoding="utf-8")):
        declared_rpcs.add((obj, method))
        if (obj, method) in exempt:
            continue
        assert (obj, method) in granted_ubus, (
            f"{rel_posix} declares ubus {obj}.{method} not granted in luci-app-sk-d840n-pon.json"
        )
assert ("uci", "commit") in declared_rpcs, "expected uci.commit rpc.declare in frontend JS"
configure = (ROOT / "scripts/configure-sk-d840n.sh").read_text(encoding="utf-8")
# include/scan.mk scans recipe text before evaluating luci.mk. Without this
# signature a custom LuCI package disappears entirely, not merely as '=n'.
for relative in ("luci-app-sk-d840n-pon/Makefile", "utils/zte-pon-tools/Makefile", "libs/libnftnl/Makefile", "network/config/firewall4/Makefile", "network/utils/nftables/Makefile", "network/utils/iproute2/Makefile"):
    recipe = ROOT / "overlays/package" / relative
    assert re.search(r"call (Build/DefaultTargets|BuildPackage|KernelPackage)", recipe.read_text(encoding="utf-8")), recipe
for package in ("zte-pon-tools", "firewall4", "luci-app-sk-d840n-pon", "luci-theme-argon"):
    assert "CONFIG_PACKAGE_" + package + "=y" in configure
assert "pin_y ZTE_ZX279133_PON_HW" in configure
assert "1917d2f0c02d084bf1311310d0fe55f1803ae121" in (ROOT / "scripts/prepare-sk-d840n-ui.sh").read_text(encoding="utf-8")
# Single-track C11 zte-pon-tools replaces Rust libzxpon-omci; no Rust toolchain is installed.
wf73 = (ROOT / ".github/workflows/build-sk-d840n-73.yml").read_text(encoding="utf-8")
assert "rustup toolchain install" not in wf73
assert "tools/zte-pon-tools/src" in wf73
for isolated in ("libs/libnftnl/Makefile", "network/utils/nftables/Makefile", "network/utils/iproute2/Makefile"):
    assert "PATCH_DIR:=./sk-patches" in (ROOT / "overlays/package" / isolated).read_text(encoding="utf-8"), isolated
fw4 = ROOT / "overlays/package/network/config/firewall4"
fw4_mk = (fw4 / "Makefile").read_text(encoding="utf-8")
assert "PATCH_DIR:=./sk-patches" in fw4_mk
assert "PKG_BUILD_DEPENDS:=ucode/host" in fw4_mk
assert sorted(p.name[:3] for p in (fw4 / "sk-patches").glob("*.patch")) == ["002", "003", "004", "005", "006", "007"]
fw4_rev = re.search(r"^PKG_SOURCE_VERSION:=([0-9a-f]{40})$", fw4_mk, re.M).group(1)
ucode_check = (ROOT / "scripts/check-sk-d840n-ucode.sh").read_text(encoding="utf-8")
assert "bash run_tests.sh" in ucode_check and fw4_rev in ucode_check
kernel = ROOT / "kernel-overlays-73/drivers/net/ethernet/zte"
for retired in ("zx279133-pon.c", "zxpon.c", "zxpon.h", "zx279133-omci.c"):
    assert not (kernel / retired).exists(), f"retired legacy PON stub must not exist: {retired}"
pon_hw = (kernel / "zx279133-pon-hw.c").read_text(encoding="utf-8")
assert '"zte-pon"' in pon_hw and "pon->miscdev.mode = 0600;" in pon_hw
assert "capable(CAP_NET_ADMIN)" in pon_hw
assert '"zte,defer-tx-until-configured"' in pon_hw
assert 'devm_gpiod_get_optional(dev, "txp", GPIOD_OUT_LOW)' in pon_hw
assert "zx279133_bosa_set_tx_enable(false)" in pon_hw
assert "zx279133_pon_serdes_claim_hw(true)" in pon_hw
# r11 hardening contracts: zero raw TOPCRM/pinctrl ioremap, RCU/SRCU, SKB pull, omci_tx_mode=0, wrap-safe IPC
assert "0x10e10000" not in pon_hw and "0x10e20000" not in pon_hw
assert "synchronize_net()" in pon_hw and "synchronize_srcu(&g_pon_ops_srcu)" in pon_hw
assert "pskb_may_pull(skb, VLAN_ETH_HLEN)" in pon_hw
assert re.search(r"\bstatic\s+uint\s+omci_tx_mode\s*=\s*0\s*;", pon_hw)
assert "regid_hw_sync_pending" in pon_hw
# r12 hardening contracts: ioctl CAP_NET_ADMIN + 5 master-only writes + read-only _IOR + ABI lock + userspace fixes
assert "static_assert(sizeof(struct zte_pon_info) == 132);" in pon_hw
ioctl_m = re.search(r"static long zx279133_pon_chr_ioctl\s*\([^)]*\)\s*\{.*?\n\}", pon_hw, re.S)
assert ioctl_m is not None
ioctl_cases = {
    cm.group(1): cm.group(2)
    for cm in re.finditer(
        r"case\s+(ZTE_PON_IOC_\w+)\s*:\s*\{(.*?)(?=\n\tcase\s+ZTE_PON_IOC_|\n\tdefault:)",
        ioctl_m.group(0), re.S,
    )
}
for ioc in (
    "ZTE_PON_IOC_GET_INFO", "ZTE_PON_IOC_SET_CONFIG", "ZTE_PON_IOC_SET_MSK",
    "ZTE_PON_IOC_SET_DATAPATH", "ZTE_PON_IOC_SET_AUTH_STATE", "ZTE_PON_IOC_GET_OMCI_CAP",
    "ZTE_PON_IOC_GET_DIAG_SNAP", "ZTE_PON_IOC_GET_L2BR", "ZTE_PON_IOC_SET_EPON_CHURNING",
    "ZTE_PON_IOC_SET_EPON_CTRL", "ZTE_PON_IOC_GET_EPON_INFO",
):
    assert "capable(CAP_NET_ADMIN)" in ioctl_cases.get(ioc, ""), f"{ioc} missing CAP_NET_ADMIN"
for master_ioc in (
    "ZTE_PON_IOC_SET_MSK", "ZTE_PON_IOC_SET_DATAPATH", "ZTE_PON_IOC_SET_AUTH_STATE",
    "ZTE_PON_IOC_SET_EPON_CHURNING", "ZTE_PON_IOC_SET_EPON_CTRL",
):
    assert "priv->is_master" in ioctl_cases.get(master_ioc, ""), f"{master_ioc} missing priv->is_master"
assert "is_master" not in ioctl_cases["ZTE_PON_IOC_SET_CONFIG"], "SET_CONFIG must not require is_master"
fill_info_m = re.search(r"static void zx279133_pon_fill_info_locked\s*\([^)]*\)\s*\{.*?\n\}", pon_hw, re.S)
assert fill_info_m and "mod_delayed_work" not in fill_info_m.group(0)
assert "zx279133_pon_read_ugem_tx_cnt" not in fill_info_m.group(0) and "writel(" not in fill_info_m.group(0)
fill_diag_m = re.search(r"static void zx279133_pon_fill_diag_snap\s*\([^)]*\)\s*\{.*?\n\}", pon_hw, re.S)
assert fill_diag_m and "zx279133_pon_bind_stat_monitors" not in fill_diag_m.group(0)
assert "zx279133_pon_read_ugem_tx_cnt" not in fill_diag_m.group(0) and "writel(" not in fill_diag_m.group(0)
uci_cfg_c = (ROOT / "tools/zte-pon-tools/src/uci_cfg.c").read_text(encoding="utf-8")
for tok in ('"pon_mode"', '"mac_address"', '"omci_psk"', "O_NOFOLLOW", "O_EXCL", "st_uid", "65535U", "zte_read_bosa_sysfs_ddm_raw"):
    assert tok in uci_cfg_c, f"missing {tok} in uci_cfg.c"
ponctl_c = (ROOT / "tools/zte-pon-tools/src/ponctl.c").read_text(encoding="utf-8")
assert '"pon.main' not in ponctl_c and "pon.main." not in ponctl_c, "hardcoded pon.main override in ponctl.c"
assert "zte_uci_detect_pon_section" in ponctl_c
assert "parse_sysfs_extra_line" in ponctl_c and "load_sysfs_extra" in ponctl_c
status_json_m = re.search(r"static int cmd_status_json\s*\([^)]*\)\s*\{.*?\n\}", ponctl_c, re.S)
assert status_json_m is not None
assert r'\"has_regid\"' in status_json_m.group(0)
assert "sb_put_json_str(&sb, fac.regid)" not in status_json_m.group(0) and r',\"regid\":' not in status_json_m.group(0)
omci_flow_c = (ROOT / "tools/zte-pon-tools/src/omci_flow.c").read_text(encoding="utf-8")
assert "after_seq >= ctx->event_seq" in omci_flow_c
assert "count = ctx->event_seq - oldest + 1U;" in omci_flow_c
pond_main_c = (ROOT / "tools/zte-pon-tools/src/main.c").read_text(encoding="utf-8")
assert "ZTE_IPC_CLIENT_TIMEOUT_MS" in pond_main_c
assert "MSG_NOSIGNAL" in pond_main_c
assert "v > UINT32_MAX" in pond_main_c
uapi_h = (ROOT / "kernel-overlays-73/include/uapi/linux/zte_pon.h").read_text(encoding="utf-8")
for sym in ("ZTE_PON_ABI_VERSION", '"/dev/zte-pon"', "ZTE_PON_IOC_GET_INFO",
            "ZTE_PON_IOC_SET_CONFIG", "ZTE_PON_IOC_SET_DATAPATH", "ZTE_PON_IOC_GET_EPON_INFO"):
    assert sym in uapi_h, sym
hw_h = (ROOT / "kernel-overlays-73/include/linux/zx279133-pon-hw.h").read_text(encoding="utf-8")
for sym in ("zx279133_pon_hw_register_ops", "zx279133_pon_hw_rx_omci", "zx279133_pon_hw_flow_gem"):
    assert sym in hw_h, sym
assert not (ROOT / "overlays/package/utils/zxpond").exists(), "legacy zxpond package must be removed"
assert not (ROOT / "overlays/package/libs/libzxpon-omci").exists(), "legacy libzxpon-omci package must be removed"
zte_pkg = ROOT / "overlays/package/utils/zte-pon-tools"
assert (zte_pkg / "Makefile").is_file()
assert (zte_pkg / "files/zte-pond.init").is_file()
assert (zte_pkg / "files/zte-pon-tools.keep").is_file()
assert (zte_pkg / "files/identity").is_file()
assert "/usr/sbin/zte-pond --migrate" in (RUNTIME / "etc/uci-defaults/94-skd840n-pon").read_text(encoding="utf-8")
assert "+zte-pon-tools" in (PACKAGE / "Makefile").read_text(encoding="utf-8")
print("PASS: 8 menu targets, bounded RPC/ACL (read-only zero file.exec, no wildcard), no donor runtime paths, unified pon-hw + zte-pon-tools single-track, UTF-8, source pins and build selections")
