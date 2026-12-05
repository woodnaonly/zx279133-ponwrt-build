/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef ZXPON_CONFIG_H
#define ZXPON_CONFIG_H
#include <stdint.h>
#include <zxpon-omci.h>
struct zx_config {
	struct omci_identity identity;
	uint8_t regid[36];
	uint8_t vendor[4];
	uint8_t pon_mode;
	uint8_t oam_operator;
	uint8_t ctc_version;
	int enabled, has_identity, has_mac;
};
int zx_hex(const char *text, uint8_t *output, unsigned int width);
int zx_serial(const char *text, uint8_t output[8]);
int zx_vendor(const char *text, uint8_t output[4]);
int zx_mac_address(const char *text, uint8_t output[6]);
int zx_mac_is_valid_unicast(const uint8_t mac[6]);
int zx_onu_serial(const char *serial, const uint8_t vendor[4], const uint8_t mac[6],
		  uint8_t output[8]);
int zx_registration(const char *text, const char *format, uint8_t output[36]);
int zx_gpon_password(const char *text, uint8_t output[10]);
int zx_pon_mode(const char *text, uint8_t *output);
int zx_migrate(const char *destination, const char *legacy);
int zx_config_load(struct zx_config *config, const char *directory);
#endif
