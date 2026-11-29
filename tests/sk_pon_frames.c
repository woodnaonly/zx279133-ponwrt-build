/* SPDX-License-Identifier: GPL-2.0-only */
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "zxpon-backend.h"

int main(void)
{
	struct omci_identity identity = {.serial = {'T','E','S','T',1,2,3,4}};
	struct omci_agent *agent = zxpon_omci_new(&identity);
	uint8_t frame[2049] = {0}, response[2048], paths[65536];
	assert(agent);
	for (size_t i = 0; i < 2049; i++) {
		memset(response, 0xa5, sizeof(response));
		assert(zx_backend_dispatch(agent, frame, i, response) < 0);
		assert(response[0] == 0xa5);
	}
	/* Baseline GET ONU-G serial, exact TCI and no fabricated missing-node status. */
	const uint8_t get[44] = {0x12,0x34,0x49,0x0a,0x01,0x00,0,0,0x20,0, [43] = 0x28};
	assert(zx_backend_dispatch(agent, get, sizeof(get), response) > 0);
	assert(response[0] == 0x12 && response[1] == 0x34 && response[2] == 0x29 && !response[8]);
	assert(!memcmp(response + 11, identity.serial, 8));
	memcpy(frame, get, sizeof(get)); frame[43] = 0;
	assert(zx_backend_dispatch(agent, frame, 44, response) == -EBADMSG);
	frame[43] = 0x28; frame[2] = 0x29;
	assert(zx_backend_dispatch(agent, frame, 44, response) == -EBADMSG);
	/* Empty graph has no side effects; unsupported hardware graph is rejected. */
	int length = zxpon_omci_paths(agent, paths);
	assert(length == 12 && !zx_backend_apply(NULL, paths, (size_t)length));
	paths[2] = 1;
	assert(zx_backend_apply(NULL, paths, (size_t)length) == -EOPNOTSUPP);
	assert(zx_backend_apply(NULL, paths, 0) == -EOPNOTSUPP);
	/* A disconnected GEM is not an excuse to ACK a hardware mutation. */
	uint8_t create[44] = {0,2,0x44,0x0a,1,0x0c,0,1, [43] = 0x28};
	assert(zx_backend_dispatch(agent, create, sizeof(create), response) == 44);
	assert(response[8] == 2);
	uint8_t find[44] = {0,3,0x49,0x0a,1,0x0c,0,1,0x80,0, [43] = 0x28};
	assert(zx_backend_dispatch(agent, find, sizeof(find), response) == 44);
	assert(response[8] == 5); /* No instance was committed. */
	zxpon_omci_free(agent);

	/* Also verify the exact IEEE 802.3ah + CTC 3.0 OAM FFI sequence used by zxpond --self-test. */
	{
		struct omci_identity oam_id = {0};
		struct oam_agent *oam;
		struct oam_status st = {0};
		uint8_t rx[128] = {0}, tx[1518] = {0};
		int n;

		memcpy(oam_id.serial, "HWTC1234", 8);
		memcpy(oam_id.equipment, "SK-D840N", 8);
		memcpy(oam_id.hardware, "ZX279133", 8);
		memcpy(oam_id.software, "zxpon-1.0", 9);
		memcpy(oam_id.loid, "SELFTESTLOID", 12);
		memcpy(oam_id.password, "PASS1234", 8);
		memcpy(oam_id.operator_id, "CTC", 3);
		oam_id.mac_address[0] = 0xd0; oam_id.mac_address[1] = 0x45;
		oam_id.mac_address[2] = 0x8d; oam_id.mac_address[3] = 0x84;
		oam_id.mac_address[4] = 0x09; oam_id.mac_address[5] = 0x00;
		oam_id.pon_mode = 5;
		oam_id.oam_operator = ZXPON_OAM_OP_CTC;
		oam_id.ctc_version = 0x30;

		oam = zxpon_oam_new(&oam_id);
		assert(oam);
		rx[0] = 0x01; rx[1] = 0x80; rx[2] = 0xc2; rx[5] = 0x02;
		rx[6] = 0x00; rx[7] = 0x11; rx[8] = 0x22; rx[9] = 0x33; rx[10] = 0x44; rx[11] = 0x55;
		rx[12] = 0x88; rx[13] = 0x09; rx[14] = 0x03; rx[15] = 0x00; rx[16] = 0x50; rx[17] = 0x00;
		rx[18] = 0x01; rx[19] = 16; rx[20] = 0x01; rx[22] = 0x01; rx[24] = 0x09; rx[25] = 0x05; rx[26] = 0xdc;
		rx[34] = 0xfe; rx[35] = 15;
		rx[36] = 0x11; rx[37] = 0x11; rx[38] = 0x11; rx[39] = 0x01; rx[40] = 0x00;
		rx[41] = 0x11; rx[42] = 0x11; rx[43] = 0x11; rx[44] = 0x21;
		rx[45] = 0x11; rx[46] = 0x11; rx[47] = 0x11; rx[48] = 0x30;
		n = zxpon_oam_dispatch(oam, rx, 60, tx, sizeof(tx));
		assert(n >= 60);

		memset(rx + 34, 0, 26);
		rx[34] = 0xfe; rx[35] = 7;
		rx[36] = 0x11; rx[37] = 0x11; rx[38] = 0x11; rx[39] = 0x01; rx[40] = 0x30;
		n = zxpon_oam_dispatch(oam, rx, 60, tx, sizeof(tx));
		assert(n >= 60);

		memset(rx + 17, 0, 43);
		rx[17] = 0xfe; rx[18] = 0x11; rx[19] = 0x11; rx[20] = 0x11;
		rx[21] = 0x05; rx[22] = 0x01; rx[23] = 0x00; rx[24] = 0x01; rx[25] = 0x01;
		n = zxpon_oam_dispatch(oam, rx, 60, tx, sizeof(tx));
		assert(n >= 60);

		rx[22] = 0x03; rx[24] = 0x00; rx[25] = 0x00;
		n = zxpon_oam_dispatch(oam, rx, 60, tx, sizeof(tx));
		assert(n == 0);

		n = zxpon_oam_tick(oam, tx, sizeof(tx));
		assert(n == 60);

		zxpon_oam_status(oam, &st);
		assert(st.enabled && st.ctc_enabled && st.ctc_version == 0x30);
		assert(st.discovery_state == ZXPON_OAM_DISC_OPERATIONAL);
		assert(st.auth_state == ZXPON_OAM_AUTH_AUTHENTICATED);
		zxpon_oam_free(oam);
	}

	puts("PASS: baseline GET, 2049 malformed/oversize frames, fail-closed hardware boundary, and IEEE/CTC 3.0 OAM FFI");
	return 0;
}
