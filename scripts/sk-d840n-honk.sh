#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Sourced from configure-sk-d840n.sh in the OpenWrt build root.
# Never touch the target fragments: a later default build must remain clean.

skd840n_honk_seed() {
	case "${SK_HONK:-0}" in
		0) return 0 ;;
		1) ;;
		*) echo "SK_HONK must be 0 or 1" >&2; return 1 ;;
	esac
	[ "$1:$2" = 7.3:initramfs ] || {
		echo "SK_HONK=1 is for 7.3 initramfs only, not the 8 MiB flash kernel" >&2
		return 1
	}
	[ -f package/network/services/pon-honk/Makefile ] || {
		echo "Missing pon-honk: copy overlays-73 into the build tree first" >&2
		return 1
	}
	# KERNEL_DEBUG_INFO_BTF selects the host dwarves/pahole tool in this tree.
	# Do not force it from the kernel fragment behind OpenWrt's back.
	for sym in PACKAGE_pon-honk KERNEL_CGROUPS KERNEL_CGROUP_BPF KERNEL_NAMESPACES \
		KERNEL_NET_NS KERNEL_DEBUG_INFO KERNEL_DEBUG_INFO_BTF KERNEL_DEBUG_INFO_REDUCED; do
		sed -i -e "/^CONFIG_$sym=/d" -e "/^# CONFIG_$sym is not set\$/d" .config
		if [ "$sym" = KERNEL_DEBUG_INFO_REDUCED ]; then
			printf '# CONFIG_%s is not set\n' "$sym" >>.config
		else
			printf 'CONFIG_%s=y\n' "$sym" >>.config
		fi
	done
}

skd840n_honk_resolved() {
	[ "${SK_HONK:-0}" = 1 ] || return 0
	for sym in PACKAGE_pon-honk KERNEL_CGROUPS KERNEL_CGROUP_BPF KERNEL_NAMESPACES \
		KERNEL_NET_NS KERNEL_DEBUG_INFO KERNEL_DEBUG_INFO_BTF; do
		grep -qx "CONFIG_$sym=y" .config || {
			echo "Missing CONFIG_$sym=y after defconfig (Honk RAM profile)" >&2
			return 1
		}
	done
}
