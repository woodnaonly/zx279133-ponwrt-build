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

# 2. Multicall compile check (-DZTE_CORE_MULTICALL=1, including zte_core_pon.c)
gcc $CFLAGS -DZTE_CORE_MULTICALL=1 -fsyntax-only \
	"$SRC/uci_cfg.c" "$SRC/omci_mib.c" "$SRC/omci_flow.c" \
	"$SRC/epon_oam.c" "$SRC/main.c" "$SRC/ponctl.c" "$SRC/zte_core_pon.c"

# 3. Real host execution: version, help, and legacy identity --migrate
# Capture stdout before grepping so a non-zero binary exit is never swallowed by a pipe.
ver_out=$("$BUILD/zte-pond" --version)
printf '%s\n' "$ver_out" | grep -q '^zte-pond '
pond_ver=${ver_out#zte-pond }
ctl_ver_out=$("$BUILD/zte-ponctl" --version 2>"$BUILD/ponctl_ver.err")
[ ! -s "$BUILD/ponctl_ver.err" ]
[ "$ctl_ver_out" = "zte-ponctl $pond_ver" ]
ctl_v_out=$("$BUILD/zte-ponctl" -V 2>"$BUILD/ponctl_v.err")
[ ! -s "$BUILD/ponctl_v.err" ]
[ "$ctl_v_out" = "zte-ponctl $pond_ver" ]
help_out=$("$BUILD/zte-ponctl" --help)
printf '%s\n' "$help_out" | grep -q 'Usage: zte-ponctl'
printf '%s\n' "$help_out" | grep -q -- '--version'

cat > "$BUILD/legacy.id" <<'EOF'
SN=5445535401020304
REGID=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff00112233
EOF
"$BUILD/zte-pond" --migrate -c "$BUILD/pon.uci" --legacy-identity "$BUILD/legacy.id"
[ -f "$BUILD/pon.uci" ]
# Migration keeps the identity but never auto-enables the PON (docs/100).
grep -q "option enabled '0'" "$BUILD/pon.uci"
grep -q "option serial_number '5445535401020304'" "$BUILD/pon.uci"
grep -q "option registration_id_format 'hex'" "$BUILD/pon.uci"
mode=$(stat -c %a "$BUILD/pon.uci" 2>/dev/null || stat -f %Lp "$BUILD/pon.uci")
[ "$mode" = "600" ]

# Existing config must not be overwritten by a second --migrate
printf "# sentinel\n" >> "$BUILD/pon.uci"
"$BUILD/zte-pond" --migrate -c "$BUILD/pon.uci" --legacy-identity "$BUILD/legacy.id"
grep -q '^# sentinel$' "$BUILD/pon.uci"

# 4. Lightweight pure C11 unit tests for UCI/SN derivation, OMCI MIB, and EPON OAM
cat > "$BUILD/unit_test.c" <<'EOF'
#include "zte_pond.h"
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void zte_pond_log_event(struct zte_pond_ctx *ctx, const char *type, const char *fmt, ...)
{
	va_list ap;
	(void)ctx;
	(void)type;
	va_start(ap, fmt);
	va_end(ap);
}

void zte_pond_log_event_prio(struct zte_pond_ctx *ctx, int prio, const char *type, const char *fmt, ...)
{
	va_list ap;
	(void)ctx;
	(void)prio;
	(void)type;
	va_start(ap, fmt);
	va_end(ap);
}

static void test_uci_and_sn(const char *dir)
{
	uint8_t sn[8] = {0};
	uint8_t mac[6] = {0};
	struct zte_factory_info fac;
	struct zte_uci_cfg cfg;
	char cfg_path[512];
	FILE *fp;

	assert(zte_parse_sn_8b("ZTEG12345678", sn));
	assert(sn[0] == 'Z' && sn[1] == 'T' && sn[2] == 'E' && sn[3] == 'G');
	assert(sn[4] == 0x12 && sn[5] == 0x34 && sn[6] == 0x56 && sn[7] == 0x78);

	assert(zte_parse_sn_8b("5445535401020304", sn));
	assert(sn[0] == 0x54 && sn[3] == 0x54 && sn[4] == 0x01 && sn[7] == 0x04);
	assert(!zte_parse_sn_8b("SHORT", sn));
	assert(!zte_parse_sn_8b("ZTEGZZZZZZZZ", sn));

	assert(zte_parse_mac_str("02:11:22:33:44:55", mac));
	assert(mac[0] == 0x02 && mac[5] == 0x55);
	assert(!zte_parse_mac_str("not-a-mac", mac));

	memset(&fac, 0, sizeof(fac));
	fac.valid = true;
	snprintf(fac.sn, sizeof(fac.sn), "SKYW11223344");
	snprintf(fac.vendor_id, sizeof(fac.vendor_id), "SKYW");
	snprintf(fac.model, sizeof(fac.model), "SK-D840N");
	snprintf(fac.hw_ver, sizeof(fac.hw_ver), "V1.0");

	snprintf(cfg_path, sizeof(cfg_path), "%s/unit_pon.uci", dir);
	fp = fopen(cfg_path, "w");
	assert(fp != NULL);
	fprintf(fp,
		"config pon 'pon'\n"
		"\toption enabled '1'\n"
		"\toption mode 'xgpon'\n"
		"\toption serial_number 'ZTEG01020304'\n"
		"\toption loid 'TESTLOID01'\n"
		"\toption loid_password 'PASS1234'\n");
	fclose(fp);

	memset(&cfg, 0, sizeof(cfg));
	assert(zte_load_uci_cfg(cfg_path, NULL, &fac, &cfg) == 0);
	assert(cfg.enabled);
	assert(cfg.pon_mode == ZTE_PON_MODE_XGPON);
	assert(memcmp(cfg.sn_bytes, "ZTEG\x01\x02\x03\x04", 8) == 0);
	assert(strcmp(cfg.loid, "TESTLOID01") == 0);
	assert(strcmp(cfg.loid_passwd, "PASS1234") == 0);
	assert(zte_mode_is_epon(ZTE_PON_MODE_EPON));
	assert(!zte_mode_is_epon(ZTE_PON_MODE_XGPON));
}

static void test_omci_mib(void)
{
	static struct zte_pond_ctx ctx;
	uint8_t rx[48];
	uint8_t tx[64];
	size_t tx_len = 0;
	const struct zte_omci_me *onug;

	memset(&ctx, 0, sizeof(ctx));
	ctx.pon_fd = -1;
	ctx.sock_fd = -1;
	ctx.oam_fd = -1;
	ctx.cfg.pon_mode = ZTE_PON_MODE_XGPON;
	memcpy(ctx.cfg.sn_bytes, "ZTEG\x01\x02\x03\x04", 8);
	memcpy(ctx.cfg.vendor_id_bytes, "ZTEG", 4);
	snprintf(ctx.cfg.vendor_id, sizeof(ctx.cfg.vendor_id), "ZTEG");
	snprintf(ctx.cfg.equipment_id, sizeof(ctx.cfg.equipment_id), "SK-D840N");
	snprintf(ctx.cfg.hw_ver, sizeof(ctx.cfg.hw_ver), "V1.0");
	snprintf(ctx.cfg.sw_ver_a, sizeof(ctx.cfg.sw_ver_a), "V1.0.0");
	snprintf(ctx.cfg.sw_ver_b, sizeof(ctx.cfg.sw_ver_b), "V1.0.0");
	ctx.cfg.ge_ports = 4;

	zte_omci_mib_reset(&ctx);
	onug = zte_omci_find_me_const(&ctx, 256, 0);
	assert(onug != NULL);

	/* Baseline OMCI Get (action 9) on ONU-G (ME 256, entity 0), attr 1 (Vendor ID) */
	memset(rx, 0, sizeof(rx));
	rx[0] = 0x12; rx[1] = 0x34; /* TCI */
	rx[2] = 0x49;               /* AR=1, AK=0, Action=9 (Get) */
	rx[3] = 0x0a;               /* Baseline OMCI device ID */
	rx[4] = 0x01; rx[5] = 0x00; /* Class 256 (ONU-G) */
	rx[6] = 0x00; rx[7] = 0x00; /* Entity 0 */
	rx[8] = 0x80; rx[9] = 0x00; /* Attr mask: bit 1 (Vendor ID) */

	assert(zte_omci_handle_pdu(&ctx, rx, 44, tx, sizeof(tx), &tx_len) == 0);
	assert(tx_len >= 40);
	assert(tx[0] == 0x12 && tx[1] == 0x34);
	assert((tx[2] & 0x1f) == 9);
	assert(tx[8] == 0x00); /* result = Success */
	assert(memcmp(&tx[11], "ZTEG", 4) == 0);
}

static void test_epon_oam(void)
{
	static struct zte_pond_ctx ctx;
	uint8_t short_frame[10] = {0};
	uint8_t info_oam[64];

	memset(&ctx, 0, sizeof(ctx));
	ctx.pon_fd = -1;
	ctx.sock_fd = -1;
	ctx.oam_fd = -1;
	ctx.cfg.pon_mode = ZTE_PON_MODE_10GEPON_ASYM;
	zte_oam_reset_state(&ctx);
	assert(!ctx.oam_remote_seen);

	/* Malformed/short frame must be ignored without marking remote seen */
	zte_oam_process_frame(&ctx, short_frame, sizeof(short_frame));
	assert(!ctx.oam_remote_seen);

	/* Minimal IEEE 802.3ah Information OAMPDU (EtherType 0x8809, subtype 0x03, code 0x00) */
	memset(info_oam, 0, sizeof(info_oam));
	info_oam[0] = 0x01; info_oam[1] = 0x80; info_oam[2] = 0xc2;
	info_oam[3] = 0x00; info_oam[4] = 0x00; info_oam[5] = 0x02;
	info_oam[6] = 0x00; info_oam[7] = 0x11; info_oam[8] = 0x22;
	info_oam[9] = 0x33; info_oam[10] = 0x44; info_oam[11] = 0x55;
	info_oam[12] = 0x88; info_oam[13] = 0x09; /* Slow Protocols */
	info_oam[14] = 0x03;                      /* OAM subtype */
	info_oam[15] = 0x00; info_oam[16] = 0x10; /* Flags: local evaluating */
	info_oam[17] = 0x00;                      /* Code: Information */
	/* Local Information TLV (type=1, len=16) */
	info_oam[18] = 0x01; info_oam[19] = 0x10;
	info_oam[20] = 0x01;                      /* OAM version 1 */
	info_oam[21] = 0x00; info_oam[22] = 0x01; /* Revision 1 */
	info_oam[23] = 0x00;                      /* State */
	info_oam[24] = 0x01;                      /* OAM config: active */
	info_oam[25] = 0x05; info_oam[26] = 0xee; /* Max OAMPDU size 1518 */
	info_oam[27] = 0x11; info_oam[28] = 0x11; info_oam[29] = 0x11; /* OUI */

	zte_oam_process_frame(&ctx, info_oam, sizeof(info_oam));
	assert(ctx.oam_remote_seen);
	assert(ctx.oam_peer_local_valid);
	assert(memcmp(ctx.oam_olt_mac, &info_oam[6], 6) == 0);
}

int main(int argc, char **argv)
{
	assert(argc == 2);
	test_uci_and_sn(argv[1]);
	test_omci_mib();
	test_epon_oam();
	printf("PASS: zte-pon-tools C11 unit tests (UCI/SN, OMCI MIB, EPON OAM)\n");
	return 0;
}
EOF
gcc $CFLAGS -o "$BUILD/unit_test" \
	"$BUILD/unit_test.c" "$SRC/uci_cfg.c" "$SRC/omci_mib.c" \
	"$SRC/omci_flow.c" "$SRC/epon_oam.c" -lm
"$BUILD/unit_test" "$BUILD"

# 5. Shell syntax check on init script and loopback script
sh -n overlays/package/utils/zte-pon-tools/files/zte-pond.init
sh -n tools/zte-pon-tools/test-no-fiber-loopback.sh

echo "PASS: zte-pon-tools host C11 build (standalone + multicall), unit tests and --migrate smoke tests"
