#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Assert image contents, not just selected config symbols. Existing size/zrec gates remain separate.
set -eu
SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
. "$SCRIPT_DIR/sk-d840n-theme.sh"
TREE=${1:?OpenWrt tree}
TREE=$(cd "$TREE" && pwd)
ROOT=$(find "$TREE/build_dir" -maxdepth 3 -type d -name root-zte | head -1)
[ -n "$ROOT" ] || { echo 'No staged root-zte image'; exit 1; }
MANIFEST=$(find "$TREE/bin/targets" -name '*.manifest' | head -1)
[ -n "$MANIFEST" ] || { echo 'No target image manifest'; exit 1; }
for package in zte-pon-tools luci-app-sk-d840n-pon luci-mod-system firewall4 nftables tc-tiny luci-app-firewall rpcd-mod-ucode ucode-mod-fs; do
	grep -q "^$package " "$MANIFEST" || { echo "Image manifest is missing $package"; exit 1; }
done
skd840n_check_theme_image "$ROOT" "$MANIFEST"
python3 tools/check-sk-mtd-rw.py --tree "$TREE" --root "$ROOT" --manifest "$MANIFEST"
python3 tools/check-sk-offload.py --root "$ROOT" --manifest "$MANIFEST"
[ -L "$ROOT/etc/rc.d/S96zte-pond" ] || { echo 'Protocol daemon is not enabled in the image'; exit 1; }
for file in usr/sbin/zte-pond usr/sbin/zte-ponctl etc/init.d/zte-pond lib/upgrade/keep.d/zte-pon-tools sbin/fw4 etc/init.d/firewall etc/config/firewall \
	usr/sbin/nft usr/share/rpcd/ucode/luci.skd840n-pon usr/share/rpcd/ucode/luci.skd840n-system \
	usr/share/rpcd/acl.d/luci-app-sk-d840n-pon.json usr/share/luci/menu.d/luci-app-sk-d840n-pon.json \
	www/luci-static/resources/skd840n/ui.js www/luci-static/resources/skd840n/cpufreq.js \
	www/luci-static/resources/skd840n/wanport.js www/luci-static/resources/skd840n/status.css \
	usr/libexec/sk-cpu-freq etc/init.d/sk-cpufreq etc/config/sk_cpu \
	usr/libexec/sk-wan-switch usr/libexec/sk-wan-adapt \
	etc/uci-defaults/94-skd840n-pon \
	etc/uci-defaults/13_zte-dhcp-duid-ll etc/init.d/network \
	etc/hotplug.d/iface/15-zx279133-wan-ports; do
	[ -s "$ROOT/$file" ] || { echo "Image root is missing $file"; exit 1; }
done
for execfile in usr/libexec/sk-wan-switch usr/libexec/sk-wan-adapt \
	etc/uci-defaults/94-skd840n-pon etc/uci-defaults/13_zte-dhcp-duid-ll etc/init.d/network; do
	[ -x "$ROOT/$execfile" ] || { echo "Image root script is not executable: $execfile"; exit 1; }
done
if grep -qE '^ppp(-mod-pppoe)? ' "$MANIFEST"; then
	[ -x "$ROOT/lib/netifd/ppp6-up" ] || { echo 'Image root is missing executable lib/netifd/ppp6-up'; exit 1; }
	grep -q 'check_static_dhcpv6' "$ROOT/lib/netifd/ppp6-up" || { echo 'lib/netifd/ppp6-up is missing static dhcpv6 guard'; exit 1; }
	[ -x "$ROOT/lib/netifd/proto/ppp.sh" ] || { echo 'Image root is missing executable lib/netifd/proto/ppp.sh'; exit 1; }
fi
for view in overview hardware config internet iptv acceleration diagnostics cpu wanport; do
	[ -s "$ROOT/www/luci-static/resources/view/skd840n/$view.js" ] || { echo "Missing $view page"; exit 1; }
done
[ "$(stat -c %a "$ROOT/etc/pon/identity")" = 600 ] || { echo 'Legacy credentials are not mode 0600'; exit 1; }
UCODE="$TREE/staging_dir/hostpkg/bin/ucode"
[ -x "$UCODE" ] || { echo 'No build host ucode interpreter'; exit 1; }
python3 tests/test_sk_pon_rpc.py "$UCODE"
python3 tests/test_sk_pon_firstboot.py --ucode "$UCODE"
python3 tests/test_sk_pon_target.py "$ROOT"
python3 tools/check-sk-lan1-led.py --root "$ROOT"
python3 tests/test_sk_lan1_led.py --root "$ROOT"
FIREWALL=$(find "$TREE/build_dir" -maxdepth 2 -type d -name 'firewall4-*' | head -1)
[ -n "$FIREWALL" ] || { echo 'No firewall4 source to test'; exit 1; }
# Upstream tests exercise the shipped rule generator with real ucode and mock ubus/UCI.
(cd "$FIREWALL" && PATH="$(dirname "$UCODE"):$PATH" bash run_tests.sh)
echo 'PASS: final staged root/manifest contain management UI, single protocol daemon, only Argon with Chinese defaults and firewall4'
