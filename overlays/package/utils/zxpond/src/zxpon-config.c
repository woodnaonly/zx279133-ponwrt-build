/* SPDX-License-Identifier: GPL-2.0-only */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "zxpon.h"
#include "zxpon-config.h"

static int nibble(unsigned char ch)
{
	if (ch >= '0' && ch <= '9') return ch - '0';
	if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
	if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
	return -1;
}

int zx_hex(const char *text, uint8_t *output, unsigned int width)
{
	unsigned int i;
	if (!text || strlen(text) != width * 2) return -EINVAL;
	for (i = 0; i < width; i++)
		if (nibble((unsigned char)text[i * 2]) < 0 ||
		    nibble((unsigned char)text[i * 2 + 1]) < 0) return -EINVAL;
	for (i = 0; i < width; i++)
		output[i] = (uint8_t)((nibble((unsigned char)text[i * 2]) << 4) |
				      nibble((unsigned char)text[i * 2 + 1]));
	return 0;
}

static int text_field(const char *text, void *output, size_t width)
{
	size_t i, length = text ? strlen(text) : 0;
	if (length > width) return -EINVAL;
	for (i = 0; i < length; i++)
		if ((unsigned char)text[i] < 32 || (unsigned char)text[i] == 127) return -EINVAL;
	memset(output, 0, width);
	if (length) memcpy(output, text, length);
	return 0;
}

int zx_serial(const char *text, uint8_t output[8])
{
	unsigned int i;
	if (!text) return -EINVAL;
	if (strlen(text) == 16) return zx_hex(text, output, 8);
	if (strlen(text) != 12) return -EINVAL;
	for (i = 0; i < 4; i++)
		if ((unsigned char)text[i] < 32 || (unsigned char)text[i] > 126) return -EINVAL;
	if (zx_hex(text + 4, output + 4, 4)) return -EINVAL;
	memcpy(output, text, 4);
	return 0;
}

/* The vendor id is four bytes: four printable characters, or eight hex
 * digits.  A vendor id of any other length is a mistake and is refused,
 * because the serial number below is built out of exactly four of them. */
int zx_vendor(const char *text, uint8_t output[4])
{
	unsigned int i;
	if (!text) return -EINVAL;
	if (strlen(text) == 8) return zx_hex(text, output, 4);
	if (strlen(text) != 4) return -EINVAL;
	for (i = 0; i < 4; i++)
		if ((unsigned char)text[i] < 32 || (unsigned char)text[i] > 126) return -EINVAL;
	memcpy(output, text, 4);
	return 0;
}

/* The rule the upstream OMCI engine uses for the ONU serial number: the
 * serial number if one is configured, and otherwise the vendor id
 * followed by the last four bytes of the station's own MAC address.  A
 * station with neither has no serial number, and the caller is told so
 * rather than given eight zero bytes that look like one. */
int zx_onu_serial(const char *serial, const uint8_t vendor[4], const uint8_t mac[6],
		  uint8_t output[8])
{
	if (serial && serial[0]) return zx_serial(serial, output);
	if (!vendor || !mac) return -EINVAL;
	memcpy(output, vendor, 4);
	memcpy(output + 4, mac + 2, 4);
	return 0;
}

/* The MAC address of the station, as six bytes.  The separators people
 * write it with are not part of the number. */
int zx_mac_address(const char *text, uint8_t output[6])
{
	char digits[13];
	size_t i, length = text ? strlen(text) : 0, kept = 0;
	if (!length) return -EINVAL;
	for (i = 0; i < length; i++) {
		char character = text[i];
		if (character == ':' || character == '-' || character == '.') continue;
		if (kept >= sizeof(digits) - 1) return -EINVAL;
		digits[kept++] = character;
	}
	digits[kept] = 0;
	if (kept != 12) return -EINVAL;
	return zx_hex(digits, output, 6);
}

int zx_mac_is_valid_unicast(const uint8_t mac[6])
{
	int i, nonzero = 0;

	if (!mac)
		return 0;
	if (mac[0] & 0x01)
		return 0;
	for (i = 0; i < 6; i++)
		if (mac[i])
			nonzero = 1;
	return nonzero;
}

int zx_registration(const char *text, const char *format, uint8_t output[36])
{
	memset(output, 0, 36);
	if (format && strcmp(format, "hex") && strcmp(format, "text")) return -EINVAL;
	if (!text || !text[0]) return 0;
	if (format && !strcmp(format, "text")) return text_field(text, output, 36);
	return zx_hex(text, output, 36);
}

int zx_gpon_password(const char *text, uint8_t output[10])
{
	size_t len;

	memset(output, 0, 10);
	if (!text || !text[0]) return 0;
	len = strlen(text);
	if (len == 20 && zx_hex(text, output, 10) == 0)
		return 0;
	return text_field(text, output, 10);
}

int zx_pon_mode(const char *text, uint8_t *output)
{
	if (!output) return -EINVAL;
	if (!text || !text[0] || !strcmp(text, "xgpon") || !strcmp(text, "xg-pon")) {
		*output = ZXPON_MODE_XGPON;
		return 0;
	}
	if (!strcmp(text, "auto")) { *output = ZXPON_MODE_AUTO; return 0; }
	if (!strcmp(text, "gpon") || !strcmp(text, "gpon-2g5")) {
		*output = ZXPON_MODE_GPON;
		return 0;
	}
	if (!strcmp(text, "xgspon") || !strcmp(text, "xgs-pon")) {
		*output = ZXPON_MODE_XGSPON;
		return 0;
	}
	if (!strcmp(text, "epon") || !strcmp(text, "epon-1g")) {
		*output = ZXPON_MODE_EPON;
		return 0;
	}
	if (!strcmp(text, "10gepon_asym") || !strcmp(text, "10gepon-asym") ||
	    !strcmp(text, "10g-epon-asym")) {
		*output = ZXPON_MODE_10GEPON_ASYM;
		return 0;
	}
	if (!strcmp(text, "10gepon_sym") || !strcmp(text, "10gepon-sym") ||
	    !strcmp(text, "10g-epon-sym")) {
		*output = ZXPON_MODE_10GEPON_SYM;
		return 0;
	}
	return -EINVAL;
}

/* Never source the legacy file as shell. Only exact, validated hex values enter UCI. */
int zx_migrate(const char *destination, const char *legacy)
{
	struct stat existing;
	char line[256], serial[17] = "", registration[73] = "", temporary[512];
	uint8_t bytes[36];
	FILE *input, *output;
	int descriptor, result = 0;
	if (lstat(destination, &existing) == 0) {
		if (!S_ISREG(existing.st_mode)) return -EINVAL;
		descriptor = open(destination, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
		if (descriptor < 0) return -errno;
		if (fstat(descriptor, &existing) || !S_ISREG(existing.st_mode)) result = -EINVAL;
		else if (fchmod(descriptor, 0600)) result = -errno;
		close(descriptor);
		return result;
	}
	if (errno != ENOENT) return -errno;
	descriptor = open(legacy, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (descriptor < 0 && errno != ENOENT) return -errno;
	input = NULL;
	if (descriptor >= 0) {
		if (fstat(descriptor, &existing) || !S_ISREG(existing.st_mode)) { close(descriptor); return -EINVAL; }
		if (fchmod(descriptor, 0600)) { result = -errno; close(descriptor); return result; }
		input = fdopen(descriptor, "r");
		if (!input) { result = -errno; close(descriptor); return result; }
	}
	if (input) {
		while (fgets(line, sizeof(line), input)) {
			char *p = line;
			if (!strchr(line, '\n') && !feof(input)) {
				int ch;
				while ((ch = fgetc(input)) != '\n' && ch != EOF) {}
				continue;
			}
			while (*p == ' ' || *p == '\t') p++;
			p[strcspn(p, "\r\n")] = 0;
			if (!strncmp(p, "SN=", 3) && !zx_hex(p + 3, bytes, 8)) strcpy(serial, p + 3);
			if (!strncmp(p, "REGID=", 6) && !zx_hex(p + 6, bytes, 36)) strcpy(registration, p + 6);
		}
		result = ferror(input) ? -EIO : 0;
		fclose(input);
		if (result) return result;
	}
	if (snprintf(temporary, sizeof(temporary), "%s.XXXXXX", destination) >= (int)sizeof(temporary)) return -ENAMETOOLONG;
	descriptor = mkstemp(temporary);
	if (descriptor < 0) return -errno;
	output = fdopen(descriptor, "w");
	if (!output) { result = -errno; close(descriptor); unlink(temporary); return result; }
	if (fprintf(output, "config pon 'pon'\n\toption enabled '%d'\n\toption pon_mode 'xgpon'\n"
		"\toption mode 'xgpon'\n\toption oam_mode 'auto'\n\toption ctc_version '30'\n"
		"\toption serial_number '%s'\n\toption registration_id_format 'hex'\n"
		"\toption registration_id '%s'\n\toption omcc_version '0xb0'\n"
		"\toption disable_enhanced_security '0'\n", serial[0] && registration[0] ? 1 : 0,
		serial, registration) < 0 || fflush(output) || fsync(descriptor)) result = -EIO;
	if (fclose(output) && !result) result = -EIO;
	/* link() publishes atomically without overwriting a concurrently created config. */
	if (!result && link(temporary, destination) && errno != EEXIST) result = -errno;
	unlink(temporary);
	memset(bytes, 0, sizeof(bytes));
	memset(registration, 0, sizeof(registration));
	return result;
}

#ifndef ZX_CONFIG_STANDALONE
#include <uci.h>
static const char *option(struct uci_context *ctx, struct uci_section *section, const char *key)
{
	return uci_lookup_option_string(ctx, section, key);
}

static int uci_is_true(const char *value)
{
	return value && (!strcmp(value, "1") || !strcmp(value, "true") ||
			 !strcmp(value, "TRUE") || !strcmp(value, "yes") ||
			 !strcmp(value, "YES") || !strcmp(value, "on") ||
			 !strcmp(value, "ON"));
}

static int read_network_eth0_mac(struct uci_context *ctx, uint8_t output[6], int *found)
{
	struct uci_package *net_pkg = NULL;
	struct uci_element *e;
	int result = 0;

	*found = 0;
	if (uci_load(ctx, "network", &net_pkg) != UCI_OK || !net_pkg)
		return 0;

	/* Prefer explicit config device (name='eth0') macaddr. */
	uci_foreach_element(&net_pkg->sections, e) {
		struct uci_section *s = uci_to_section(e);
		const char *name, *mac;

		if (!s->type || strcmp(s->type, "device"))
			continue;
		name = option(ctx, s, "name");
		if (!name || strcmp(name, "eth0"))
			continue;
		mac = option(ctx, s, "macaddr");
		if (!mac || !mac[0])
			continue;
		if (zx_mac_address(mac, output) || !zx_mac_is_valid_unicast(output)) {
			result = -EINVAL;
			goto out;
		}
		*found = 1;
		goto out;
	}

	/* Fallback to an enabled config interface directly referencing eth0. */
	uci_foreach_element(&net_pkg->sections, e) {
		struct uci_section *s = uci_to_section(e);
		const char *dev, *mac;

		if (!s->type || strcmp(s->type, "interface"))
			continue;
		if (uci_is_true(option(ctx, s, "disabled")))
			continue;
		dev = option(ctx, s, "device");
		if (!dev || !dev[0])
			dev = option(ctx, s, "ifname");
		if (!dev || strcmp(dev, "eth0"))
			continue;
		mac = option(ctx, s, "macaddr");
		if (!mac || !mac[0])
			continue;
		if (zx_mac_address(mac, output) || !zx_mac_is_valid_unicast(output)) {
			result = -EINVAL;
			goto out;
		}
		*found = 1;
		goto out;
	}

out:
	uci_unload(ctx, net_pkg);
	return result;
}

static int read_sysfs_eth0_mac(uint8_t output[6])
{
	FILE *fp = fopen("/sys/class/net/eth0/address", "r");
	char line[64];
	size_t len;

	if (!fp)
		return 0;
	if (!fgets(line, sizeof(line), fp)) {
		fclose(fp);
		return 0;
	}
	fclose(fp);
	len = strlen(line);
	while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r' ||
			   line[len - 1] == ' ' || line[len - 1] == '\t'))
		line[--len] = '\0';
	if (zx_mac_address(line, output) || !zx_mac_is_valid_unicast(output))
		return 0;
	return 1;
}

int zx_config_load(struct zx_config *config, const char *directory)
{
	struct uci_context *ctx = uci_alloc_context();
	struct uci_package *package = NULL;
	struct uci_section *section;
	const char *value, *mode_val;
	int result = -EINVAL;
	int net_mac_found = 0;
	memset(config, 0, sizeof(*config));
	if (!ctx) return -ENOMEM;
	if (uci_set_confdir(ctx, directory) != UCI_OK) goto done;
	if (uci_load(ctx, "pon", &package) != UCI_OK || !(section = uci_lookup_section(ctx, package, "pon"))) goto done;
	if (strcmp(section->type, "pon")) goto done;
	value = option(ctx, section, "enabled");
	if (value && strcmp(value, "0") && strcmp(value, "1")) goto done;
	config->enabled = value && !strcmp(value, "1");

	mode_val = option(ctx, section, "pon_mode");
	if (!mode_val || !mode_val[0])
		mode_val = option(ctx, section, "mode");
	if (zx_pon_mode(mode_val, &config->pon_mode)) goto done;
	config->identity.pon_mode = config->pon_mode;

	value = option(ctx, section, "vendor_id");
	if (zx_vendor(value && value[0] ? value : "OWRT", config->vendor)) goto done;

	if (read_network_eth0_mac(ctx, config->identity.mac_address, &net_mac_found))
		goto done;
	if (net_mac_found) {
		config->has_mac = 1;
	} else {
		value = option(ctx, section, "mac_address");
		if (value && value[0]) {
			if (zx_mac_address(value, config->identity.mac_address) ||
			    !zx_mac_is_valid_unicast(config->identity.mac_address))
				goto done;
			config->has_mac = 1;
		} else if (read_sysfs_eth0_mac(config->identity.mac_address)) {
			config->has_mac = 1;
		}
	}

	value = option(ctx, section, "serial_number");
	if (value && value[0]) {
		if (zx_serial(value, config->identity.serial)) goto done;
		config->has_identity = 1;
	} else if (config->has_mac) {
		/* No serial number of its own: derive from vendor id + last 4 bytes of MAC. */
		if (zx_onu_serial(NULL, config->vendor, config->identity.mac_address,
				  config->identity.serial)) goto done;
		config->has_identity = 1;
	}

	if (zx_registration(option(ctx, section, "registration_id"),
			    option(ctx, section, "registration_id_format"),
			    config->regid)) goto done;
	if (zx_gpon_password(option(ctx, section, "gpon_password"),
			     config->identity.gpon_password)) goto done;

	config->identity.omcc_version = 0xb0;
	value = option(ctx, section, "omcc_version");
	if (value && value[0] && strcmp(value, "0xb0") && strcmp(value, "0x86")) goto done;
	if (value && !strcmp(value, "0x86")) config->identity.omcc_version = 0x86;

	value = option(ctx, section, "disable_enhanced_security");
	if (value && strcmp(value, "0") && strcmp(value, "1")) goto done;
	config->identity.disable_enhanced_security = value && !strcmp(value, "1");

	value = option(ctx, section, "oam_mode");
	if (!value || !value[0] || !strcmp(value, "auto")) {
		if (zxpon_mode_is_ieee((enum zxpon_mode)config->pon_mode) ||
		    config->pon_mode == ZXPON_MODE_AUTO)
			config->oam_operator = ZXPON_OAM_OP_CTC;
		else
			config->oam_operator = ZXPON_OAM_OP_OFF;
	} else if (!strcmp(value, "off")) {
		config->oam_operator = ZXPON_OAM_OP_OFF;
	} else if (!strcmp(value, "ieee")) {
		config->oam_operator = ZXPON_OAM_OP_IEEE;
	} else if (!strcmp(value, "ctc")) {
		config->oam_operator = ZXPON_OAM_OP_CTC;
	} else {
		goto done;
	}
	config->identity.oam_operator = config->oam_operator;

	config->ctc_version = 0x30;
	value = option(ctx, section, "ctc_version");
	if (value && value[0]) {
		if (!strcmp(value, "30") || !strcmp(value, "0x30"))
			config->ctc_version = 0x30;
		else if (!strcmp(value, "21") || !strcmp(value, "0x21"))
			config->ctc_version = 0x21;
		else
			goto done;
	}
	config->identity.ctc_version = config->ctc_version;

#define FIELD(key, member, fallback) do { \
	value = option(ctx, section, key); \
	if (text_field(value && value[0] ? value : fallback, config->identity.member, sizeof(config->identity.member))) goto done; \
} while (0)
	FIELD("equipment_id", equipment, "SK-D840N");
	FIELD("hardware_version", hardware, "ZX279133");
	FIELD("software_version", software, "zxpon-1.0");
	FIELD("loid", loid, "");
	FIELD("loid_password", password, "");
	FIELD("operator_id", operator_id, "CTC");
#undef FIELD
	value = option(ctx, section, "omci_psk");
	if (value && value[0]) {
		if (zx_hex(value, config->identity.psk, 16)) goto done;
		config->identity.has_psk = 1;
	}
	result = 0;
done:
	uci_free_context(ctx);
	if (result) memset(config, 0, sizeof(*config));
	return result;
}
#endif
