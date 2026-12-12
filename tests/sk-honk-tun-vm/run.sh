#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Host builds only. Real network changes are confined to the disposable VM.
set -eu
cd "$(dirname "$(realpath "$0")")/../.."
vm=tools/sk-honk-vm
dir=tests/sk-honk-tun-vm
pkg=overlays-73/package/network/services/pon-honk-tun
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
mkdir "$tmp/guest"
cp "$dir/test.sh" "$tmp/guest/test.sh"
cc -std=c11 -O2 -static -Wall -Wextra -Werror "$pkg/src/sk-honk-tun.c" -o "$tmp/sk-honk-tun"
cc -std=c11 -O2 -static -Wall -Wextra -Werror "$dir/echo.c" -o "$tmp/guest/echo-sk"
case "${1:-udp}" in
	udp) ;;
	quic) "$vm/quic/build.sh" "$tmp/guest" ;;
	control-loss) touch "$tmp/guest/stop-honk" ;;
	stock-refusal) touch "$tmp/guest/expect-xdp-reject" ;;
	*) echo "usage: $0 [udp|quic|control-loss|stock-refusal]" >&2; exit 2 ;;
esac
"$vm/run.sh" "$tmp/guest" "$tmp/sk-honk-tun"
