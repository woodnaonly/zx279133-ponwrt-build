#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# SK-D840N diagnostic ABI v0. No sysfs writes, route changes or implicit TUN.
set -eu
export LC_ALL=C PATH=/usr/sbin:/usr/bin:/sbin:/bin
sys=/sys
attr=$sys/bus/platform/devices/19000000.ethernet/npu_tun

refuse() {
	printf '%s\n' "$2" >&2
	exit "$1"
}

usage() {
	refuse 2 "usage: sk-npu-tun.sh status|disable|{check|enable} DEV 198.{18,19}.N.0/24"
}

# Deliberately only one canonical /24 within the lab range. No auto/FIB mode.
validate() {
	case "$1" in
		''|auto|none|dae0|[!A-Za-z]*|*[!A-Za-z0-9_.-]*) usage ;;
	esac
	[ "${#1}" -lt 16 ] || usage
	case "$2" in
		198.1[89].*.0/24) octet=${2#198.1?.}; octet=${octet%.0/24} ;;
		*) usage ;;
	esac
	case "$octet" in
		[0-9]|[1-9][0-9]|1[0-9][0-9]|2[0-4][0-9]|25[0-5]) ;;
		*) usage ;;
	esac
}

case "${1-}" in
	status|disable) [ "$#" = 1 ] || usage ;;
	check|enable) [ "$#" = 3 ] || usage; validate "$2" "$3" ;;
	*) usage ;;
esac

[ "$(id -u)" = 0 ] || refuse 3 "root required"
[ -f "$attr" ] || refuse 4 "SK-D840N npu_tun endpoint absent"
state=$(cat "$attr") || refuse 4 "npu_tun unavailable on this board"
case "$state" in
	'abi=sk-tun-v0 backend=none enabled=0 active=0 ppu_armed=0 tun_xdp='[01]) ;;
	*) refuse 4 "unrecognised ABI or state; refusing to control this endpoint" ;;
esac
case "$1" in
	status) printf '%s\n' "$state" ;;
	disable)
		# A v0 endpoint can only be off. Never touch another controller's state.
		printf '%s\n' "already disabled"
		;;
	check|enable)
		net=$sys/class/net/$2
		[ "$(cat "$net/type" 2>/dev/null)" = 65534 ] &&
		[ "$(cat "$net/tun_flags" 2>/dev/null)" = 0x1001 ] &&
		[ "$(cat "$net/carrier" 2>/dev/null)" = 1 ] ||
			refuse 5 "need a live, single-queue IFF_TUN | IFF_NO_PI device"
		printf 'candidate dev=%s prefix=%s (input valid only)\n' "$2" "$3"
		refuse 6 "unsupported: RX binding and verified PPU gate absent; not enabled"
		;;
esac
