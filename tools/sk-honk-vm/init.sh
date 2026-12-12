#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Only embedded in the ephemeral guest initramfs. Never run directly.
[ "$$" = 1 ] || exit 2
set -e
PATH=/usr/sbin:/sbin:/bin:/usr/bin
export PATH HOME=/root
/bin/busybox --install -s /bin
rm -f /bin/ip; ln -sf /usr/sbin/ip /bin/ip
mount -t devtmpfs devtmpfs /dev
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mkdir -p /sys/fs/bpf /sys/fs/cgroup /dev/pts /run/netns /var/run /dev/shm /run/lock
mount -t devpts devpts /dev/pts
mount -t bpf bpf /sys/fs/bpf
mount -t cgroup2 cgroup2 /sys/fs/cgroup
mount -t tmpfs tmpfs /dev/shm
echo '--- GUEST ---'
uname -r
cat /proc/cmdline
grep -qw sk_honk_test=1 /proc/cmdline
[ "$(ls /sys/class/net)" = lo ]
for k in tun veth sch_ingress cls_bpf nf_tables nft_ct nft_fib_inet nft_flow_offload nft_tproxy nft_socket nf_tproxy_ipv4 ip_tables; do /sbin/modprobe "$k" || { echo "module failed: $k"; exit 1; }; done
ls -l /dev/net/tun /sys/kernel/btf/vmlinux
ip link set lo up
ip -br link
nft --version
honk-core --version
cd /opt
result=0
/bin/sh ./test.sh || result=$?
echo "GUEST_TEST_STATUS=$result"
poweroff -f
