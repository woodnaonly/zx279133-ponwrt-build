#!/bin/sh
set -eu
grep -qw sk_honk_test=1 /proc/cmdline || exit 90
cd /opt
echo SKHD_BEGIN
# Mock endpoints only, never run on host.
[ -f /opt/check.nft ]
ip link add br-lan type veth peer name skclient
ip link add eth0 type veth peer name skserver
cleanup(){
 nft delete table inet direct_smoke 2>/dev/null || :
 ip link del br-lan 2>/dev/null || :
 ip link del eth0 2>/dev/null || :
 ip netns del skcl 2>/dev/null || :
 ip netns del sksrv 2>/dev/null || :
}
trap 'grep -Ei "running|20008|19888|UDP connection|proxy|failed.*attach" /tmp/direct.log | tail -17; cleanup' EXIT
ip link set br-lan up
ip link set eth0 up
nft -c -f /opt/check.nft
echo SKHD_SW_SYNTAX_PASS
[ -x ./skudp ] || exit 1
ip netns add skcl
ip netns add sksrv
ip link set skclient netns skcl
ip link set skserver netns sksrv
ip addr add 192.168.9.1/24 dev br-lan
ip addr add 192.0.2.1/24 dev eth0
ip -n skcl link set dev skclient address 02:00:00:00:00:10
ip -n skcl link set skclient up
ip -n sksrv link set skserver up
ip -n skcl addr add 192.168.9.10/24 dev skclient
ip -n sksrv addr add 192.0.2.80/24 dev skserver
ip -n skcl route add default via 192.168.9.1
ip -n sksrv route add default via 192.0.2.1
old=$(cat /proc/sys/net/ipv4/ip_forward)
echo 1 >/proc/sys/net/ipv4/ip_forward
nft -f /opt/check.nft
mkdir -p /var/lib/honk
chmod 600 /opt/config.dae
honk-core --config /opt/config.dae >/tmp/direct.log 2>&1 &
hpid=$!
for i in $(seq 1 35); do if grep -q "is running" /tmp/direct.log; then break; fi; kill -0 "$hpid" 2>/dev/null || break; sleep 1; done
grep -E "is running|fatal|error:" /tmp/direct.log | tail -3
grep -q "is running" /tmp/direct.log || exit 62
ip netns exec sksrv ./skudp server &
spid=$!
sleep 1
count(){
 nft list chain inet direct_smoke sk_honk_direct | sed -n 's/.*counter packets \([0-9]*\).*sk-honk-candidate-2.*/\1/p'
}
for port in 20006 20005 20009 20008 20001;do
 if [ "$port" = 20008 ]; then ./skudp mockproxy & proxy=$!; sleep 1;fi
 ip netns exec skcl ./skudp "$port"
 n=$(count)
 echo "SKHD_SPORT=$port packets=$n"
 if [ "$port" = 20001 ]; then [ "$n" = 1 ]; else [ "$n" = 0 ]; fi
done
nft list chain inet direct_smoke sk_honk_direct
wait "$proxy"
grep -q "20008.*outbound=labproxy" /tmp/direct.log
nft delete table inet direct_smoke
if nft list table inet direct_smoke >/dev/null 2>&1; then exit 12;fi
nft add table inet direct_verify
nft 'add chain inet direct_verify blocked { type filter hook forward priority 0; policy accept; }'
nft add rule inet direct_verify blocked iifname br-lan udp sport 20001 counter drop
ip netns exec skcl ./skudp blocked
nft list chain inet direct_verify blocked | grep 'counter packets 5 '
nft delete table inet direct_verify
ip netns exec skcl ./skudp 20001
kill "$spid" || :
echo "$old" >/proc/sys/net/ipv4/ip_forward
echo SKHD_TEARDOWN_PASS
kill "$hpid"; echo SKHD_HONK_SW_PASS
