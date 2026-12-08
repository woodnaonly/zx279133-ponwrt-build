/* SPDX-License-Identifier: GPL-2.0-only */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "zxpon-config.h"

static void write_file(const char *path, const char *text)
{
	FILE *stream = fopen(path, "w");
	assert(stream && fputs(text, stream) >= 0 && !fclose(stream));
}
static void read_file(const char *path, char output[4096])
{
	FILE *stream = fopen(path, "r");
	assert(stream);
	size_t n = fread(output, 1, 4095, stream);
	assert(!ferror(stream)); output[n] = 0; fclose(stream);
}
int main(void)
{
	uint8_t bytes[36];
	assert(!zx_serial("TEST01020304", bytes));
	assert(!memcmp(bytes, "TEST\1\2\3\4", 8));
	assert(!zx_serial("5445535401020304", bytes));
	assert(zx_serial("TEST0102030", bytes) == -EINVAL);
	assert(zx_serial("TEST0102030z", bytes) == -EINVAL);
	assert(zx_serial("TES\n01020304", bytes) == -EINVAL);
	assert(!zx_registration("", "hex", bytes));
	for (unsigned int i = 0; i < 36; i++) assert(!bytes[i]);
	assert(!zx_registration("123456789012345678901234567890123456", "text", bytes));
	assert(zx_registration("1234567890123456789012345678901234567", "text", bytes) == -EINVAL);
	assert(zx_registration("abc\n", "text", bytes) == -EINVAL);
	assert(zx_registration("abc", "auto", bytes) == -EINVAL);
	assert(!zx_registration("0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f2021222324", "hex", bytes));
	for (unsigned int i = 0; i < 36; i++) assert(bytes[i] == i + 1);
	assert(zx_registration("aa", "hex", bytes) == -EINVAL);

	char temporary[] = "/tmp/sk-pon-config-XXXXXX", config[256], legacy[256], content[4096], original[4096];
	struct stat st;
	assert(mkdtemp(temporary));
	snprintf(config, sizeof(config), "%s/pon", temporary);
	snprintf(legacy, sizeof(legacy), "%s/identity", temporary);
	write_file(legacy, "# comments\nSN=5445535401020304\nREGID=0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f2021222324\n");
	read_file(legacy, original);
	assert(!zx_migrate(config, legacy));
	assert(!stat(config, &st) && (st.st_mode & 0777) == 0600);
	assert(!stat(legacy, &st) && (st.st_mode & 0777) == 0600);
	read_file(config, content);
	assert(strstr(content, "option enabled '1'") && strstr(content, "5445535401020304"));
	read_file(legacy, content); assert(!strcmp(content, original));
	write_file(config, "# user's existing UCI file, preserve it byte for byte\n");
	assert(!chmod(config, 0644) && !zx_migrate(config, legacy));
	read_file(config, content); assert(!strcmp(content, "# user's existing UCI file, preserve it byte for byte\n"));
	assert(!stat(config, &st) && (st.st_mode & 0777) == 0600);
	assert(!unlink(config));
	write_file(legacy, "SN=$(touch never-execute)\nREGID='shell data'\n");
	assert(!zx_migrate(config, legacy));
	read_file(config, content); assert(strstr(content, "option enabled '0'") && !strstr(content, "touch"));
	assert(!unlink(config) && !unlink(legacy));
	assert(!zx_migrate(config, legacy));
	read_file(config, content); assert(strstr(content, "option serial_number ''"));
	assert(!unlink(config));
	assert(!symlink("missing", config));
	assert(zx_migrate(config, legacy) == -EINVAL);
	assert(!unlink(config));
	assert(!symlink("missing", legacy));
	assert(zx_migrate(config, legacy) < 0 && access(config, F_OK));
	assert(!unlink(legacy) && !rmdir(temporary));
	/* The rule the upstream OMCI engine uses for the ONU serial number: the
	 * serial number if one is configured, and otherwise the vendor id
	 * followed by the last four bytes of the station's own MAC address. */
	uint8_t vendor[4], mac[6], serial[8];
	assert(!zx_vendor("OWRT", vendor) && !memcmp(vendor, "OWRT", 4));
	assert(!zx_vendor("4f575254", vendor) && !memcmp(vendor, "OWRT", 4));
	assert(zx_vendor("OWR", vendor) == -EINVAL);
	assert(zx_vendor("OWRTX", vendor) == -EINVAL);
	assert(zx_vendor("", vendor) == -EINVAL);
	assert(!zx_mac_address("021122334455", mac) && !memcmp(mac, "\x02\x11\x22\x33\x44\x55", 6));
	assert(!zx_mac_address("02:11:22:33:44:55", mac) && !memcmp(mac, "\x02\x11\x22\x33\x44\x55", 6));
	assert(zx_mac_is_valid_unicast(mac) == 1);
	assert(!zx_mac_address("00:00:00:00:00:00", mac) && zx_mac_is_valid_unicast(mac) == 0);
	assert(!zx_mac_address("ff:ff:ff:ff:ff:ff", mac) && zx_mac_is_valid_unicast(mac) == 0);
	assert(!zx_mac_address("01:22:33:44:55:66", mac) && zx_mac_is_valid_unicast(mac) == 0);
	assert(zx_mac_is_valid_unicast(NULL) == 0);
	assert(zx_mac_address("0211223344", mac) == -EINVAL);
	assert(zx_mac_address("", mac) == -EINVAL);
	assert(!zx_onu_serial("5445535401020304", vendor, mac, serial));
	assert(!memcmp(serial, "\x54\x45\x53\x54\x01\x02\x03\x04", 8));
	mac[0] = 0x02; mac[1] = 0x11; mac[2] = 0x22;
	mac[3] = 0x33; mac[4] = 0x44; mac[5] = 0x55;
	assert(!zx_onu_serial(NULL, vendor, mac, serial));
	assert(!memcmp(serial, "OWRT\x22\x33\x44\x55", 8));
	assert(!zx_onu_serial("", vendor, mac, serial));
	assert(!memcmp(serial, "OWRT\x22\x33\x44\x55", 8));
	assert(zx_onu_serial(NULL, vendor, NULL, serial) == -EINVAL);
	/* The same rule, the same vectors and the same file the Rust side
	 * reads: one rule, two implementations, one set of expected bytes. */
	{
		FILE *vectors = fopen("tests/fixtures/onu-serial-vectors.txt", "r");
		char line[256];
		unsigned int checked = 0;
		assert(vectors);
		while (fgets(line, sizeof(line), vectors)) {
			char vendor_text[32], mac_text[32], serial_text[32];
			uint8_t expected[8], got[8];
			if (line[0] == '#') continue;
			if (sscanf(line, "%31s %31s %31s", vendor_text, mac_text, serial_text) != 3) continue;
			assert(!zx_vendor(vendor_text, vendor));
			assert(!zx_mac_address(mac_text, mac));
			assert(!zx_hex(serial_text, expected, 8));
			assert(!zx_onu_serial(NULL, vendor, mac, got));
			assert(!memcmp(got, expected, 8));
			checked++;
		}
		assert(checked > 0);
		fclose(vectors);
	}

	/* All 6 PON modes + auto and GPON 10-byte password validation. */
	{
		uint8_t mode = 99;
		uint8_t gpwd[10];
		assert(!zx_pon_mode("auto", &mode) && mode == 0);
		assert(!zx_pon_mode("gpon", &mode) && mode == 1);
		assert(!zx_pon_mode("gpon-2g5", &mode) && mode == 1);
		assert(!zx_pon_mode("xgpon", &mode) && mode == 2);
		assert(!zx_pon_mode("xg-pon", &mode) && mode == 2);
		assert(!zx_pon_mode("xgspon", &mode) && mode == 3);
		assert(!zx_pon_mode("xgs-pon", &mode) && mode == 3);
		assert(!zx_pon_mode("epon", &mode) && mode == 4);
		assert(!zx_pon_mode("epon-1g", &mode) && mode == 4);
		assert(!zx_pon_mode("10gepon_asym", &mode) && mode == 5);
		assert(!zx_pon_mode("10gepon-asym", &mode) && mode == 5);
		assert(!zx_pon_mode("10g-epon-asym", &mode) && mode == 5);
		assert(!zx_pon_mode("10gepon_sym", &mode) && mode == 6);
		assert(!zx_pon_mode("10gepon-sym", &mode) && mode == 6);
		assert(!zx_pon_mode("10g-epon-sym", &mode) && mode == 6);
		assert(!zx_pon_mode(NULL, &mode) && mode == 2);
		assert(zx_pon_mode("bogus", &mode) == -EINVAL);
		assert(!zx_gpon_password("", gpwd));
		assert(!zx_gpon_password("1234567890", gpwd) && !memcmp(gpwd, "1234567890", 10));
		assert(!zx_gpon_password("0102030405060708090a", gpwd) && gpwd[0] == 1 && gpwd[9] == 10);
		assert(zx_gpon_password("12345678901", gpwd) == -EINVAL);
	}

	puts("PASS: exact SN/REGID bytes, all 6 PON modes, GPON password, validation, safe one-time migration, permissions, no shell/symlink following");
	return 0;
}
