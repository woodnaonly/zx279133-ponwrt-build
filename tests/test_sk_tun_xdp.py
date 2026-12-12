#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Offline default-off checks and host packet vectors for local patch 620.

Run with python3 tests/test_sk_tun_xdp.py. A C compiler is required.
This does not simulate the NPU, page pool, RCU, DMA or hardware checksum.
"""
from pathlib import Path
import re
import runpy
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
NAME = "620-sk-zx279133-tun-xdp.patch"
PREP = runpy.run_path(str(ROOT / "tools/prepare-sk-kernel-73.py"))


def sources():
    # load_lock also checks the size and SHA-256 of every patch in both series.
    lock = PREP["load_lock"]()
    patch = dict(lock["local_patches"])[NAME]
    assert not re.search(rb"^-(?!-- )", patch.split(b"diff --git", 1)[1], re.M), "existing kernel code removed"
    return {part["path"]: "\n".join(part["added"]) + "\n"
            for part in PREP["patch_sections"](patch)}


def test_default_off():
    src = sources()
    assert set(src) == {"drivers/net/Kconfig", "drivers/net/tun.c", "include/linux/if_tun.h"}
    kconfig = src["drivers/net/Kconfig"]
    for flag, dependency in [("TUN_ZX279133_XDP", "TUN=y"),
                             ("TUN_ZX279133_XDP_CSUM", "TUN_ZX279133_XDP")]:
        section = kconfig.split("config " + flag + "\n", 1)[1].split("\nconfig ", 1)[0]
        assert "depends on " + dependency + "\n" in section
        assert "\tdefault n\n" in section and "default y" not in section
        for conf in (ROOT / "configs").glob("*.config"):
            assert "CONFIG_" + flag + "=y" not in conf.read_text()
    # In the default build all new C and header lines must preprocess away.
    for name in ("drivers/net/tun.c", "include/linux/if_tun.h"):
        out = subprocess.check_output(["cc", "-E", "-P", "-nostdinc", "-x", "c", "-"],
                                      input=src[name], text=True)
        assert not out.strip(), f"unguarded addition in {name}: {out}"
    tun = src["drivers/net/tun.c"]
    for prohibited in (".ndo_xdp_xmit", "NETDEV_XDP_ACT_NDO_XMIT", "dev->tx_queue_len",
                       "dev->hw_features", "xdp_return_frame(", "xdp_set_features_flag"):
        assert prohibited not in tun
    for guard in ("dev->netdev_ops != &tun_netdev_ops", "netif_carrier_ok(dev)",
                  "IFF_MULTI_QUEUE | IFF_BACKPRESSURE | IFF_PERSIST",
                  "READ_ONCE(tun->numqueues) != 1", "rcu_access_pointer(dev->xdp_prog)",
                  "rcu_access_pointer(tun->filter_prog)", "tfile->socket.sk->sk_filter",
                  "flags != XDP_XMIT_FLUSH", "n > TUN_ZX279133_XDP_BATCH_MAX",
                  "xdp_frame->metasize == sizeof(u32)", "xdp_frame->headroom >= sizeof(u32)"):
        assert guard in tun, guard
    csum = tun.split("#ifdef CONFIG_TUN_ZX279133_XDP_CSUM", 1)[1].split("#endif", 1)[0]
    assert "TUN_XDP_META_CSUM_VALID_MAGIC" in csum and "VIRTIO_NET_HDR_F_DATA_VALID" in csum


def test_linear_ip_frames():
    # Extract the actual leaf function rather than testing a Python translation.
    tun = sources()["drivers/net/tun.c"]
    parser = re.search(r"static bool tun_zx279133_frame_ok\(.*?\n}", tun, re.S).group(0)
    source = """
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <netinet/in.h>
typedef uint8_t u8;
typedef uint32_t u32;
struct xdp_frame { const void *data; u32 len, headroom, metasize; bool frags; };
#define IS_ENABLED(x) (x)
#define xdp_frame_has_frags(f) ((f)->frags)
static inline unsigned get_unaligned_be16(const u8 *p) { return (p[0] << 8) | p[1]; }
""" + parser + """
int main(void)
{
    u8 dat[65] = {0};
    u8 *p = dat + 1; /* exercise unaligned IP headers */
    struct xdp_frame f = { .data = p, .len = 28 };
    p[0] = 0x45; p[3] = 28; p[9] = IPPROTO_UDP; p[25] = 8;
    assert(tun_zx279133_frame_ok(&f, 28));
    assert(!tun_zx279133_frame_ok(NULL, 28));
    assert(!tun_zx279133_frame_ok(&f, 27));
    f.frags = true; assert(!tun_zx279133_frame_ok(&f, 28)); f.frags = false;
    f.metasize = 4; assert(!tun_zx279133_frame_ok(&f, 28)); f.metasize = 0;
    for (int i = 0; i < 28; i++) {
        f.len = i;
        assert(!tun_zx279133_frame_ok(&f, 1500));
    }
    f.len = 28;
    p[6] = 0x20; assert(!tun_zx279133_frame_ok(&f, 28)); /* MF */
    p[6] = 0x40; assert(tun_zx279133_frame_ok(&f, 28)); /* DF */
    p[7] = 1; assert(!tun_zx279133_frame_ok(&f, 28)); p[7] = 0;
    p[25] = 9; assert(!tun_zx279133_frame_ok(&f, 28));
    p[3] = f.len = 40; p[9] = IPPROTO_TCP; p[32] = 0x50;
    assert(tun_zx279133_frame_ok(&f, 40));
    p[32] = 0x40; assert(!tun_zx279133_frame_ok(&f, 40));
    p[32] = 0x60; assert(!tun_zx279133_frame_ok(&f, 40));
    f.len = 60; p[0] = 0x60; p[5] = 20; p[6] = IPPROTO_TCP; p[52] = 0x50;
    assert(tun_zx279133_frame_ok(&f, 60) == !!CONFIG_IPV6);
    p[6] = IPPROTO_FRAGMENT; assert(!tun_zx279133_frame_ok(&f, 60));
    p[6] = IPPROTO_UDP; p[45] = 20;
    assert(tun_zx279133_frame_ok(&f, 60) == !!CONFIG_IPV6);
    p[5] = 0; assert(!tun_zx279133_frame_ok(&f, 60));
    return 0;
}
"""
    with tempfile.TemporaryDirectory() as tmp:
        target = str(Path(tmp) / "tun-vectors")
        for ipv6 in ("0", "1"):
            subprocess.run(["cc", "-Wall", "-Werror", "-std=c11", "-DCONFIG_IPV6=" + ipv6,
                            "-o", target, "-x", "c", "-"], input=source, text=True, check=True)
            subprocess.run([target], check=True)


if __name__ == "__main__":
    test_default_off()
    test_linear_ip_frames()
    print("PASS: manifest, disabled build guards, IPv4/IPv6 frame checks")
