/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef ZXPON_OMCI_H
#define ZXPON_OMCI_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ZXPON_OAM_OP_OFF   0
#define ZXPON_OAM_OP_IEEE  1
#define ZXPON_OAM_OP_CTC   2

#define ZXPON_OAM_DISC_PASSIVE_WAIT 0
#define ZXPON_OAM_DISC_OFFERED      1
#define ZXPON_OAM_DISC_OPERATIONAL  2

#define ZXPON_OAM_AUTH_NOT_REQUESTED 0
#define ZXPON_OAM_AUTH_REQUESTED     1
#define ZXPON_OAM_AUTH_AUTHENTICATED 2
#define ZXPON_OAM_AUTH_FAILED        3

struct omci_identity {
	uint8_t serial[8], equipment[20], hardware[14], software[14];
	uint8_t loid[24], password[12], operator_id[4];
	uint8_t psk[16], has_psk;
	uint8_t omcc_version, disable_enhanced_security;
	uint8_t pon_mode;
	uint8_t gpon_password[10];
	uint8_t mac_address[6];
	uint8_t oam_operator;
	uint8_t ctc_version;
};

struct oam_status {
	uint8_t enabled;
	uint8_t ctc_enabled;
	uint8_t ctc_version;
	uint8_t discovery_state;
	uint8_t auth_state;
	uint8_t auth_failure;
	uint8_t vlan_mode;
	uint8_t reserved;
	uint64_t rx_frames;
	uint64_t tx_frames;
	uint64_t info_rx;
	uint64_t event_rx;
	uint64_t ctc_get_rx;
	uint64_t ctc_set_rx;
	uint64_t ctc_unsupported;
};

struct omci_agent;
struct oam_agent;

uint8_t zxpon_omci_led_auth(const struct omci_agent *agent);
struct omci_agent *zxpon_omci_new(const struct omci_identity *identity);
void zxpon_omci_free(struct omci_agent *agent);
int zxpon_omci_dispatch(struct omci_agent *agent, const uint8_t *data, size_t length, uint8_t *output, int backend_result);
int zxpon_omci_dispatch_apply(struct omci_agent *agent, const uint8_t *data, size_t length,
	uint8_t *output, int *backend_result,
	int (*apply)(void *context, const uint8_t *paths, size_t length), void *context);
int zxpon_omci_broadcast(const struct omci_agent *agent, const uint8_t *data, size_t length, uint8_t row[18]);
int zxpon_omci_paths(struct omci_agent *agent, uint8_t *output);
int zxpon_omci_session_key(struct omci_agent *agent, uint8_t *output);
void zxpon_omci_key_complete(struct omci_agent *agent, bool installed);
int zxpon_omci_notification(struct omci_agent *agent, uint8_t *output);
void zxpon_omci_epoch(struct omci_agent *agent);

struct oam_agent *zxpon_oam_new(const struct omci_identity *identity);
void zxpon_oam_free(struct oam_agent *agent);
void zxpon_oam_reset(struct oam_agent *agent);
int zxpon_oam_dispatch(struct oam_agent *agent, const uint8_t *rx, size_t rx_len,
	uint8_t *tx, size_t tx_cap);
int zxpon_oam_tick(struct oam_agent *agent, uint8_t *tx, size_t tx_cap);
void zxpon_oam_status(const struct oam_agent *agent, struct oam_status *out);
#endif
