#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Hardware reboot contract for SK-D840N (Linux 7.3 line).

On SK-D840N (ZX279133), the community U-Boot / ATF PSCI SYSTEM_RESET SMC halts
the CPU instead of resetting the SoC.  Without WDT0 (14f09000) enabled with
zte,restart-watchdog and CRM 0x10e10208 routing asserted, both `reboot` and
`sysupgrade`'s `reboot -f` wedge until a manual power cycle.

Two modes:
  python3 tests/test_sk_reboot_watchdog.py              # source + patch + CI contract + negative controls
  python3 tests/test_sk_reboot_watchdog.py --dtb FILE   # compiled DTB binary check
"""
import argparse
import hashlib
import json
import re
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DTS_PATH = ROOT / "kernel-overlays-73/arch/arm64/boot/dts/zte/zx279133-sk-d840n.dts"
PATCH_NAME = "320-sk-zx279133-wdt-reliable-restart.patch"
PATCH_PATH = ROOT / "kernel-patches/7.3-local" / PATCH_NAME
MANIFEST_PATH = ROOT / "kernel-patches/7.3-local/MANIFEST.json"
CONFIGURE_PATH = ROOT / "scripts/configure-sk-d840n.sh"
WORKFLOW_PATH = ROOT / ".github/workflows/build-sk-d840n-73.yml"

MIN_TIMEOUT_SEC = 30
MAX_TIMEOUT_SEC = 63


def _node_block(dts_text: str, label: str) -> str:
    pattern = re.compile(rf"^{re.escape(label)}\s*\{{(.*?)\n\}};", re.M | re.S)
    match = pattern.search(dts_text)
    return match.group(1) if match else ""


def check_dts_text(dts_text: str) -> list[str]:
    failures = []
    wdt0 = _node_block(dts_text, "&watchdog0")
    if not wdt0:
        failures.append("DTS is missing &watchdog0 node override")
    else:
        if not re.search(r'\bstatus\s*=\s*"okay"\s*;', wdt0):
            failures.append("&watchdog0 must have status = \"okay\"")
        tmatch = re.search(r'\btimeout-sec\s*=\s*<(\d+)>\s*;', wdt0)
        if not tmatch:
            failures.append("&watchdog0 must set timeout-sec")
        else:
            secs = int(tmatch.group(1))
            if not (MIN_TIMEOUT_SEC <= secs <= MAX_TIMEOUT_SEC):
                failures.append(
                    f"&watchdog0 timeout-sec={secs} outside [{MIN_TIMEOUT_SEC}, {MAX_TIMEOUT_SEC}]"
                )
    wdt1 = _node_block(dts_text, "&watchdog1")
    if not wdt1 or not re.search(r'\bstatus\s*=\s*"disabled"\s*;', wdt1):
        failures.append("&watchdog1 must stay status = \"disabled\"")
    return failures


def check_patch_text(patch_text: str) -> list[str]:
    failures = []
    required_snippets = (
        ("CRM global reset enable constant", "ZX279133_WDT_CRM_GLOBAL_ENABLE"),
        ("lockless MMIO reset-route helper", "zx279133_wdt_enable_reset_route"),
        ("highest restart handler priority 255", "watchdog_set_restart_priority(&wdt->wdd, 255)"),
        ("atomic short-count programming helper", "zx279133_wdt_program_count"),
        ("probe stops watchdog until userspace open", "clear_bit(WDOG_HW_RUNNING, &wdt->wdd.status)"),
    )
    for label, snippet in required_snippets:
        if snippet not in patch_text:
            failures.append(f"{PATCH_NAME} missing {label} ({snippet})")

    rmatch = re.search(
        r"static int zx279133_wdt_restart\b(.*?)^ \}",
        patch_text, re.M | re.S,
    )
    if not rmatch:
        failures.append(f"{PATCH_NAME} does not patch zx279133_wdt_restart()")
    else:
        body = rmatch.group(1)
        if "zx279133_wdt_enable_reset_route(wdt)" not in body:
            failures.append("zx279133_wdt_restart() must re-assert CRM 0x10e10208 reset route")
        if "ZX279133_WDT_RESTART_RETRY_TICKS" not in body:
            failures.append("zx279133_wdt_restart() must keep fallback retry countdown")
    return failures


def check_repo_contract() -> list[str]:
    failures = []
    dts_text = DTS_PATH.read_text(encoding="utf-8")
    failures.extend(check_dts_text(dts_text))

    if not PATCH_PATH.is_file():
        failures.append(f"missing {PATCH_PATH}")
    else:
        patch_bytes = PATCH_PATH.read_bytes()
        patch_text = patch_bytes.decode("utf-8")
        failures.extend(check_patch_text(patch_text))

        manifest = json.loads(MANIFEST_PATH.read_text(encoding="utf-8"))
        entries = [p for p in manifest.get("patches", []) if p.get("file") == PATCH_NAME]
        if len(entries) != 1:
            failures.append(f"MANIFEST.json must list {PATCH_NAME} once (found {len(entries)})")
        else:
            entry = entries[0]
            sha = hashlib.sha256(patch_bytes).hexdigest()
            if entry.get("sha256") != sha:
                failures.append(f"MANIFEST.json sha256 mismatch for {PATCH_NAME}")
            if entry.get("bytes") != len(patch_bytes):
                failures.append(f"MANIFEST.json bytes mismatch for {PATCH_NAME}")

    cfg = CONFIGURE_PATH.read_text(encoding="utf-8")
    for sym in ("WATCHDOG", "WATCHDOG_CORE", "ZX279133_WATCHDOG", "MFD_SYSCON"):
        if f"pin_y {sym}" not in cfg:
            failures.append(f"configure-sk-d840n.sh must pin_y {sym}")

    wf = WORKFLOW_PATH.read_text(encoding="utf-8")
    for needle in (
        "- tests/test_sk_reboot_watchdog.py",
        "python3 tests/test_sk_reboot_watchdog.py",
        "python3 tests/test_sk_reboot_watchdog.py --dtb /tmp/sk-d840n.dtb",
        "--file drivers/watchdog/zx279133_wdt.c",
        "ZX279133_WATCHDOG",
        "CONFIG_WATCHDOG_NOWAYOUT=y",
    ):
        if needle not in wf:
            failures.append(f"build-sk-d840n-73.yml missing {needle!r}")

    # Negative controls: prove the checks actually catch regressions.
    broken_disabled = dts_text.replace('status = "okay";', 'status = "disabled";')
    if not check_dts_text(broken_disabled):
        failures.append("negative control failed: disabled watchdog0 was accepted")

    broken_short = re.sub(r'timeout-sec\s*=\s*<\d+>\s*;', 'timeout-sec = <5>;', dts_text, count=1)
    if not check_dts_text(broken_short):
        failures.append("negative control failed: timeout-sec=5 was accepted")

    broken_long = re.sub(r'timeout-sec\s*=\s*<\d+>\s*;', 'timeout-sec = <100>;', dts_text, count=1)
    if not check_dts_text(broken_long):
        failures.append("negative control failed: timeout-sec=100 was accepted")

    if PATCH_PATH.is_file():
        ptext = PATCH_PATH.read_text(encoding="utf-8")
        if not check_patch_text(ptext.replace("watchdog_set_restart_priority(&wdt->wdd, 255)",
                                              "watchdog_set_restart_priority(&wdt->wdd, 128)")):
            failures.append("negative control failed: low restart priority was accepted")

    return failures


def check_dtb(dtb_path: Path) -> list[str]:
    sys.path.insert(0, str(ROOT / "tools"))
    import fdtwalk

    blob = dtb_path.read_bytes()
    fdt = fdtwalk.FDT(blob)
    _, selftest_problems = fdt.selftest()
    if selftest_problems:
        return [f"FDT selftest failed: {p}" for p in selftest_problems]

    by_path = {node["path"]: node["props"] for node in fdt.nodes}
    failures = []

    wdt0 = by_path.get("/soc/watchdog@14f09000")
    if not wdt0:
        return ["DTB missing /soc/watchdog@14f09000"]

    compat = [s for s in wdt0.get("compatible", b"").split(b"\x00") if s]
    if b"zte,zx279133-watchdog" not in compat:
        failures.append(f"watchdog@14f09000 unexpected compatible: {compat!r}")

    status = fdtwalk.decode_str(wdt0.get("status", b"okay"))
    if status != "okay":
        failures.append(f"watchdog@14f09000 status is {status!r}, expected 'okay'")

    if "zte,restart-watchdog" not in wdt0:
        failures.append("watchdog@14f09000 missing zte,restart-watchdog")

    def u32(props, key):
        raw = props.get(key)
        if not raw or len(raw) != 4:
            return None
        return struct.unpack(">I", raw)[0]

    timeout_sec = u32(wdt0, "timeout-sec")
    if timeout_sec is None or not (MIN_TIMEOUT_SEC <= timeout_sec <= MAX_TIMEOUT_SEC):
        failures.append(
            f"watchdog@14f09000 timeout-sec={timeout_sec} outside [{MIN_TIMEOUT_SEC}, {MAX_TIMEOUT_SEC}]"
        )

    if u32(wdt0, "zte,reset-offset") != 0:
        failures.append(f"watchdog@14f09000 zte,reset-offset={u32(wdt0, 'zte,reset-offset')}, expected 0")

    if u32(wdt0, "zte,reset-mask") != 0x10:
        failures.append(f"watchdog@14f09000 zte,reset-mask={u32(wdt0, 'zte,reset-mask')}, expected 0x10")

    rc_phandle = u32(wdt0, "zte,reset-controller")
    crm = by_path.get("/soc/syscon@10e10208")
    if not crm:
        failures.append("DTB missing /soc/syscon@10e10208")
    else:
        crm_phandle = u32(crm, "phandle") or u32(crm, "linux,phandle")
        if rc_phandle is None or rc_phandle != crm_phandle:
            failures.append(
                f"watchdog@14f09000 zte,reset-controller phandle {rc_phandle} != syscon@10e10208 ({crm_phandle})"
            )
        crm_compat = [s for s in crm.get("compatible", b"").split(b"\x00") if s]
        if b"zte,zx279133-wdt-reset" not in crm_compat:
            failures.append(f"syscon@10e10208 unexpected compatible: {crm_compat!r}")

    wdt1 = by_path.get("/soc/watchdog@14f0a000")
    if wdt1 and fdtwalk.decode_str(wdt1.get("status", b"okay")) != "disabled":
        failures.append("watchdog@14f0a000 must stay disabled")

    return failures


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dtb", type=Path, default=None,
                        help="verify a compiled DTB binary instead of repository sources")
    args = parser.parse_args(argv)

    if args.dtb is not None:
        failures = check_dtb(args.dtb)
        label = f"reboot watchdog DTB ({args.dtb})"
    else:
        failures = check_repo_contract()
        label = "reboot watchdog contract"

    if failures:
        print(f"FAIL: {label} ({len(failures)} problem(s))", file=sys.stderr)
        for item in failures:
            print(f"  - {item}", file=sys.stderr)
        return 1

    print(f"PASS: {label}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
