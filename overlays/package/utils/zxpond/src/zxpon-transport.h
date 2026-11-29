/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef ZXPON_TRANSPORT_H
#define ZXPON_TRANSPORT_H
#include <stddef.h>
#include <stdint.h>
/* Sends an already sealed baseline/extended OMCI PDU. A zero result is an IDM
 * completion ACK, never an OLT acceptance or registration result.
 */
int zx_transport_send(const uint8_t *frame, size_t length);
int zx_transport_send_oam(const uint8_t *frame, size_t length);
int zx_transport_set_mode(uint8_t mode);
int zx_transport_get_caps(uint8_t *configured_mode, uint8_t *active_mode,
			  uint32_t *chip_caps, uint32_t *bosa_caps);
int zx_genl_command(unsigned int command, const void *attributes, size_t length);
#endif
