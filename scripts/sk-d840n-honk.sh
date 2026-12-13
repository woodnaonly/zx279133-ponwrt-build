#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Sourced from configure-sk-d840n.sh in the OpenWrt build root.
# Never touch the target fragments: a later default build must remain clean.

skd840n_honk_select() {
	if [ "${SK_HONK+x}" != x ]; then
		case "$1:$2" in
			7.3:initramfs) echo 1 ;;
			*) echo 0 ;;
		esac
		return 0
	fi
	case "$SK_HONK" in
		0) echo 0; return 0 ;;
		1) ;;
		*) echo "SK_HONK must be 0 or 1" >&2; return 1 ;;
	esac
	[ "$1:$2" = 7.3:initramfs ] || {
		echo "SK_HONK=1 is for 7.3 initramfs only, not the 8 MiB flash kernel" >&2
		return 1
	}
	echo 1
}

skd840n_honk_seed() {
	if [ "$1" = 1 ] && [ ! -f package/network/services/pon-honk/Makefile ]; then
		echo "Missing pon-honk: copy overlays-73 into the build tree first" >&2
		return 1
	fi
	case "${SK_HONK_TUN-0}:$1" in
		0:0|0:1) ;;
		1:1)
			[ -f package/network/services/pon-honk-tun/Makefile ] || {
				echo "Missing pon-honk-tun: copy overlays-73 first" >&2
				return 1
			} ;;
		1:0) echo "SK_HONK_TUN=1 requires Honk in the 7.3 RAM profile" >&2; return 1 ;;
		*) echo "SK_HONK_TUN must be 0 or 1" >&2; return 1 ;;
	esac
	sed -i -e '/^CONFIG_PACKAGE_pon-honk-tun=/d' -e '/^# CONFIG_PACKAGE_pon-honk-tun is not set$/d' .config
	if [ "${SK_HONK_TUN-0}" = 1 ]; then
		printf 'CONFIG_PACKAGE_pon-honk-tun=y\n' >>.config
	else
		printf '# CONFIG_PACKAGE_pon-honk-tun is not set\n' >>.config
	fi
	# Replace a previous seed value even when disabling the package. Do not
	# disable unrelated kernel options that were enabled for other consumers.
	sed -i -e '/^CONFIG_PACKAGE_pon-honk=/d' -e '/^# CONFIG_PACKAGE_pon-honk is not set$/d' .config
	if [ "$1" = 0 ]; then
		printf '# CONFIG_PACKAGE_pon-honk is not set\n' >>.config
		return 0
	fi
	# KERNEL_DEBUG_INFO_BTF selects the host dwarves/pahole tool in this tree.
	# Do not force it from the kernel fragment behind OpenWrt's back.
	printf 'CONFIG_PACKAGE_pon-honk=y\n' >>.config
	for sym in KERNEL_CGROUPS KERNEL_CGROUP_BPF KERNEL_NAMESPACES \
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
	if [ "${SK_HONK_TUN-0}" = 1 ]; then
		grep -qx 'CONFIG_PACKAGE_pon-honk-tun=y' .config || {
			echo "Missing pon-honk-tun after defconfig" >&2
			return 1
		}
	elif grep -qE '^CONFIG_PACKAGE_pon-honk-tun=[ym]$' .config; then
		echo "Unexpected pon-honk-tun selection after defconfig" >&2
		return 1
	fi
	if [ "$1" = 0 ]; then
		if grep -qE '^CONFIG_PACKAGE_pon-honk=[ym]$' .config; then
			echo "Unexpected pon-honk selection after defconfig" >&2
			return 1
		fi
		return 0
	fi
	for sym in PACKAGE_pon-honk KERNEL_CGROUPS KERNEL_CGROUP_BPF KERNEL_NAMESPACES \
		KERNEL_NET_NS KERNEL_DEBUG_INFO KERNEL_DEBUG_INFO_BTF; do
		grep -qx "CONFIG_$sym=y" .config || {
			echo "Missing CONFIG_$sym=y after defconfig (Honk RAM profile)" >&2
			return 1
		}
	done
}

# Opt-in flash bundle (pon-honk-flash): stock-native-api honk-core + pinned
# doona web UI + LuCI manager + external raw BTF staged out of the 8 MiB kernel.
skd840n_honk_flash_select() {
	case "${SK_HONK_FLASH-0}" in
		0) echo 0; return 0 ;;
		1) ;;
		*) echo "SK_HONK_FLASH must be 0 or 1" >&2; return 1 ;;
	esac
	[ "$1:$2" = 7.3:flash ] || {
		echo "SK_HONK_FLASH=1 is for 7.3 flash only" >&2
		return 1
	}
	echo 1
}

skd840n_honk_flash_seed() {
	if [ "$1" = 1 ] && [ ! -f package/network/services/pon-honk-flash/Makefile ]; then
		echo "Missing pon-honk-flash: copy overlays-73 into the build tree first" >&2
		return 1
	fi
	sed -i -e '/^CONFIG_PACKAGE_pon-honk-flash=/d' -e '/^# CONFIG_PACKAGE_pon-honk-flash is not set$/d' .config
	if [ "$1" = 0 ]; then
		printf '# CONFIG_PACKAGE_pon-honk-flash is not set\n' >>.config
		return 0
	fi
	printf 'CONFIG_PACKAGE_pon-honk-flash=y\n' >>.config
	# Keep built-in BTF off so the 8 MiB flash kernel does not grow, but emit
	# full DWARF in vmlinux so pahole can extract a matching external raw BTF.
	for sym in KERNEL_CGROUPS KERNEL_CGROUP_BPF KERNEL_NAMESPACES \
		KERNEL_NET_NS KERNEL_DEBUG_INFO KERNEL_DEBUG_INFO_REDUCED KERNEL_DEBUG_INFO_BTF; do
		sed -i -e "/^CONFIG_$sym=/d" -e "/^# CONFIG_$sym is not set\$/d" .config
		case "$sym" in
			KERNEL_DEBUG_INFO_REDUCED|KERNEL_DEBUG_INFO_BTF)
				printf '# CONFIG_%s is not set\n' "$sym" >>.config ;;
			*)
				printf 'CONFIG_%s=y\n' "$sym" >>.config ;;
		esac
	done
}

skd840n_honk_flash_resolved() {
	if [ "$1" = 0 ]; then
		if grep -qE '^CONFIG_PACKAGE_pon-honk-flash=[ym]$' .config; then
			echo "Unexpected pon-honk-flash selection after defconfig" >&2
			return 1
		fi
		return 0
	fi
	for sym in PACKAGE_pon-honk-flash KERNEL_CGROUPS KERNEL_CGROUP_BPF KERNEL_NAMESPACES \
		KERNEL_NET_NS KERNEL_DEBUG_INFO; do
		grep -qx "CONFIG_$sym=y" .config || {
			echo "Missing CONFIG_$sym=y after defconfig (Honk flash profile)" >&2
			return 1
		}
	done
	if grep -qx 'CONFIG_KERNEL_DEBUG_INFO_REDUCED=y' .config; then
		echo "CONFIG_KERNEL_DEBUG_INFO_REDUCED=y prevents external BTF encoding" >&2
		return 1
	fi
	if grep -qx 'CONFIG_KERNEL_DEBUG_INFO_BTF=y' .config; then
		echo "CONFIG_KERNEL_DEBUG_INFO_BTF=y must stay off for 8 MiB flash kernel" >&2
		return 1
	fi
}
