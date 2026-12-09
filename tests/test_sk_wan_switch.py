#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""What sk-wan-switch does to the board.

THE CASE

The second WAN is a panel jack that leaves the LAN bridge, and the change
has to be a transaction: it either lands or it does not, and the old
configuration comes back when it does not.

Every test here runs the shipped script in the sandbox board of
tests/sk_wan_switch_fixture.py and reads the committed configuration file
back, because that file is what the board comes back with after a power
cut.  A test that read "uci get" would read the staged delta and would not
see a change that never reached the file.

    python3 tests/test_sk_wan_switch.py
"""

import json
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tests"))
import sk_wan_switch_fixture as fx


class SwitchTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="sk-wan-switch-")
        self.addCleanup(self.tmp.cleanup)
        self.board = fx.make_board(self.tmp.name)
        for jack in fx.JACKS:
            self.board.netdev(jack, lower=fx.CONDUIT)
        self.board.netdev(fx.CONDUIT, dsa=True)
        self.board.netdev("eth0")
        self.board.bridge("br-lan", ("lan1", "lan2", "lan3", "lan4"))

    # ---- the helpers ----

    def apply(self, *args, **kwargs):
        return self.board.run(fx.SWITCH, ["apply-wan2"] + list(args), **kwargs)

    def status(self, *args):
        proc = self.board.run(fx.SWITCH, ["status"] + list(args))
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return json.loads(proc.stdout)

    def token(self):
        path = self.board.root / "run" / "sk-wan-switch.token"
        self.assertTrue(path.is_file(), "the change left no token behind")
        return path.read_text(encoding="utf-8").strip()

    # ---- the change ----

    def test_the_jack_leaves_the_bridge_and_becomes_the_second_wan(self):
        proc = self.apply("--device", "lan2", "--proto", "dhcp")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        net = self.board.config_text("network")
        self.assertIn("list ports 'lan1'", net)
        self.assertIn("list ports 'lan3'", net)
        self.assertIn("list ports 'lan4'", net)
        self.assertNotIn("list ports 'lan2'", net)
        self.assertIn("option device 'lan2'", net)
        self.assertIn("option proto 'dhcp'", net)

    def test_the_firewall_gets_a_zone_for_the_second_wan(self):
        self.apply("--device", "lan2", "--proto", "dhcp")
        fw = self.board.config_text("firewall")
        self.assertIn("config zone 'wan2'", fw)
        self.assertIn("option network 'wan2'", fw)
        self.assertIn("option masq '1'", fw)
        self.assertIn("config forwarding 'lan_wan2'", fw)
        self.assertIn("option dest 'wan2'", fw)

    def test_the_bridge_is_a_list_and_not_one_string(self):
        """A bridge written as one string holds a port called "lan1 lan3"."""
        self.apply("--device", "lan2", "--proto", "dhcp")
        net = self.board.config_text("network")
        self.assertNotIn("option ports", net)
        for port in ("lan1", "lan3", "lan4"):
            self.assertIn("\n\tlist ports '%s'" % port, net)

    def test_the_status_says_what_the_board_is(self):
        self.apply("--device", "lan2", "--proto", "dhcp")
        state = self.status()
        # The page reads the ok field and treats a reply without it as a
        # failed reply, so the status carries it like every other reply.
        self.assertIs(state["ok"], True,
                      "the status does not carry ok, and the page reads that field")
        self.assertEqual(state["wan1"]["device"], "eth0")
        self.assertEqual(state["wan2"]["device"], "lan2")
        self.assertEqual(state["wan2"]["proto"], "dhcp")
        self.assertEqual(sorted(state["bridge"]), ["lan1", "lan3", "lan4"])
        self.assertEqual(state["primary"], "wan")

    def test_asking_for_what_is_already_there_changes_nothing(self):
        """A page that applies twice must not cut the link twice."""
        self.apply("--device", "lan2", "--proto", "dhcp")
        proc = self.apply("--device", "lan2", "--proto", "dhcp")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertFalse(json.loads(proc.stdout)["changed"])

    def test_the_old_jack_goes_back_into_the_bridge(self):
        self.apply("--device", "lan2", "--proto", "dhcp")
        self.apply("--device", "lan3", "--proto", "dhcp")
        net = self.board.config_text("network")
        self.assertIn("list ports 'lan2'", net)
        self.assertNotIn("list ports 'lan3'", net)

    def test_the_metric_follows_the_primary(self):
        self.apply("--device", "lan2", "--proto", "dhcp", "--primary", "wan2")
        self.assertEqual(self.board.uci_get("network.wan.metric"), "20")
        self.assertEqual(self.board.uci_get("network.wan2.metric"), "10")
        self.assertEqual(self.board.uci_get("sk_wan.wan.primary"), "wan2")

    def test_a_port_that_is_not_a_jack_is_refused(self):
        proc = self.apply("--device", "lan-cpu0", "--proto", "dhcp")
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("must be one of", proc.stdout)
        # A refusal is a reply too, and it says that it failed.
        self.assertIs(json.loads(proc.stdout)["ok"], False)
        net = self.board.config_text("network")
        self.assertIn("list ports 'lan1'", net)
        self.assertNotIn("option device 'lan-cpu0'", net)

    # ---- the transaction ----

    def test_the_change_is_taken_back_when_nobody_confirms(self):
        self.apply("--device", "lan2", "--proto", "dhcp")
        token = self.token()
        proc = self.board.run(fx.SWITCH, ["watchdog", "1", token])
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        net = self.board.config_text("network")
        self.assertIn("list ports 'lan2'", net)
        self.assertNotIn("option device 'lan2'", net)

    def test_the_confirmation_keeps_the_change(self):
        self.apply("--device", "lan2", "--proto", "dhcp")
        token = self.token()
        proc = self.board.run(fx.SWITCH, ["confirm"])
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.board.run(fx.SWITCH, ["watchdog", "1", token])
        net = self.board.config_text("network")
        self.assertNotIn("list ports 'lan2'", net)
        self.assertIn("option device 'lan2'", net)

    def test_the_rollback_takes_the_change_back_at_once(self):
        self.apply("--device", "lan2", "--proto", "dhcp")
        proc = self.board.run(fx.SWITCH, ["rollback"])
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        net = self.board.config_text("network")
        self.assertIn("list ports 'lan2'", net)
        self.assertNotIn("option device 'lan2'", net)

    def test_a_change_that_does_not_reach_the_file_is_taken_back(self):
        """The check that reads the committed file back has to have teeth."""
        proc = self.apply("--device", "lan2", "--proto", "dhcp",
                          extra_env={"UCI_DROP": "network.wan2.device"})
        self.assertNotEqual(proc.returncode, 0, proc.stdout)
        self.assertIn("did not land", proc.stdout)

    def test_the_reset_gives_the_jack_back(self):
        self.apply("--device", "lan2", "--proto", "dhcp")
        proc = self.board.run(fx.SWITCH, ["reset"])
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        net = self.board.config_text("network")
        self.assertIn("list ports 'lan2'", net)
        self.assertIn("option device 'eth0'", net)
        self.assertIn("option disabled '1'", net)

    def test_apply_device_none_disables_wan2_and_passes_verify(self):
        """Applying --device none must verify wan2 is disabled instead of expecting device 'none'."""
        proc = self.apply("--device", "none", "--primary", "wan")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        net = self.board.config_text("network")
        self.assertIn("option disabled '1'", net)
        self.assertNotIn("option device 'none'", net)

    def test_changing_proto_on_same_wan2_does_not_readd_port_to_bridge(self):
        """P1-16: compute_ports must not put old_wan2 back into br-lan when old_wan2 == new_wan2."""
        self.apply("--device", "lan2", "--proto", "dhcp")
        proc = self.apply("--device", "lan2", "--proto", "pppoe", "--username", "user1", "--password", "pass1")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        reply = json.loads(proc.stdout)
        self.assertTrue(reply["ok"])
        self.assertTrue(reply["changed"])
        self.assertNotIn("lan2", reply["bridge"])
        net = self.board.config_text("network")
        self.assertNotIn("list ports 'lan2'", net)
        self.assertIn("option device 'lan2'", net)
        self.assertIn("option proto 'pppoe'", net)

    def test_changing_primary_or_credentials_or_policy_on_same_port_is_not_dropped(self):
        """P1-17: idempotence must check primary, credentials, static fields, and adaptive policy."""
        self.apply("--device", "lan2", "--proto", "pppoe", "--username", "u1", "--password", "p1", "--primary", "wan")
        proc = self.apply("--device", "lan2", "--proto", "pppoe", "--primary", "wan2")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertTrue(json.loads(proc.stdout)["changed"])
        self.assertEqual(self.board.uci_get("sk_wan.wan.primary"), "wan2")
        self.assertEqual(self.board.uci_get("network.wan.metric"), "20")
        self.assertEqual(self.board.uci_get("network.wan2.metric"), "10")

        proc2 = self.apply("--device", "lan2", "--proto", "pppoe", "--username", "u2", "--password", "p1", "--primary", "wan2")
        self.assertEqual(proc2.returncode, 0, proc2.stdout + proc2.stderr)
        self.assertTrue(json.loads(proc2.stdout)["changed"])
        self.assertEqual(self.board.uci_get("network.wan2.username"), "u2")

        proc3 = self.apply("--device", "lan2", "--proto", "pppoe", "--username", "u2", "--password", "p1", "--primary", "wan2")
        self.assertEqual(proc3.returncode, 0, proc3.stdout + proc3.stderr)
        self.assertFalse(json.loads(proc3.stdout)["changed"])

    def test_confirm_clears_pending_in_status(self):
        """P2-32: status must report pending=false, confirmed=true after confirm."""
        self.apply("--device", "lan2", "--proto", "dhcp")
        st_before = self.status()
        self.assertTrue(st_before["pending"])
        self.assertFalse(st_before["confirmed"])
        proc = self.board.run(fx.SWITCH, ["confirm"])
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        st_after = self.status()
        self.assertFalse(st_after["pending"])
        self.assertTrue(st_after["confirmed"])

    def test_policy_auto_and_exclude_are_atomic_and_rolled_back(self):
        """P2-34: --auto and --exclude are persisted atomically and restored on rollback."""
        self.apply("--device", "lan2", "--proto", "dhcp", "--auto", "1", "--exclude", "lan1")
        self.board.run(fx.SWITCH, ["confirm"])
        self.assertEqual(self.board.uci_get("sk_wan.wan.auto"), "1")
        self.assertEqual(self.board.uci_get("sk_wan.wan.exclude"), "lan1")

        proc = self.apply("--device", "lan3", "--proto", "dhcp", "--auto", "0", "--exclude", "lan1 lan4")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual(self.board.uci_get("sk_wan.wan.auto"), "0")
        self.assertEqual(self.board.uci_get("sk_wan.wan.exclude"), "lan1 lan4")

        rb = self.board.run(fx.SWITCH, ["rollback"])
        self.assertEqual(rb.returncode, 0, rb.stdout + rb.stderr)
        self.assertEqual(self.board.uci_get("sk_wan.wan.auto"), "1")
        self.assertEqual(self.board.uci_get("sk_wan.wan.exclude"), "lan1")

    def test_missing_option_value_and_die_json_escape(self):
        """P2-34: missing flag value must exit cleanly with valid escaped JSON."""
        proc = self.apply("--device")
        self.assertNotEqual(proc.returncode, 0)
        parsed = json.loads(proc.stdout)
        self.assertIs(parsed["ok"], False)
        self.assertIn("missing value", parsed["error"])

        proc2 = self.apply("--device", 'bad "port"\\x')
        self.assertNotEqual(proc2.returncode, 0)
        parsed2 = json.loads(proc2.stdout)
        self.assertIs(parsed2["ok"], False)
        self.assertIn('bad "port"\\x', parsed2["error"])

    # ---- the management port ----

    def test_the_management_port_is_found(self):
        """The jack the client is in is the one that must not be taken."""
        self.board.neighbour("192.168.9.25", "84:47:09:5b:bd:2c")
        self.board.showmacs("1 84:47:09:5b:bd:2c\n")
        state = self.status("192.168.9.25")
        self.assertEqual(state["mgmt_port"], "lan1")

    def test_an_unknown_client_takes_no_port(self):
        state = self.status("192.168.9.99")
        self.assertEqual(state["mgmt_port"], "")

    def test_board_root_paths_and_shell_syntax(self):
        """sk-wan-switch reads sysfs/module params under board root and passes sh -n."""
        import subprocess
        for script in (fx.SWITCH, fx.ADAPT, fx.PORTS):
            res = subprocess.run([self.board.sh, "-n", fx.posix(script)],
                                 capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, f"{script.name}: {res.stderr}")
        self.board.wan_ports_attr("lan2\n")
        self.board.module_param("wan_type", "N")
        state = self.status()
        self.assertEqual(state["npu"]["wan_ports"].strip(), "lan2")
        self.assertEqual(state["npu"]["wan_type"], "N")
        # Direct mgmt-port subcommand honors the sandbox board root.
        self.board.neighbour("192.168.9.30", "84:47:09:5b:bd:2c")
        self.board.showmacs("2 84:47:09:5b:bd:2c\n")
        mp = self.board.run(fx.SWITCH, ["mgmt-port", "192.168.9.30"])
        self.assertEqual(mp.returncode, 0, mp.stderr)
        self.assertEqual(mp.stdout.strip(), "lan2")

    def test_status_and_mgmt_port_are_quiet_on_stderr_and_kmsg(self):
        """Read-only status and mgmt-port queries must not pollute stderr or /dev/kmsg."""
        self.board.neighbour("192.168.9.25", "84:47:09:5b:bd:2c")
        self.board.showmacs("1 84:47:09:5b:bd:2c\n")
        kmsg = self.board.root / "tmp" / "kmsg"
        env = {"SKW_KMSG": fx.posix(kmsg)}

        for args in (["status", "192.168.9.25"], ["status"],
                     ["mgmt-port", "192.168.9.25"], ["mgmt-port"]):
            proc = self.board.run(fx.SWITCH, args, extra_env=env)
            self.assertEqual(proc.returncode, 0, f"{args}: {proc.stdout}{proc.stderr}")
            self.assertEqual(proc.stderr, "", f"{args} polluted stderr: {proc.stderr!r}")
            kmsg_text = kmsg.read_text(encoding="utf-8") if kmsg.exists() else ""
            self.assertEqual(kmsg_text, "", f"{args} polluted kmsg: {kmsg_text!r}")
            if args[0] == "status":
                parsed = json.loads(proc.stdout)
                self.assertIs(parsed["ok"], True)
                self.assertEqual(parsed["mgmt_port"], "lan1")
            else:
                self.assertEqual(proc.stdout.strip(), "lan1")

        # Negative control: real error paths still log to stderr and kmsg.
        err_proc = self.apply("--device", "lan-cpu0", "--proto", "dhcp", extra_env=env)
        self.assertNotEqual(err_proc.returncode, 0)
        self.assertIn("must be one of", err_proc.stderr)
        self.assertTrue(kmsg.is_file())
        self.assertIn("must be one of", kmsg.read_text(encoding="utf-8"))


if __name__ == "__main__":
    sys.exit(0 if fx.run_tests(sys.modules[__name__]) else 1)
