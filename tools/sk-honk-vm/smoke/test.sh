#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
set -eu
grep -qw sk_honk_test=1 /proc/cmdline
[ "$(ls /sys/class/net)" = lo ]
test -c /dev/net/tun
ip netns add probe
ip link add hrlan0 type veth peer name testnet0
ip link set testnet0 netns probe
ip netns exec probe ip -br link
ip tuntap add name skhonk0 mode tun
ip link set skhonk0 up
ip -br link
nft add table inet smoke
nft 'add chain inet smoke check { type filter hook forward priority 10 ; policy accept ; }'
nft 'add rule inet smoke check iifname "hrlan0" udp dport 443 counter'
nft list ruleset
test -s /sys/kernel/btf/vmlinux
mkdir -p /tmp/honk
cat > /tmp/smoke.dae <<'EOF'
global {
    lan_interface: skhonk0
    data_dir: '/tmp/honk'
    log_level: info
    dial_mode: ip
    auto_config_kernel_parameter: true
    nfqueue_enable: false
    tcp_check_url: ''
    udp_check_dns: '127.0.0.1:53'
}
routing {
    fallback: block
}
EOF
chmod 600 /tmp/smoke.dae
honk-core --config /tmp/smoke.dae --disable-timestamp >/tmp/honk.log 2>&1 &
pid=$!
trap 'cat /tmp/honk.log; kill "$pid" 2>/dev/null || :' EXIT
i=0
until grep -q 'honk-core is running' /tmp/honk.log; do
    kill -0 "$pid"
    i=$((i+1))
    [ "$i" -le 90 ]
    sleep 1
done
grep -q 'eBPF loaded and attached' /tmp/honk.log
grep -q 'configured interface is bound interface=skhonk0' /tmp/honk.log
grep -q 'dae0peer_ingress attached in daens' /tmp/honk.log
ip link show dae0
echo HONK_REAL_EBPF_SMOKE_PASS
