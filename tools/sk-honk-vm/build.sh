#!/bin/bash
set -euo pipefail
# SPDX-License-Identifier: GPL-2.0-only
# Host-side only: restore a private disposable initramfs. No root or host networking changes.
here=$(dirname "$(realpath "$0")")
umask 077
mkdir -p "$here/.cache"
cd "$here/.cache"
mkdir -p downloads
test ! -e root && test ! -e base || {
  echo "Use a fresh .cache directory for a new build." >&2; exit 1
}
while read -r sha url; do
  file="downloads/${url##*/}"
  if [ ! -f "$file" ]; then
    [ "${VM_OFFLINE:-0}" != 1 ] || { echo "Missing offline asset: $file" >&2; exit 1; }
    curl -fsSL --proto '=https' --proto-redir '=https' --retry 2 "$url" -o "$file.part"
    mv "$file.part" "$file"
  fi
  printf '%s  %s\n' "$sha" "$file" | sha256sum -c -
done < "$here/assets.sha256"
while read -r sha url; do
  case "$url" in *.deb) dpkg-deb -x "downloads/${url##*/}" root ;; esac
done < "$here/assets.sha256"
export LD_LIBRARY_PATH=$PWD/root/usr/lib/x86_64-linux-gnu
umask 022
mkdir -p base/{lib64,lib/x86_64-linux-gnu,bin,usr/sbin,sbin,usr/bin,root,run,proc,dev,sys,root,tmp,etc,usr/lib,var,opt}
chmod 1777 base/tmp
ln -sfn /run base/var/run
cp "$here/init.sh" base/init; chmod +x base/init
tar -xOf downloads/honk-core-v0.1.0-beta.7-x86_64-unknown-linux-musl-stock-native-api.tar.gz --wildcards '*/honk-core' >base/bin/honk-core
chmod +x base/bin/honk-core
cp root/usr/bin/busybox base/bin/
cp /usr/bin/dash base/bin/dash; ln -sfn dash base/bin/sh
cp root/usr/bin/kmod base/sbin/
ln -sfn kmod base/sbin/modprobe
cp root/usr/sbin/{nft,ip,tc} base/usr/sbin/
ldd root/usr/bin/qemu-system-x86_64 root/usr/sbin/{nft,ip,tc} root/usr/bin/kmod >dependencies.txt
if grep 'not found' dependencies.txt; then echo 'Missing Debian 13 shared libraries' >&2; exit 1; fi
for l in $(ldd root/usr/sbin/{nft,ip,tc} root/usr/bin/kmod | awk '$2=="=>" && $3~/^\// {print $3}'|sort -u); do cp -L "$l" base/lib/x86_64-linux-gnu/;done
cp -L /lib64/ld-linux-x86-64.so.2 base/lib64/
printf 'root:x:0:0::/root:/bin/sh\n' >base/etc/passwd
printf 'root:x:0:\n' >base/etc/group
printf '127.0.0.1 localhost\n::1 localhost\n' >base/etc/hosts
touch base/etc/resolv.conf
printf 'ip 0 IP\nicmp 1 ICMP\ntcp 6 TCP\nudp 17 UDP\nipv6 41 IPv6\n' > base/etc/protocols
mkdir -p base/etc/ssl/certs
cp /usr/share/ca-certificates/mozilla/ISRG_Root_X1.crt base/etc/ssl/certs/ca-certificates.crt
k=$(basename root/usr/lib/modules/*)
root/usr/sbin/depmod -b "$PWD/root/usr" "$k"
mkdir -p base/lib/modules/"$k"
cp root/usr/lib/modules/"$k"/modules.* base/lib/modules/"$k"/
cd root/usr
cp -r --parents lib/modules/"$k"/kernel/net ../../base/
for m in tun veth sch_ingress cls_bpf nf_tables nft_ct nft_fib_inet nft_flow_offload nft_tproxy nft_socket nf_tproxy_ipv4 ip_tables nf_flow_table_inet; do
 sbin/modprobe -d "$PWD" -S "$k" --show-depends "$m" 2>/dev/null | awk '$1=="insmod" {print $2}' | while read -r f; do cp --parents "${f#"$PWD"/}" ../../base; done
done
cd ../../base
find . -print0 | ../root/usr/bin/cpio --null --quiet -o -H newc --owner=0:0 >../base.cpio.tmp
mv ../base.cpio.tmp ../base.cpio
