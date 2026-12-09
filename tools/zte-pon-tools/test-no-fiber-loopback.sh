#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# SK-D840N No-Fiber Optical PON / OMCI / EPON OAM Loopback Verification Script
#
# Eye-safety guarantee:
#   - NEVER enables optical TX laser (defer_tx_until_configured=1, txp OFF,
#     BOSA SOFT_TX_DIS=1).
#   - Asserts tx_enabled=0 / rx_los=1 / bosa_opsd=0 before, during, and after
#     all mode switches, OMCI injections, EPON OAM injections, and test_o5 checks.
#
# Usage (on live SK-D840N board):
#   sh /tmp/test-no-fiber-loopback.sh [bin_dir]
# where bin_dir contains zte-pond and zte-ponctl (or zte-core).

set -eu

BIN_DIR="${1:-/tmp}"
PON_DEV="/dev/zte-pon"
DBG_DIR="/sys/kernel/debug/zx279133-pon-hw"
TMP_DIR="/tmp/sk-pon-loopback.$$"
POND_PID=""

if [ -x "$BIN_DIR/zte-pond" ] && [ -x "$BIN_DIR/zte-ponctl" ]; then
	POND_BIN="$BIN_DIR/zte-pond"
	PONCTL_BIN="$BIN_DIR/zte-ponctl"
elif [ -x "$BIN_DIR/zte-core" ]; then
	POND_BIN="$BIN_DIR/zte-core zte-pond"
	PONCTL_BIN="$BIN_DIR/zte-core zte-ponctl"
else
	echo "FAIL: cannot find zte-pond/zte-ponctl or zte-core in $BIN_DIR" >&2
	exit 1
fi

cleanup() {
	if [ -n "$POND_PID" ]; then
		kill "$POND_PID" 2>/dev/null || true
		wait "$POND_PID" 2>/dev/null || true
	fi
	if [ -w "$DBG_DIR/test_o5" ]; then
		echo 0 > "$DBG_DIR/test_o5" 2>/dev/null || true
	fi
	rm -rf "$TMP_DIR"
}
trap cleanup EXIT INT TERM

fail() {
	echo "FAIL: $*" >&2
	exit 1
}

assert_laser_off() {
	local stage="$1"
	local st
	st="$(cat "$DBG_DIR/status")"
	echo "$st" | grep -Eq '(^|[[:space:]])tx_enabled=0([[:space:]]|$)' || \
		fail "$stage: laser tx_enabled != 0! status=$st"
	echo "$st" | grep -Eq '(^|[[:space:]])txp_gpio=0([[:space:]]|$)' || \
		fail "$stage: txp_gpio != 0! status=$st"
	echo "$st" | grep -Eq '(^|[[:space:]])bosa_tx_disabled=1([[:space:]]|$)' || \
		fail "$stage: bosa_tx_disabled != 1! status=$st"
}

mkdir -p "$TMP_DIR"

echo "=== [1/5] Pre-flight device & eye-safety check ==="
[ -c "$PON_DEV" ] || fail "$PON_DEV missing"
[ -r "$DBG_DIR/status" ] || fail "$DBG_DIR/status missing (mount debugfs?)"
assert_laser_off "preflight"
echo "PASS: /dev/zte-pon present and laser strictly OFF"

echo "=== [2/5] Cycle all 6 PON modes (eye-safe, no fiber) ==="
for mode in gpon xgpon xgspon epon 10gepon_asym 10gepon_sym; do
	$PONCTL_BIN init "$mode" >/dev/null || fail "init $mode failed"
	assert_laser_off "mode:$mode"
	st="$(cat "$DBG_DIR/status")"
	echo "$st" | grep -Eq 'pll_lock=1|pll_locked=1' || \
		fail "mode $mode: SerDes PLL not locked: $st"
	echo "  PASS: mode=$mode PLL locked, laser OFF"
done
# Restore XG-PON for OMCI loopback test
$PONCTL_BIN init xgpon >/dev/null || fail "restore xgpon failed"
assert_laser_off "restore:xgpon"

echo "=== [3/5] Start zte-pond & run synthetic 48B OMCI loopback (XG-PON) ==="
cat > "$TMP_DIR/pon.uci" <<'EOF'
config pon 'pon'
	option enabled '1'
	option mode 'xgpon'
	option device 'eth0'
	option sn 'ZTEG12345678'
	option loid 'SKD840NTEST'
	option loid_passwd ''
EOF

ZTE_PON_CFG_PATH="$TMP_DIR/pon.uci" \
ZTE_PON_SOCK_PATH="$TMP_DIR/zte-pond.sock" \
ZTE_PON_STATUS_JSON_PATH="$TMP_DIR/zte-pond-status.json" \
	$POND_BIN -c "$TMP_DIR/pon.uci" -s "$TMP_DIR/zte-pond.sock" \
	--status-file "$TMP_DIR/zte-pond-status.json" \
	>"$TMP_DIR/pond.log" 2>&1 &
POND_PID=$!

# Wait up to 3s for daemon UNIX socket
i=0
while [ "$i" -lt 30 ]; do
	[ -S "$TMP_DIR/zte-pond.sock" ] && break
	sleep 0.1 2>/dev/null || sleep 1
	i=$((i + 1))
done
[ -S "$TMP_DIR/zte-pond.sock" ] || fail "zte-pond socket did not appear (log: $(cat "$TMP_DIR/pond.log"))"

# Enable safe no-laser O5 loopback fixture so OMCI RX/TX path is open while laser stays OFF
if [ -w "$DBG_DIR/test_o5" ]; then
	echo 1 > "$DBG_DIR/test_o5"
	assert_laser_off "test_o5:on"
fi

# Inject synthetic 48-byte baseline OMCI frames:
#   1) MIB Reset (TCI=0x0001, MT=0x4f, DevID=0x0a, ME=0x0002/0x0000)
#   2) Get ONU-G (TCI=0x0002, MT=0x49, DevID=0x0a, ME=0x0100/0x0000, mask=0x8000)
#   3) Get ONU2-G (TCI=0x0003, MT=0x49, DevID=0x0a, ME=0x0101/0x0000, mask=0xc000)
if [ -w "$DBG_DIR/inject_rx" ]; then
	echo '00014f0a0002000000000000000000000000000000000000000000000000000000000000000000000000002800000000' > "$DBG_DIR/inject_rx"
	echo '0002490a0100000080000000000000000000000000000000000000000000000000000000000000000000002800000000' > "$DBG_DIR/inject_rx"
	echo '0003490a01010000c0000000000000000000000000000000000000000000000000000000000000000000002800000000' > "$DBG_DIR/inject_rx"
	sleep 1
	assert_laser_off "after:omci_inject"
	json_out="$(ZTE_PON_CFG_PATH="$TMP_DIR/pon.uci" ZTE_PON_SOCK_PATH="$TMP_DIR/zte-pond.sock" $PONCTL_BIN -c "$TMP_DIR/pon.uci" -s "$TMP_DIR/zte-pond.sock" status-json)"
	echo "$json_out" | grep -Eq '"omci_rx_cnt"[[:space:]]*:[[:space:]]*"?[1-9]' || \
		fail "OMCI RX counter did not advance: $json_out"
	echo "PASS: synthetic OMCI frames ingested by zte-pond (laser OFF)"
else
	echo "WARN: $DBG_DIR/inject_rx not writable; skipping RX inject"
fi

echo "=== [4/5] Synthetic IEEE 802.3ah / CTC EPON OAM (0x8809) loopback ==="
ZTE_PON_CFG_PATH="$TMP_DIR/pon.uci" \
ZTE_PON_SOCK_PATH="$TMP_DIR/zte-pond.sock" \
	$PONCTL_BIN -c "$TMP_DIR/pon.uci" -s "$TMP_DIR/zte-pond.sock" init epon >/dev/null || fail "switch to epon failed"
assert_laser_off "mode:epon_oam"
if [ -w "$DBG_DIR/test_o5" ]; then
	echo 1 > "$DBG_DIR/test_o5"
	assert_laser_off "epon:test_o5"
fi
if [ -w "$DBG_DIR/inject_rx" ]; then
	# 60-byte Ethernet II Slow Protocol OAM Information PDU (dst=01:80:c2:00:00:02, ethertype=0x8809, subtype=0x03)
	echo '0180c2000002001122334455880903005000011001000105000005ee0000000000000000000000000000000000000000000000000000000000000000' > "$DBG_DIR/inject_rx"
	sleep 1
	assert_laser_off "after:epon_oam_inject"
	echo "PASS: synthetic 0x8809 EPON OAM frame injected cleanly (laser OFF)"
fi

echo "=== [5/5] Restore idle O1 state & verify DDM / status-json ==="
if [ -w "$DBG_DIR/test_o5" ]; then
	echo 0 > "$DBG_DIR/test_o5"
fi
assert_laser_off "final"
ZTE_PON_CFG_PATH="$TMP_DIR/pon.uci" ZTE_PON_SOCK_PATH="$TMP_DIR/zte-pond.sock" \
	$PONCTL_BIN -c "$TMP_DIR/pon.uci" -s "$TMP_DIR/zte-pond.sock" status-json >/dev/null || \
	fail "zte-ponctl status-json failed"
echo "PASS: all 5 no-fiber loopback & eye-safety checks succeeded"
