#!/bin/sh
# Configure ImmortalWrt for the Skyworth SK-D840N.
#   sh scripts/configure-sk-d840n.sh <openwrt-dir> <kernel-tree> <initramfs|flash>
# initramfs = same RAM-only FIT mode cnjn upstream ships (fast, needs a console or kexec)
# flash     = legacy uImage + separate dtb + jffs2 root on the community partition map
#             (what the board's existing U-Boot bootcmd boots with no serial cable)
set -eu

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
. "$SCRIPT_DIR/sk-d840n-theme.sh"
. "$SCRIPT_DIR/sk-d840n-offload.sh"
. "$SCRIPT_DIR/sk-d840n-honk.sh"
OFFLOAD_PROFILE="$SCRIPT_DIR/../configs/sk-d840n-offload.config"

IW_DIR=${1:?openwrt dir}
KERNEL_TREE=${2:?kernel tree}
MODE=${3:?initramfs or flash}

[ -f "$KERNEL_TREE/Makefile" ] || { echo "invalid kernel tree: $KERNEL_TREE" >&2; exit 1; }
[ -f "$KERNEL_TREE/arch/arm64/boot/dts/zte/zx279133-sk-d840n.dts" ] || {
	echo "missing board dts in $KERNEL_TREE (kernel-overlays not applied?)" >&2; exit 1; }
grep -q 'zx279133-sk-d840n.dtb' "$KERNEL_TREE/arch/arm64/boot/dts/zte/Makefile" || {
	echo "board dts is not in arch/arm64/boot/dts/zte/Makefile" >&2; exit 1; }

cd "$IW_DIR"
# Defensive Linux >=6.18/7.3 kmod packaging fix (ported from fxfall/ZWRT 3e025076):
# crypto-crc32 uses crc32-cryptoapi.ko on >=6.18 and libcrc32c.ko was removed on >=6.18.
skd840n_fix_linux73_crc32_kmods() {
	crypto_mk="$1/package/kernel/linux/modules/crypto.mk"
	lib_mk="$1/package/kernel/linux/modules/lib.mk"
	if [ -f "$crypto_mk" ]; then
		sed -i \
			-e 's|^  FILES:=\$(LINUX_DIR)/crypto/crc32_generic\.ko$|  FILES:=$(LINUX_DIR)/crypto/$(if $(call kernel_patchver_ge,6.18),crc32-cryptoapi,crc32_generic).ko|' \
			-e 's|^  AUTOLOAD:=\$(call AutoLoad,04,crc32_generic,1)$|  AUTOLOAD:=$(call AutoLoad,04,$(if $(call kernel_patchver_ge,6.18),crc32-cryptoapi,crc32_generic),1)|' \
			"$crypto_mk"
	fi
	if [ -f "$lib_mk" ]; then
		awk '
			/^define KernelPackage\/lib-crc32c$/ { in_blk = 1 }
			in_blk && $0 == "  KCONFIG:=CONFIG_LIBCRC32C" { $0 = "  KCONFIG:=CONFIG_LIBCRC32C@lt6.18" }
			in_blk && $0 == "  FILES:=$(LINUX_DIR)/lib/libcrc32c.ko" { $0 = "  FILES:=$(if $(call kernel_patchver_ge,6.18),,$(LINUX_DIR)/lib/libcrc32c.ko)" }
			in_blk && $0 == "  AUTOLOAD:=$(call AutoProbe,libcrc32c)" { $0 = "  AUTOLOAD:=$(if $(call kernel_patchver_ge,6.18),,$(call AutoProbe,libcrc32c))" }
			in_blk && /^endef$/ { in_blk = 0 }
			{ print }
		' "$lib_mk" >"$lib_mk.tmp" && mv "$lib_mk.tmp" "$lib_mk"
	fi
}
skd840n_fix_linux73_crc32_kmods .
# Defensive Linux >=6.13/7.3 external kmod symvers fix (ported from fxfall/ZWRT 05978f53):
# Linux >=6.13 writes relative paths in Module.symvers, so grep -F $(PKG_BUILD_DIR)
# drops all entries unless we fall back to non-absolute-path entries.
skd840n_fix_linux73_symvers() {
	kernel_mk="$1/include/kernel.mk"
	[ -f "$kernel_mk" ] || return 0
	grep -q 'symfile=\$(PKG_BUILD_DIR)/\$\$\$\$subdir/Module\.symvers' "$kernel_mk" && return 0
	awk '
		/^define collect_module_symvers$/ {
			print
			print "\trm -f $(PKG_BUILD_DIR)/Module.symvers.tmp; \\"
			print "\tfor subdir in $(PKG_EXTMOD_SUBDIRS); do \\"
			print "\t\tsymfile=$(PKG_BUILD_DIR)/$$$$subdir/Module.symvers; \\"
			print "\t\t[ -s \"$$$$symfile\" ] || continue; \\"
			print "\t\trealdir=$$$$(readlink -f $(PKG_BUILD_DIR)); \\"
			print "\t\tif grep -F $(PKG_BUILD_DIR) \"$$$$symfile\" >> $(PKG_BUILD_DIR)/Module.symvers.tmp || \\"
			print "\t\t   { [ \"$(PKG_BUILD_DIR)\" != \"$$$$realdir\" ] && grep -F $$$$realdir \"$$$$symfile\" >> $(PKG_BUILD_DIR)/Module.symvers.tmp; }; then \\"
			print "\t\t\ttrue; \\"
			print "\t\telse \\"
			print "\t\t\tgrep -Ev \047^[^[:blank:]]+[[:blank:]]+[^[:blank:]]+[[:blank:]]+/\047 \"$$$$symfile\" >> $(PKG_BUILD_DIR)/Module.symvers.tmp || true; \\"
			print "\t\tfi; \\"
			print "\tdone; \\"
			print "\tsort -u $(PKG_BUILD_DIR)/Module.symvers.tmp > $(PKG_BUILD_DIR)/Module.symvers 2>/dev/null || : > $(PKG_BUILD_DIR)/Module.symvers; \\"
			print "\tmkdir -p $(PKG_SYMVERS_DIR); \\"
			print "\tmv $(PKG_BUILD_DIR)/Module.symvers $(PKG_SYMVERS_DIR)/$(PKG_NAME).symvers"
			in_blk = 1
			next
		}
		in_blk && /^endef$/ {
			in_blk = 0
			print
			next
		}
		!in_blk { print }
	' "$kernel_mk" >"$kernel_mk.tmp" && mv "$kernel_mk.tmp" "$kernel_mk"
}
skd840n_fix_linux73_symvers .
# Defensive netifd handler_load() EOF spin fix (ported from fxfall/ZWRT 96e37856):
# Break on null/empty f.read("line") at EOF so ucode fs.last_error == 0 does not spin.
skd840n_fix_netifd_utils_eof() {
	utils_uc="$1/package/network/config/netifd/files/lib/netifd/utils.uc"
	[ -f "$utils_uc" ] || return 0
	grep -q 'if (!line)' "$utils_uc" && return 0
	awk '
		/^[[:space:]]*let[[:space:]]+[A-Za-z_][A-Za-z0-9_]*[[:space:]]*=[[:space:]]*trim\(f\.read\("line"\)\);[[:space:]]*$/ {
			match($0, /^[[:space:]]*/)
			indent = substr($0, RSTART, RLENGTH)
			var = $0
			sub(/^[[:space:]]*let[[:space:]]+/, "", var)
			sub(/[[:space:]]*=.*/, "", var)
			print indent "let line = f.read(\"line\");"
			print indent "if (!line)"
			print indent "\tbreak;"
			if (var == "line")
				print indent "line = trim(line);"
			else
				print indent "let " var " = trim(line);"
			next
		}
		{ print }
	' "$utils_uc" >"$utils_uc.tmp" && mv "$utils_uc.tmp" "$utils_uc"
}
skd840n_fix_netifd_utils_eof .
# Native sysupgrade and standalone images must use the same compressor.
cp "$SCRIPT_DIR/../tools/mkgzip.py" scripts/skd840n-mkgzip.py
[ -f configs/zte_zx279133_sr1010_initramfs.config ] || { echo "no sr1010 base config" >&2; exit 1; }
cp configs/zte_zx279133_sr1010_initramfs.config .config
printf 'CONFIG_EXTERNAL_KERNEL_TREE="%s"\n' "$(cd "$KERNEL_TREE" && pwd)" >>.config

cat >>.config <<EOF
# CONFIG_TARGET_zte_zx279133_DEVICE_zte_zxslc-sr1010 is not set
CONFIG_TARGET_zte_zx279133_DEVICE_skyworth_sk-d840n=y
EOF

# The external PHY on this board is a Realtek RTL8226B. Evidence on the running unit:
# /lib/modules/4.19.136+/rlt8226b.ko, /sys/module/rlt8226b, dmesg "Start insmod
# R8226b_init!", and the DT property soc:pon_plat/mdio_8226_id = <1>, which names
# 14f02000.mdio (dmesg "MDIO id = 1") - the bus this PHY sits on, at address 5.
# cnjn's target config enables ZX279051_PHY and MARVELL_10G_PHY but has no Realtek
# driver at all, so phylib has nothing that can match the chip's read ID and the one
# port that matters cannot come up.
#
# Driver symbols belong in target/linux/<target>/<subtarget>/config-<version>, which is
# what OpenWrt merges into the kernel build; putting one in the top-level .config is
# dropped by defconfig in silence. That mistake cost a 7-minute Configure failure here
# rather than a 70-minute build with a dead port, which is the trade to remember.
KVER_SERIES=$(skd840n_target_config_series . "$KERNEL_TREE") || {
	echo "cannot determine kernel config series from $KERNEL_TREE/Makefile" >&2; exit 1; }
HONK_PROFILE=$(skd840n_honk_select "$KVER_SERIES" "$MODE")
HONK_FLASH_PROFILE=$(skd840n_honk_flash_select "$KVER_SERIES" "$MODE")
# Configure only this OpenWrt build; never modify the source overlay.
python3 "$SCRIPT_DIR/../tools/sk-honk-direct.py" stage "$KVER_SERIES" "$MODE" "$HONK_PROFILE"
KCFG="target/linux/zte/zx279133/config-$KVER_SERIES"
[ -f "$KCFG" ] || { echo "missing target kernel config fragment: $KCFG" >&2; exit 1; }

# The gzip uImage must fit the board's fixed 8 MiB kernel partition. Run 332
# exceeded it by 48,824 bytes with -O2. Use the kernel's standard -Os choice
# without removing drivers or diagnostics. Pin both config layers: OpenWrt
# appends CONFIG_KERNEL_* from the build root after the target fragments.
skd840n_pin_kernel_size() (
	config=$1
	prefix=${2:-}
	[ -f "$config" ] || { echo "missing kernel config: $config" >&2; exit 1; }
	case "$prefix" in
		''|KERNEL_) ;;
		*) echo "invalid kernel config prefix: $prefix" >&2; exit 1 ;;
	esac
	sed -i \
		-e "/^CONFIG_${prefix}CC_OPTIMIZE_FOR_SIZE=/d" \
		-e "/^# CONFIG_${prefix}CC_OPTIMIZE_FOR_SIZE is not set$/d" \
		-e "/^CONFIG_${prefix}CC_OPTIMIZE_FOR_PERFORMANCE=/d" \
		-e "/^# CONFIG_${prefix}CC_OPTIMIZE_FOR_PERFORMANCE is not set$/d" \
		"$config"
	printf 'CONFIG_%sCC_OPTIMIZE_FOR_SIZE=y\n# CONFIG_%sCC_OPTIMIZE_FOR_PERFORMANCE is not set\n' \
		"$prefix" "$prefix" >>"$config"
)
skd840n_pin_kernel_size "$KCFG"

# pin_y <symbol>: make it =y in the target config whatever form the line is in (=m, "is
# not set", or absent). Writing only the =y form is not enough - appending a second line
# for a symbol the file already carries leaves the merge order to decide. The name is
# passed without the CONFIG_ prefix, because prefixing it twice produces a symbol that
# does not exist, and a symbol that does not exist is dropped by defconfig in silence:
# the first version of this helper wrote CONFIG_CONFIG_REALTEK_PHY=y and self-verified it
# by looking for the same misspelling.
pin_y() {
	sym=CONFIG_$1
	if grep -q "^$sym=" "$KCFG"; then
		sed -i "s|^$sym=.*|$sym=y|" "$KCFG"
	elif grep -q "^# $sym is not set$" "$KCFG"; then
		sed -i "s|^# $sym is not set\$|$sym=y|" "$KCFG"
	else
		printf '%s=y\n' "$sym" >>"$KCFG"
	fi
	grep -qx "$sym=y" "$KCFG" || { echo "could not pin $sym=y in $KCFG" >&2; exit 1; }
}
pin_n() {
	sym=CONFIG_$1
	for frag in "target/linux/generic/config-$KVER_SERIES" \
		"target/linux/zte/config-$KVER_SERIES" \
		"$KCFG"; do
		[ -f "$frag" ] || continue
		sed -i -e "/^$sym=/d" -e "/^# $sym is not set\$/d" "$frag"
		printf '# %s is not set\n' "$sym" >>"$frag"
	done
	grep -qx "# $sym is not set" "$KCFG" || { echo "could not disable $sym in $KCFG" >&2; exit 1; }
}
pin_y REALTEK_PHY

# Keep the optional mtd-rw module loadable and unloadable in both image modes.
# Installing its package does not remove any device-tree read-only flags.
pin_y MODULES
pin_y MODULE_UNLOAD

# Built-in ZX279133 datapath, switch, flow offload and hardware PON drivers.
# Pin BRIDGE=y (satisfies 570 Kconfig "depends on BRIDGE || BRIDGE=n" without
# modular demotion) and disable SUSPEND/HIBERNATION (satisfies 550 IPsec
# Kconfig "depends on !SUSPEND && !HIBERNATION").
pin_y ZTE_ZX279133_ETH
pin_y ZTE_ZX279133_LAN_CONDUIT
pin_y ZTE_ZX279133_SWITCH
pin_y ZTE_ZX279133_FNOFFLOAD
pin_y ZTE_ZX279133_PON_HW
pin_y BRIDGE
pin_n SUSPEND
pin_n HIBERNATION

# debugfs and the NPU native hardware debug endpoint (/sys/kernel/debug/zte-npu-*/native).
# ACL #164, 9132 console, fnoffload, and PON SerDes diagnostics all depend on DEBUG_FS,
# and ZTE_ZX279133_NATIVE_DEBUG depends on ZTE_ZX279133_ETH && DEBUG_FS.
pin_y DEBUG_FS
pin_y ZTE_ZX279133_NATIVE_DEBUG

# Built-in PPP/PPPoE and IPv6 support: this target has no kmod repository,
# so dial-up WAN and IPv6 must not depend on loadable modules or upstream
# fragment defaults.  SLHC is selected by PPP as a tristate, so pin it =y
# explicitly in case an upstream fragment sets it to =m or "is not set".
pin_y PPP
pin_y SLHC
pin_y PPPOE
pin_y PPPOX
pin_y IPV6

# The panel beacon needs the LED class devices to exist *in the RAM image*, and =m means
# they only appear if something loads kmod-leds-gpio first - which is exactly the
# userspace that the beacon is there to prove. So these two are pinned built-in: without
# LEDS_GPIO there is no /sys/class/leds entry per DTS node, and without the GPIO driver
# there is no /sys/class/gpio either, leaving the trial with no signal at all. (cnjn's
# config already has both =y; pinning them keeps that true if upstream changes it.)
# The switch's PHY LED consumes the LED class; do not reverse-select it from
# the networking dependency graph. Keep both the class and its parent menu
# built in so this dependency cannot demote the built-in switch to a module.
pin_y NEW_LEDS
pin_y LEDS_CLASS
pin_y LEDS_GPIO
pin_y GPIO_ZX279133
# Panel LAN/WAN and USB use standard triggers, including in the recovery image.
# Pin the actual kernel symbols, not a module package that might not be loaded.
pin_y LEDS_TRIGGERS
pin_y LEDS_TRIGGER_NETDEV
pin_y LEDS_TRIGGER_DEFAULT_ON
pin_y USB_LEDS_TRIGGER_USBPORT

# pstore/ramoops is the closest thing this board can have to a console: the log goes into
# DRAM, a warm reset keeps it, and the flashed system dumps the region back out. Without
# it every failed round teaches us nothing beyond "it did not come back". ImmortalWrt's
# generic config ships "# CONFIG_PSTORE is not set", so all three are pinned here; the
# board DTS carries the matching no-map ramoops region.
pin_y PSTORE
pin_y PSTORE_CONSOLE
pin_y PSTORE_RAM

# Reading a stalled board needs three things, and this build had none of them:
#   * MAGIC_SYSRQ - on 2026-10-16 the RAM trial printed "- generating board file -" and
#     then went fully mute: not one byte back for a break+w/t/l, and a ^C that used to be
#     echoed by the tty layer stopped being echoed too. Without sysrq there is no way to
#     tell "console output wedged" from "cpus gone", which is the only question that
#     decides whether to keep probing or to power-cycle.
#   * DETECT_HUNG_TASK + SOFTLOCKUP_DETECTOR - the kernel says out loud, 120 s in, which
#     task is stuck and in which function, instead of leaving us to infer it from the last
#     line of userspace output.
#   * IKCONFIG_PROC - /proc/config.gz was absent, so every guess about what this kernel
#     actually contains had to come from grepping the 28 MB Image.
# These are bring-up instruments, not features: they cost a little RAM and a taint flag on
# the hung-task print, and they are what makes the next silent round legible.
#
# What is known about whether they arrive: MAGIC_SYSRQ and MAGIC_SYSRQ_SERIAL do (the gate
# reads =y in the merged .config). DETECT_HUNG_TASK did not, in runs 28/29/30/31, and the
# reason is still not established - pin_y writes the line into the subtarget fragment, that
# fragment is the last thing merged, and DEBUG_KERNEL is =y in target/linux/generic, so the
# two candidate explanations (a dependency this tree turns off, or a merge order that beats
# the append) are not separable from the file being edited. The gate therefore reports these
# four instead of blocking on them, and prints the merged line either way; blocking here
# produced four red runs and no image to test the one thing that actually gates the trial.
pin_y MAGIC_SYSRQ
# The break path in the serial core is what makes a TTL line able to reach sysrq at all,
# and it is MAGIC_SYSRQ_SERIAL that compiles it (Kconfig: "Enable magic SysRq key over
# serial", default y once MAGIC_SYSRQ is on). cnjn's base config carries it as "is not set"
# only because MAGIC_SYSRQ was off, so this pin is insurance against a default moving -
# without it, a board with sysrq built in is still unreachable from the wire, which reads
# exactly like a dead board.
pin_y MAGIC_SYSRQ_SERIAL
pin_y DETECT_HUNG_TASK
pin_y SOFTLOCKUP_DETECTOR
pin_y IKCONFIG
pin_y IKCONFIG_PROC

# DYNAMIC_DEBUG is what makes a dev_dbg() site switchable at runtime, and the
# log volume is the reason it is needed here: the 9132 driver dumped fifteen
# register words of the 2.5G lane every 750 ms for the first 32 seconds of
# every boot ("lane: far an=..." in zx279133-switch.c), and that dump is what
# filled most of the 64 KiB ring buffer during the window where the boot log
# is worth reading.  Demoting that dump to dev_dbg() only moves the problem -
# a dev_dbg() is compiled to no_printk unless DYNAMIC_DEBUG (or DEBUG) is on,
# so without this pin the line would disappear instead of becoming switchable.
# With it, the default is silence and the evidence stays one command away:
#
#   echo 'file zx279133-switch.c +p' > /sys/kernel/debug/dynamic_debug/control
#
# DEBUG_KERNEL is already =y in target/linux/generic and DYNAMIC_DEBUG depends
# on it; defconfig drops a symbol whose dependency is not met without a word,
# so the merged kernel .config is the only place this can be checked - the CI
# gate checks it, and it blocks.
pin_y DYNAMIC_DEBUG
# DYNAMIC_DEBUG_CORE is the other half of the same feature, and it is NOT
# redundant with the line above.  Two different things are gated by two
# different symbols:
#
#   * include/linux/dynamic_debug.h:137 - a dev_dbg() site becomes runtime
#     switchable when CONFIG_DYNAMIC_DEBUG is on; without it the site is
#     dev_no_printk() and the line is gone for good.
#   * lib/Makefile: "obj-$(CONFIG_DYNAMIC_DEBUG_CORE) += dynamic_debug.o", and
#     lib/dynamic_debug.c:1494 is the fs_initcall() that creates
#     /sys/kernel/debug/dynamic_debug/control.  Without CORE the file does not
#     exist - there is nothing to write "+p" into.
#
# The two are linked by "select DYNAMIC_DEBUG_CORE" in lib/Kconfig.debug, and a
# select is NOT a depends on: an explicit "# CONFIG_DYNAMIC_DEBUG_CORE is not
# set" in a fragment beats it, because kconfig gives the user's own value
# priority over a select.  target/linux/generic/config-6.18:1876 carries
# exactly that line, so pinning DYNAMIC_DEBUG alone leaves CORE at n - the CI
# gate would go green on CONFIG_DYNAMIC_DEBUG=y while the control file was
# never created and the demoted line was neither switchable nor recoverable.
pin_y DYNAMIC_DEBUG_CORE

# Reading MMIO from the board is the only way to compare a lane that works with a lane that
# does not, and on 2026-10-17 that comparison was impossible: /proc/config.gz (the symbol
# pinned just above is what made it readable) says "# CONFIG_DEVMEM is not set", so
# `mknod /dev/mem c 1 1` creates the node and `open()` still fails with ENXIO. The same
# round proved the initramfs has no `devmem` and no `od` applet, and that the nppt driver
# implements no ethtool register dump ("Cannot get register dump: Not supported"), so there
# was no path at all to a register value from inside Linux. CONFIG_STRICT_DEVMEM is off in
# this tree, so turning DEVMEM on leaves /dev/mem reads of MMIO allowed.
#
# Why this is pinned rather than reached by a default: every register reading this session
# that changed a conclusion came from U-Boot's `md`, i.e. from the one environment that had
# no way to be scriptable, reproducible or diffable. The driver-level claim under test now is
# that nppt programs the PON serdes/XPCS pair while this board's LAN lane is the UNI pair
# (main.c:429/434 take only "serdes" and "pcs-handle"; "lan-serdes"/zte,lan-pcs-handle are
# consumed only by the rtl8372n switch driver this board does not have) - and proving or
# disproving that from the running kernel needs /dev/mem.
pin_y DEVMEM

# Hardware reboot on SK-D840N relies on WDT0 (14f09000) + CRM 0x10e10208 because
# the board's PSCI SYSTEM_RESET SMC halts the CPU instead of resetting the SoC.
# Pin the watchdog driver and core support so a kernel config drift cannot
# silently bring back the "must power-cycle after sysupgrade/reboot" bug.
pin_y WATCHDOG
pin_y WATCHDOG_CORE
pin_y ZX279133_WATCHDOG
pin_y MFD_SYSCON

# Optical BOSA (Semtech GN28L95/96 on I2C0 0x14f03000) and multi-mode PON SerDes.
pin_y I2C
pin_y I2C_CHARDEV
pin_y I2C_ZX279133
pin_y ZX279133_BOSA
pin_y HWMON
pin_y PHY_ZX279133_PON_SERDES

# CONFIG_PANIC_TIMEOUT=1 (cnjn's generic config) means a panic prints and then reboots one
# second later. Measured 2026-10-16: a ^C that killed /init in the RAM trial came back as a
# clean-looking U-Boot banner ~30 s later with nothing left to read, because the panic text
# had already scrolled past a reboot. Zero leaves the message on the console forever, which
# is the difference between "the kernel said why" and "the board is cycling".
sym=CONFIG_PANIC_TIMEOUT
if grep -q "^$sym=" "$KCFG"; then
	sed -i "s|^$sym=.*|$sym=0|" "$KCFG"
else
	printf '%s=0\n' "$sym" >>"$KCFG"
fi
grep -qx "$sym=0" "$KCFG" || { echo "could not pin $sym=0 in $KCFG" >&2; exit 1; }

# The board hangs at `Waiting for root device /dev/mtdblock7...`, and for a while that looked
# like the community U-Boot's `ft_fixup_flash-spinand`, because that function does print
# itself into the boot log and does own a `root=/dev/mtdblock%d rootfstype=%s` template. It
# is not the source. Three readings say so:
#   - "rootwait" is not a string anywhere in the boot partition (backups/mtd1_boot.bin);
#   - our built dtb carries no /chosen/bootargs at all;
#   - the literal `console=ttyAMA0,115200n8 root=/dev/mtdblock7 rootfstype=squashfs ro
#     rootwait` is inside the kernel image, next to the other early-params literals.
# So it is CONFIG_CMDLINE, inherited from the SR1010 profile, and SR1010's flash layout is
# not ours: on this board U-Boot's own table (`mtdparts` in env) is
# whole,boot,kernel,dtb,parameter tags,root -> root is mtdblock5, and our DTS pins rootpart
# to alias mtd5, so 5 is what mainline really creates.
#
# Both files are searched because a kernel symbol may live in the subtarget config, in the
# target's generic one, or in the profile copy under configs/. Which one is irrelevant to the
# sed and vital to the assertion afterwards: a leftover mtdblock7 anywhere in the tree boots
# a board that waits forever, and the two cases look identical from outside.
# Why the two clock flags are in the built-in line, and why they cannot be put anywhere else:
# the cold-boot log of this board reads (the 21:27 boot in staging/ctl/serial.log)
#   [    0.232717] zx279133-eth 19000000.ethernet: WAN netdev and LAN child devices registered
#   [    0.235546] clk: Disabling unused clocks
#   [    0.235606] PM: genpd: Disabling unused power domains
# and `clk_disable_unused` is a late_initcall: it reaps every clock the bootloader left enabled
# that no driver has *requested* by then. This lane's nppt/PPU/SerDes clocks are only taken
# inside its bring-up, which runs when the netdev is opened - seconds later in a RAM round (our
# `ip link set eth0 up`), and later still on a flashed boot. So the reap lands exactly between
# "driver registered" and "lane wanted", and what it can take away is the datapath U-Boot moved
# 11 MB through. It also matches the one shape we have measured from inside a booted kernel:
# run 50 counted `xmac_tx_good_frames 12` with not one RX descriptor - the MAC's clock claimed,
# the packet path's not.
#
# env `bootargs` cannot carry these flags: CONFIG_CMDLINE_FORCE=y means the bootloader's line
# never reaches the kernel (measured 2026-10-18 - `setenv bootargs ... clk_ignore_unused`, then
# `printenv bootargs` shows it and the kernel still prints the built-in one). So the only place
# this board's flags can live is here.
CMDLINE='console=ttyAMA0,115200n8 root=/dev/mtdblock5 rootfstype=jffs2 ro rootwait clk_ignore_unused pd_ignore_unused'
hits=$(grep -rl --include='config-*' '^CONFIG_CMDLINE=' target/linux/ 2>/dev/null || true)
[ -n "$hits" ] || { echo "no CONFIG_CMDLINE= in any target/linux/**/config-* - where does the built-in cmdline come from?" >&2; exit 1; }
for f in $hits; do
	printf 'patching built-in cmdline in %s\n' "$f"
	sed -i "s|^CONFIG_CMDLINE=.*|CONFIG_CMDLINE=\"$CMDLINE\"|" "$f"
done
left=$(grep -rn --include='config-*' 'mtdblock7' target/linux/ 2>/dev/null || true)
[ -z "$left" ] || { echo "a mtdblock7 cmdline survived: $left" >&2; exit 1; }
grep -rn --include='config-*' '^CONFIG_CMDLINE' target/linux/

# The flash on this board is a Unim UM19A1HISW (READ ID b0 24 b0 24 b0) and no spi-nand
# table in this tree - or in mainline - has manufacturer 0xb0, so the driver rejects the
# chip and the board ends up with no MTD devices at all:
#   spi-nand spi0.0: unknown raw ID b024b024b0
#   spi-nand spi0.0: probe with driver spi-nand failed with error -95
# unim.c arrives through kernel-overlays; these two edits are what register it. They are
# done as targeted insertions rather than by shipping whole copies of core.c/Makefile
# because both of those are upstream-owned, and a stale copy of a 49 kB file wins silently
# and would take the flash with it.
SN=$KERNEL_TREE/drivers/mtd/nand/spi
HDR=$KERNEL_TREE/include/linux/mtd/spinand.h
[ -f "$SN/unim.c" ] || { echo "$SN/unim.c missing (kernel-overlays not applied?)" >&2; exit 1; }
[ -f "$HDR" ] || { echo "$HDR missing - the manufacturer externs live there" >&2; exit 1; }
# Three edits, not two. core.c's spinand_manufacturers[] refers to the symbol, and the only
# reason it compiles for the other vendors is that spinand.h declares each one extern:
# without that line the array entry is a plain compile error
#   core.c:1273: error: 'unim_spinand_manufacturer' undeclared here; did you mean
#   'xtx_spinand_manufacturer'?
# which is how run 22/23 died an hour into the kernel build (2026-10-15). Anchor on any
# sibling declaration rather than on `xtx_...` specifically, because a rename upstream would
# otherwise take this patch down with it - and assert each edit separately, because all three
# failures look identical on the board: a chip that is not in any table has no MTD devices.
grep -q 'unim_spinand_manufacturer;' "$HDR" || {
	# Not sed: `0,/regex/i` is a *range*, and a range address runs the command once per line
	# inside it, so the first rehearsal of this inserted the declaration 362 times - once
	# before every line up to the first sibling extern. awk with a latch inserts exactly once.
	awk '!done && /^extern const struct spinand_manufacturer /{
		print "extern const struct spinand_manufacturer unim_spinand_manufacturer;"
		done = 1
	}
	{print}' "$HDR" >"$HDR.new" && mv "$HDR.new" "$HDR"; }
grep -q '&unim_spinand_manufacturer' "$SN/core.c" ||
	sed -i '/spinand_manufacturers\[\] = {/a\
	&unim_spinand_manufacturer,' "$SN/core.c"
grep -q 'unim\.o' "$SN/Makefile" || printf 'spinand-objs += unim.o\n' >>"$SN/Makefile"
# Assert the outcome, not the intent: an unregistered manufacturer is indistinguishable
# from the -95 this patch exists to fix, and both show up as a board that never gets a
# root device.
grep -q '^extern const struct spinand_manufacturer unim_spinand_manufacturer;$' "$HDR" || {
	echo "spinand.h did not take the unim declaration" >&2; exit 1; }
grep -q '&unim_spinand_manufacturer,' "$SN/core.c" || {
	echo "core.c did not take the unim manufacturer" >&2; exit 1; }
grep -q 'unim\.o' "$SN/Makefile" || {
	echo "spi-nand Makefile did not take unim.o" >&2; exit 1; }
grep -E '^CONFIG_(REALTEK_PHY|LEDS_GPIO|GPIO_ZX279133|GPIO_SYSFS|PSTORE)' "$KCFG"

# cnjn's target config embeds the SoC's microcode into the kernel image, and points at
# it with a path that is only correct for the directory names on his own machine:
#   CONFIG_EXTRA_FIRMWARE="zte/zx279133/mcode_intel.bin"
#   CONFIG_EXTRA_FIRMWARE_DIR="../../immortalwrt/target/linux/zte/zx279133/firmware"
# This CI checks the tree out as `openwrt`, so the kernel build died in both modes with
# "No rule to make target '../../immortalwrt/...mcode_intel.bin'" (run 38193151039,
# 2026-10-12). The fix rewrites the value to this checkout, rather than clearing
# EXTRA_FIRMWARE: a kernel that lacks the microcode is precisely the kind of change that
# would leave the NPPT port dead and give no clue why. If upstream ever drops the symbol
# the block does nothing, and if it comes back with a different relative path the sed
# still pins it here.
if grep -q '^CONFIG_EXTRA_FIRMWARE=' "$KCFG"; then
	FWDIR=$(pwd)/target/linux/zte/zx279133/firmware
	[ -f "$FWDIR/zte/zx279133/mcode_intel.bin" ] || {
		echo "CONFIG_EXTRA_FIRMWARE is set but $FWDIR/zte/zx279133/mcode_intel.bin is absent" >&2
		exit 1; }
	grep -q '^CONFIG_EXTRA_FIRMWARE_DIR=' "$KCFG" || printf 'CONFIG_EXTRA_FIRMWARE_DIR=""\n' >>"$KCFG"
	sed -i "s|^CONFIG_EXTRA_FIRMWARE_DIR=.*|CONFIG_EXTRA_FIRMWARE_DIR=\"$FWDIR\"|" "$KCFG"
	grep -E '^CONFIG_EXTRA_FIRMWARE' "$KCFG"
fi
# GPIO_CDEV_V1 used to be appended here on the belief that it gates
# /sys/class/gpio/export. It does not: that interface is CONFIG_GPIO_SYSFS, which
# cnjn's target config already sets. GPIO_CDEV_V1 only selects the v1 ioctl ABI on
# /dev/gpiochipN, which nothing in the image uses, so it is not a config delta this
# board needs - and the trial beacon drives the panel through /sys/class/leds and
# /sys/class/gpio instead.
grep -E '^CONFIG_(REALTEK_PHY|GPIO_SYSFS)' "$KCFG"

if [ "$MODE" = flash ]; then
	# Only jffs2 matters here: the root partition is written as a raw jffs2 image.
	# Leaving squashfs/targz on would emit extra -rootfs.jffs2 artifacts whose
	# payload is not jffs2 at all (Device/Build/image builds one per fs type).
	cat >>.config <<'EOF'
# CONFIG_TARGET_ROOTFS_INITRAMFS is not set
# CONFIG_TARGET_ROOTFS_SQUASHFS is not set
# CONFIG_TARGET_ROOTFS_TARGZ is not set
# CONFIG_TARGET_IMAGES_GZIP is not set
CONFIG_TARGET_ROOTFS_JFFS2=y
EOF
elif [ "$MODE" != initramfs ]; then
	echo "unknown mode: $MODE" >&2; exit 1
fi

# zrec - the browser upload+flash service - belongs in the RAM image and nowhere
# else. It is the answer to "I want to push an image and have it programmed", at
# the stage this board lets us control (there is no rebuildable U-Boot for
# ZX279133), and it is only reachable on the test network of an image that is
# already running from RAM. A flashed root must not carry a page that can erase
# kernel and root, so the symbol is pinned off outside initramfs mode.
if [ "$MODE" = initramfs ]; then
	printf 'CONFIG_PACKAGE_zrec=y\n' >>.config
else
	printf '# CONFIG_PACKAGE_zrec is not set\n' >>.config
fi

# rdreg belongs in both images. It is the register reader the driver's ethtool -S list cannot
# replace: /dev/mem read() answers EFAULT for MMIO on this SoC, `hexdump -s` gets the same
# EFAULT, and the shipped busybox has no devmem applet (measured 2026-10-19 on the run-62
# failsafe shell: "devmem: applet not found", `grep -c devmem /bin/busybox` = 0). Until now the
# only in-kernel view of a register was the ~13 addresses a build happens to name in
# netdev.c's stat table, so every new address cost a 70-minute build. mmap is what makes it
# work, and that is also why this is a package rather than a shell recipe.
# Unlike zrec it cannot touch flash, so the released root can carry it.
printf 'CONFIG_PACKAGE_rdreg=y\n' >>.config

# Build against this image's exact kernel; never auto-load with the unlock flag.
printf 'CONFIG_PACKAGE_kmod-mtd-rw=y\n' >>.config

# mdread is the other half of the same observability gap. eth0 runs fixed-link, so phylib never
# attaches the RTL8226B at mdio1 address 5 and SIOCGMIIREG has no phydev to ask; and the only way
# back into U-Boot is a power cut, which resets the PHY, so the bootloader can show the chip's
# state *before* Linux but never after. The traffic-proven reference already exists
# (staging/ctl/traffic-proven-phy-uboot.txt, read with `mii 45read`); this is what produces the
# other side of that diff. Has to be pinned before `make defconfig`, which is where the rdreg
# comment above learned that a symbol defconfig has not been shown is dropped without a word.
printf 'CONFIG_PACKAGE_mdread=y\n' >>.config

# wrreg is what turns the next hypothesis into a five-minute test instead of an eighty-minute
# build plus a ten-minute window. The live candidate is the direct SPA block: U-Boot's snapshot
# from the cycle that moved 11,464,708 bytes holds nppt+0x8000=0x68000000, +0x8014=0x06111113,
# +0x8018=0x01111111, all three zero before that transfer, and zx279133-np.c never writes that
# block at all - it only uses the indirect CMD/STATUS/DATA triple. If mainline leaves them zero,
# the answer is one writel, and the way to learn that before spending a build is to write those
# words from the console and watch this PC's byte counter move. The write is fenced to the
# network blocks; see the comment in src/wrreg.c.
printf 'CONFIG_PACKAGE_wrreg=y\n' >>.config

# ---------------------------------------------------------------------------
# The router half of the plan: netfilter, nft, and a virtual Ethernet pair.
#
# The image this build produced so far could not be a router at all, and the
# reason is in two places that are easy to mistake for "the NAT is not
# configured yet":
#
#   * the kernel has no netfilter.  The feed's own fragment says so -
#     target/linux/generic/config-6.18:4003 "# CONFIG_NETFILTER is not set" -
#     and the merged kernel config of run 51 agrees: "# CONFIG_NF_TABLES is
#     not set", "# CONFIG_IP_NF_IPTABLES is not set".  Every netfilter symbol
#     lives under `if NETFILTER` (net/Kconfig:165), so with that off there is
#     no conntrack, no NAT and no nft, whatever the userspace asks for.
#   * the image has no NAT userspace.  The run-86 rootfs carries ip-full,
#     dnsmasq, dropbear, ethtool, brctl and udhcpc, and no nft and no
#     iptables - the feed's nftables package cannot even be selected, because
#     it depends on kmod-nft-core and this branch has no netfilter kmod
#     packages (package/kernel/modules/nf_tables.ko and its siblings are 404).
#
# So the NAT is pinned into the kernel, built in rather than as modules (a
# module build would leave a kmod package with nothing to package), and the
# userspace comes from overlays/package/network/utils/nftables/Makefile, which
# is the feed's recipe without the kmod dependency.
#
# The symbol names are this tree's, not the ones a web page would give:
#   * the masquerade expression is CONFIG_NFT_MASQ here, not
#     CONFIG_NFT_MASQUERADE (net/netfilter/Kconfig:543);
#   * the counter expression has no symbol of its own - nft_counter.o is part
#     of nf_tables-objs (net/netfilter/Makefile:91), so the counters the plan
#     asks for exist as soon as nf_tables does;
#   * CONFIG_NF_TABLES_IPV4 lives in net/ipv4/netfilter/Kconfig:35, not in
#     net/netfilter/Kconfig, and it is what "table ip" needs;
#   * CONFIG_VETH (drivers/net/Kconfig:440) is what lets the board be its own
#     lab client, so that the LAN side of the router has something on it even
#     when the bench has only one cable.
#
# Every fragment is rewritten, not just the subtarget: kconfig keeps the last
# statement for a symbol, so a "# CONFIG_X is not set" left in an earlier
# fragment decides the outcome unless it is taken out, and the DEVMEM round
# already lost once to exactly that.
# Installing tc does not compile its kernel classifiers or actions. The
# shared profile includes clsact/ingress, flower, redirect, pedit and csum
# as well as nft flowtables; the final merged kernel is checked against it.
skd840n_pin_offload_fragments . "$OFFLOAD_PROFILE" "$KERNEL_TREE"
# $KCFG is the subtarget fragment this tree actually carries (config-6.18 on
# the 6.18 line, config-7.3 on the 7.3 line), resolved by the glob above, so
# this line does not have to know which kernel generation it is configuring.
grep -hE "^(CONFIG_|# CONFIG_)(NETFILTER|NETFILTER_ADVANCED|NF_CONNTRACK|NF_NAT|NF_TABLES|NF_TABLES_IPV4|NFT_NAT|NFT_MASQ|VETH)=" \
	"$KCFG"

# The NAT userspace.  Both images get it: a flashed root that cannot
# masquerade is a router that only works on the bench.
printf 'CONFIG_PACKAGE_nftables=y\n' >>.config

# Keep a manual flower client alongside nft's automatic flowtable path.
# zx279133-offload.c answers TC_SETUP_BLOCK, TC_SETUP_FT and
# TC_SETUP_CLSFLOWER. tc can exercise the driver's eth0/lan-cpu0 ingress
# interface independently of fw4; it does not enable hardware forwarding
# by itself. DSA user ports use the conduit for nft's TC_SETUP_FT path.
#
# The symbol is tc-tiny, not tc, and the difference is not cosmetic: this
# tree's iproute2 (cnjn/ImmortalWrt sr1010-zx279133) has no Package/tc at
# all.  It has Package/tc-tiny, Package/tc-bpf and Package/tc-full, each
# with "PROVIDES:=tc", so "tc" is a *virtual* package - a name the three of
# them provide - and a virtual package cannot be selected on its own: the
# line "CONFIG_PACKAGE_tc=y" is dropped by defconfig in silence, exactly the
# way a config line for a symbol that does not exist is.  Asking for the
# real package is what survives.
#
# tc-tiny and not tc-full: the variant switch in iproute2's Makefile only
# turns the xtables family and IPSET on or off, and the flower classifier
# is in every variant - so the client this is here for does not depend on
# the choice, and the tiny one does not drag libxtables and libbpf into the
# image for actions this board never installs.
#
# There is one more thing this tree is missing, and it is why
# overlays/package/network/utils/iproute2/Makefile exists: the feed's recipe
# makes every tc variant depend on "+kmod-sched-core", and this branch has
# no kernel module packages at all - there is no package/kernel/modules/
# directory in it.  A package whose dependency names a package that does not
# exist cannot be selected, so the overlay is the feed's recipe with that
# one dependency dropped. Built-in scheduling support from OFFLOAD_PROFILE
# replaces it, including the ingress qdisc used by flower.
printf 'CONFIG_PACKAGE_tc-tiny=y\n' >>.config

# The overview row is not a package. luci-mod-status already owns
# 29_ports.js, and a second package installing that path is rejected while
# the image is assembled. base-files carries the view, and 99-sk-ports
# copies it into place on the first boot.
printf 'CONFIG_PACKAGE_zte-pon-tools=y\n' >>.config
printf 'CONFIG_PACKAGE_sk-layout-check=y\n' >>.config
printf 'CONFIG_PACKAGE_kmod-gpio-button-hotplug=y\n' >>.config
printf '%s\n' CONFIG_PACKAGE_luci-app-sk-d840n-pon=y CONFIG_PACKAGE_luci-theme-argon=y \
	CONFIG_PACKAGE_luci-i18n-argon-config-zh-cn=y CONFIG_LUCI_LANG_zh_Hans=y \
	CONFIG_PACKAGE_firewall4=y CONFIG_PACKAGE_luci-app-firewall=y CONFIG_PACKAGE_luci-i18n-firewall-zh-cn=y >>.config

skd840n_select_theme .
skd840n_honk_seed "$HONK_PROFILE"
skd840n_honk_flash_seed "$HONK_FLASH_PROFILE"
make defconfig
skd840n_pin_offload_build_config .config "$OFFLOAD_PROFILE"
skd840n_pin_kernel_size .config KERNEL_
skd840n_check_theme_config .config
skd840n_honk_resolved "$HONK_PROFILE"
skd840n_honk_flash_resolved "$HONK_FLASH_PROFILE"
for package in kmod-mtd-rw kmod-gpio-button-hotplug sk-layout-check libfdt zte-pon-tools luci-app-sk-d840n-pon luci-mod-system luci-theme-argon luci-i18n-base-zh-cn luci-i18n-argon-config-zh-cn firewall4 luci-app-firewall luci-i18n-firewall-zh-cn rpcd-mod-ucode ucode-mod-fs; do
	grep -qx "CONFIG_PACKAGE_$package=y" .config || {
		echo "Required ONU/firewall package lost after defconfig: $package" >&2; exit 1;
	}
done
# The same rule that this file already states twice: a config line for a symbol
# that does not exist is dropped by defconfig in silence. Assert the outcome.
if [ "$MODE" = initramfs ]; then
	grep -qx 'CONFIG_PACKAGE_zrec=y' .config || {
		echo "CONFIG_PACKAGE_zrec did not survive defconfig - is package/utils/zrec/Makefile in the tree?" >&2
		ls -d package/utils/zrec 2>/dev/null || echo "package/utils/zrec is NOT in the tree" >&2
		echo "--- what defconfig knows about zrec ---" >&2
		grep -i 'zrec' .config || echo "(nothing at all)" >&2
		exit 1; }
elif grep -q '^CONFIG_PACKAGE_zrec=y' .config; then
	echo "flash mode selected zrec - the released root must not ship a flasher" >&2
	exit 1
fi

# Same assertion, same reason: a symbol defconfig does not know is dropped without a word, and
# the build that costs 70 minutes is the one that finds out.
grep -qx 'CONFIG_PACKAGE_rdreg=y' .config || {
	echo "CONFIG_PACKAGE_rdreg did not survive defconfig - is package/utils/rdreg/Makefile in the tree?" >&2
	ls -d package/utils/rdreg 2>/dev/null || echo "package/utils/rdreg is NOT in the tree" >&2
	grep -i 'rdreg' .config || echo "(nothing at all)" >&2
	exit 1; }

grep -qx 'CONFIG_PACKAGE_mdread=y' .config || {
	echo "CONFIG_PACKAGE_mdread did not survive defconfig - is package/utils/mdread/Makefile in the tree?" >&2
	ls -d package/utils/mdread 2>/dev/null || echo "package/utils/mdread is NOT in the tree" >&2
	grep -i 'mdread' .config || echo "(nothing at all)" >&2
	exit 1; }

grep -qx 'CONFIG_PACKAGE_wrreg=y' .config || {
	echo "CONFIG_PACKAGE_wrreg did not survive defconfig - is package/utils/wrreg/Makefile in the tree?" >&2
	ls -d package/utils/wrreg 2>/dev/null || echo "package/utils/wrreg is NOT in the tree" >&2
	grep -i 'wrreg' .config || echo "(nothing at all)" >&2
	exit 1; }

# The NAT userspace, asserted the same way: a package whose dependency cannot
# be satisfied is dropped by defconfig in silence, and an image without nft is
# an image whose NAT rules cannot be loaded at all.
grep -qx 'CONFIG_PACKAGE_nftables=y' .config || {
	echo "CONFIG_PACKAGE_nftables did not survive defconfig - is overlays/package/network/utils/nftables/Makefile in the tree?" >&2
	ls -d package/network/utils/nftables 2>/dev/null || echo "package/network/utils/nftables is NOT in the tree" >&2
	grep -i 'nftables' .config || echo "(nothing at all)" >&2
	exit 1; }

# Keep the manual diagnostic client as well as fw4. The concrete package
# is tc-tiny, not the virtual "tc" that defconfig drops without a word.
grep -qx 'CONFIG_PACKAGE_tc-tiny=y' .config || {
	echo "CONFIG_PACKAGE_tc-tiny did not survive defconfig - is package/network/utils/iproute2 in the tree, and is the overlay applied?" >&2
	ls -d package/network/utils/iproute2 2>/dev/null || echo "package/network/utils/iproute2 is NOT in the tree" >&2
	grep 'PACKAGE_tc' .config || echo "(no PACKAGE_tc line at all)" >&2
	exit 1; }

grep -qx 'CONFIG_PACKAGE_zte-pon-tools=y' .config || {
	echo "CONFIG_PACKAGE_zte-pon-tools did not survive defconfig - is package/utils/zte-pon-tools/Makefile in the tree?" >&2
	ls -d package/utils/zte-pon-tools 2>/dev/null || echo "package/utils/zte-pon-tools is NOT in the tree" >&2
	grep -i 'zte-pon-tools' .config || echo "(nothing at all)" >&2
	exit 1; }

# CONFIG_DEVMEM lost three rounds, and the winner is not the fragment merge. Read out of
# include/kernel-defaults.mk, define Kernel/Configure/Default:
#
#   $(LINUX_CONF_CMD) > $(LINUX_DIR)/.config.target
#   awk '/^(#[[:space:]]+)?CONFIG_KERNEL/{sub("CONFIG_KERNEL_","CONFIG_");print}' \
#	$(TOPDIR)/.config >> $(LINUX_DIR)/.config.target
#   $(SCRIPT_DIR)/kconfig.pl 'm+' '+' $(LINUX_DIR)/.config.target /dev/null \
#	$(LINUX_DIR)/.config.override > $(LINUX_DIR)/.config.set
#
# Every CONFIG_KERNEL_* line of the build-root .config is re-emitted with the prefix
# stripped and appended to .config.target - after generic/target/subtarget, because
# LINUX_CONF_CMD wrote those first. An appended "# CONFIG_DEVMEM is not set" therefore
# beats whatever the fragments pin, which is why three seed-side asserts went green while
# the shipped Image kept saying "is not set" in its own IKCFG_ST block. config/
# Config-kernel.in declares `config KERNEL_DEVMEM` with no default, so defconfig writes
# the "is not set" form here unless it is switched on in the file the awk reads: the
# build-root .config, after `make defconfig`. The neighbouring ZTE board's own build-root
# config (upstream-read/an7581.config:435) says `CONFIG_KERNEL_DEVMEM=y` - the community
# reached /dev/mem through this symbol, not through a fragment.
pin_y_build() {
	sym=CONFIG_$1
	if grep -q "^$sym=" .config; then
		sed -i "s|^$sym=.*|$sym=y|" .config
	elif grep -q "^# $sym is not set\$" .config; then
		sed -i "s|^# $sym is not set\$|$sym=y|" .config
	else
		printf '%s=y\n' "$sym" >>.config
	fi
	grep -qx "$sym=y" .config || {
		echo "could not pin $sym=y in the build-root .config" >&2
		grep -n "$sym" .config || echo "	$sym does not appear there at all" >&2
		exit 1; }
}
pin_y_build KERNEL_DEVMEM
# Same merge-order guard for DEBUG_FS, ZTE_ZX279133_NATIVE_DEBUG, and IPV6:
# OpenWrt's include/kernel-defaults.mk appends every CONFIG_KERNEL_* line of
# the build-root .config (prefix stripped) AFTER target/linux/**/config-*.
# target/linux/zte/image/Config.in declares KERNEL_ZTE_ZX279133_NATIVE_DEBUG
# with "default y if PACKAGE_npu-debug", so without PACKAGE_npu-debug defconfig
# emits "# CONFIG_KERNEL_ZTE_ZX279133_NATIVE_DEBUG is not set" and overrides
# the config-7.3 pin unless pinned here too.
pin_y_build KERNEL_DEBUG_FS
pin_y_build KERNEL_ZTE_ZX279133_NATIVE_DEBUG
pin_y_build KERNEL_IPV6
# The fragment pin for DYNAMIC_DEBUG above is not enough on its own, and this
# is the DEVMEM trap again.  LINUX_CONF_CMD runs "$(LINUX_CONF_CMD) >
# .config.target" (the fragments) and then appends every CONFIG_KERNEL_* line
# of the build-root .config with the prefix stripped, so the build root's
# "# CONFIG_KERNEL_DYNAMIC_DEBUG is not set" lands AFTER the fragment's
# CONFIG_DYNAMIC_DEBUG=y and wins the merge - exactly what happened to
# CONFIG_DEVMEM on runs 42 and 43, where the seed said =y and the merged
# .config still had no CONFIG_DEVMEM=y.  Writing the build-root symbol is what
# actually reaches the kernel; the fragment stays as the documented way to ask
# for it, and the CI gate checks the merged result.
pin_y_build KERNEL_DYNAMIC_DEBUG
# And CORE, for the reason spelled out at the fragment pin above: without it
# lib/dynamic_debug.c is not compiled, /sys/kernel/debug/dynamic_debug/control
# is never created, and the demoted lane dump has no switch to be turned by.
# The same merge order applies - the build-root's "is not set" would land after
# the fragment's =y and win it - so the build-root symbol has to be written
# here as well.
pin_y_build KERNEL_DYNAMIC_DEBUG_CORE
# The applet as well: kernel /dev/mem with no `devmem` in busybox still means mknod + dd,
# which reads one register per invocation. Only pin it if defconfig knows the symbol -
# appending a line for a symbol that is not there would assert green and ship nothing, and
# the only proof that counts is `devmem` answering on the board.
if grep -qE '^(# )?CONFIG_BUSYBOX_CONFIG_DEVMEM' .config; then
	pin_y_build BUSYBOX_CONFIG_DEVMEM
else
	echo "note: no CONFIG_BUSYBOX_CONFIG_DEVMEM in the build-root config; the RAM image keeps mknod+dd" >&2
fi

echo "== resolved selection =="
grep -E 'CONFIG_TARGET_zte|CONFIG_EXTERNAL_KERNEL_TREE|CONFIG_TARGET_ROOTFS' .config || true
grep -q 'CONFIG_TARGET_zte_zx279133_DEVICE_skyworth_sk-d840n=y' .config || {
	echo "SK-D840N device was not selected by defconfig" >&2; exit 1; }
# A config line for a symbol that does not exist is dropped in silence, which is
# how a 70-minute build ended with no rootfs image at all. Verify the outcome
# instead of the intent.
if [ "$MODE" = flash ] && ! grep -q '^CONFIG_TARGET_ROOTFS_JFFS2=y' .config; then
	echo "CONFIG_TARGET_ROOTFS_JFFS2 is not enabled - the zte target needs jffs2 in FEATURES" >&2
	exit 1
fi
# Same rule for the PHY driver, but it cannot be checked here: the top-level .config
# never carries driver symbols, so the real assertion is against the kernel's own
# .config under build_dir/ after the compile step.
