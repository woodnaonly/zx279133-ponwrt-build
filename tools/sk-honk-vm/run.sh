#!/bin/bash
set -euo pipefail
# SPDX-License-Identifier: GPL-2.0-only
here=$(dirname "$(realpath "$0")")/.cache
umask 077
[ -s "$here/base.cpio" ] || { echo "Run build.sh first" >&2; exit 1; }
[ "$#" -ge 1 ] && [ "$#" -le 2 ] || { echo "Usage: run.sh CASE_DIR [STATIC_SIDECAR]" >&2; exit 2; }
guest=$(realpath "$1")
[ -d "$guest" ] && [ -f "$guest/test.sh" ] || exit 2
if find "$guest" ! -type d ! -type f -print -quit | grep -q .; then echo "Only regular guest fixtures are allowed" >&2; exit 2; fi
binary=""
if [ -n "${2:-}" ]; then binary=$(realpath "$2"); [ -f "$binary" ] || exit 2; fi
cd "$here"
d=$(mktemp -d "$PWD/vm.XXXXXXXX")
trap 'rm -rf -- "$d"' EXIT
mkdir -p "$d"/{opt,bin}
cp -r "$guest/." "$d/opt/"
if [ -n "$binary" ]; then cp "$binary" "$d/bin/sk-honk-tun"; chmod +x "$d/bin/sk-honk-tun"; fi
(cd "$d"; find opt bin -print0 | "$here"/root/usr/bin/cpio --null --quiet -o -H newc --owner=0:0 > "$d/test.cpio")
cat base.cpio "$d/test.cpio" > "$d/combined.cpio"
export LD_LIBRARY_PATH=$PWD/root/usr/lib/x86_64-linux-gnu
timeout "${QEMU_TIMEOUT:-165}" root/usr/bin/qemu-system-x86_64 -nodefaults -no-user-config -nic none -machine pc,accel=tcg -smp 2 -m 768 -cpu max -L root/usr/share/qemu -bios "$PWD"/root/usr/share/seabios/bios-256k.bin -display none -serial stdio -monitor none -no-reboot -kernel root/boot/vmlinuz-* -initrd "$d/combined.cpio" -append 'console=ttyS0 quiet panic=-1 sk_honk_test=1' 2>&1 | tee "$d/out"
test "$(tr -d '\r' <"$d/out" | grep '^GUEST_TEST_STATUS=')" = GUEST_TEST_STATUS=0
