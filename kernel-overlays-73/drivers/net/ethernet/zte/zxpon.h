#ifndef ZXPON_H
#define ZXPON_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdint.h>
#endif

/* genl "zxpon" numbers shared with the userspace daemon. */
#define ZXPON_A_STATE		1
#define ZXPON_A_SN		2
#define ZXPON_A_REGID		3
#define ZXPON_A_ALLOC		4
#define ZXPON_A_GEM		5
#define ZXPON_A_OMCC		6
#define ZXPON_A_KEY		7
#define ZXPON_A_OMCI_FRAME	8
#define ZXPON_A_MODE		9
#define ZXPON_A_ACTIVE_MODE	10
#define ZXPON_A_CHIP_CAPS	11
#define ZXPON_A_BOSA_CAPS	12
#define ZXPON_A_OAM_FRAME	13
#define ZXPON_A_OMCI_EXT_FRAME	14
#define ZXPON_A_GPON_PWD	15
#define ZXPON_A_ONU_MAC		16
#define ZXPON_A_MAX		17

#define ZXPON_CMD_GET_STATE	1
#define ZXPON_CMD_SET_IDENTITY	2
#define ZXPON_CMD_ADD_TCONT	3
#define ZXPON_CMD_ADD_GEM	4
#define ZXPON_CMD_MAP_GEM	5
#define ZXPON_CMD_SET_KEY	6
#define ZXPON_CMD_OMCI_TX	7
#define ZXPON_CMD_SET_MODE	8
#define ZXPON_CMD_GET_CAPS	9
#define ZXPON_CMD_OAM_TX	10
#define ZXPON_CMD_MAX		11

/* Multi-protocol PON physical/link modes supported by ZX279133 silicon. */
enum zxpon_mode {
	ZXPON_MODE_AUTO = 0,
	ZXPON_MODE_GPON = 1,
	ZXPON_MODE_XGPON = 2,
	ZXPON_MODE_XGSPON = 3,
	ZXPON_MODE_EPON = 4,
	ZXPON_MODE_10GEPON_ASYM = 5,
	ZXPON_MODE_10GEPON_SYM = 6,
	ZXPON_MODE_MAX = 7
};

#define ZXPON_CAP_GPON		(1U << ZXPON_MODE_GPON)
#define ZXPON_CAP_XGPON		(1U << ZXPON_MODE_XGPON)
#define ZXPON_CAP_XGSPON	(1U << ZXPON_MODE_XGSPON)
#define ZXPON_CAP_EPON		(1U << ZXPON_MODE_EPON)
#define ZXPON_CAP_10GEPON_ASYM	(1U << ZXPON_MODE_10GEPON_ASYM)
#define ZXPON_CAP_10GEPON_SYM	(1U << ZXPON_MODE_10GEPON_SYM)
#define ZXPON_CAP_ALL_CHIP	(ZXPON_CAP_GPON | ZXPON_CAP_XGPON | \
				 ZXPON_CAP_XGSPON | ZXPON_CAP_EPON | \
				 ZXPON_CAP_10GEPON_ASYM | ZXPON_CAP_10GEPON_SYM)

static inline const char *zxpon_mode_name(enum zxpon_mode mode)
{
	switch (mode) {
	case ZXPON_MODE_AUTO:		return "auto";
	case ZXPON_MODE_GPON:		return "gpon";
	case ZXPON_MODE_XGPON:		return "xgpon";
	case ZXPON_MODE_XGSPON:		return "xgspon";
	case ZXPON_MODE_EPON:		return "epon";
	case ZXPON_MODE_10GEPON_ASYM:	return "10gepon_asym";
	case ZXPON_MODE_10GEPON_SYM:	return "10gepon_sym";
	default:			return "unknown";
	}
}

static inline int zxpon_mode_is_ieee(enum zxpon_mode mode)
{
	return mode == ZXPON_MODE_EPON ||
	       mode == ZXPON_MODE_10GEPON_ASYM ||
	       mode == ZXPON_MODE_10GEPON_SYM;
}

static inline int zxpon_mode_is_itu(enum zxpon_mode mode)
{
	return mode == ZXPON_MODE_GPON ||
	       mode == ZXPON_MODE_XGPON ||
	       mode == ZXPON_MODE_XGSPON;
}

/* XG-PON activation (G.987.3) and the small G.988 MIB this ONU answers.
 * Hardware PON MAC registers (0x17000000) are not programmed here yet.
 */

enum zxpon_state {
	ZXPON_O1 = 1,
	ZXPON_O23 = 23,
	ZXPON_O4 = 4,
	ZXPON_O5 = 5,
	ZXPON_O6 = 6,
	ZXPON_O7 = 7
};

#define ZXPON_DS_BURST_PROFILE		0x01
#define ZXPON_DS_ASSIGN_ONUID		0x03
#define ZXPON_DS_RANGING_TIME		0x04
#define ZXPON_DS_DEACTIVATE		0x05
#define ZXPON_DS_DISABLE_SN		0x06
#define ZXPON_DS_REQUEST_REG		0x09
#define ZXPON_DS_ASSIGN_ALLOCID		0x0a
#define ZXPON_DS_KEY_CONTROL		0x0d

#define ZXPON_US_SERIAL_NUMBER		0x01
#define ZXPON_US_REGISTRATION		0x02
#define ZXPON_US_KEY_REPORT		0x05
#define ZXPON_US_ACK			0x09

#define ZXPON_PLOAM_LEN			48
#define ZXPON_OMCI_LEN			48
#define ZXPON_OMCI_EXT_MIN_LEN		14
#define ZXPON_OMCI_EXT_MAX_LEN		1980
#define ZXPON_OAM_MIN_LEN		60
#define ZXPON_OAM_MAX_LEN		1518
#define ZXPON_SN_LEN			8
#define ZXPON_REGID_LEN			36
#define ZXPON_GPON_PWD_LEN		10
#define ZXPON_MAC_LEN			6
#define ZXPON_KEY_LEN			16
#define ZXPON_BCAST_ONUID		0x03ff
#define ZXPON_ALLOC_F_OMCC		0x01

#define ZXPON_PLOAM_Q			8
#define ZXPON_OMCI_Q			32
#define ZXPON_ME_MAX			24

struct zxpon_me {
	uint16_t class_id;
	uint16_t inst;
	uint8_t used;
	uint8_t builtin;
	uint16_t gem_port;
	uint16_t gem_ctp;
	uint8_t vlan_op;
	uint16_t vlan_tci;
};

struct zxpon {
	enum zxpon_state state;
	uint8_t sn[ZXPON_SN_LEN];
	uint8_t regid[ZXPON_REGID_LEN];
	int has_identity;
	int los;
	int lods;
	uint16_t onu_id;
	uint32_t to1_ms;
	uint32_t to2_ms;
	uint16_t omcc_gem;
	int omcc_valid;
	uint16_t data_gem;
	int data_valid;
	uint8_t key[ZXPON_KEY_LEN];
	int key_valid;
	uint8_t ploam_tx[ZXPON_PLOAM_Q][ZXPON_PLOAM_LEN];
	int ploam_tx_n;
	uint8_t omci_tx[ZXPON_OMCI_Q][ZXPON_OMCI_LEN];
	int omci_tx_n;
	struct zxpon_me me[ZXPON_ME_MAX];
	int me_n;
	uint8_t vlan_op;
	uint16_t vlan_tci;
};

void zxpon_init(struct zxpon *z);
void zxpon_set_identity(struct zxpon *z, const uint8_t sn[ZXPON_SN_LEN],
			const uint8_t regid[ZXPON_REGID_LEN]);
void zxpon_set_los(struct zxpon *z, int light_absent);
void zxpon_set_lods(struct zxpon *z, int lost);
void zxpon_tick(struct zxpon *z, uint32_t ms);
int zxpon_rx_ploam(struct zxpon *z, const uint8_t frame[ZXPON_PLOAM_LEN]);
int zxpon_rx_omci(struct zxpon *z, const uint8_t frame[ZXPON_OMCI_LEN]);
enum zxpon_state zxpon_state(const struct zxpon *z);
const char *zxpon_state_name(const struct zxpon *z);
int zxpon_take_ploam(struct zxpon *z, uint8_t out[ZXPON_PLOAM_LEN]);
int zxpon_take_omci(struct zxpon *z, uint8_t out[ZXPON_OMCI_LEN]);
int zxpon_ploam_pending(const struct zxpon *z);
int zxpon_data_gem(const struct zxpon *z, uint16_t *gem);
int zxpon_omcc_gem(const struct zxpon *z, uint16_t *gem);
int zxpon_map_gem(struct zxpon *z, uint16_t gem);
int zxpon_add_tcont(struct zxpon *z, uint16_t alloc_id, int omcc, uint16_t gem);
int zxpon_set_key(struct zxpon *z, const uint8_t key[ZXPON_KEY_LEN]);
void zxpon_ploam_seal(uint8_t frame[ZXPON_PLOAM_LEN]);
int zxpon_ploam_mic_ok(const uint8_t frame[ZXPON_PLOAM_LEN]);
void zxpon_cmac(const uint8_t key[ZXPON_KEY_LEN], const uint8_t *msg,
		uint32_t len, uint8_t mac[ZXPON_KEY_LEN]);
uint32_t zxpon_crc32(const uint8_t *buf, uint32_t len);
int zxpon_vlan(const struct zxpon *z, const uint8_t *in, uint32_t in_len,
	       uint8_t *out, uint32_t out_cap, uint32_t *out_len);

#endif
