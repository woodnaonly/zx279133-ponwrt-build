#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Only for an isolated disposable VM with no network adapter.
set -eu
grep -qw sk_honk_test=1 /proc/cmdline || exit 2
[ "$(ls /sys/class/net)" = lo ] || exit 2
export PATH=/usr/sbin:/usr/bin:/sbin:/bin
cd /opt
dump() {
	test -z "${sidecar:-}" || kill -USR1 "$sidecar" || :
	sleep 1
	ip rule
	ip -n skclient route
	ip netns exec daens ip -s link show || :
    ip netns exec daens cat /proc/net/snmp || :
    cat /proc/net/snmp
    find /sys/fs/bpf -name DATAPATH_STATE_MAP
	for f in /tmp/sidecar.log /tmp/honk.log /tmp/echo.log /tmp/server.log; do
		[ ! -e "$f" ] || tail -80 "$f"
	done
	ip -s link show
	nft list table inet sk_honk_lab || :
}
trap 'rc=$?; if [ "$rc" != 0 ]; then dump; fi' EXIT
ip link set lo up
mkdir -p /run/netns /tmp/honk
ip netns add skclient
ip link add hrlan0 type veth peer name end0
ip link set end0 netns skclient
ip addr add 10.81.0.1/24 dev hrlan0
ip link set hrlan0 up
ip -n skclient link set lo up
ip -n skclient addr add 10.81.0.2/24 dev end0
ip -n skclient link set end0 up
ip -n skclient route add 1.1.1.1/32 via 10.81.0.1
echo 1 >/proc/sys/net/ipv4/ip_forward
for d in all default hrlan0; do echo 0 > "/proc/sys/net/ipv4/conf/$d/rp_filter"; done
echo '1.1.1.1 honk.test' >>/etc/hosts
cat > /tmp/test.dae <<'DAE'
global {
    lan_interface: skhonk0
    wan_interface: skhonk0
    log_level: debug
    data_dir: '/tmp/honk'
    dial_mode: ip
    auto_config_kernel_parameter: true
    nfqueue_enable: false
    tcp_check_url: ''
    udp_check_dns: '127.0.0.1:53'
    check_interval: 3600s
}
node {
    localprobe: 'socks5://127.0.0.1:11080'
}
group {
    lab {
        filter: name('localprobe')
        policy: fixed(0)
    }
}
dns {
    bind: '10.81.0.1:1053'
    use_host: true
}
routing {
    domain(full: honk.test) && dport(443) && l4proto(udp) -> lab(must)
    fallback: block
}
DAE
chmod 600 /tmp/test.dae
/opt/echo-sk server >/tmp/echo.log 2>&1 &
echo_pid=$!
mode=--run
if [ -f /opt/expect-xdp-reject ]; then mode=--run-xdp; fi
/bin/sk-honk-tun "$mode" 10.81.0.2 45123 1.1.1.1 443 hrlan0 >/tmp/sidecar.log 2>&1 &
sidecar=$!
wait_log() {
	i=0
	until grep -q "$1" "$2"; do
		kill -0 "$3" || return 1
		i=$((i+1)); [ "$i" -le 100 ] || return 1
		sleep 1
	done
}
wait_log ECHO_READY /tmp/echo.log "$echo_pid"
wait_log SK_HONK_LINKS_UP /tmp/sidecar.log "$sidecar"
echo "LAB_LINKS_UP"
/bin/honk-core --config /tmp/test.dae --disable-timestamp >/tmp/honk.log 2>&1 &
honk=$!
wait_log 'honk-core is running' /tmp/honk.log "$honk"
if [ "$mode" = --run-xdp ]; then
	if wait "$sidecar"; then exit 1; fi
	cat /tmp/sidecar.log
	grep -q 'SK_HONK_SET rejected' /tmp/sidecar.log
	if ip link show dev skhonk0 >/dev/null 2>&1 || ip link show dev skhret0 >/dev/null 2>&1 ||
	   nft list table inet sk_honk_lab >/dev/null 2>&1; then exit 1; fi
	kill "$honk" "$echo_pid"
	echo SK_HONK_STOCK_REFUSAL_PASS
	exit 0
fi
wait_log SK_HONK_HOOKS_READY /tmp/sidecar.log "$sidecar"
echo "LAB_HOOKS_READY"
sleep 2
ip netns exec skclient /opt/echo-sk dns
sleep 1
echo 0 >/proc/sys/net/ipv4/conf/skhret0/rp_filter
ip route add 1.1.1.1/32 dev skhonk0 table 181
ip rule add pref 181 iif hrlan0 from 10.81.0.2/32 to 1.1.1.1/32 ipproto 17 sport 45123 dport 443 lookup 181
# The guest has no general route. Only the enrolled tuple enters the TUN.
ip route get 1.1.1.1 from 10.81.0.2 iif hrlan0 ipproto 17 sport 45123 dport 443 | grep -q skhonk0
for other in "6 sport 45123 dport 443" "17 sport 45124 dport 443" "17 sport 45123 dport 53"; do
	if ip route get 1.1.1.1 from 10.81.0.2 iif hrlan0 ipproto $other 2>/dev/null | grep -q skhonk0; then exit 1; fi
done
echo OTHER_FLOWS_NOT_STEERED
if [ -x /opt/quic-sk ]; then
	/opt/quic-sk server >/tmp/server.log 2>&1 &
	server=$!
	wait_log QUIC_SERVER_READY /tmp/server.log "$server"
	ip netns exec skclient /opt/quic-sk client
	wait "$server"
	cat /tmp/server.log
	grep -q QUIC_SERVER_PASS /tmp/server.log
else
	ip netns exec skclient /opt/echo-sk client
fi
ip rule del pref 181
kill -USR1 "$sidecar"
sleep 1
cat /tmp/echo.log /tmp/sidecar.log
if [ -x /opt/quic-sk ]; then
	grep -q 'SOCKS_QUIC original=1.1.1.1:443' /tmp/echo.log
	grep -Eq 'requests=[1-9][0-9]* replies=[1-9][0-9]* rejected=0 errors=0' /tmp/sidecar.log
else
	test "$(grep -c 'SOCKS_ECHO original=' /tmp/echo.log)" -eq 3
	grep -q 'requests=3 replies=3 rejected=0 errors=0' /tmp/sidecar.log
fi
if [ -f /opt/stop-honk ]; then
	kill -TERM "$honk"
	if wait "$sidecar"; then exit 1; fi
	grep -q 'SK_HONK_STOP missing TCX/LAN readiness' /tmp/sidecar.log
	echo HONK_STOP_CLOSED_BRIDGE
else
	kill -TERM "$sidecar"
	wait "$sidecar"
	kill "$honk"
fi
if ip link show dev skhonk0 >/dev/null 2>&1 || ip link show dev skhret0 >/dev/null 2>&1 ||
   nft list table inet sk_honk_lab >/dev/null 2>&1; then exit 1; fi
kill "$echo_pid"
echo SK_HONK_VM_PASS
