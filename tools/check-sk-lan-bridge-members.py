#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check that the 7.3 line's sk-bridge puts the DSA user ports into the LAN bridge.

THE DEFECT THIS CHECKS FOR

/etc/config/network is not in the image: it is generated on the first boot, in
the preinit stage, right after the kernel pivots into the new rootfs.  On this
board the 9132's DSA ports are registered about a second LATER than that, so
the generation sees none of the panel jacks, takes its fallback branch and
publishes the LAN as the conduit alone:

	config device
		option name 'br-lan'
		list ports 'lan-cpu0'

A DSA bridge may hold either the conduit or the DSA user ports, never both.
The kernel says so, and says it with EINVAL.  Measured on the running 7.3.4
board on 2026-11-24, 17:45:

	ip link add br-t type bridge
	ip link set dev lan0 master br-t        -> RC=0
	ip link set dev lan-cpu0 master br-t    -> RTNETLINK answers: Invalid argument
	ip link set dev lan0 master br-lan      -> RTNETLINK answers: Invalid argument

The second refusal is on a bridge that already holds the conduit, which is
what the generation leaves behind.  So the list the generation produces is
the one list the kernel will not accept the jacks into, and a repair that
only ADDS to it cannot work: the bridge ends up holding the conduit and
none of the user ports, which is the dead LAN.

The bridge has to hold the five DSA user ports (lan0..lan4) and must not
hold the conduit.  That is what this check asks for.

WHAT THIS CHECK DOES

It runs the shipped script, unmodified apart from the two absolute paths it
is given, in a sandbox with a fake uci and a fake /sys/class/net, and reads
back the port list the script committed.  It is a behavioural check and not a
text match: a script that has the words "lan-cpu0" in it and does not repair
anything fails this check.

The sandbox is a board, and it is handed to the script as one: the
environment markers that say "this is a package build" are taken out first
(BUILD_MARKERS below).  Without that, the gate measured the runner's
environment instead of the script.

Usage:
  python3 tools/check-sk-lan-bridge-members.py [--script PATH] [--ports LIST]
"""

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_SCRIPT = (ROOT / "overlays-73" / "target" / "linux" / "zte" / "zx279133" /
                  "base-files" / "etc" / "init.d" / "sk-bridge")

# The DSA user ports of the 9132: the four panel jacks (lan1..lan4) and the
# jackless one (lan0).  These are what the LAN bridge has to hold.
WANTED = ("lan0", "lan1", "lan2", "lan3", "lan4")
# The conduit is the CPU-facing netdev.  A DSA bridge may hold it OR the user
# ports, never both, so it must not be in the list.
FORBIDDEN = ("lan-cpu0",)

# The markers the shipped script reads as "this is a package build, there is
# no network config to edit here".  The sandbox is a board, not a build
# machine, so they must not reach the script.
#
# This is not a detail.  GitHub Actions sets CI=true in every step, and the
# shipped script skips the whole repair when it sees CI: the gate ran the
# script in that environment, the script did nothing, and the gate read the
# degenerate bridge and went red - on the runner, and only there, because a
# developer's machine has no CI in its environment.  The controls say so out
# loud now: the gate has to pass with CI=true around it.
BUILD_MARKERS = ("CI", "IPKG_INSTROOT", "PKG_ROOT")

# The uci the script runs against.  It is a shell function rather than a
# program on PATH, so the sandbox needs no PATH and the check works the same
# on a Linux runner and on a Windows box with Git's sh.
#
# The state lives in two files:
#   $UCI_STATE.ports       one port entry per line (or one scalar line for option)
#   $UCI_STATE.ports_type  "list", "option", or "unset"
#
# Real OpenWrt uci distinguishes `list ports` (`uci add_list`) from scalar
# `option ports` (`uci set`): rewriting `network.@device[0].ports` with
# `uci set ...="lan0 lan1 ..."` turns the UCI list into a single whitespace-
# joined scalar option that netifd cannot attach as individual bridge ports
# (the C-08 defect).  This shim implements `delete`, `add_list` and `set`
# faithfully so any regression back to `uci set` is caught immediately.
FAKE_UCI = r"""
uci() {
	if [ "$1" = "-q" ]; then
		shift
	fi
	case "$1" in
	get)
		case "$2" in
		"network.@device[0]") echo device ;;
		"network.@device[0].type") echo bridge ;;
		"network.@device[0].ports")
			_t=$(cat "$UCI_STATE.ports_type" 2>/dev/null || echo unset)
			if [ "$_t" = "unset" ] || [ ! -s "$UCI_STATE.ports" ]; then
				return 1
			fi
			_out=""
			while IFS= read -r _line || [ -n "$_line" ]; do
				if [ -z "$_out" ]; then
					_out="$_line"
				else
					_out="$_out $_line"
				fi
			done <"$UCI_STATE.ports"
			printf '%s\n' "$_out"
			;;
		network.wan) [ -f "$UCI_STATE.wan" ] || return 1; echo interface ;;
		*) return 1 ;;
		esac ;;
	delete)
		case "$2" in
		"network.@device[0].ports")
			: >"$UCI_STATE.ports"
			printf 'unset' >"$UCI_STATE.ports_type"
			;;
		network.wan)
			rm -f "$UCI_STATE.wan"
			;;
		*) return 1 ;;
		esac ;;
	add_list)
		case "$2" in
		"network.@device[0].ports="*)
			_p=${2#*=}
			printf '%s\n' "$_p" >>"$UCI_STATE.ports"
			printf 'list' >"$UCI_STATE.ports_type"
			printf '%s\n' "$_p" >>"$UCI_STATE.added"
			;;
		*) return 1 ;;
		esac ;;
	set)
		case "$2" in
		network.wan=*) : >"$UCI_STATE.wan" ;;
		network.wan.*) : ;;
		network.wan) : >"$UCI_STATE.wan" ;;
		"network.@device[0].ports="*)
			_p=${2#*=}
			printf '%s\n' "$_p" >"$UCI_STATE.ports"
			printf 'option' >"$UCI_STATE.ports_type"
			;;
		*) return 1 ;;
		esac ;;
	commit) : ;;
	*) return 1 ;;
	esac
	return 0
}
"""


def find_sh():
    """The shell to run the script with."""
    found = shutil.which("sh")
    if found:
        return found
    for cand in (r"C:\Program Files\Git\usr\bin\sh.exe",
                 r"C:\Program Files\Git\bin\sh.exe",
                 r"C:\Program Files (x86)\Git\usr\bin\sh.exe",
                 r"C:\Program Files (x86)\Git\bin\sh.exe"):
        if os.path.exists(cand):
            return cand
    print("FAIL  no sh on PATH (and no Git for Windows sh.exe found); "
          "the check runs the shipped script and needs one")
    return None


def prepare(script, tmp, ports, netdevs):
    """Write the sandbox: the script, the fake uci and the netdevs.

    The two absolute paths in the script are rewritten to relative ones and
    the script is run with the sandbox as its working directory, so the same
    sandbox works on a Linux runner and on a Windows box.
    """
    (tmp / "sys" / "class" / "net").mkdir(parents=True, exist_ok=True)
    (tmp / "etc" / "config").mkdir(parents=True, exist_ok=True)
    for name in netdevs:
        (tmp / "sys" / "class" / "net" / name).mkdir(parents=True, exist_ok=True)

    port_lines = "".join("\tlist ports '%s'\n" % p for p in ports.split())
    (tmp / "etc" / "config" / "network").write_text(
        "config device\n\toption name 'br-lan'\n\toption type 'bridge'\n"
        "%s" % port_lines, encoding="utf-8", newline="\n")

    body = script.read_text(encoding="utf-8", errors="replace")
    body = body.replace("/etc/config/network", "etc/config/network")
    body = body.replace("/sys/class/net/", "sys/class/net/")
    # The script is an rc.common init script: on the board it is started
    # through /etc/rc.common, which is what calls its start().  Run with a
    # plain sh, nothing would happen at all - so the sandbox calls it.
    runnable = tmp / "sk-bridge"
    runnable.write_text(FAKE_UCI + body + "\nstart\n", encoding="utf-8",
                        newline="\n")
    return runnable


def run(script, tmp, ports, netdevs, sh):
    """Run the script and return (port_entries, uci_type, proc)."""
    runnable = prepare(script, tmp, ports, netdevs)

    initial = ports.split()
    state = tmp / "uci"
    (state.with_suffix(".ports")).write_text(
        "".join("%s\n" % p for p in initial), encoding="utf-8", newline="\n")
    (state.with_suffix(".ports_type")).write_text(
        "list" if initial else "unset", encoding="utf-8", newline="")
    (state.with_suffix(".added")).write_text("", encoding="utf-8", newline="")

    env = dict(os.environ)
    for name in BUILD_MARKERS:
        env.pop(name, None)
    sh_dir = os.path.dirname(sh)
    if sh_dir:
        env["PATH"] = sh_dir + os.pathsep + env.get("PATH", "")
    env["UCI_STATE"] = str(state)

    proc = subprocess.run([sh, str(runnable)], cwd=str(tmp), env=env,
                          capture_output=True, text=True,
                          encoding="utf-8", errors="replace", timeout=120)
    raw = (state.with_suffix(".ports")).read_text(encoding="utf-8")
    ports_type = (state.with_suffix(".ports_type")).read_text(encoding="utf-8").strip()
    entries = [line for line in raw.splitlines() if line != ""]
    return entries, ports_type, proc


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--script", type=Path, default=DEFAULT_SCRIPT,
                    help="the sk-bridge to check (default: the 7.3 line's)")
    ap.add_argument("--ports", default="lan-cpu0",
                    help="the port list the LAN bridge starts with")
    args = ap.parse_args(argv)

    script = args.script
    if not script.is_file():
        print("FAIL  no sk-bridge at %s" % script)
        return 1

    sh = find_sh()
    if sh is None:
        return 1

    tmp = Path(tempfile.mkdtemp(prefix="sk-lan-bridge-"))
    try:
        # The case that matters: the config the preinit-stage generation
        # leaves behind - the conduit alone - and the DSA ports registered
        # by the time the script runs.
        ports, ports_type, proc = run(
            script, tmp, args.ports,
            ("lan0", "lan1", "lan2", "lan3", "lan4", "lan-cpu0"), sh)
        not_list = ports_type != "list"
        bad_items = [p for p in ports if any(ch.isspace() for ch in p)]
        missing = [p for p in WANTED if p not in ports]
        kept = [p for p in FORBIDDEN if p in ports]
        if not_list or bad_items or missing or kept:
            if not_list:
                print("FAIL  network.@device[0].ports is %s, not a UCI list "
                      "after the script ran (uci set overwrote list ports "
                      "with a scalar option)" % (ports_type or "unset"))
            if bad_items:
                print("FAIL  network.@device[0].ports contains whitespace-"
                      "joined scalar entries after the script ran: %s"
                      % ", ".join(repr(p) for p in bad_items))
            if missing:
                print("FAIL  the LAN bridge is missing %s after the script ran"
                      % ", ".join(missing))
            if kept:
                print("FAIL  the LAN bridge still holds %s after the script ran"
                      % ", ".join(kept))
            print("      the bridge holds (%s): %s"
                  % (ports_type or "unset",
                     ", ".join(repr(p) for p in ports) if ports else "(nothing)"))
            if proc.stdout.strip():
                print("      the script said:\n%s" % proc.stdout.strip())
            if proc.stderr.strip():
                print("      the script complained:\n%s" % proc.stderr.strip())
            return 1
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    print("PASS  %s puts every DSA user port into the LAN bridge as a UCI "
          "list and leaves the conduit out of it" % script)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
