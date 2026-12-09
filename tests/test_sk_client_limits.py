#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Contracts for the 7.3 conntrack client-quota overlay (S99client-limits).

Kernel patch 460-netfilter-client-conntrack-quota.patch replaced
/proc/net/nf_flowtable_client_limits (version=2 quota=npu-connections) with
/proc/net/nf_conntrack_client_limits (version=1 quota=conntrack-total, writing
"replace\\n<MAC> <limit> <ip>\\n").  The pinned luci-mod-status snapshot still
targets the removed flowtable procfs path, causing S99client-limits to fail at
boot with:

    {"ok": false, "connection_limit_ready": false, "errors": ["npu-connection-limits"]}

These tests verify the overlays-73/files/ override matches the 7.3 kernel ABI
and passes shell syntax checks.
"""
import os
import re
import shutil
import subprocess
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
UCODE = ROOT / "overlays-73/files/usr/share/rpcd/ucode/luci.client-limits"
INIT = ROOT / "overlays-73/files/etc/init.d/client-limits"
HOTPLUG = ROOT / "overlays-73/files/etc/hotplug.d/dhcp/98-client-limits"
KERNEL_PATCH = ROOT / "kernel-patches/7.3/460-netfilter-client-conntrack-quota.patch"


def find_sh():
    found = shutil.which("sh")
    if found:
        return found
    for candidate in (r"C:\Program Files\Git\usr\bin\sh.exe",
                      r"C:\Program Files\Git\bin\bash.exe"):
        if os.path.isfile(candidate):
            return candidate
    raise RuntimeError("no POSIX sh found for syntax checks")


class ClientLimitsOverlayTests(unittest.TestCase):
    def test_files_exist_utf8_no_bom_and_lf_only(self):
        for path in (UCODE, INIT, HOTPLUG):
            self.assertTrue(path.is_file(), f"missing {path}")
            raw = path.read_bytes()
            self.assertFalse(raw.startswith(b"\xef\xbb\xbf"), f"UTF-8 BOM in {path}")
            self.assertNotIn(b"\r", raw, f"CRLF in {path}")
            raw.decode("utf-8")

    def test_shell_scripts_pass_sh_n(self):
        sh = find_sh()
        for script in (INIT, HOTPLUG):
            res = subprocess.run(
                [sh, "-n", str(script).replace("\\", "/")],
                capture_output=True, text=True,
            )
            self.assertEqual(res.returncode, 0, f"{script.name}: {res.stderr}")

    def test_ucode_matches_73_conntrack_quota_kernel_abi(self):
        patch_text = KERNEL_PATCH.read_text(encoding="utf-8")
        ucode_text = UCODE.read_text(encoding="utf-8")

        # Kernel 460 patch exports /proc/net/nf_conntrack_client_limits with
        # header "version=1 quota=conntrack-total".
        self.assertIn('proc_create_net_single_write("nf_conntrack_client_limits"', patch_text)
        self.assertIn("version=1 quota=conntrack-total", patch_text)

        # Userspace ucode must prefer /proc/net/nf_conntrack_client_limits and
        # parse version=1 / quota=conntrack-total.
        self.assertIn("/proc/net/nf_conntrack_client_limits", ucode_text)
        self.assertIn("'conntrack-total'", ucode_text)
        self.assertIn("parse_limits_table(ct_text, '1', 'conntrack-total'", ucode_text)

        # Conntrack quota write format requires "replace\n" and "<MAC> <limit> <ip>\n".
        self.assertIn("let command = 'replace\\n'", ucode_text)
        self.assertIn("`${mac} ${policies[mac].connections} ${parsed.addr}\\n`", ucode_text)

        # Link-local IPv6 (fe80::/10) and multicast (ff00::/8) must be filtered
        # to match kernel ct_quota_add() validation.
        self.assertIn("bytes[0] == 0xfe && (bytes[1] & 0xc0) == 0x80", ucode_text)
        self.assertIn("bytes[0] == 0xff", ucode_text)

        # Required ubus RPC methods exported for S99client-limits and LuCI 40_dhcp.js.
        for method in ("list:", "set:", "restore:"):
            self.assertIn(method, ucode_text)
        self.assertIn("'luci.client-limits'", ucode_text)

    def test_init_and_hotplug_guard_missing_npu_debug_and_empty_config(self):
        init_text = INIT.read_text(encoding="utf-8")
        self.assertIn("START=99", init_text)
        self.assertIn("[ -x /usr/sbin/npu-debug ]", init_text)
        self.assertIn("ubus call luci.client-limits restore '{}'", init_text)
        # Must not invoke /usr/sbin/npu-debug unconditionally without an executable check.
        self.assertIsNone(re.search(r"^\t/usr/sbin/npu-debug\b", init_text, re.M))

        hp_text = HOTPLUG.read_text(encoding="utf-8")
        self.assertIn("add|update|old", hp_text)
        self.assertIn("config client", hp_text)
        self.assertIn("ubus call luci.client-limits restore '{}'", hp_text)


if __name__ == "__main__":
    unittest.main()
