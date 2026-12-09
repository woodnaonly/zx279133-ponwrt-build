#!/usr/bin/env python3
"""Run the shipped ucode RPCs against isolated sysfs/proc fixtures (no router)."""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
RPC = ROOT / "overlays/package/luci-app-sk-d840n-pon/root/usr/share/rpcd/ucode"


def check_posix_ere_sources():
    """Ensure musl POSIX ERE compatibility: no PCRE/JS escapes in ucode regexes."""
    for name in ("luci.skd840n-pon", "luci.skd840n-system"):
        src = (RPC / name).read_text(encoding="utf-8")
        for forbidden in (r"\d", r"\s", r"\b"):
            assert forbidden not in src, f"Non-POSIX-ERE escape {forbidden!r} in {name}"
        assert r"/\r?\n/" not in src, f"Non-POSIX-ERE /\\r?\\n/ in {name}"


def run_tests(ucode):
    check_posix_ere_sources()
    with tempfile.TemporaryDirectory(prefix="sk-pon-rpc-") as temporary:
        fixture = Path(temporary)

        def write(path, value):
            destination = fixture / path.lstrip("/")
            destination.parent.mkdir(parents=True, exist_ok=True)
            destination.write_text(value, encoding="utf-8")

        def call(name, method="status", req_args=None):
            source = (RPC / name).read_text(encoding="utf-8").split("\n", 1)[1]
            source = source.replace("import { readfile } from 'fs';", "")
            source = source.replace("import { readfile, stat } from 'fs';", "")
            source = source.replace("import { readfile, stat, popen } from 'fs';", "")
            source = source.replace("import { readfile, glob } from 'fs';", "")
            program = fixture / "rpc.uc"
            req_js = json.dumps({"args": req_args or {}})
            program.write_text(
                "import { readfile as read_fixture, glob as glob_fixture, stat as stat_fixture } from 'fs';\n"
                + "const FIXTURE = " + json.dumps(str(fixture)) + ";\n"
                + "function readfile(p) { return substr(p, 0, length(FIXTURE)) == FIXTURE ? read_fixture(p) : read_fixture(FIXTURE + p); }\n"
                + "function glob(p) { return glob_fixture(FIXTURE + p); }\n"
                + "function stat(p) { return stat_fixture(FIXTURE + p); }\n"
                + "function popen(cmd, mode) {\n"
                + "  let stub = read_fixture(FIXTURE + '/_mock_popen.json');\n"
                + "  if (stub == null) return null;\n"
                + "  let cfg = json(stub);\n"
                + "  let out = cfg[cmd];\n"
                + "  if (out == null) return { read: () => '', close: () => 1 };\n"
                + "  return { read: () => out.stdout, close: () => out.rc };\n"
                + "}\n"
                + "let api = (function() {\n"
                + source
                + "\n})();\nprint(sprintf('%J', api[" + json.dumps(name) + "][" + json.dumps(method) + "].call(" + req_js + ")));\n",
                encoding="utf-8",
            )
            return json.loads(subprocess.check_output([ucode, str(program)], text=True))

        empty = call("luci.skd840n-pon")
        assert empty["ports"] == [] and empty["service"] is None
        assert empty["pon"]["registered"] is None and empty["pon"]["optical"] is None
        assert empty["acceleration"]["flows"] is None
        cpu = call("luci.skd840n-system")
        assert cpu["cpu"]["cores"] is None and cpu["temperature_mC"] is None

        write("/proc/uptime", "100.25 200.00\n")
        write("/proc/stat", "cpu 0 0 0 1\ncpu0 0 0 0 1\ncpu1 0 0 0 1\n")
        write("/proc/123/stat", "123 (zte-pond (test)) " + " ".join(["S"] + ["0"] * 18 + ["12345"] + ["0"] * 10))
        marker = {"schema": 1, "pid": 123, "process_start": "12345", "updated_s": 99,
                  "enabled": True, "configuration_valid": True, "identity_configured": True,
                  "engine_ready": True, "transport_ready": True, "error": -95,
                  "registration_id": "SECRET", "password": "SECRET", "psk": "SECRET"}
        write("/var/run/zte-pond-status.json", json.dumps(marker))
        for key, value in {"ifindex": "2", "carrier": "1", "speed": "2500", "statistics/rx_packets": "0"}.items():
            write("/sys/class/net/lan1/" + key, value + "\n")
        write("/sbin/fw4", "#!/bin/sh\n")
        current = call("luci.skd840n-pon")
        assert current["service"]["engine_ready"] is True
        assert current["service"]["transport_ready"] is False  # No trust in a marker claim without kernel pon-hw.
        assert "SECRET" not in json.dumps(current)
        assert current["ports"][0]["rx_packets"] == 0 and current["ports"][0]["tx_packets"] is None
        assert current["ports"][0]["speed_mbps"] == 2500
        assert current["acceleration"]["firewall4"] is True
        for field, bad in [("updated_s", 80), ("updated_s", 101), ("pid", "123"), ("schema", 2), ("process_start", "999")]:
            write("/var/run/zte-pond-status.json", json.dumps({**marker, field: bad}))
            assert call("luci.skd840n-pon")["service"] is None, field
        write("/var/run/zte-pond-status.json", json.dumps(marker))
        write("/proc/123/stat", "123 (zte-pond) Z " + " ".join(["0"] * 18 + ["12345"]))
        assert call("luci.skd840n-pon")["service"] is None
        write("/var/run/zte-pond-status.json", "{broken")
        assert call("luci.skd840n-pon")["service"] is None
        write("/sys/class/net/lan1/speed", "-1\n")
        assert call("luci.skd840n-pon")["ports"][0]["speed_mbps"] is None
        write("/sys/class/thermal/thermal_zone0/type", "soc-thermal\n")
        write("/sys/class/thermal/thermal_zone0/temp", "-5000\n")
        cpu = call("luci.skd840n-system")
        assert cpu["cpu"]["cores"] == 2 and cpu["cpu"]["current_khz"] is None
        assert cpu["temperature_mC"] == -5000 and cpu["cpu"]["frequency_control"] is False
        assert cpu["voltage_mV"] is None
        assert cpu["cpu"]["available_governors"] == [] and cpu["cpu"]["available_frequencies"] == []
        write("/sys/class/hwmon/hwmon1/name", "zx279133_pvt\n")
        write("/sys/class/hwmon/hwmon1/in0_input", "926\n")
        write("/sys/devices/system/cpu/cpufreq/policy0/scaling_cur_freq", "900000\n")
        partial_cpu = call("luci.skd840n-system")
        assert partial_cpu["cpu"]["current_khz"] == 900000
        assert partial_cpu["cpu"]["frequency_control"] is False
        assert partial_cpu["voltage_mV"] == 926
        write("/sys/devices/system/cpu/cpufreq/policy0/cpuinfo_cur_freq", "1000000\n")
        write("/sys/devices/system/cpu/cpufreq/policy0/cpuinfo_min_freq", "500000\n")
        write("/sys/devices/system/cpu/cpufreq/policy0/cpuinfo_max_freq", "1400000\n")
        write("/sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq", "500000\n")
        write("/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq", "1400000\n")
        write("/sys/devices/system/cpu/cpufreq/policy0/scaling_setspeed", "1000000\n")
        write("/sys/devices/system/cpu/cpufreq/policy0/scaling_governor", "userspace\n")
        write("/sys/devices/system/cpu/cpufreq/policy0/scaling_driver", "cpufreq-dt\n")
        write("/sys/devices/system/cpu/cpufreq/policy0/scaling_available_governors", "userspace performance schedutil \n")
        write("/sys/devices/system/cpu/cpufreq/policy0/scaling_available_frequencies", "1400000 500000 1000000 688128\n")
        full_cpu = call("luci.skd840n-system")
        assert full_cpu["cpu"]["frequency_control"] is True
        assert full_cpu["cpu"]["current_khz"] == 1000000
        assert full_cpu["cpu"]["governor"] == "userspace"
        assert full_cpu["cpu"]["driver"] == "cpufreq-dt"
        assert full_cpu["cpu"]["available_governors"] == ["userspace", "performance", "schedutil"]
        assert full_cpu["cpu"]["available_frequencies"] == [500000, 688128, 1000000, 1400000]
        assert call("luci.skd840n-pon")["capabilities"]["cpu_frequency_control"] is True

        # Multi-protocol PON mode, caps, SerDes, BOSA optical telemetry, and OAM status
        write("/sys/class/net/eth0/pon_mode", "configured=10gepon_asym active=10gepon_asym family=ieee\n")
        write("/sys/class/net/eth0/pon_caps", "chip=0x7e bosa=0x24 compatible=1\n")
        write("/sys/class/net/eth0/pon_serdes", "profile=10gepon_asym mode=5 pll_lock=1 cdr_lock=0 rx_los=1 pll_reg=0x00000001 rx_reg=0x00000001 diff=0\n")
        write("/sys/class/net/eth0/pon_bosa", "present=1 chip=GN28L95 pn=GN28L95 id=0xa0 caps=0x24 temp_mc=41250 vcc_mv=3310 bias_ua=0 tx_01uw=0 rx_01uw=0 tx_disable=1 rx_los=1\n")
        write("/sys/class/net/eth0/oam_transport", "implemented=1 ready=0 rx_ready=0 submitted=0 completed=0 error=-67\n")
        write("/var/run/zte-pond-status.json", json.dumps({
            **marker,
            "pon_mode": "10gepon_asym", "active_mode": "10gepon_asym",
            "omci_engine_ready": False, "oam_engine_ready": True,
            "oam_operator": "ctc", "oam_discovery": "passive-wait", "oam_ctc_version": 48,
            "oam_auth": "not-requested", "oam_rx_frames": 0, "oam_tx_frames": 0,
        }))
        write("/proc/123/stat", "123 (zte-pond) S " + " ".join(["0"] * 18 + ["12345"]))
        proto = call("luci.skd840n-pon")
        assert proto["pon"]["configured_mode"] == "10gepon_asym"
        assert proto["pon"]["chip_supported_modes"] == ["gpon", "xgpon", "xgspon", "epon", "10gepon_asym", "10gepon_sym"]
        assert proto["pon"]["bosa_supported_modes"] == ["xgpon", "10gepon_asym"]
        assert proto["pon"]["mode_compatible"] is True
        assert proto["pon"]["optical"]["chip"] == "GN28L95"
        assert proto["pon"]["optical"]["tx_disabled"] is True
        assert proto["serdes"]["pll_lock"] is True and proto["serdes"]["diff_words"] == 0
        assert proto["oam"]["engine_ready"] is True and proto["oam"]["operator"] == "ctc"
        assert proto["oam"]["transport"]["implemented"] is True and proto["oam"]["transport"]["channel_ready"] is False
        assert "SECRET" not in json.dumps(proto)

        # Firewall offload config variants (standard, quoted, named, CRLF, multi-section)
        write("/etc/config/firewall",
              "config defaults\r\n"
              "\toption flow_offloading '1'\r\n"
              "\toption flow_offloading_hw '1'\r\n"
              "config zone\r\n"
              "\toption flow_offloading '0'\r\n")
        off = call("luci.skd840n-pon", "offload_status")
        assert off["firewall4"] is True
        assert off["hardware_verified"] is False
        assert off["flow_offloading"] is True and off["flow_offloading_hw"] is True

        write("/etc/config/firewall",
              "config 'defaults'\n"
              "\toption 'flow_offloading' '1'\n"
              "\toption flow_offloading_hw 0\n"
              "config defaults\n"
              "\toption flow_offloading_hw '1'\n")
        off = call("luci.skd840n-pon", "offload_status")
        assert off["flow_offloading"] is True and off["flow_offloading_hw"] is False

        write("/etc/config/firewall",
              "config defaults 'defaults'\n"
              "\toption flow_offloading '0'\n"
              "\toption flow_offloading_hw '1'\n")
        off = call("luci.skd840n-pon", "offload_status")
        assert off["flow_offloading"] is False and off["flow_offloading_hw"] is True

        # ACL #164 debugfs & RX-hash /proc/interrupts parsing (zero traffic vs active dual queue)
        write("/sys/kernel/debug/zx279133-acl164",
              "onu_active: 1 initialized: 1 ppu_crc32: 0xdeadbeef\n"
              "parser: 0x8800=0x00000001(v4,mask4=0x00400000) 0x8801=0x00000002(v6,mask4=0x00200000)\n"
              "usage: zcam=5 acl164_zcam=3 acl164_ddr=1\n\n"
              "[mac50]\n"
              "  mac=aa:bb:cc:dd:ee:01 port=1 zcam=0/0/0 users=1\n"
              "  mac=aa:bb:cc:dd:ee:02 port=2 zcam=0/0/1 users=2\n\n"
              "[acl164_rules]\n"
              "  id=1 v4 proto=6 192.168.1.2:12345->1.2.3.4:443 out=1 zcam=0/0/0 #112=1 #113=2 #114=0 #111=0 #49=1 age=1 pkts=100 bytes=20480\n"
              "  id=2 v6 proto=17 [2001:db8::1]:5300->[2001:db8::2]:53 out=2 ddr=4 #112=2 #113=3 #114=1 #111=0 #49=2 age=2 pkts=50 bytes=4096\n\n"
              "[last]\nok\n")
        write("/proc/interrupts",
              "           CPU0       CPU1\n"
              " 42:          0          0     GICv3  74 Level     19000000.ethernet\n"
              " 43:          0          0     GICv3  75 Level     zx279133-idm-local\n")
        off_idle = call("luci.skd840n-pon", "offload_status")
        assert off_idle["flows"] == 2
        assert off_idle["acl164"] == {
            "available": True,
            "onu_active": True,
            "initialized": True,
            "ppu_crc32": "0xdeadbeef",
            "zcam_used": 5,
            "acl164_zcam": 3,
            "acl164_ddr": 1,
            "mac50_count": 2,
            "rule_count": 2,
            "total_pkts": 150,
            "total_bytes": 24576,
        }
        assert off_idle["rx_hash"]["rx_total"] == 0 and off_idle["rx_hash"]["local_total"] == 0
        assert off_idle["rx_hash"]["dual_queue_active"] is False

        write("/proc/interrupts",
              "           CPU0       CPU1\n"
              " 42:       1200          5     GICv3  74 Level     19000000.ethernet\n"
              " 43:          0        950     GICv3  75 Level     zx279133-idm-local\n")
        off_active = call("luci.skd840n-pon", "offload_status")
        assert off_active["rx_hash"] == {
            "dual_queue_active": True,
            "rx_cpu0": 1200,
            "rx_cpu1": 5,
            "rx_total": 1205,
            "local_cpu0": 0,
            "local_cpu1": 950,
            "local_total": 950,
        }
        assert call("luci.skd840n-pon")["acceleration"] == off_active

        # Unified hardware PON driver (/sys/kernel/debug/zx279133-pon-hw/status)
        # fallback when legacy /sys/class/net/eth0/pon_* and zxpond marker are absent.
        for legacy_path in (
            "/sys/class/net/eth0/pon_mode",
            "/sys/class/net/eth0/pon_caps",
            "/sys/class/net/eth0/pon_serdes",
            "/sys/class/net/eth0/pon_bosa",
            "/sys/class/net/eth0/oam_transport",
            "/sys/class/net/eth0/omci_transport",
            "/sys/class/net/eth0/pon_state",
            "/var/run/zte-pond-status.json",
        ):
            p = fixture / legacy_path.lstrip("/")
            if p.exists():
                p.unlink()
        write(
            "/sys/kernel/debug/zx279133-pon-hw/status",
            "driver=zx279133-pon-hw\n"
            "abi_version=2\n"
            "active=1\n"
            "initialized=1\n"
            "mode=7 (xgpon)\n"
            "init_errno=0\n"
            "bosa_present=1 bosa_chip=UX3361 bosa_tx_disabled=1 bosa_rx_los=1\n"
            "pll_locked=1 rx_los=1 cdr_locked=1 ds_synced=0 serdes_diff_words=0\n"
            "serdes_pll_reg=0x00000001 serdes_rx_reg=0x00000003\n"
            "onu_state=O1 onu_id=0 eqd=0 state_seq=2\n"
            "ploam_rx=0 ploam_tx=0 omci_rx=7 omci_tx=7 epon_oam_rx=1 epon_oam_tx=1 idm_omci_cb=8\n"
            "service_ready=0 flow_count=0 tx_pon_control=0x080003ff vlan_rewrite=0\n"
            "sn=SECRET_SN_DO_NOT_LEAK loid=SECRET_LOID_DO_NOT_LEAK\n",
        )
        hw_res = call("luci.skd840n-pon")
        assert hw_res["capabilities"]["pon_transport"] is True
        assert hw_res["pon"]["software_state"] == "O1"
        assert hw_res["pon"]["active_mode"] == "xgpon"
        assert hw_res["pon"]["family"] == "itu"
        assert hw_res["pon"]["optical"]["chip"] == "UX3361"
        assert hw_res["pon"]["optical"]["tx_disabled"] is True
        assert hw_res["serdes"]["profile"] == "xgpon"
        assert hw_res["serdes"]["pll_lock"] is True and hw_res["serdes"]["cdr_lock"] is True
        assert hw_res["serdes"]["diff_words"] == 0
        assert hw_res["transport"]["implemented"] is True and hw_res["transport"]["submitted"] == 7
        assert hw_res["oam"]["transport"]["submitted"] == 1
        assert hw_res["pon"]["chip_supported_modes"] == ["gpon", "xgpon", "xgspon", "epon", "10gepon_asym", "10gepon_sym"]
        assert "SECRET" not in json.dumps(hw_res)

        # P1-9: 10gepon mode name normalization, pon-hw precedence over stale eth0/pon_serdes, and pon_bosa caps fallback
        write("/sys/class/net/eth0/pon_serdes", "profile=none mode=0 pll_lock=0 cdr_lock=0 rx_los=1 pll_reg=0x0 rx_reg=0x0 diff=0\n")
        write("/sys/class/net/eth0/pon_bosa", "present=1 chip=GN28L95 pn=GN28L95 id=0xa0 caps=0x24 temp_mc=41250 vcc_mv=3310 bias_ua=0 tx_01uw=0 rx_01uw=0 tx_disable=1 rx_los=1\n")
        write(
            "/sys/kernel/debug/zx279133-pon-hw/status",
            "driver=zx279133-pon-hw\n"
            "initialized=1\n"
            "mode=1 (10gepon)\n"
            "init_errno=0\n"
            "bosa_present=1 bosa_chip=GN28L95 bosa_tx_disabled=1 bosa_rx_los=0\n"
            "pll_locked=1 rx_los=0 cdr_locked=1 serdes_diff_words=0\n"
            "onu_state=O5\n"
            "service_ready=1\n",
        )
        epon_hw = call("luci.skd840n-pon")
        assert epon_hw["pon"]["active_mode"] == "10gepon_asym"
        assert epon_hw["pon"]["family"] == "ieee"
        assert epon_hw["pon"]["bosa_supported_modes"] == ["xgpon", "10gepon_asym"]
        assert epon_hw["pon"]["mode_compatible"] is True
        assert epon_hw["serdes"]["profile"] == "10gepon_asym"
        assert epon_hw["serdes"]["pll_lock"] is True and epon_hw["serdes"]["rx_los"] is False

        # pon-hw-owned marker in eth0/pon_serdes must yield serdes=None when pon-hw debugfs is absent
        (fixture / "sys/kernel/debug/zx279133-pon-hw/status").unlink()
        write("/sys/class/net/eth0/pon_serdes",
              "profile=pon-hw-owned mode=0 pll_lock=0 cdr_lock=0 rx_los=1 pll_reg=0x0 rx_reg=0x0 diff=0\n")
        owned_res = call("luci.skd840n-pon")
        assert owned_res["serdes"] is None, owned_res["serdes"]

        # P1-18: bounded read-only wan_status RPC validates IPv4/IPv6 client IP and rejects malformed/injection inputs
        write("/_mock_popen.json", json.dumps({
            "/usr/libexec/sk-wan-switch status": {
                "rc": 0,
                "stdout": json.dumps({"ok": True, "mgmt_port": "", "pending": False, "confirmed": False}),
            },
            "/usr/libexec/sk-wan-switch status 192.168.9.25": {
                "rc": 0,
                "stdout": json.dumps({"ok": True, "mgmt_port": "lan1", "pending": False, "confirmed": True}),
            },
            "/usr/libexec/sk-wan-switch status 2001:db8::1": {
                "rc": 0,
                "stdout": json.dumps({"ok": True, "mgmt_port": "lan2", "pending": False, "confirmed": True}),
            },
            "/usr/libexec/sk-wan-switch status ::1": {
                "rc": 0,
                "stdout": json.dumps({"ok": True, "mgmt_port": "", "pending": False, "confirmed": True}),
            },
        }))
        ws_bare = call("luci.skd840n-pon", "wan_status")
        assert ws_bare["ok"] is True and ws_bare["mgmt_port"] == ""
        ws_ip = call("luci.skd840n-pon", "wan_status", {"client": "192.168.9.25"})
        assert ws_ip["ok"] is True and ws_ip["mgmt_port"] == "lan1"
        ws_v6 = call("luci.skd840n-pon", "wan_status", {"client": "2001:db8::1"})
        assert ws_v6["ok"] is True and ws_v6["mgmt_port"] == "lan2"
        ws_v6_loop = call("luci.skd840n-pon", "wan_status", {"client": "::1"})
        assert ws_v6_loop["ok"] is True
        for bad_client in (
            "192.168.9.25;id",
            "$(id)",
            "lan1 --device",
            "-x",
            "1.2.3.4\nid",
            "2001:db8:::1",
            "2001::db8::1",
            ":2001:db8::1",
            "2001:db8::1:",
            "2001:db8::gggg",
            "1:2:3:4:5:6:7:8:9",
            "2001:db8::1;id",
            "2001:db8::999.1.2.3",
        ):
            ws_bad = call("luci.skd840n-pon", "wan_status", {"client": bad_client})
            assert ws_bad["ok"] is False, (bad_client, ws_bad)
        print("PASS: real ucode RPCs, all-protocol PON/BOSA/SerDes/OAM fields, pon-hw-owned guard, zx279133-pon-hw debugfs fallback, IPv4/IPv6 wan_status RPC, offload_status/ACL164/RX-hash, POSIX-ERE check, missing nodes, PID reuse/zombie/stale state, null values, temperature, no credentials")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("ucode", nargs="?", help="path to the build's host ucode executable")
    parser.add_argument("--static-only", action="store_true", help="only run static POSIX-ERE checks without executing ucode")
    args = parser.parse_args()
    if args.static_only:
        check_posix_ere_sources()
        print("PASS: static POSIX-ERE checks on luci.skd840n-pon")
    else:
        if not args.ucode:
            parser.error("ucode path is required unless --static-only is given")
        run_tests(args.ucode)
