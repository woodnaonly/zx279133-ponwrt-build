#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Copy the SK-D840N board layer into a prepared Linux 7.3 tree.
#
# The board layer is this repository's own copy of the files the 7.3 tree is
# built on top of: the device tree and its Makefile, the Unim SPI-NAND
# driver, the DSA transport-VID header, the Uni SerDes PHY, the 9132 switch
# driver and the PON / OMCI stack.  It lives in kernel-overlays-73/ and it
# is copied into the tree as it is - there is no second generation of it to
# choose between.
#
# What the tree brings is its own driver.  Linux 7.3 ships a rewritten
# ZX279133 driver with a different module layout - one composite npu.o made
# of main/tm/np/idm/mac/netdev/offload-api/ptp/host/native/meter/qos - so
# nothing of the 6.18 generation may be copied over it: those files do not
# build against the new driver.  That generation is not in this repository
# any more, and the checks below say so - the 6.18 driver's files must not
# reach the tree, and the 7.3 driver's files must still be the tree's own.
#
# One file of the 6.18 generation is not in that category, and this script
# used to get it wrong.  The Uni SerDes PHY: the tree's own 7.3 PHY comes
# from the vendor's patch series, but this repository's copy carries the
# fixes that came out of the board - the cold LAN1 SerDes reset, the 2.5G
# rate change - and the 7.3 line is built and run with it.  So it belongs
# to the board layer, and the checks below treat it as one: it has to be in
# the tree, and it has to be byte for byte the one this repository carries.
#
# What went wrong before: the exclusion named drivers/net/phy/zte, while
# the file has always been at drivers/phy/zte - so the exclusion never
# excluded it, and the check that was supposed to prove the 6.18 PHY stayed
# out of the 7.3 tree looked at a path nothing ever writes.  The file was
# in the tree all along, and the build was using it.  That was luck, not
# design: the same mistake would have taken it out of the tree the moment
# the exclusion was made to work.
#
# usage: sh tools/apply-sk-overlay-73.sh <kernel-tree>

set -eu

tree=${1:?kernel tree}
script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo=$(CDPATH= cd -- "$script_dir/.." && pwd)

[ -f "$tree/Makefile" ] || { echo "not a kernel tree: $tree" >&2; exit 1; }

# The board layer, as it is.  The 9132 LAN switch driver is written against
# the 7.3 driver set's DSA API and its LAN service, and the PON / OMCI stack
# is written against the 7.3 tree's eth structure; the device tree, the
# Unim NAND driver and the DSA transport-VID header are the board's own and
# are the same on both kernel lines.
( cd "$repo/kernel-overlays-73" && tar cf - . ) | ( cd "$tree" && tar xf - )

# The NPU microcode.  config-7.3 sets CONFIG_EXTRA_FIRMWARE="zte/zx279133/
# mcode_intel.bin" with CONFIG_EXTRA_FIRMWARE_DIR="firmware", which the
# kernel resolves against its own source tree, so the file has to sit in the
# tree we hand to OpenWrt - not in the OpenWrt checkout.
#
# Instead of shipping a statically committed compiled blob, npu-mcode/build_mcode.py
# dynamically assembles the SK-D840N custom PPU microcode from the immutable
# stock baseline (npu-mcode/baseline/mcode_133.bin) + modular pass pipeline,
# verifies 0 new RAW hazards and jump-table/trailer integrity, and emits both:
#   * $tree/firmware/zte/zx279133/mcode_intel.bin
#   * $tree/drivers/net/ethernet/zte/zx279133-mcode-gen.h (CRC32 + feature macros)
# Optional SK_MCODE_BUILD_ARGS (e.g. "--without rx_hash_onu_baseline") allows
# live-board A/B bisection without editing kernel sources.
mkdir -p "$tree/firmware/zte/zx279133" "$tree/drivers/net/ethernet/zte"
# shellcheck disable=SC2086
python3 "$repo/npu-mcode/build_mcode.py" ${SK_MCODE_BUILD_ARGS:-} \
	--out-bin "$tree/firmware/zte/zx279133/mcode_intel.bin" \
	--out-header "$tree/drivers/net/ethernet/zte/zx279133-mcode-gen.h" || {
	echo "failed to dynamically assemble the SK-D840N PPU microcode" >&2
	exit 1; }
python3 "$repo/tools/check-sk-mcode.py" --tree "$tree" || {
	echo "the NPU microcode in the tree is not the one this driver takes" >&2
	exit 1; }

# What the copy has to have produced.
[ -f "$tree/arch/arm64/boot/dts/zte/zx279133-sk-d840n.dts" ] || {
	echo "the board device tree did not reach the tree" >&2; exit 1; }
grep -q 'zx279133-sk-d840n.dtb' "$tree/arch/arm64/boot/dts/zte/Makefile" || {
	echo "the board dtb is not in the dts Makefile" >&2; exit 1; }
[ -f "$tree/drivers/mtd/nand/spi/unim.c" ] || {
	echo "the Unim NAND driver did not reach the tree" >&2; exit 1; }
grep -q 'ZX279133_RTL8372N_USER_PORT_MAX[[:space:]]*8' \
	"$tree/include/net/dsa_zx279133_rtl8372n.h" || {
	echo "the DSA transport-VID range was not widened to port 8" >&2; exit 1; }
[ -f "$tree/firmware/zte/zx279133/mcode_intel.bin" ] || {
	echo "the NPU microcode did not reach the tree" >&2; exit 1; }
[ -f "$tree/drivers/net/ethernet/zte/zx279133-mcode-gen.h" ] || {
	echo "the generated NPU microcode header did not reach the tree" >&2; exit 1; }

# What the copy must NOT have produced: the 6.18 driver files and retired
# cold-load ONU microcode stubs are still absent, and the 7.3 driver is still
# the one that is there.
#
# The Uni SerDes PHY is not in this list: it is part of the board layer
# now, and the check for it is the one below that says it is in the tree.
for leftover in \
	drivers/net/ethernet/zte/zx279133-rgmii.c \
	drivers/net/ethernet/zte/zx279133-pon.c \
	drivers/net/ethernet/zte/zx279133-omci.c \
	drivers/net/ethernet/zte/zx279133-rx-hash-onu.h \
	drivers/net/ethernet/zte/zxpon.c \
	drivers/net/ethernet/zte/zxpon.h ; do
	[ ! -e "$tree/$leftover" ] || {
		echo "the 6.18/legacy driver file $leftover reached the 7.3 tree" >&2; exit 1; }
done
for kept in \
	drivers/net/ethernet/zte/zx279133.h \
	drivers/net/ethernet/zte/zx279133-host.c \
	drivers/net/ethernet/zte/zx279133-native.c \
	drivers/net/ethernet/zte/zx279133-offload.c \
	drivers/net/ethernet/zte/zx279133-idm.c \
	drivers/net/ethernet/zte/zx279133-offload-api.c \
	drivers/net/ethernet/zte/zx279133-switch.c \
	drivers/net/ethernet/zte/zx279133-lan1-led.h \
	drivers/net/ethernet/zte/zx279133-9132.h \
	drivers/net/ethernet/zte/zx279133-pon-hw.c \
	include/linux/zx279133-pon-hw.h \
	include/uapi/linux/zte_pon.h \
	drivers/phy/zte/phy-zx279133-uni-serdes.c ; do
	[ -f "$tree/$kept" ] || {
		echo "the 7.3 driver file $kept is missing from the tree" >&2; exit 1; }
done

# Every file the board layer carries has to be the one the tree got, byte
# for byte.  The list is not written down here - it is read out of the board
# layer directory - so a file that is added to the board layer cannot be
# left out of this comparison by accident, and a file that is moved cannot
# escape it either.
#
# The earlier version of this check named eight files and compared nothing
# else, so the board's own files - the device tree, the Unim driver, the
# DSA header - were not compared at all, and a tree built from a different
# copy of them would have passed.
board_list=$(mktemp)
trap 'rm -f "$board_list"' EXIT
( cd "$repo/kernel-overlays-73" && find . -type f | sed 's|^\./||' | sort ) \
	> "$board_list"
[ -s "$board_list" ] || {
	echo "the board layer carries no files at all" >&2; exit 1; }
while IFS= read -r brought; do
	cmp -s "$tree/$brought" "$repo/kernel-overlays-73/$brought" || {
		echo "the tree's $brought is not the one the repository carries" >&2
		exit 1; }
done < "$board_list"

echo "board layer applied to $tree; the 7.3 driver set is intact"
