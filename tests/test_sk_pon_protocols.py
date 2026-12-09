#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Repository and DTB contract gate for all-protocol PON support on SK-D840N."""
import argparse
import hashlib
import json
import re
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MANIFEST = ROOT / "kernel-patches/7.3-local/MANIFEST.json"
P330 = ROOT / "kernel-patches/7.3-local/330-sk-pon-serdes-all-modes.patch"
P340 = ROOT / "kernel-patches/7.3-local/340-sk-zx279133-bosa-optical.patch"
P560 = ROOT / "kernel-patches/7.3-local/560-sk-pon-pinctrl-dts-bosa-serdes.patch"
P570 = ROOT / "kernel-patches/7.3-local/570-sk-pon-hw-mac.patch"
P580 = ROOT / "kernel-patches/7.3-local/580-sk-pon-datapath-offload.patch"
K_ZTE = ROOT / "kernel-overlays-73/drivers/net/ethernet/zte"
K_PON_HW_C = K_ZTE / "zx279133-pon-hw.c"
K_PON_HW_H = ROOT / "kernel-overlays-73/include/linux/zx279133-pon-hw.h"
K_ZTE_PON_H = ROOT / "kernel-overlays-73/include/uapi/linux/zte_pon.h"
DTS = ROOT / "kernel-overlays-73/arch/arm64/boot/dts/zte/zx279133-sk-d840n.dts"
CFG = ROOT / "scripts/configure-sk-d840n.sh"
ZTE_PON_SRC = ROOT / "tools/zte-pon-tools/src"


def check_repo():
    # 1. Legacy software PON stub files are retired; unified UAPI v2 + kernel header intact
    for retired in ("zx279133-pon.c", "zxpon.c", "zxpon.h", "zx279133-omci.c"):
        assert not (K_ZTE / retired).exists(), f"retired legacy PON stub still present: {retired}"

    uapi_txt = K_ZTE_PON_H.read_text(encoding="utf-8")
    for tok in (
        "#define ZTE_PON_ABI_VERSION",
        'ZTE_PON_DEV_PATH',
        '"/dev/zte-pon"',
        "ZTE_PON_MODE_EPON",
        "ZTE_PON_MODE_10GEPON_ASYM",
        "ZTE_PON_MODE_10GEPON_SYM",
        "ZTE_PON_MODE_GPON",
        "ZTE_PON_MODE_XGPON",
        "ZTE_PON_MODE_XGSPON",
        "ZTE_PON_IOC_GET_INFO",
        "ZTE_PON_IOC_SET_CONFIG",
        "ZTE_PON_IOC_SET_MSK",
        "ZTE_PON_IOC_SET_DATAPATH",
        "ZTE_PON_IOC_SET_AUTH_STATE",
        "ZTE_PON_IOC_GET_OMCI_CAP",
        "ZTE_PON_IOC_GET_DIAG_SNAP",
        "ZTE_PON_IOC_GET_L2BR",
        "ZTE_PON_IOC_SET_EPON_CHURNING",
        "ZTE_PON_IOC_SET_EPON_CTRL",
        "ZTE_PON_IOC_GET_EPON_INFO",
    ):
        assert tok in uapi_txt, f"missing {tok} in include/uapi/linux/zte_pon.h"

    hw_h_txt = K_PON_HW_H.read_text(encoding="utf-8")
    for tok in (
        "struct zx279133_pon_hw_ops",
        "zx279133_pon_hw_register_ops",
        "zx279133_pon_hw_unregister_ops",
        "zx279133_pon_hw_is_active",
        "zx279133_pon_hw_select_tx_ctrl",
        "zx279133_pon_hw_rx_omci",
        "zx279133_pon_hw_flow_gem",
    ):
        assert tok in hw_h_txt, f"missing {tok} in include/linux/zx279133-pon-hw.h"

    # 2. Unified hardware PON driver (zx279133-pon-hw.c) + patches 560/570/580 contracts
    pon_hw_c = K_PON_HW_C.read_text(encoding="utf-8")
    for sym in (
        '"zte,zx279133-pon-hw"',
        '"zte,defer-tx-until-configured"',
        'devm_gpiod_get_optional(dev, "txp", GPIOD_OUT_LOW)',
        "zx279133_pon_serdes_claim_hw(true)",
        "zx279133_bosa_set_tx_enable(false)",
        "zx279133_bosa_get_diag",
        "pon->miscdev.mode = 0600;",
        "capable(CAP_NET_ADMIN)",
        "zx279133_pon_ops_set_o5_state",
        "DEFINE_STATIC_SRCU(g_pon_ops_srcu);",
        "synchronize_srcu(&g_pon_ops_srcu);",
        "synchronize_net();",
        "pskb_may_pull(skb, VLAN_ETH_HLEN)",
        "regid_hw_sync_pending",
        'platform_get_resource_byname(pdev, IORESOURCE_MEM, "serdes-pll")',
        "pinctrl_select_default_state(pon->dev)",
        "devm_clk_bulk_get(",
        "devm_reset_control_get_exclusive_released(",
        "zx279133_pon_ops_reinit_begin(&reinit_guard)",
        "zx279133_pon_ops_reinit_end(&reinit_guard)",
    ):
        assert sym in pon_hw_c, f"missing {sym} in zx279133-pon-hw.c"
    assert "0x10e10000" not in pon_hw_c and "0x10e20000" not in pon_hw_c, (
        "raw 0x10e10000/0x10e20000 ioremap must not appear in zx279133-pon-hw.c"
    )
    assert re.search(r"\bstatic\s+uint\s+omci_tx_mode\s*=\s*0\s*;", pon_hw_c), (
        "default omci_tx_mode must be 0 in zx279133-pon-hw.c"
    )
    chr_read_m = re.search(
        r"static ssize_t zx279133_pon_chr_read\s*\([^)]*\)\s*\{.*?\n\}",
        pon_hw_c, re.S)
    assert chr_read_m and "0x28002c" not in chr_read_m.group(0), (
        "zx279133_pon_chr_read() must not read pon_base + 0x28002c locklessly"
    )
    ingest_m = re.search(
        r"static bool zx279133_pon_ingest_omci_frame\s*\([^)]*\)\s*\{.*?\n\}",
        pon_hw_c, re.S)
    assert ingest_m and "0x59854" not in ingest_m.group(0), (
        "zx279133_pon_ingest_omci_frame() must not write 0x59854 MMIO in softirq/NAPI"
    )
    # r12 kernel security hardening: CAP_NET_ADMIN on all ioctls, is_master on 5 writes, pure read-only _IOR, ABI lock
    assert "static_assert(sizeof(struct zte_pon_info) == 132);" in pon_hw_c
    ioctl_m = re.search(
        r"static long zx279133_pon_chr_ioctl\s*\([^)]*\)\s*\{.*?\n\}",
        pon_hw_c, re.S)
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
        assert "capable(CAP_NET_ADMIN)" in ioctl_cases.get(ioc, ""), (
            f"{ioc} must enforce capable(CAP_NET_ADMIN)"
        )
    for master_ioc in (
        "ZTE_PON_IOC_SET_MSK", "ZTE_PON_IOC_SET_DATAPATH", "ZTE_PON_IOC_SET_AUTH_STATE",
        "ZTE_PON_IOC_SET_EPON_CHURNING", "ZTE_PON_IOC_SET_EPON_CTRL",
    ):
        assert "priv->is_master" in ioctl_cases.get(master_ioc, ""), (
            f"{master_ioc} must enforce priv->is_master"
        )
    assert "is_master" not in ioctl_cases["ZTE_PON_IOC_SET_CONFIG"], (
        "ZTE_PON_IOC_SET_CONFIG must not require priv->is_master"
    )
    fill_info_m = re.search(
        r"static void zx279133_pon_fill_info_locked\s*\([^)]*\)\s*\{.*?\n\}",
        pon_hw_c, re.S)
    assert fill_info_m is not None
    assert "mod_delayed_work" not in fill_info_m.group(0)
    assert "zx279133_pon_read_ugem_tx_cnt" not in fill_info_m.group(0)
    assert "writel(" not in fill_info_m.group(0)
    fill_diag_m = re.search(
        r"static void zx279133_pon_fill_diag_snap\s*\([^)]*\)\s*\{.*?\n\}",
        pon_hw_c, re.S)
    assert fill_diag_m is not None
    assert "zx279133_pon_bind_stat_monitors" not in fill_diag_m.group(0)
    assert "zx279133_pon_read_ugem_tx_cnt" not in fill_diag_m.group(0)
    assert "writel(" not in fill_diag_m.group(0)

    p560 = P560.read_text(encoding="utf-8")
    for tok in (
        "pon-hw@17000000",
        'compatible = "zte,zx279133-pon-hw";',
        'reg-names = "pon", "serdes-pll", "serdes";',
        "ZX279133_TOPCRM_CLK_PON_GATE_B4",
        "ZX279133_TOPCRM_CLK_PON_WCLK0_MUX",
        "ZX279133_TOPCRM_RESET_PON_MAC",
        "pinctrl-0 = <&pon_ben_pins>;",
        "zte,defer-tx-until-configured;",
        "zx279133_pon_serdes_hw_owned",
        "if (READ_ONCE(zx279133_pon_serdes_hw_owned))",
        "return -EBUSY;",
    ):
        assert tok in p560, f"missing {tok} in 560-sk-pon-pinctrl-dts-bosa-serdes.patch"
    assert "txp-gpios = <&gpio2 2 GPIO_ACTIVE_LOW>;" not in p560, (
        "board-specific txp-gpios must live in zx279133-sk-d840n.dts, not shared zx279133.dtsi (560)"
    )

    p570 = P570.read_text(encoding="utf-8")
    for tok in (
        "config ZTE_ZX279133_PON_HW",
        "-npu-y += zx279133-pon.o zx279133-omci.o zxpon.o",
        "+obj-$(CONFIG_ZTE_ZX279133_PON_HW) += zx279133-pon-hw.o",
    ):
        assert tok in p570, f"missing {tok} in 570-sk-pon-hw-mac.patch"

    p580 = P580.read_text(encoding="utf-8")
    for tok in (
        'led_trigger_register_simple("zx279133-pon", &eth->pon_led)',
        "zx279133_pon_hw_cb_set_o5_state",
        "netif_carrier_on(eth->ndev)",
        "netif_carrier_off(eth->ndev)",
        "dev_attr_pon_serdes",
        "dev_attr_pon_bosa",
        "zx279133_pon_hw_register_ops",
        "zx279133_pon_hw_rx_omci",
        "zx279133_pon_hw_flow_gem",
    ):
        assert tok in p580, f"missing {tok} in 580-sk-pon-datapath-offload.patch"
    cb_diag_m = re.search(
        r"zx279133_pon_hw_cb_read_npu_diag\s*\([^)]*\)\s*\n\+?\s*\{.*?\n[+ ]\}",
        p580, re.S)
    assert cb_diag_m and "mutex_lock(&eth->datapath_lock)" in cb_diag_m.group(0), (
        "580 must lock eth->datapath_lock in zx279133_pon_hw_cb_read_npu_diag()"
    )
    assert "zx279133_flow_offload_lock(eth)" in p580 and "ZX279133_PON_REINIT_LOCK_LLID" in p580, (
        "580 must serialize PON hw_init/flush_offload under np->access -> datapath_lock"
    )
    assert p580.index("if (skb_linearize(skb))") < p580.index("zx279133_pon_hw_tx_vlan_fixup(&skb)"), (
        "580 must call skb_linearize(skb) before zx279133_pon_hw_tx_vlan_fixup(&skb)"
    )

    # r11-5d userspace IPC / events wrap hardening
    omci_flow_c = (ROOT / "tools/zte-pon-tools/src/omci_flow.c").read_text(encoding="utf-8")
    assert "after_seq >= ctx->event_seq" in omci_flow_c
    assert "count = ctx->event_seq - oldest + 1U;" in omci_flow_c
    pond_main_c = (ROOT / "tools/zte-pon-tools/src/main.c").read_text(encoding="utf-8")
    assert "ZTE_IPC_CLIENT_TIMEOUT_MS" in pond_main_c
    assert "MSG_NOSIGNAL" in pond_main_c
    assert "O_NONBLOCK" in pond_main_c and "v > UINT32_MAX" in pond_main_c

    # r12 userspace hardening & LuCI/UCI/BOSA/multi-KV regressions
    uci_cfg_c = (ROOT / "tools/zte-pon-tools/src/uci_cfg.c").read_text(encoding="utf-8")
    for tok in ('"pon_mode"', '"mac_address"', '"omci_psk"', "O_NOFOLLOW", "O_EXCL", "st_uid", "65535U", "zte_read_bosa_sysfs_ddm_raw"):
        assert tok in uci_cfg_c, f"missing {tok} in tools/zte-pon-tools/src/uci_cfg.c"
    ponctl_c = (ROOT / "tools/zte-pon-tools/src/ponctl.c").read_text(encoding="utf-8")
    assert '"pon.main' not in ponctl_c and "pon.main." not in ponctl_c, (
        "hardcoded pon.main override must not appear in tools/zte-pon-tools/src/ponctl.c"
    )
    assert "zte_uci_detect_pon_section" in ponctl_c
    assert "parse_sysfs_extra_line" in ponctl_c and "load_sysfs_extra" in ponctl_c
    status_json_m = re.search(
        r"static int cmd_status_json\s*\([^)]*\)\s*\{.*?\n\}",
        ponctl_c, re.S)
    assert status_json_m is not None
    assert r'\"has_regid\"' in status_json_m.group(0)
    assert "sb_put_json_str(&sb, fac.regid)" not in status_json_m.group(0)
    assert r',\"regid\":' not in status_json_m.group(0)

    # 3. Unified pure-C11 zte-pon-tools protocol engine contracts (OMCI + IEEE/CTC OAM + status JSON)
    assert not (ROOT / "overlays/package/libs/libzxpon-omci").exists(), "retired libzxpon-omci must stay deleted"
    assert not (ROOT / "overlays/package/utils/zxpond").exists(), "retired zxpond must stay deleted"
    pond_h = (ZTE_PON_SRC / "zte_pond.h").read_text(encoding="utf-8")
    for tok in (
        "zte_oam_handle_rx", "zte_oam_periodic", "zte_oam_reset_state",
        "zte_ct_memeq", "zte_migrate_legacy_identity", "ZTE_PON_STATUS_JSON",
    ):
        assert tok in pond_h, f"missing {tok} in zte_pond.h"
    epon_oam_c = (ZTE_PON_SRC / "epon_oam.c").read_text(encoding="utf-8")
    for tok in ("handle_ctc_ext_oam", "handle_ctc_set", "0x86U", "zte_read_bosa_ddm_raw"):
        assert tok in epon_oam_c, f"missing {tok} in epon_oam.c"
    omci_mib_c = (ZTE_PON_SRC / "omci_mib.c").read_text(encoding="utf-8")
    assert "zte_ct_memeq" in omci_mib_c and "a->writable" in omci_mib_c

    # 4. Patch 330 carries all 6 PON SerDes 49-word profiles & EPON/GPON PLL words
    p330 = P330.read_text(encoding="utf-8")
    for prof in (
        "zx279133_pon_serdes_gpon_profile",
        "zx279133_pon_serdes_xgpon_profile",
        "zx279133_pon_serdes_xgspon_profile",
        "zx279133_pon_serdes_epon_profile",
        "zx279133_pon_serdes_10gepon_asym_profile",
        "zx279133_pon_serdes_10gepon_sym_profile",
        "0x20101054", "0x00202054", "0x042673e2",
        "EXPORT_SYMBOL_GPL(zx279133_pon_serdes_set_pon_mode)",
        "EXPORT_SYMBOL_GPL(zx279133_pon_serdes_get_status)",
    ):
        assert prof in p330, f"missing {prof} in 330-sk-pon-serdes-all-modes.patch"

    # 5. Patch 340 carries I2C0 0x14f03000 + eye-safe adaptive multi-BOSA driver
    p340 = P340.read_text(encoding="utf-8")
    for tok in (
        "ZX279133_I2C0_CLK_CTRL", "0x0c", "i2c@14f03000", "zte,zx279133-i2c",
        "zte,zx279133-bosa", "BOSA_CTRL_SOFT_TX_DIS", "GN28L95", "GN28L96_ID_VAL",
        "GN28L97", "UX3360", "UX3361", "BOSA_UX_DEFAULT_PAGE",
        "BOSA_GN95_DEFAULT_PAGE", "BOSA_A2_PW_START",
        "BOSA_PW_DELAY_MIN_US", "BOSA_PAGE_DELAY_MIN_US",
        "zx_bosa_unlock_ff", "zx_bosa_select_page",
        "usleep_range(BOSA_PAGE_DELAY_MIN_US, BOSA_PAGE_DELAY_MAX_US)",
        "#include <linux/delay.h>",
        "i2c0_pins: i2c0-pins {", "case ZX279133_MUX_I2C0:",
        "zx279133_set_pin_mux(pctldev, group, 0);",
        "EXPORT_SYMBOL_GPL(zx279133_bosa_get_caps)",
        "EXPORT_SYMBOL_GPL(zx279133_bosa_get_diag)",
    ):
        assert tok in p340, f"missing {tok} in 340-sk-zx279133-bosa-optical.patch"

    # 6. MANIFEST.json matches exact byte size & SHA256 for 330, 340, 560, 570, 580
    manifest = json.loads(MANIFEST.read_text(encoding="utf-8"))
    by_name = {e["file"]: e for e in manifest["patches"]}
    for path in (P330, P340, P560, P570, P580):
        ent = by_name.get(path.name)
        assert ent is not None, f"{path.name} missing from MANIFEST.json"
        raw = path.read_bytes()
        assert ent["bytes"] == len(raw), (path.name, ent["bytes"], len(raw))
        assert ent["sha256"] == hashlib.sha256(raw).hexdigest(), path.name

    # 7. DTS enables &i2c0 with bosa@51, opsd-gpios, and PON/LOS LED triggers;
    #    configure script pins I2C/BOSA/HWMON/PHY_ZX279133_PON_SERDES
    dts = DTS.read_text(encoding="utf-8")
    assert "&i2c0 {" in dts and 'compatible = "zte,zx279133-bosa";' in dts and "reg = <0x51>;" in dts
    assert "opsd-gpios = <&gpio2 1 GPIO_ACTIVE_HIGH>;" in dts
    assert re.search(
        r"&pon_hw\s*\{[^}]*txp-gpios\s*=\s*<&gpio2\s+2\s+GPIO_ACTIVE_LOW>;",
        dts, re.S,
    ), "board-specific txp-gpios missing on &pon_hw in zx279133-sk-d840n.dts"
    assert 'linux,default-trigger = "zx279133-pon";' in dts
    assert 'linux,default-trigger = "zx279133-los";' in dts
    cfg = CFG.read_text(encoding="utf-8")
    for sym in ("I2C", "I2C_CHARDEV", "I2C_ZX279133", "ZX279133_BOSA", "HWMON", "PHY_ZX279133_PON_SERDES"):
        assert f"pin_y {sym}" in cfg, f"missing pin_y {sym} in configure-sk-d840n.sh"

    print("PASS: all-protocol unified PON contracts (6 SerDes profiles + -EBUSY guard, /dev/zte-pon ABI v2, pon-hw eye-safety, OAM FFI, I2C0/BOSA, MANIFEST 330/340/560/570/580, DTS)")


def check_dtb(dtb_path: Path):
    data = dtb_path.read_bytes()
    magic, totalsize, off_struct, off_strings = struct.unpack_from(">IIII", data, 0)
    assert magic == 0xd00dfeed, hex(magic)

    def get_str(off):
        end = data.find(b"\0", off_strings + off)
        return data[off_strings + off:end].decode("utf-8", "replace")

    p = off_struct
    stack = []
    nodes = {}
    while p < totalsize:
        tok = struct.unpack_from(">I", data, p)[0]
        p += 4
        if tok == 1:
            end = data.find(b"\0", p)
            name = data[p:end].decode("utf-8", "replace")
            p = (end + 4) & ~3
            stack.append((name, {}))
        elif tok == 2:
            name, props = stack.pop()
            path = "/" + "/".join(x[0] for x in stack + [(name, None)] if x[0])
            nodes[path] = props
        elif tok == 3:
            plen, nameoff = struct.unpack_from(">II", data, p)
            p += 8
            stack[-1][1][get_str(nameoff)] = data[p:p + plen]
            p = (p + plen + 3) & ~3
        elif tok == 9:
            break

    i2c_nodes = [k for k in nodes if k.endswith("/i2c@14f03000")]
    assert i2c_nodes, "i2c@14f03000 missing from compiled DTB"
    i2c_path = i2c_nodes[0]
    assert nodes[i2c_path].get("status") == b"okay\0", nodes[i2c_path]
    bosa_path = i2c_path + "/bosa@51"
    assert bosa_path in nodes, "bosa@51 missing under i2c@14f03000"
    assert nodes[bosa_path].get("compatible") == b"zte,zx279133-bosa\0", nodes[bosa_path]
    pon_hw_nodes = [k for k in nodes if k.endswith("/pon-hw@17000000")]
    assert pon_hw_nodes, "pon-hw@17000000 missing from compiled DTB"
    pon_hw_path = pon_hw_nodes[0]
    assert nodes[pon_hw_path].get("status") == b"okay\0", nodes[pon_hw_path]
    assert nodes[pon_hw_path].get("compatible") == b"zte,zx279133-pon-hw\0", nodes[pon_hw_path]
    assert "txp-gpios" in nodes[pon_hw_path], "txp-gpios missing on pon-hw@17000000"
    assert "zte,defer-tx-until-configured" in nodes[pon_hw_path], "zte,defer-tx-until-configured missing on pon-hw@17000000"
    for prop in ("reg-names", "clocks", "clock-names", "resets", "reset-names", "pinctrl-0"):
        assert prop in nodes[pon_hw_path], f"{prop} missing on pon-hw@17000000"
    assert b"serdes-pll\0" in nodes[pon_hw_path]["reg-names"], "serdes-pll missing from pon-hw reg-names"
    print(f"PASS: DTB verified ({i2c_path} okay + {bosa_path} zte,zx279133-bosa + {pon_hw_path} zte,zx279133-pon-hw eye-safe + DT clk/reset/pinctrl)")


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--dtb", type=Path, default=None)
    args = ap.parse_args()
    check_repo()
    if args.dtb:
        check_dtb(args.dtb)
