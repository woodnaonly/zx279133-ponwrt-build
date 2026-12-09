#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check that the unified hardware PON stack fits the Linux 7.3 tree.

None of the driver can be compiled on the machine that pushes this
repository: there is no aarch64 cross toolchain there, and the build only
happens in CI, seventy minutes into a job.  So the things a compiler would
say about it are checked here instead, against the tree the build will
actually use.

What is checked:

  * The unified hardware PON files are in the tree and match the copies
    carried in kernel-overlays-73/, while the 4 retired legacy software PON
    stub files (zx279133-pon.c, zxpon.c, zxpon.h, zx279133-omci.c) are gone.
  * The UAPI v2 header (include/uapi/linux/zte_pon.h) and kernel bridge header
    (include/linux/zx279133-pon-hw.h) define the full /dev/zte-pon ABI and
    datapath/offload callback contract.
  * Every kernel function zx279133-pon-hw.c calls is reachable through its
    own include closure.
  * The kernel-side contract holds: zx279133.h declares the unified Queue 0
    OMCI/OAM and WAN-mode helpers (and no retired legacy stubs), and
    struct zx279133_eth carries the fields they use.
  * Conflict #1 & #2 closures hold:
    - zx279133-main.c drives BOTH eth0 carrier and the zx279133-pon green LED
      trigger from zx279133_pon_hw_cb_set_o5_state(), registers zx279133-los,
      reads opsd-gpios, and has zero calls to retired legacy attach/stop/kick.
    - phy-zx279133-pon-serdes.c guards zx279133_pon_serdes_set_pon_mode()
      with zx279133_pon_serdes_hw_owned returning -EBUSY.
    - zx279133-pon-hw.c enforces laser eye-safety (zte,defer-tx-until-configured,
      txp-gpios GPIOD_OUT_LOW, BOSA SOFT_TX_DIS), CAP_NET_ADMIN, and mode 0600.
  * The build wiring builds zx279133-pon-hw.o under CONFIG_ZTE_ZX279133_PON_HW
    and omits the retired legacy stub objects.
  * The board device tree & SoC dtsi declare opsd-gpios, zx279133-los,
    zx279133-pon, pon-hw@17000000, board-level txp-gpios on &pon_hw, and
    SoC-level zte,defer-tx-until-configured, and the kernel config fragments
    enable LEDS_CLASS and LEDS_TRIGGERS.

Usage:
  check-sk-pon-api.py --tree TREE [--repo REPO]
"""
import argparse
import hashlib
import re
import sys
from collections import deque
from pathlib import Path

ZTE = "drivers/net/ethernet/zte"

# The files the unified hardware PON stack brings into the kernel tree.
STACK_FILES = [
    f"{ZTE}/zx279133-pon-hw.c",
    "include/linux/zx279133-pon-hw.h",
    "include/uapi/linux/zte_pon.h",
]

# Retired legacy software PON stub files that must NOT be present.
RETIRED_FILES = [
    f"{ZTE}/zx279133-pon.c",
    f"{ZTE}/zxpon.c",
    f"{ZTE}/zxpon.h",
    f"{ZTE}/zx279133-omci.c",
]

# The functions the unified NPU/PON integration declares in zx279133.h.
KERNEL_FUNCTIONS = [
    "zx279133_omci_reclaim",
    "zx279133_omci_prepare",
    "zx279133_idm_omci_xmit_ppu",
    "zx279133_idm_epon_oam_xmit",
    "zx279133_pon_sync_wan_mode",
    "zx279133_tm_epon_usch_quiesce",
]

# Retired legacy prototypes that must no longer appear in zx279133.h.
RETIRED_FUNCTIONS = [
    "zx279133_pon_attach",
    "zx279133_pon_stop",
    "zx279133_pon_carrier_kick",
    "zx279133_pon_note_rxsd",
]

# The fields the unified PON/LED integration uses in struct zx279133_eth.
ETH_FIELDS = [
    "omci_ring_buf",
    "omci_ring_dma",
    "omci_done",
    "omci_producer",
    "pon_hw_ops",
    "pon_hw_present",
    "pon_o5_ready",
    "pon_led_work",
    "opsd_gpio",
    "los_trigger",
    "pon_led",
]

# Kernel symbols zx279133-pon-hw.c calls that must be reachable via its include closure.
KERNEL_APIS = {
    f"{ZTE}/zx279133-pon-hw.c": [
        ("readl", "linux/io.h"),
        ("writel", "linux/io.h"),
        ("devm_gpiod_get_optional", "linux/gpio/consumer.h"),
        ("gpiod_set_value_cansleep", "linux/gpio/consumer.h"),
        ("gpiod_get_value_cansleep", "linux/gpio/consumer.h"),
        ("misc_register", "linux/miscdevice.h"),
        ("misc_deregister", "linux/miscdevice.h"),
        ("capable", "linux/capability.h"),
        ("CAP_NET_ADMIN", "uapi/linux/capability.h"),
        ("static_assert", "linux/build_bug.h"),
        ("debugfs_create_dir", "linux/debugfs.h"),
        ("of_property_read_bool", "linux/of.h"),
        ("zx279133_pon_serdes_claim_hw", "linux/phy/phy-zx279133-pon.h"),
        ("zx279133_bosa_set_tx_enable", "linux/zx279133-bosa.h"),
        ("zx279133_bosa_get_diag", "linux/zx279133-bosa.h"),
        ("spin_lock_irqsave", "linux/spinlock.h"),
        ("spin_unlock_irqrestore", "linux/spinlock.h"),
        ("cancel_delayed_work_sync", "linux/workqueue.h"),
        ("msecs_to_jiffies", "linux/jiffies.h"),
        ("devm_clk_bulk_get", "linux/clk.h"),
        ("clk_bulk_prepare_enable", "linux/clk.h"),
        ("clk_set_parent", "linux/clk.h"),
        ("devm_reset_control_get_exclusive", "linux/reset.h"),
        ("devm_reset_control_get_exclusive_released", "linux/reset.h"),
        ("reset_control_acquire", "linux/reset.h"),
        ("reset_control_release", "linux/reset.h"),
        ("pinctrl_select_default_state", "linux/pinctrl/consumer.h"),
        ("srcu_read_lock", "linux/srcu.h"),
        ("synchronize_srcu", "linux/srcu.h"),
        ("synchronize_net", "linux/netdevice.h"),
        ("pskb_may_pull", "linux/skbuff.h"),
    ],
}

INCLUDE_RE = re.compile(r'^\s*#\s*include\s+([<"])([^>"]+)[>"]')

# Words that end a statement rather than start a type.
CONTROL_WORDS = {
    "return", "if", "while", "for", "switch", "goto", "do", "else", "case",
    "sizeof", "typeof", "default", "break", "continue",
}

# Words that can start a declaration (including kernel return qualifiers).
TYPE_WORDS = {
    "int", "void", "char", "long", "short", "unsigned", "signed", "struct",
    "union", "enum", "const", "static", "extern", "inline", "bool", "size_t",
    "ssize_t", "u8", "u16", "u32", "u64", "s8", "s16", "s32", "s64", "__u8",
    "__u16", "__u32", "__u64", "__s32", "__le16", "__le32", "__le64",
    "__be16", "__be32", "__be64", "__sum16", "__sum32", "__wsum",
    "__must_check", "__init", "__exit", "__maybe_unused", "__always_inline",
    "__cold",
}


def is_declaration(line, name, previous=""):
    """Is this line a declaration of the name, rather than a call to it?

    A declaration ends in a semicolon, a brace or a comma - the last one
    because a prototype may run over several lines - and what comes before
    the name has to be a type, not the end of a statement.

    The kernel also writes the return type on the line above and lets the
    name start the next one, so that shape is accepted too when the line
    above names a type.
    """
    stripped = line.strip()
    if stripped.startswith(name) and re.match(r"^%s\s*\(" % re.escape(name),
                                              stripped):
        above = previous.strip().rstrip(";{,").strip()
        if above:
            last = above.split()[-1]
            if last.strip("*") in TYPE_WORDS or last.endswith("*"):
                return True
    if not stripped.endswith((";", "{", ",")):
        return False
    match = re.match(r"^(.*?)\b" + re.escape(name) + r"\s*\(", stripped)
    if not match:
        return False
    prefix = match.group(1).strip()
    if not prefix:
        return False
    last = prefix.split()[-1]
    if last in CONTROL_WORDS:
        return False
    return last.strip("*") in TYPE_WORDS or last.endswith("*")


# What a header has to look like for a name to count as defined by it.
DEFINE_PATTERNS = [
    r"^\s*#\s*define\s+{name}\b",
    r"^\s*static\s+(?:(?:__)?(?:always|force)_inline|inline)\b.*\b{name}\s*\(",
    r"^\s*inline\b.*\b{name}\s*\(",
    r"^\s*(?:extern\s+)?(?:struct|union|enum)\s+{name}\b",
    r"^\s*(?:struct|union|enum)\s+{name}\s*\{{",
    r"^\s*(?:const\s+)?(?:struct|union|enum)\s+{name}\s+[A-Za-z_]",
    r"^\s*typedef\s+.*\b{name}\s*;",
]


class Report:
    def __init__(self):
        self.failures = []
        self.notes = []

    def require(self, ok, message):
        print(f"  [{'OK ' if ok else 'FAIL'}] {message}")
        if not ok:
            self.failures.append(message)
        return ok

    def note(self, message):
        print(f"  [note] {message}")
        self.notes.append(message)


def read(path):
    with open(path, "r", encoding="utf-8", errors="replace") as handle:
        return handle.read()


def strip_comments(text):
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    text = re.sub(r"//[^\n]*", " ", text)
    return text


def defines_of(text):
    """Every name a C file or header defines."""
    names = set(re.findall(r"^\s*#\s*define\s+([A-Za-z_]\w*)", text, re.M))
    names |= set(re.findall(r"^\s*(?:static\s+)?(?:const\s+)?[\w \*]*?\b([a-z_]\w+)\s*\(",
                            text, re.M))
    names |= set(re.findall(r"^\s*(?:struct|union|enum)\s+(\w+)\s*\{", text, re.M))
    names |= set(re.findall(r"^\s*typedef\b.*?\b(\w+)\s*;", text, re.M))
    names |= set(re.findall(
        r"^\s*(?:static\s+)?(?:const\s+)?[\w \*]*?\b((?:zx279133_|ZX279133_|zxpon_)\w+)"
        r"\s*(?:=|;|\[|\()", text, re.M))
    return names


def includes_of(path):
    out = []
    try:
        text = path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return out
    for line in text.splitlines():
        match = INCLUDE_RE.match(line)
        if match:
            out.append((match.group(1), match.group(2)))
    return out


class Closure:
    """The headers a file reaches, and the names those headers define."""

    def __init__(self, tree):
        self.tree = Path(tree)
        self.include_dirs = [
            self.tree / "include",
            self.tree / "include" / "uapi",
            self.tree / "arch" / "arm64" / "include",
            self.tree / "arch" / "arm64" / "include" / "uapi",
        ]
        self.source_dirs = [self.tree / ZTE]
        self.texts = {}
        self.order = []

    def resolve(self, kind, name, origin):
        if name.startswith("generated/"):
            return None
        if kind == '"':
            for base in [origin.parent] + self.source_dirs + self.include_dirs:
                candidate = base / name
                if candidate.is_file():
                    return candidate
            return None
        for base in self.include_dirs:
            candidate = base / name
            if candidate.is_file():
                return candidate
        return None

    def build(self, source):
        source = Path(source)
        queue = deque([source])
        seen = set()
        while queue:
            path = queue.popleft()
            key = str(path)
            if key in seen:
                continue
            seen.add(key)
            if path not in self.texts:
                try:
                    self.texts[path] = path.read_text(encoding="utf-8",
                                                     errors="replace")
                except OSError:
                    continue
                self.order.append(path)
            for kind, name in includes_of(path):
                resolved = self.resolve(kind, name, path)
                if resolved is not None:
                    queue.append(resolved)
        return self

    def header_path(self, name):
        for base in self.include_dirs:
            candidate = base / name
            if candidate.is_file():
                return candidate
        return None

    def index(self, names):
        """Where each of the wanted names is defined inside the closure.

        A name is visible to the compiler when any header the file reaches
        defines it - the header that happens to define it does not matter,
        and demanding a particular one would be a rule of its own that the
        kernel does not have.
        """
        wanted = set(names)
        patterns = {
            name: [re.compile(p.format(name=re.escape(name)))
                   for p in DEFINE_PATTERNS]
            for name in wanted
        }
        found = {}
        token_re = re.compile(r"[A-Za-z_]\w*")
        for path, text in self.texts.items():
            previous = ""
            for line in text.splitlines():
                for token in set(token_re.findall(line)):
                    if token not in wanted or token in found:
                        continue
                    for pattern in patterns[token]:
                        if pattern.match(line):
                            found[token] = (str(path), line.strip())
                            break
                    else:
                        if is_declaration(line, token, previous):
                            found[token] = (str(path), line.strip())
                previous = line
        return found


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", required=True)
    parser.add_argument("--repo", default=None,
                        help="the repository root, for the files the 7.3 line "
                             "carries and the config fragment it builds with")
    parser.add_argument("--openwrt", default=None,
                        help="the OpenWrt checkout, for the kernel config "
                             "fragment the LED class comes from")
    parser.add_argument("--config", action="append", default=None,
                        help="a kernel config fragment to check, repeatable")
    args = parser.parse_args()

    tree = Path(args.tree)
    report = Report()
    zte = tree / ZTE

    print(f"the unified hardware PON stack in {tree}")

    print("the files the stack brings")
    for rel in STACK_FILES:
        report.require((tree / rel).is_file(), f"{rel} is in the tree")
    for rel in RETIRED_FILES:
        report.require(not (tree / rel).exists(),
                       f"retired legacy stub {rel} is absent from the tree")

    if not all((tree / rel).is_file() for rel in STACK_FILES):
        return finish(report)

    if args.repo:
        repo = Path(args.repo)
        overlay = repo / "kernel-overlays-73"
        for rel in STACK_FILES:
            carried = overlay / rel
            if not carried.is_file():
                report.require(False, f"the 7.3 driver tree carries {rel}")
                continue
            in_tree = (tree / rel).read_bytes()
            carried_bytes = carried.read_bytes()
            report.require(
                hashlib.sha256(in_tree).hexdigest() ==
                hashlib.sha256(carried_bytes).hexdigest(),
                f"the tree's {rel} is the one the repository carries")
        for rel in RETIRED_FILES:
            report.require(not (overlay / rel).exists(),
                           f"retired legacy stub {rel} is absent from kernel-overlays-73")

    print("the UAPI v2 and hardware bridge headers")
    uapi_h = strip_comments(read(tree / "include/uapi/linux/zte_pon.h"))
    for token in (
        "ZTE_PON_ABI_VERSION",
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
        "ZTE_PON_IOC_SET_DATAPATH",
        "ZTE_PON_IOC_GET_EPON_INFO",
    ):
        report.require(token in uapi_h,
                       f"include/uapi/linux/zte_pon.h defines {token}")
    hw_h = strip_comments(read(tree / "include/linux/zx279133-pon-hw.h"))
    for token in (
        "struct zx279133_pon_hw_ops",
        "zx279133_pon_hw_register_ops",
        "zx279133_pon_hw_unregister_ops",
        "zx279133_pon_hw_is_active",
        "zx279133_pon_hw_select_tx_ctrl",
        "zx279133_pon_hw_rx_omci",
        "zx279133_pon_hw_flow_gem",
    ):
        report.require(token in hw_h,
                       f"include/linux/zx279133-pon-hw.h declares {token}")

    print("the kernel names the stack calls")
    for rel, apis in KERNEL_APIS.items():
        closure = Closure(tree).build(tree / rel)
        wanted = [symbol for symbol, _ in apis]
        found = closure.index(wanted)
        absent = [symbol for symbol in wanted if symbol not in found]
        report.require(not absent,
                       f"{rel} sees every kernel name it calls"
                       + (f" (missing: {absent})" if absent else ""))

    print("the kernel-side contract")
    eth_header = strip_comments(read(zte / "zx279133.h"))
    for function in KERNEL_FUNCTIONS:
        report.require(re.search(r"\b%s\s*\(" % re.escape(function),
                                 eth_header) is not None,
                       f"zx279133.h declares {function}")
    for retired in RETIRED_FUNCTIONS:
        report.require(re.search(r"\b%s\s*\(" % re.escape(retired),
                                 eth_header) is None,
                       f"zx279133.h no longer declares retired {retired}")
    struct_match = re.search(r"struct zx279133_eth \{(.*?)\n\};", eth_header, re.S)
    struct_body = struct_match.group(1) if struct_match else ""
    for field in ETH_FIELDS:
        report.require(re.search(r"\b%s\b" % re.escape(field),
                                 struct_body) is not None,
                       f"struct zx279133_eth carries {field}")

    print("the unified hooks, Conflict #1/#2 closures, and laser eye-safety")
    main_c = strip_comments(read(zte / "zx279133-main.c"))
    idm_c = strip_comments(read(zte / "zx279133-idm.c"))
    pon_hw_c = strip_comments(read(zte / "zx279133-pon-hw.c"))
    report.require(re.search(r"devm_gpiod_get_optional\s*\(\s*dev\s*,\s*"
                             r"\"opsd\"", main_c) is not None,
                   "main.c reads the optical signal detect GPIO")
    report.require(re.search(r"led_trigger_register_simple\s*\(\s*"
                             r"\"zx279133-los\"", main_c) is not None,
                   "main.c registers the loss-of-signal LED trigger")
    report.require(re.search(r"led_trigger_register_simple\s*\(\s*"
                             r"\"zx279133-pon\"", main_c) is not None,
                   "main.c registers the green PON LED trigger")
    report.require("zx279133_pon_hw_register_ops" in main_c
                   and "zx279133_pon_hw_unregister_ops" in main_c,
                   "main.c registers and unregisters zx279133_pon_hw_ops")
    o5_match = re.search(
        r"zx279133_pon_hw_cb_set_o5_state\s*\([^)]*\)\s*\{.*?\n\}",
        main_c, re.S)
    o5_body = o5_match.group(0) if o5_match else ""
    report.require(
        "led_trigger_event(eth->pon_led" in o5_body
        and "netif_carrier_on(eth->ndev)" in o5_body
        and "netif_carrier_off(eth->ndev)" in o5_body,
        "Conflict #1: zx279133_pon_hw_cb_set_o5_state drives both green LED and eth0 carrier")
    for retired in ("zx279133_pon_attach", "zx279133_pon_stop", "zx279133_pon_carrier_kick"):
        report.require(retired not in main_c,
                       f"main.c has no call to retired {retired}")
    report.require(re.search(r"zx279133_omci_prepare\s*\(", idm_c) is not None,
                   "idm.c prepares the Queue 0 management ring")
    report.require("zx279133_pon_hw_rx_omci" in idm_c,
                   "idm.c dispatches BIT(15) management RX frames to zx279133_pon_hw_rx_omci")
    report.require(
        '"zte,defer-tx-until-configured"' in pon_hw_c
        and 'devm_gpiod_get_optional(dev, "txp", GPIOD_OUT_LOW)' in pon_hw_c
        and "zx279133_bosa_set_tx_enable(false)" in pon_hw_c,
        "zx279133-pon-hw.c enforces laser eye-safety defaults (defer-tx, txp LOW, BOSA TX off)")
    report.require(
        "pon->miscdev.mode = 0600;" in pon_hw_c
        and "capable(CAP_NET_ADMIN)" in pon_hw_c,
        "zx279133-pon-hw.c restricts /dev/zte-pon to mode 0600 and CAP_NET_ADMIN")
    report.require("zx279133_pon_serdes_claim_hw(true)" in pon_hw_c,
                   "zx279133-pon-hw.c claims PON SerDes hardware ownership")

    # r11 hardening checks: MMIO/locking, datapath_lock, SKB bounds, RCU/SRCU, clk/reset/pinctrl
    report.require(
        "0x10e10000" not in pon_hw_c and "0x10e20000" not in pon_hw_c,
        "r11-5c: zx279133-pon-hw.c has zero raw 0x10e10000/0x10e20000 ioremap")
    report.require(
        'platform_get_resource_byname(pdev, IORESOURCE_MEM, "serdes-pll")' in pon_hw_c
        and "pinctrl_select_default_state(" in pon_hw_c
        and "devm_clk_bulk_get(" in pon_hw_c
        and "devm_reset_control_get_exclusive_released(" in pon_hw_c,
        "r11-5c: zx279133-pon-hw.c uses DT reg-names, clk, reset, and pinctrl APIs")
    diag_match = re.search(
        r"zx279133_pon_hw_cb_read_npu_diag\s*\([^)]*\)\s*\{.*?\n\}",
        main_c, re.S)
    diag_body = diag_match.group(0) if diag_match else ""
    report.require(
        "mutex_lock(&eth->datapath_lock)" in diag_body
        and "eth->hardware_prepared" in diag_body
        and "mutex_unlock(&eth->datapath_lock)" in diag_body,
        "r11-2: zx279133_pon_hw_cb_read_npu_diag serializes under eth->datapath_lock")
    report.require(
        "ZX279133_PON_REINIT_LOCK_LLID" in main_c
        and "zx279133_flow_offload_lock(eth)" in main_c
        and "zx279133_pon_ops_reinit_begin(" in pon_hw_c
        and "zx279133_pon_ops_reinit_end(" in pon_hw_c,
        "r11-reinit: PON hw_init/soft_reset and flush_offload serialize under np->access -> datapath_lock")
    netdev_c_path = zte / "zx279133-netdev.c"
    if netdev_c_path.is_file():
        netdev_c = strip_comments(read(netdev_c_path))
        xmit_m = re.search(
            r"zx279133_start_xmit_common\s*\([^)]*\)\s*\{.*?\n\}",
            netdev_c, re.S)
        xmit_body = xmit_m.group(0) if xmit_m else ""
        lin_pos = xmit_body.find("skb_linearize(skb)")
        fix_pos = xmit_body.find("zx279133_pon_hw_tx_vlan_fixup(&skb)")
        report.require(
            lin_pos != -1 and fix_pos != -1 and lin_pos < fix_pos,
            "r11-4: zx279133_start_xmit_common() calls skb_linearize() before zx279133_pon_hw_tx_vlan_fixup()")
    tx_fix_m = re.search(
        r"zx279133_pon_hw_tx_vlan_fixup\s*\([^)]*\)\s*\{.*?\n\}",
        pon_hw_c, re.S)
    rx_fix_m = re.search(
        r"zx279133_pon_hw_rx_fixup\s*\([^)]*\)\s*\{.*?\n\}",
        pon_hw_c, re.S)
    report.require(
        tx_fix_m is not None and "pskb_may_pull(skb, VLAN_ETH_HLEN)" in tx_fix_m.group(0)
        and rx_fix_m is not None and "pskb_may_pull(skb, VLAN_ETH_HLEN)" in rx_fix_m.group(0),
        "r11-4: tx_vlan_fixup and rx_fixup guard header reads with pskb_may_pull(skb, VLAN_ETH_HLEN)")
    unreg_m = re.search(
        r"zx279133_pon_hw_unregister_ops\s*\([^)]*\)\s*\{.*?\n\}",
        pon_hw_c, re.S)
    rem_m = re.search(
        r"zx279133_pon_hw_remove\s*\([^)]*\)\s*\{.*?\n\}",
        pon_hw_c, re.S)
    report.require(
        unreg_m is not None and "synchronize_srcu(&g_pon_ops_srcu)" in unreg_m.group(0)
        and rem_m is not None and "synchronize_net()" in rem_m.group(0),
        "r11-5a: teardown/unregister drain readers via synchronize_net() and synchronize_srcu()")
    chr_rd_m = re.search(
        r"zx279133_pon_chr_read\s*\([^)]*\)\s*\{.*?\n\}",
        pon_hw_c, re.S)
    report.require(
        re.search(r"\bstatic\s+uint\s+omci_tx_mode\s*=\s*0\s*;", pon_hw_c) is not None
        and chr_rd_m is not None and "0x28002c" not in chr_rd_m.group(0),
        "r11-1/5b: default omci_tx_mode=0 and chr_read() performs zero lockless 0x28002c MMIO")

    # r12 hardening checks: ioctl CAP_NET_ADMIN / is_master boundaries, read-only _IOR, ABI size lock
    report.require(
        "static_assert(sizeof(struct zte_pon_info) == 132);" in pon_hw_c,
        "r12-4: zx279133-pon-hw.c locks struct zte_pon_info size to 132 bytes")
    ioctl_m = re.search(
        r"zx279133_pon_chr_ioctl\s*\([^)]*\)\s*\{.*?\n\}",
        pon_hw_c, re.S)
    ioctl_body = ioctl_m.group(0) if ioctl_m else ""
    ioctl_cases = {}
    for cm in re.finditer(
        r"case\s+(ZTE_PON_IOC_\w+)\s*:\s*\{(.*?)(?=\n\tcase\s+ZTE_PON_IOC_|\n\tdefault:)",
        ioctl_body, re.S,
    ):
        ioctl_cases[cm.group(1)] = cm.group(2)
    all_ioctls = (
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
    )
    master_ioctls = (
        "ZTE_PON_IOC_SET_MSK",
        "ZTE_PON_IOC_SET_DATAPATH",
        "ZTE_PON_IOC_SET_AUTH_STATE",
        "ZTE_PON_IOC_SET_EPON_CHURNING",
        "ZTE_PON_IOC_SET_EPON_CTRL",
    )
    missing_cap = [c for c in all_ioctls if "capable(CAP_NET_ADMIN)" not in ioctl_cases.get(c, "")]
    report.require(
        not missing_cap,
        "r12-4: every /dev/zte-pon ioctl enforces capable(CAP_NET_ADMIN)"
        + (f" (missing: {missing_cap})" if missing_cap else ""))
    missing_master = [c for c in master_ioctls if "priv->is_master" not in ioctl_cases.get(c, "")]
    report.require(
        not missing_master,
        "r12-4: all 5 daemon-exclusive mutating ioctls enforce priv->is_master"
        + (f" (missing: {missing_master})" if missing_master else ""))
    report.require(
        "ZTE_PON_IOC_SET_CONFIG" in ioctl_cases
        and "is_master" not in ioctl_cases["ZTE_PON_IOC_SET_CONFIG"],
        "r12-4: ZTE_PON_IOC_SET_CONFIG allows CAP_NET_ADMIN O_RDONLY callers (no is_master)")
    fill_info_m = re.search(
        r"zx279133_pon_fill_info_locked\s*\([^)]*\)\s*\{.*?\n\}",
        pon_hw_c, re.S)
    fill_info_body = fill_info_m.group(0) if fill_info_m else ""
    report.require(
        fill_info_m is not None
        and "mod_delayed_work" not in fill_info_body
        and "zx279133_pon_read_ugem_tx_cnt" not in fill_info_body
        and "writel(" not in fill_info_body,
        "r12-4: zx279133_pon_fill_info_locked() is strictly read-only (no mod_delayed_work/writel)")
    fill_diag_m = re.search(
        r"zx279133_pon_fill_diag_snap\s*\([^)]*\)\s*\{.*?\n\}",
        pon_hw_c, re.S)
    fill_diag_body = fill_diag_m.group(0) if fill_diag_m else ""
    report.require(
        fill_diag_m is not None
        and "zx279133_pon_bind_stat_monitors" not in fill_diag_body
        and "zx279133_pon_read_ugem_tx_cnt" not in fill_diag_body
        and "writel(" not in fill_diag_body,
        "r12-4: zx279133_pon_fill_diag_snap() is strictly read-only (no bind_stat_monitors/writel)")

    serdes_c_path = tree / "drivers/phy/zte/phy-zx279133-pon-serdes.c"
    if serdes_c_path.is_file():
        serdes_c = strip_comments(read(serdes_c_path))
        set_mode_match = re.search(
            r"zx279133_pon_serdes_set_pon_mode\s*\([^)]*\)\s*\{.*?\n\}",
            serdes_c, re.S)
        set_mode_body = set_mode_match.group(0) if set_mode_match else ""
        report.require(
            "zx279133_pon_serdes_hw_owned" in set_mode_body
            and "return -EBUSY;" in set_mode_body,
            "Conflict #2: zx279133_pon_serdes_set_pon_mode returns -EBUSY when hw_owned")
    else:
        report.note("phy-zx279133-pon-serdes.c is not in this tree")

    print("the build wiring")
    makefile = read(zte / "Makefile")
    report.require("zx279133-pon-hw.o" in makefile,
                   "the zte Makefile builds zx279133-pon-hw.o")
    for retired_obj in ("zx279133-pon.o", "zx279133-omci.o", "zxpon.o"):
        report.require(retired_obj not in makefile,
                       f"the zte Makefile no longer builds retired {retired_obj}")

    print("the dependencies the new code creates")
    dts = tree / "arch" / "arm64" / "boot" / "dts" / "zte" / "zx279133-sk-d840n.dts"
    if dts.is_file():
        board = read(dts)
        report.require(re.search(r"opsd-gpios\s*=\s*<&\w+\s+\d+", board)
                       is not None,
                       "the board device tree names the optical signal detect")
        report.require('linux,default-trigger = "zx279133-los"' in board,
                       "the board device tree uses the loss-of-signal trigger")
        report.require('linux,default-trigger = "zx279133-pon"' in board,
                       "the board device tree uses the green PON trigger")
        report.require(
            re.search(r"&pon_hw\s*\{[^}]*txp-gpios\s*=\s*<&gpio2\s+2\s+GPIO_ACTIVE_LOW>;",
                      board, re.S) is not None,
            "r12: the board device tree carries board-specific txp-gpios on &pon_hw")
    else:
        report.note("the board device tree is not in this tree")

    dtsi = tree / "arch" / "arm64" / "boot" / "dts" / "zte" / "zx279133.dtsi"
    if dtsi.is_file():
        soc = read(dtsi)
        report.require("pon-hw@17000000" in soc
                       and 'compatible = "zte,zx279133-pon-hw"' in soc
                       and '"serdes-pll"' in soc
                       and "clock-names =" in soc
                       and "reset-names =" in soc
                       and "pinctrl-0 = <&pon_ben_pins>;" in soc
                       and "zte,defer-tx-until-configured" in soc
                       and "txp-gpios" not in soc,
                       "the SoC dtsi declares eye-safe pon-hw@17000000 with DT clocks/resets/pinctrl and no board-specific txp-gpios")
    else:
        report.note("the SoC dtsi is not in this tree")

    if args.repo:
        repo = Path(args.repo)
        fragments = sorted(repo.glob("overlays-73/target/linux/zte/zx279133/config-*"))
        for fragment in fragments:
            config = read(fragment)
            report.require(re.search(r"^CONFIG_LEDS_CLASS=y\s*$", config, re.M)
                           is not None,
                           f"{fragment.name} turns the LED class on")
            report.require(re.search(r"^CONFIG_LEDS_TRIGGERS=y\s*$", config, re.M)
                           is not None,
                           f"{fragment.name} turns the LED triggers on")

    # The LED class and the LED triggers are the dependencies the new code
    # creates.  They live in the OpenWrt tree's kernel config fragment, so
    # that is where they have to be looked for - and if it cannot be found
    # the check has to say so rather than pass quietly.
    configs = list(args.config or [])
    if args.openwrt:
        openwrt = Path(args.openwrt)
        configs += sorted(str(path) for path in
                          openwrt.glob("target/linux/*/zx279133/config-*"))
        configs += sorted(str(path) for path in
                          openwrt.glob("target/linux/generic/config-*"))
    if configs:
        led_class = False
        led_triggers = False
        for name in configs:
            config = read(Path(name))
            if re.search(r"^CONFIG_LEDS_CLASS=y\s*$", config, re.M):
                led_class = True
            if re.search(r"^CONFIG_LEDS_TRIGGERS=y\s*$", config, re.M):
                led_triggers = True
        report.require(led_class,
                       "the kernel config turns the LED class on")
        report.require(led_triggers,
                       "the kernel config turns the LED triggers on")
    else:
        report.note("no kernel config fragment was given, so the LED "
                    "dependency could not be checked")

    return finish(report)


def finish(report):
    print()
    if report.failures:
        print(f"FAILED: {len(report.failures)}")
        for failure in report.failures:
            print(f"  - {failure}")
        return 1
    print("the PON / OMCI stack fits the tree")
    return 0


if __name__ == "__main__":
    sys.exit(main())
