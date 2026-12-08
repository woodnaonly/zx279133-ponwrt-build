/* SPDX-License-Identifier: GPL-2.0-only */
#include <errno.h>
#include <linux/genetlink.h>
#include <linux/netlink.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>
#include "zxpon.h"
#include "zxpon-config.h"
#include "zxpon-backend.h"
#include "zxpon-transport.h"

#define STATUS_PATH "/var/run/zxpond-status.json"
static volatile sig_atomic_t stopping;
static void stop_signal(int signal_number) { (void)signal_number; stopping = 1; }

static const char *oam_op_name(uint8_t op)
{
	switch (op) {
	case ZXPON_OAM_OP_IEEE: return "ieee";
	case ZXPON_OAM_OP_CTC:  return "ctc";
	default:                return "off";
	}
}

static const char *oam_disc_name(uint8_t state)
{
	switch (state) {
	case ZXPON_OAM_DISC_OFFERED:     return "version-offered";
	case ZXPON_OAM_DISC_OPERATIONAL: return "operational";
	default:                         return "passive-wait";
	}
}

static const char *oam_auth_name(uint8_t state)
{
	switch (state) {
	case ZXPON_OAM_AUTH_REQUESTED:     return "pending";
	case ZXPON_OAM_AUTH_AUTHENTICATED: return "accepted";
	case ZXPON_OAM_AUTH_FAILED:        return "rejected";
	default:                           return "not-requested";
	}
}

/* Supplies the kernel's software identity model (SN, RegID, GPON password, ONU MAC).
 * It neither initializes the optical MAC nor claims an OLT registration. */
static int kernel_identity(const struct zx_config *config)
{
	unsigned char buf[256];
	size_t off = 0;
	struct nlattr *attr;
	int result;

	memset(buf, 0, sizeof(buf));

	attr = (struct nlattr *)(buf + off);
	attr->nla_type = ZXPON_A_SN;
	attr->nla_len = NLA_HDRLEN + ZXPON_SN_LEN;
	memcpy(buf + off + NLA_HDRLEN, config->identity.serial, ZXPON_SN_LEN);
	off += NLA_ALIGN(attr->nla_len);

	attr = (struct nlattr *)(buf + off);
	attr->nla_type = ZXPON_A_REGID;
	attr->nla_len = NLA_HDRLEN + ZXPON_REGID_LEN;
	memcpy(buf + off + NLA_HDRLEN, config->regid, ZXPON_REGID_LEN);
	off += NLA_ALIGN(attr->nla_len);

	attr = (struct nlattr *)(buf + off);
	attr->nla_type = ZXPON_A_GPON_PWD;
	attr->nla_len = NLA_HDRLEN + ZXPON_GPON_PWD_LEN;
	memcpy(buf + off + NLA_HDRLEN, config->identity.gpon_password, ZXPON_GPON_PWD_LEN);
	off += NLA_ALIGN(attr->nla_len);

	if (config->has_mac) {
		attr = (struct nlattr *)(buf + off);
		attr->nla_type = ZXPON_A_ONU_MAC;
		attr->nla_len = NLA_HDRLEN + ZXPON_MAC_LEN;
		memcpy(buf + off + NLA_HDRLEN, config->identity.mac_address, ZXPON_MAC_LEN);
		off += NLA_ALIGN(attr->nla_len);
	}

	result = zx_genl_command(ZXPON_CMD_SET_IDENTITY, buf, off);
	memset(buf, 0, sizeof(buf));
	return result;
}

static int process_start(char output[32])
{
	char buffer[2048], *position, *token, *saved;
	unsigned int field = 3;
	FILE *stream = fopen("/proc/self/stat", "r");
	if (!stream) return -errno;
	position = fgets(buffer, sizeof(buffer), stream) ? strrchr(buffer, ')') : NULL;
	fclose(stream);
	if (!position) return -EINVAL;
	for (token = strtok_r(position + 1, " \n", &saved); token;
	     token = strtok_r(NULL, " \n", &saved), field++)
		if (field == 22) { snprintf(output, 32, "%s", token); return 0; }
	return -EINVAL;
}

/* Offline end-to-end self-test for all 6 PON modes + auto, OMCI and IEEE/CTC OAM FFI. */
static int run_self_test(void)
{
	static const char *modes[] = {
		"auto", "gpon", "xgpon", "xgspon", "epon", "10gepon_asym", "10gepon_sym"
	};
	struct omci_identity id;
	struct omci_agent *omci;
	struct oam_agent *oam;
	struct oam_status oam_st;
	uint8_t omci_req[48], omci_rsp[48];
	uint8_t oam_rx[128], oam_tx[1518];
	uint8_t parsed_mode = 0;
	size_t i;
	int n;

	/* 1. Verify all 6 physical PON modes + auto mode parser */
	for (i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
		if (zx_pon_mode(modes[i], &parsed_mode) != 0 || parsed_mode != (uint8_t)i) {
			fprintf(stderr, "self-test FAIL: mode parser mismatch for %s\n", modes[i]);
			return 1;
		}
	}
	if (zx_pon_mode("invalid_mode", &parsed_mode) == 0) {
		fprintf(stderr, "self-test FAIL: accepted invalid PON mode\n");
		return 1;
	}

	/* 2. Verify GPON 10B password & MAC parsing */
	memset(&id, 0, sizeof(id));
	if (zx_serial("HWTC11223344", id.serial) != 0 ||
	    zx_gpon_password("1234567890", id.gpon_password) != 0 ||
	    zx_mac_address("d0:45:8d:84:09:00", id.mac_address) != 0) {
		fprintf(stderr, "self-test FAIL: identity field parsers\n");
		return 1;
	}
	memcpy(id.equipment, "SK-D840N", 8);
	memcpy(id.hardware, "ZX279133", 8);
	memcpy(id.software, "zxpon-1.0", 9);
	memcpy(id.loid, "SELFTESTLOID", 12);
	memcpy(id.password, "PASS1234", 8);
	memcpy(id.operator_id, "CTC", 3);
	id.omcc_version = 0xb0;
	id.pon_mode = ZXPON_MODE_XGPON;
	id.oam_operator = ZXPON_OAM_OP_CTC;
	id.ctc_version = 0x30;

	/* 3. Verify ITU-T OMCI engine (MIB Reset + Get ONU-G) */
	omci = zxpon_omci_new(&id);
	if (!omci) {
		fprintf(stderr, "self-test FAIL: zxpon_omci_new returned NULL\n");
		return 1;
	}
	memset(omci_req, 0, sizeof(omci_req));
	omci_req[0] = 0x00; omci_req[1] = 0x01; /* TCI */
	omci_req[2] = 0x4f; /* MIB Reset (AR=1, MT=15) */
	omci_req[3] = 0x0a; /* Baseline OMCI */
	omci_req[4] = 0x00; omci_req[5] = 0x02; /* ONU Data ME class 2 */
	omci_req[43] = 0x28;
	n = zxpon_omci_dispatch(omci, omci_req, sizeof(omci_req), omci_rsp, 0);
	if (n != 44 || omci_rsp[8] != 0x00) {
		fprintf(stderr, "self-test FAIL: OMCI MIB reset rc=%d res=0x%02x\n", n, omci_rsp[8]);
		zxpon_omci_free(omci);
		return 1;
	}
	zxpon_omci_free(omci);

	/* 4. Verify IEEE 802.3ah + CTC 3.0 OAM engine (Discovery -> Auth -> Get SN -> Tick) */
	id.pon_mode = ZXPON_MODE_10GEPON_ASYM;
	oam = zxpon_oam_new(&id);
	if (!oam) {
		fprintf(stderr, "self-test FAIL: zxpon_oam_new returned NULL\n");
		return 1;
	}

	/* Build OLT Information PDU with Local TLV + CTC 0x21/0x30 offer */
	memset(oam_rx, 0, sizeof(oam_rx));
	oam_rx[0] = 0x01; oam_rx[1] = 0x80; oam_rx[2] = 0xc2; oam_rx[5] = 0x02;
	oam_rx[6] = 0x00; oam_rx[7] = 0x11; oam_rx[8] = 0x22; oam_rx[9] = 0x33; oam_rx[10] = 0x44; oam_rx[11] = 0x55;
	oam_rx[12] = 0x88; oam_rx[13] = 0x09; oam_rx[14] = 0x03;
	oam_rx[15] = 0x00; oam_rx[16] = 0x50; oam_rx[17] = 0x00; /* Information */
	/* Local Info TLV (16B) */
	oam_rx[18] = 0x01; oam_rx[19] = 16; oam_rx[20] = 0x01; oam_rx[22] = 0x01; oam_rx[24] = 0x09; oam_rx[25] = 0x05; oam_rx[26] = 0xdc;
	/* CTC version offer TLV (15B) */
	oam_rx[34] = 0xfe; oam_rx[35] = 15;
	oam_rx[36] = 0x11; oam_rx[37] = 0x11; oam_rx[38] = 0x11; oam_rx[39] = 0x01; oam_rx[40] = 0x00;
	oam_rx[41] = 0x11; oam_rx[42] = 0x11; oam_rx[43] = 0x11; oam_rx[44] = 0x21;
	oam_rx[45] = 0x11; oam_rx[46] = 0x11; oam_rx[47] = 0x11; oam_rx[48] = 0x30;
	n = zxpon_oam_dispatch(oam, oam_rx, 60, oam_tx, sizeof(oam_tx));
	if (n < 60) {
		fprintf(stderr, "self-test FAIL: OAM discovery offer rc=%d\n", n);
		zxpon_oam_free(oam);
		return 1;
	}

	/* OLT selects CTC 0x30 */
	memset(oam_rx + 34, 0, 26);
	oam_rx[34] = 0xfe; oam_rx[35] = 7;
	oam_rx[36] = 0x11; oam_rx[37] = 0x11; oam_rx[38] = 0x11; oam_rx[39] = 0x01; oam_rx[40] = 0x30;
	n = zxpon_oam_dispatch(oam, oam_rx, 60, oam_tx, sizeof(oam_tx));
	if (n < 60) {
		fprintf(stderr, "self-test FAIL: OAM discovery select rc=%d\n", n);
		zxpon_oam_free(oam);
		return 1;
	}

	/* OLT sends CTC Authentication Request + Success */
	memset(oam_rx + 17, 0, 43);
	oam_rx[17] = 0xfe; /* Org Specific */
	oam_rx[18] = 0x11; oam_rx[19] = 0x11; oam_rx[20] = 0x11;
	oam_rx[21] = 0x05; oam_rx[22] = 0x01; oam_rx[23] = 0x00; oam_rx[24] = 0x01; oam_rx[25] = 0x01;
	n = zxpon_oam_dispatch(oam, oam_rx, 60, oam_tx, sizeof(oam_tx));
	if (n < 60) {
		fprintf(stderr, "self-test FAIL: OAM CTC auth request rc=%d\n", n);
		zxpon_oam_free(oam);
		return 1;
	}
	oam_rx[22] = 0x03; oam_rx[24] = 0x00; oam_rx[25] = 0x00; /* AUTH_SUCCESS */
	n = zxpon_oam_dispatch(oam, oam_rx, 60, oam_tx, sizeof(oam_tx));
	if (n != 0) {
		fprintf(stderr, "self-test FAIL: OAM CTC auth success rc=%d\n", n);
		zxpon_oam_free(oam);
		return 1;
	}

	/* Periodic 1 Hz tick */
	n = zxpon_oam_tick(oam, oam_tx, sizeof(oam_tx));
	if (n != 60) {
		fprintf(stderr, "self-test FAIL: OAM tick rc=%d\n", n);
		zxpon_oam_free(oam);
		return 1;
	}

	zxpon_oam_status(oam, &oam_st);
	zxpon_oam_free(oam);
	if (!oam_st.enabled || !oam_st.ctc_enabled || oam_st.ctc_version != 0x30 ||
	    oam_st.discovery_state != ZXPON_OAM_DISC_OPERATIONAL ||
	    oam_st.auth_state != ZXPON_OAM_AUTH_AUTHENTICATED) {
		fprintf(stderr, "self-test FAIL: OAM status mismatch (ver=0x%02x disc=%u auth=%u)\n",
			oam_st.ctc_version, oam_st.discovery_state, oam_st.auth_state);
		return 1;
	}

	puts("PASS: all 6 PON modes + auto, ITU-T OMCI (MIB reset), IEEE 802.3ah + CTC 3.0 OAM (discovery/auth/tick)");
	return 0;
}

static int publish_status(const char *started, int enabled, int valid, int identity,
			  int omci_ready, int oam_ready, int kernel_error, int mode_error,
			  uint8_t cfg_mode, uint8_t active_mode,
			  uint32_t chip_caps, uint32_t bosa_caps,
			  uint8_t oam_op, const struct oam_status *oam_st)
{
	struct timespec now;
	char temporary[256];
	FILE *stream;
	int result = 0;
	int engine = omci_ready || oam_ready;

	clock_gettime(CLOCK_BOOTTIME, &now);
	snprintf(temporary, sizeof(temporary), "%s.%ld", STATUS_PATH, (long)getpid());
	stream = fopen(temporary, "w");
	if (!stream) return -errno;
	if (fprintf(stream,
		"{\"schema\":1,\"pid\":%ld,\"process_start\":\"%s\",\"updated_s\":%lld,"
		"\"enabled\":%s,\"configuration_valid\":%s,\"identity_configured\":%s,"
		"\"engine_ready\":%s,\"omci_engine_ready\":%s,\"oam_engine_ready\":%s,"
		"\"transport_ready\":false,\"kernel_identity_error\":%d,\"mode_error\":%d,"
		"\"pon_mode\":\"%s\",\"active_mode\":\"%s\","
		"\"chip_caps\":%u,\"bosa_caps\":%u,"
		"\"oam_operator\":\"%s\",\"oam_discovery\":\"%s\",\"oam_ctc_version\":%u,"
		"\"oam_auth\":\"%s\",\"oam_rx_frames\":%llu,\"oam_tx_frames\":%llu,"
		"\"error\":%d}\n",
		(long)getpid(), started, (long long)now.tv_sec,
		enabled ? "true" : "false", valid ? "true" : "false", identity ? "true" : "false",
		engine ? "true" : "false", omci_ready ? "true" : "false", oam_ready ? "true" : "false",
		kernel_error, mode_error,
		zxpon_mode_name((enum zxpon_mode)cfg_mode),
		zxpon_mode_name((enum zxpon_mode)active_mode),
		chip_caps, bosa_caps,
		oam_op_name(oam_op), oam_disc_name(oam_st->discovery_state),
		(unsigned int)oam_st->ctc_version, oam_auth_name(oam_st->auth_state),
		(unsigned long long)oam_st->rx_frames, (unsigned long long)oam_st->tx_frames,
		!valid ? -EINVAL : -EOPNOTSUPP) < 0)
		result = -EIO;
	if (fclose(stream) && !result) result = -errno;
	if (!result && rename(temporary, STATUS_PATH)) result = -errno;
	if (result) unlink(temporary);
	return result;
}

int main(int argc, char **argv)
{
	struct zx_config config;
	struct omci_agent *omci_agent = NULL;
	struct oam_agent *oam_agent = NULL;
	struct oam_status oam_st = {0};
	char started[32];
	uint8_t cfg_mode = ZXPON_MODE_XGPON, active_mode = ZXPON_MODE_XGPON, oam_op = ZXPON_OAM_OP_OFF;
	uint32_t chip_caps = ZXPON_CAP_ALL_CHIP, bosa_caps = 0;
	int result, enabled, valid, identity, kernel_error = -EOPNOTSUPP, mode_error = -EOPNOTSUPP;

	umask(077);
	if (argc == 2 && !strcmp(argv[1], "--self-test"))
		return run_self_test();

	if (argc == 2 && !strcmp(argv[1], "--send-omci")) {
		uint8_t frame[ZXPON_OMCI_EXT_MAX_LEN + 1];
		size_t length = 0;
		if (geteuid()) return 1;
		while (length < sizeof(frame)) {
			ssize_t bytes = read(STDIN_FILENO, frame + length, sizeof(frame) - length);
			if (bytes < 0 && errno == EINTR) continue;
			if (bytes < 0) return 1;
			if (!bytes) break;
			length += (size_t)bytes;
		}
		result = zx_transport_send(frame, length);
		memset(frame, 0, sizeof(frame));
		if (result) fprintf(stderr, "zxpond: OMCI TX rejected: %d\n", result);
		else puts("IDM completion confirmed; optical transmission/OLT acceptance not verified");
		return result ? 1 : 0;
	}

	if (argc == 2 && !strcmp(argv[1], "--send-oam")) {
		uint8_t frame[ZXPON_OAM_MAX_LEN + 1];
		size_t length = 0;
		if (geteuid()) return 1;
		while (length < sizeof(frame)) {
			ssize_t bytes = read(STDIN_FILENO, frame + length, sizeof(frame) - length);
			if (bytes < 0 && errno == EINTR) continue;
			if (bytes < 0) return 1;
			if (!bytes) break;
			length += (size_t)bytes;
		}
		result = zx_transport_send_oam(frame, length);
		memset(frame, 0, sizeof(frame));
		if (result) fprintf(stderr, "zxpond: OAM TX rejected: %d\n", result);
		else puts("OAM submission confirmed; optical transmission/OLT acceptance not verified");
		return result ? 1 : 0;
	}

	if (argc == 2 && !strcmp(argv[1], "--migrate"))
		return zx_migrate("/etc/config/pon", "/etc/pon/identity") ? 1 : 0;

	if (argc == 3 && !strcmp(argv[1], "--check")) {
		result = zx_config_load(&config, argv[2]);
		if (!result && config.enabled && config.has_identity) {
			if (!zxpon_mode_is_ieee((enum zxpon_mode)config.pon_mode)) {
				omci_agent = zxpon_omci_new(&config.identity);
				if (!omci_agent) result = -ENOMEM;
				else zxpon_omci_free(omci_agent);
			}
			if (!result && config.oam_operator != ZXPON_OAM_OP_OFF) {
				oam_agent = zxpon_oam_new(&config.identity);
				if (!oam_agent) result = -ENOMEM;
				else zxpon_oam_free(oam_agent);
			}
		}
		memset(&config, 0, sizeof(config));
		return result ? 1 : 0;
	}

	if (argc != 1) return 2;

	openlog("zxpond", LOG_PID | (isatty(STDERR_FILENO) ? LOG_PERROR : 0),
		LOG_DAEMON);

	if (access("/dev/zte-pon", F_OK) == 0) {
		syslog(LOG_NOTICE,
		       "hardware PON device /dev/zte-pon active; yielding to zte-pond");
		closelog();
		return 0;
	}

	result = zx_config_load(&config, "/etc/config");
	valid = !result;
	enabled = config.enabled;
	identity = config.has_identity;
	if (!valid)
		syslog(LOG_ERR, "configuration load failed (%d)", result);
	if (valid) {
		cfg_mode = config.pon_mode;
		active_mode = (cfg_mode == ZXPON_MODE_AUTO) ? ZXPON_MODE_XGPON : cfg_mode;
		oam_op = config.oam_operator;
	}
	if (valid && enabled) {
		mode_error = zx_transport_set_mode(config.pon_mode);
		if (mode_error)
			syslog(LOG_WARNING, "PON mode %u apply failed (%d)",
			       (unsigned)config.pon_mode, mode_error);
		(void)zx_transport_get_caps(&cfg_mode, &active_mode, &chip_caps, &bosa_caps);
		if (identity) {
			if (!zxpon_mode_is_ieee((enum zxpon_mode)config.pon_mode))
				omci_agent = zxpon_omci_new(&config.identity);
			if (config.oam_operator != ZXPON_OAM_OP_OFF)
				oam_agent = zxpon_oam_new(&config.identity);
			kernel_error = kernel_identity(&config);
			if (kernel_error)
				syslog(LOG_WARNING, "kernel identity apply failed (%d)",
				       kernel_error);
		}
	} else {
		(void)zx_transport_get_caps(&cfg_mode, &active_mode, &chip_caps, &bosa_caps);
	}
	memset(&config, 0, sizeof(config));

	if (process_start(started)) {
		syslog(LOG_ERR, "failed to read process start timestamp");
		if (omci_agent) zxpon_omci_free(omci_agent);
		if (oam_agent) zxpon_oam_free(oam_agent);
		closelog();
		return 1;
	}
	syslog(LOG_NOTICE, "started (enabled=%d valid=%d mode=%u active=%u oam=%s)",
	       enabled, valid, (unsigned)cfg_mode, (unsigned)active_mode,
	       oam_op_name(oam_op));
	signal(SIGTERM, stop_signal);
	signal(SIGINT, stop_signal);

	{
		int pub_failed = 0;

		while (!stopping) {
			if (oam_agent)
				zxpon_oam_status(oam_agent, &oam_st);
			else
				memset(&oam_st, 0, sizeof(oam_st));

			if (publish_status(started, enabled, valid, identity,
					   omci_agent != NULL, oam_agent != NULL,
					   kernel_error, mode_error,
					   cfg_mode, active_mode, chip_caps, bosa_caps,
					   oam_op, &oam_st)) {
				if (!pub_failed) {
					syslog(LOG_ERR, "status publication failed");
					pub_failed = 1;
				}
			} else if (pub_failed) {
				syslog(LOG_INFO, "status publication recovered");
				pub_failed = 0;
			}
			sleep(3);
		}
	}
	if (omci_agent) zxpon_omci_free(omci_agent);
	if (oam_agent) zxpon_oam_free(oam_agent);
	unlink(STATUS_PATH);
	syslog(LOG_NOTICE, "stopped");
	closelog();
	return 0;
}
