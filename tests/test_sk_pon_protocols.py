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
K_ZXPON_H = ROOT / "kernel-overlays-73/drivers/net/ethernet/zte/zxpon.h"
U_ZXPON_H = ROOT / "overlays/package/utils/zxpond/src/zxpon.h"
K_PON_C = ROOT / "kernel-overlays-73/drivers/net/ethernet/zte/zx279133-pon.c"
DTS = ROOT / "kernel-overlays-73/arch/arm64/boot/dts/zte/zx279133-sk-d840n.dts"
CFG = ROOT / "scripts/configure-sk-d840n.sh"
OAM_H = ROOT / "overlays/package/libs/libzxpon-omci/zxpon-omci.h"


def check_repo():
    # 1. Kernel & userspace zxpon.h ABI defines must match identically
    defines = [
        "ZXPON_A_OMCI_FRAME", "ZXPON_A_MODE", "ZXPON_A_ACTIVE_MODE",
        "ZXPON_A_CHIP_CAPS", "ZXPON_A_BOSA_CAPS", "ZXPON_A_OAM_FRAME",
        "ZXPON_A_OMCI_EXT_FRAME", "ZXPON_A_GPON_PWD", "ZXPON_A_ONU_MAC",
        "ZXPON_A_MAX", "ZXPON_CMD_OMCI_TX", "ZXPON_CMD_SET_MODE",
        "ZXPON_CMD_GET_CAPS", "ZXPON_CMD_OAM_TX", "ZXPON_CMD_MAX",
    ]
    k_txt = K_ZXPON_H.read_text(encoding="utf-8")
    u_txt = U_ZXPON_H.read_text(encoding="utf-8")
    for name in defines:
        km = re.search(r"#define\s+" + name + r"\s+(\d+)", k_txt)
        um = re.search(r"#define\s+" + name + r"\s+(\d+)", u_txt)
        assert km and um and km.group(1) == um.group(1), (name, km, um)

    for mode in (
        "ZXPON_MODE_AUTO", "ZXPON_MODE_GPON", "ZXPON_MODE_XGPON",
        "ZXPON_MODE_XGSPON", "ZXPON_MODE_EPON", "ZXPON_MODE_10GEPON_ASYM",
        "ZXPON_MODE_10GEPON_SYM",
    ):
        assert mode in k_txt and mode in u_txt, mode

    # 2. Kernel zx279133-pon.c wires SET_MODE, GET_CAPS, OAM_TX, oam netdev & sysfs
    pon_c = K_PON_C.read_text(encoding="utf-8")
    for sym in (
        "ZXPON_CMD_SET_MODE", "ZXPON_CMD_GET_CAPS", "ZXPON_CMD_OAM_TX",
        "zx279133_pon_serdes_set_pon_mode", "zx279133_bosa_get_caps",
        "zx279133_bosa_get_diag", "dev_attr_pon_mode", "dev_attr_pon_caps",
        "dev_attr_pon_serdes", "dev_attr_pon_bosa", "dev_attr_oam_transport",
        'alloc_netdev(0, "oam"',
    ):
        assert sym in pon_c, f"missing {sym} in zx279133-pon.c"

    # 3. Rust OAM FFI header exports full IEEE/CTC OAM ABI
    oam_h = OAM_H.read_text(encoding="utf-8")
    for fn in (
        "zxpon_oam_new", "zxpon_oam_free", "zxpon_oam_reset",
        "zxpon_oam_dispatch", "zxpon_oam_tick", "zxpon_oam_status",
    ):
        assert fn in oam_h, f"missing {fn} in zxpon-omci.h"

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

    # 6. MANIFEST.json matches exact byte size & SHA256 for 330 and 340
    manifest = json.loads(MANIFEST.read_text(encoding="utf-8"))
    by_name = {e["file"]: e for e in manifest["patches"]}
    for path in (P330, P340):
        ent = by_name.get(path.name)
        assert ent is not None, f"{path.name} missing from MANIFEST.json"
        raw = path.read_bytes()
        assert ent["bytes"] == len(raw), (path.name, ent["bytes"], len(raw))
        assert ent["sha256"] == hashlib.sha256(raw).hexdigest(), path.name

    # 7. DTS enables &i2c0 with bosa@51 and configure script pins I2C/BOSA/HWMON
    dts = DTS.read_text(encoding="utf-8")
    assert "&i2c0 {" in dts and 'compatible = "zte,zx279133-bosa";' in dts and "reg = <0x51>;" in dts
    cfg = CFG.read_text(encoding="utf-8")
    for sym in ("I2C", "I2C_CHARDEV", "I2C_ZX279133", "ZX279133_BOSA", "HWMON", "PHY_ZX279133_PON_SERDES"):
        assert f"pin_y {sym}" in cfg, f"missing pin_y {sym} in configure-sk-d840n.sh"

    print("PASS: all-protocol PON contracts (6 SerDes profiles, genl v2 ABI sync, OAM FFI, I2C0/BOSA eye-safety, MANIFEST, DTS)")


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
    print(f"PASS: DTB verified ({i2c_path} okay + {bosa_path} zte,zx279133-bosa)")


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--dtb", type=Path, default=None)
    args = ap.parse_args()
    check_repo()
    if args.dtb:
        check_dtb(args.dtb)
