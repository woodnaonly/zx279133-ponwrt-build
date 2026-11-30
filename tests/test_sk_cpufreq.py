#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Sandbox unit tests for /usr/libexec/sk-cpu-freq and its init/defaults wiring."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
BASE = ROOT / "overlays/target/linux/zte/zx279133/base-files"
HELPER = BASE / "usr/libexec/sk-cpu-freq"
INIT_SCRIPT = BASE / "etc/init.d/sk-cpufreq"
UCI_DEFAULTS = BASE / "etc/uci-defaults/99-sk-cpufreq"
CONFIG_FILE = BASE / "etc/config/sk_cpu"

FREQS = "500000 688128 900000 1000000 1100000 1200000 1300000 1400000"
GOVS = "userspace performance schedutil"


def find_sh():
    if os.name == "nt":
        for candidate in (
            r"C:\Program Files\Git\bin\sh.exe",
            r"C:\Program Files\Git\usr\bin\sh.exe",
        ):
            if os.path.isfile(candidate):
                return candidate
    return shutil.which("sh") or "/bin/sh"


def to_posix(path: Path) -> str:
    text = str(path.resolve())
    if os.name == "nt" and len(text) >= 2 and text[1] == ":":
        return "/" + text[0].lower() + text[2:].replace("\\", "/")
    return text.replace("\\", "/")


MOCK_UCI = """#!/bin/sh
set -eu
DB="${SKC_MOCK_UCI_DB:?}"
touch "$DB"
while [ "$#" -gt 0 ]; do
	case "$1" in
	-c) shift 2 ;;
	-q) shift ;;
	*) break ;;
	esac
done
cmd=${1:-}
shift || true
case "$cmd" in
get)
	key=$1
	awk -F= -v k="$key" '$1 == k { val = substr($0, length(k) + 2); found = 1 } END { if (found) print val; else exit 1 }' "$DB"
	;;
set)
	kv=$1
	key=${kv%%=*}
	val=${kv#*=}
	tmp="$DB.tmp.$$"
	awk -F= -v k="$key" '$1 != k { print }' "$DB" >"$tmp"
	printf '%s=%s\\n' "$key" "$val" >>"$tmp"
	mv "$tmp" "$DB"
	;;
commit)
	exit 0
	;;
*)
	exit 1
	;;
esac
"""


class CpufreqSandbox:
    def __init__(self, with_policy=True):
        self.tmp = tempfile.TemporaryDirectory(prefix="sk-cpufreq-")
        self.root = Path(self.tmp.name)
        self.sysfs = self.root / "sys"
        self.policy = self.sysfs / "devices/system/cpu/cpufreq/policy0"
        self.uci_db = self.root / "uci.db"
        self.mock_uci = self.root / "mock-uci.sh"
        self.mock_uci.write_text(MOCK_UCI, encoding="utf-8", newline="\n")
        os.chmod(self.mock_uci, 0o755)
        (self.root / "etc/config").mkdir(parents=True, exist_ok=True)
        (self.root / "run").mkdir(parents=True, exist_ok=True)
        if with_policy:
            self.policy.mkdir(parents=True, exist_ok=True)
            self._write_sys("scaling_driver", "cpufreq-dt\n")
            self._write_sys("scaling_available_governors", GOVS + "\n")
            self._write_sys("scaling_available_frequencies", FREQS + "\n")
            self._write_sys("cpuinfo_min_freq", "500000\n")
            self._write_sys("cpuinfo_max_freq", "1400000\n")
            self._write_sys("scaling_min_freq", "500000\n")
            self._write_sys("scaling_max_freq", "1400000\n")
            self._write_sys("scaling_governor", "userspace\n")
            self._write_sys("scaling_setspeed", "1000000\n")
            self._write_sys("cpuinfo_cur_freq", "1000000\n")
            self._write_sys("scaling_cur_freq", "1000000\n")

    def _write_sys(self, name, value):
        (self.policy / name).write_text(value, encoding="utf-8", newline="\n")

    def read_sys(self, name):
        return (self.policy / name).read_text(encoding="utf-8").strip()

    def run(self, *args):
        env = dict(os.environ)
        env["SKC_PREFIX"] = to_posix(self.root)
        env["SKC_SYSFS"] = to_posix(self.sysfs)
        env["SKC_UCI"] = to_posix(self.mock_uci)
        env["SKC_MOCK_UCI_DB"] = to_posix(self.uci_db)
        sh = find_sh()
        res = subprocess.run(
            [sh, to_posix(HELPER), *args],
            capture_output=True,
            text=True,
            env=env,
        )
        payload = json.loads(res.stdout.strip())
        return res.returncode, payload, res.stderr

    def close(self):
        self.tmp.cleanup()


class TestSkCpufreq(unittest.TestCase):
    def test_shipped_files_exist_and_parse(self):
        sh = find_sh()
        for script in (HELPER, INIT_SCRIPT, UCI_DEFAULTS):
            self.assertTrue(script.is_file(), f"missing {script}")
            self.assertNotIn(b"\r", script.read_bytes(), f"CRLF in {script}")
            res = subprocess.run([sh, "-n", to_posix(script)], capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, f"sh -n failed for {script}: {res.stderr}")
        self.assertTrue(CONFIG_FILE.is_file())
        cfg = CONFIG_FILE.read_text(encoding="utf-8")
        self.assertIn("option enabled '0'", cfg)
        self.assertIn("option governor 'userspace'", cfg)
        self.assertIn("option setspeed_khz '1000000'", cfg)

    def test_status_reads_live_policy(self):
        sb = CpufreqSandbox()
        try:
            rc, data, _ = sb.run("status")
            self.assertEqual(rc, 0)
            self.assertTrue(data["ok"])
            self.assertEqual(data["driver"], "cpufreq-dt")
            self.assertEqual(data["governor"], "userspace")
            self.assertEqual(data["current_khz"], 1000000)
            self.assertEqual(data["min_khz"], 500000)
            self.assertEqual(data["max_khz"], 1400000)
            self.assertEqual(data["available_governors"], ["userspace", "performance", "schedutil"])
            self.assertEqual(data["available_frequencies"], [500000, 688128, 900000, 1000000, 1100000, 1200000, 1300000, 1400000])
            self.assertFalse(data["persisted"]["enabled"])
        finally:
            sb.close()

    def test_set_userspace_and_persist_then_apply(self):
        sb = CpufreqSandbox()
        try:
            rc, data, _ = sb.run(
                "set", "--governor", "userspace",
                "--min", "500000", "--max", "1400000",
                "--setspeed", "1200000", "--persist", "1",
            )
            self.assertEqual(rc, 0)
            self.assertTrue(data["ok"])
            self.assertTrue(data["applied"])
            self.assertEqual(sb.read_sys("scaling_governor"), "userspace")
            self.assertEqual(sb.read_sys("scaling_setspeed"), "1200000")
            self.assertTrue(data["persisted"]["enabled"])
            self.assertEqual(data["persisted"]["setspeed_khz"], 1200000)

            # Simulate reboot back to stock 1000 MHz, then boot-time apply restores 1200 MHz
            sb._write_sys("scaling_setspeed", "1000000\n")
            rc2, data2, _ = sb.run("apply")
            self.assertEqual(rc2, 0)
            self.assertTrue(data2["ok"])
            self.assertTrue(data2["applied"])
            self.assertEqual(sb.read_sys("scaling_setspeed"), "1200000")
        finally:
            sb.close()

    def test_non_overlapping_window_moves_cleanly(self):
        sb = CpufreqSandbox()
        try:
            # First move to high window [1100, 1400]
            rc, data, _ = sb.run(
                "set", "--governor", "schedutil",
                "--min", "1100000", "--max", "1400000", "--persist", "0",
            )
            self.assertEqual(rc, 0)
            self.assertEqual(sb.read_sys("scaling_governor"), "schedutil")
            self.assertEqual(sb.read_sys("scaling_min_freq"), "1100000")
            self.assertEqual(sb.read_sys("scaling_max_freq"), "1400000")

            # Now move down to non-overlapping low window [500, 688.128]
            rc2, data2, _ = sb.run(
                "set", "--governor", "schedutil",
                "--min", "500000", "--max", "688128", "--persist", "0",
            )
            self.assertEqual(rc2, 0)
            self.assertTrue(data2["ok"])
            self.assertEqual(sb.read_sys("scaling_min_freq"), "500000")
            self.assertEqual(sb.read_sys("scaling_max_freq"), "688128")

            # And performance at top frequency
            rc3, data3, _ = sb.run(
                "set", "--governor", "performance",
                "--min", "1400000", "--max", "1400000", "--persist", "1",
            )
            self.assertEqual(rc3, 0)
            self.assertEqual(sb.read_sys("scaling_governor"), "performance")
            self.assertEqual(sb.read_sys("scaling_min_freq"), "1400000")
            self.assertEqual(sb.read_sys("scaling_max_freq"), "1400000")
        finally:
            sb.close()

    def test_reset_restores_1000mhz_and_disables_persist(self):
        sb = CpufreqSandbox()
        try:
            sb.run("set", "--governor", "performance", "--min", "1400000", "--max", "1400000", "--persist", "1")
            rc, data, _ = sb.run("reset", "--persist", "1")
            self.assertEqual(rc, 0)
            self.assertTrue(data["ok"])
            self.assertTrue(data["reset"])
            self.assertEqual(sb.read_sys("scaling_governor"), "userspace")
            self.assertEqual(sb.read_sys("scaling_min_freq"), "500000")
            self.assertEqual(sb.read_sys("scaling_max_freq"), "1400000")
            self.assertEqual(sb.read_sys("scaling_setspeed"), "1000000")
            self.assertFalse(data["persisted"]["enabled"])

            # apply should now be a no-op because enabled=0
            rc2, data2, _ = sb.run("apply")
            self.assertEqual(rc2, 0)
            self.assertFalse(data2["applied"])
            self.assertEqual(data2["reason"], "disabled")
        finally:
            sb.close()

    def test_rejects_invalid_inputs(self):
        sb = CpufreqSandbox()
        try:
            bad_cases = [
                ("set", "--governor", "ondemand"),
                ("set", "--governor", "userspace;rm -rf /"),
                ("set", "--governor", "schedutil", "--min", "1500000", "--max", "1400000"),
                ("set", "--governor", "schedutil", "--min", "1200000", "--max", "900000"),
                ("set", "--governor", "schedutil", "--min", "999999", "--max", "1400000"),
                ("set", "--governor", "userspace", "--min", "500000", "--max", "1400000"),
                ("set", "--governor", "userspace", "--min", "900000", "--max", "1200000", "--setspeed", "1400000"),
                ("set", "--governor", "schedutil", "--persist", "2"),
                ("bogus",),
            ]
            for args in bad_cases:
                rc, data, _ = sb.run(*args)
                self.assertNotEqual(rc, 0, f"expected failure for {args}")
                self.assertFalse(data["ok"], f"expected ok=false for {args}")
                self.assertIn("error", data)
        finally:
            sb.close()

    def test_missing_sysfs_fails_closed(self):
        sb = CpufreqSandbox(with_policy=False)
        try:
            rc, data, _ = sb.run("status")
            self.assertNotEqual(rc, 0)
            self.assertFalse(data["ok"])
            rc2, data2, _ = sb.run("set", "--governor", "userspace", "--setspeed", "1000000")
            self.assertNotEqual(rc2, 0)
            self.assertFalse(data2["ok"])
            # apply with disabled config exits cleanly without touching sysfs
            rc3, data3, _ = sb.run("apply")
            self.assertEqual(rc3, 0)
            self.assertFalse(data3["applied"])
        finally:
            sb.close()


if __name__ == "__main__":
    unittest.main(verbosity=2)
