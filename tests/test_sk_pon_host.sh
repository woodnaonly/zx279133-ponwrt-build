#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Host C11 compilation and offline smoke tests for the unified zte-pon-tools stack.
set -eu
cd "$(dirname "$0")/.."
BUILD=$(mktemp -d)
trap 'rm -rf "$BUILD"' EXIT HUP INT TERM

SRC=tools/zte-pon-tools/src
UAPI_H=kernel-overlays-73/include/uapi/linux/zte_pon.h
mkdir -p "$BUILD/uapi/linux"
cp "$UAPI_H" "$BUILD/uapi/linux/zte_pon.h"

CFLAGS="-std=c11 -D_GNU_SOURCE -O2 -Wall -Wextra -Wshadow -Wformat=2 -Werror -I$BUILD/uapi -I$SRC"

# 1. Standalone binaries (matches overlays/package/utils/zte-pon-tools/Makefile)
gcc $CFLAGS -o "$BUILD/zte-pond" \
	"$SRC/uci_cfg.c" "$SRC/omci_mib.c" "$SRC/omci_flow.c" \
	"$SRC/epon_oam.c" "$SRC/main.c" -lm
gcc $CFLAGS -o "$BUILD/zte-ponctl" \
	"$SRC/uci_cfg.c" "$SRC/ponctl.c" -lm

# 2. Multicall compile check (-DZTE_CORE_MULTICALL=1)
gcc $CFLAGS -DZTE_CORE_MULTICALL=1 -fsyntax-only \
	"$SRC/uci_cfg.c" "$SRC/omci_mib.c" "$SRC/omci_flow.c" \
	"$SRC/epon_oam.c" "$SRC/main.c" "$SRC/ponctl.c"

# 3. Real host execution: version, help, and legacy identity --migrate
"$BUILD/zte-pond" --version | grep -q '^zte-pond '
"$BUILD/zte-ponctl" --help | grep -q 'Usage: zte-ponctl'

cat > "$BUILD/legacy.id" <<'EOF'
SN=5445535401020304
REGID=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff00112233
EOF
"$BUILD/zte-pond" --migrate -c "$BUILD/pon.uci" --legacy-identity "$BUILD/legacy.id"
[ -f "$BUILD/pon.uci" ]
grep -q "option enabled '0'" "$BUILD/pon.uci"
grep -q "option serial_number '5445535401020304'" "$BUILD/pon.uci"
grep -q "option registration_id_format 'hex'" "$BUILD/pon.uci"
[ "$(stat -c %a "$BUILD/pon.uci")" = "600" ]

# Existing config must not be overwritten by a second --migrate
printf "# sentinel\n" >> "$BUILD/pon.uci"
"$BUILD/zte-pond" --migrate -c "$BUILD/pon.uci" --legacy-identity "$BUILD/legacy.id"
grep -q '^# sentinel$' "$BUILD/pon.uci"

# 4. Shell syntax check on init script and loopback script
sh -n overlays/package/utils/zte-pon-tools/files/zte-pond.init
sh -n tools/zte-pon-tools/test-no-fiber-loopback.sh

echo "PASS: zte-pon-tools host C11 build (standalone + multicall) and --migrate smoke tests"
