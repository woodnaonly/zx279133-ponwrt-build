/* SPDX-License-Identifier: GPL-2.0-only */
#include "zte_pond.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __linux__
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <sys/file.h>
#endif

struct pon_sysfs_extra {
	uint64_t irq_cnt;
	uint32_t sn_burst_tx_cnt;
	uint32_t key_ctrl_rx;
	uint32_t key_report_tx;
	char xgmac_sn_reg[24];
	char last_ploam_id[16];
	char serdes_sequence[32];
	char init_stage[24];
	bool regid_set;
};

struct pon_optical_telemetry {
	char i2c_bus[16];
	char chip[16];
	char calib_chip[16];
	char calib_status[24];
	char calib_part[16];
	char calib_source[128];
	char calib_req_mode[16];
	bool calib_mode_fallback;
	int calib_bus;
	uint32_t calib_bytes;
	bool calib_busy;
	char a2_status[16];
	char a2_page[16];
	char apd_lut_head[32];
	bool valid_ddm;
	double temp_c;
	double vcc_v;
	double tx_bias_ma;
	double tx_power_dbm;
	double rx_power_dbm;
	double tx_power_raw_dbm;
	double rx_power_raw_dbm;
	double ddm_tx_offset_db;
	double ddm_rx_offset_db;
};

struct pon_netdev_stat {
	char name[24];
	char mac[24];
	bool present;
	char operstate[16];
	int carrier;
	uint64_t rx_packets;
	uint64_t rx_bytes;
	uint64_t tx_packets;
	uint64_t tx_bytes;
};

static bool read_first_line(const char *path, char *out, size_t out_sz)
{
	FILE *fp;
	size_t n;

	if (out && out_sz)
		out[0] = '\0';
	fp = fopen(path, "r");
	if (!fp)
		return false;
	if (!fgets(out, (int)out_sz, fp)) {
		fclose(fp);
		return false;
	}
	fclose(fp);
	n = strlen(out);
	while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' '))
		out[--n] = '\0';
	return true;
}

static uint64_t read_u64_file(const char *path)
{
	char buf[48];

	if (!read_first_line(path, buf, sizeof(buf)))
		return 0;
	return (uint64_t)strtoull(buf, NULL, 10);
}

static void read_netdev_stat(const char *ifname, struct pon_netdev_stat *st)
{
	char path[160], tmp[32];
	struct stat sb;

	memset(st, 0, sizeof(*st));
	snprintf(st->name, sizeof(st->name), "%s", ifname);
	snprintf(path, sizeof(path), "/sys/class/net/%s", ifname);
	if (stat(path, &sb) != 0)
		return;

	st->present = true;
	snprintf(path, sizeof(path), "/sys/class/net/%s/address", ifname);
	(void)read_first_line(path, st->mac, sizeof(st->mac));

	snprintf(path, sizeof(path), "/sys/class/net/%s/operstate", ifname);
	if (!read_first_line(path, st->operstate, sizeof(st->operstate)))
		snprintf(st->operstate, sizeof(st->operstate), "unknown");

	snprintf(path, sizeof(path), "/sys/class/net/%s/carrier", ifname);
	if (read_first_line(path, tmp, sizeof(tmp)))
		st->carrier = atoi(tmp);

	snprintf(path, sizeof(path), "/sys/class/net/%s/statistics/rx_packets", ifname);
	st->rx_packets = read_u64_file(path);
	snprintf(path, sizeof(path), "/sys/class/net/%s/statistics/rx_bytes", ifname);
	st->rx_bytes = read_u64_file(path);
	snprintf(path, sizeof(path), "/sys/class/net/%s/statistics/tx_packets", ifname);
	st->tx_packets = read_u64_file(path);
	snprintf(path, sizeof(path), "/sys/class/net/%s/statistics/tx_bytes", ifname);
	st->tx_bytes = read_u64_file(path);
}

static size_t collect_pon_vlan_stats(const char *base_dev,
				     struct pon_netdev_stat *out, size_t cap)
{
	DIR *dir;
	struct dirent *de;
	char prefix[24];
	size_t plen, n = 0;

	snprintf(prefix, sizeof(prefix), "%s.", base_dev);
	plen = strlen(prefix);
	dir = opendir("/sys/class/net");
	if (!dir)
		return 0;

	while ((de = readdir(dir)) != NULL && n < cap) {
		if (strncmp(de->d_name, prefix, plen) == 0 &&
		    isdigit((unsigned char)de->d_name[plen])) {
			read_netdev_stat(de->d_name, &out[n++]);
		}
	}
	closedir(dir);
	return n;
}

static void drain_long_line(FILE *fp, const char *line)
{
	if (!fp || !line)
		return;
	if (!strchr(line, '\n') && !feof(fp)) {
		int ch;

		while ((ch = fgetc(fp)) != '\n' && ch != EOF)
			;
	}
}

static void parse_sysfs_extra_line(char *line, struct pon_sysfs_extra *ex)
{
	char *p = line;

	while (*p) {
		char *tok, *eq;

		while (*p && isspace((unsigned char)*p))
			p++;
		if (!*p)
			break;
		tok = p;
		while (*p && !isspace((unsigned char)*p))
			p++;
		if (*p)
			*p++ = '\0';

		eq = strchr(tok, '=');
		if (!eq || eq == tok)
			continue;
		*eq++ = '\0';

		if (!strcmp(tok, "irq_cnt"))
			ex->irq_cnt = (uint64_t)strtoull(eq, NULL, 0);
		else if (!strcmp(tok, "sn_burst_tx_cnt"))
			ex->sn_burst_tx_cnt = (uint32_t)strtoul(eq, NULL, 0);
		else if (!strcmp(tok, "key_ctrl_rx"))
			ex->key_ctrl_rx = (uint32_t)strtoul(eq, NULL, 0);
		else if (!strcmp(tok, "key_report_tx"))
			ex->key_report_tx = (uint32_t)strtoul(eq, NULL, 0);
		else if (!strcmp(tok, "xgmac_sn_reg"))
			snprintf(ex->xgmac_sn_reg, sizeof(ex->xgmac_sn_reg), "%s", eq);
		else if (!strcmp(tok, "last_ploam_id"))
			snprintf(ex->last_ploam_id, sizeof(ex->last_ploam_id), "%s", eq);
		else if (!strcmp(tok, "serdes_sequence"))
			snprintf(ex->serdes_sequence, sizeof(ex->serdes_sequence), "%s", eq);
		else if (!strcmp(tok, "init_stage"))
			snprintf(ex->init_stage, sizeof(ex->init_stage), "%s", eq);
		else if (!strcmp(tok, "regid_set"))
			ex->regid_set = strcmp(eq, "1") == 0;
	}
}

static void load_sysfs_extra(const char *netdev, struct pon_sysfs_extra *ex)
{
	const char *env_status = getenv("ZTE_PON_STATUS_PATH");
	char path[160], line[512];
	FILE *fp = NULL;

	memset(ex, 0, sizeof(*ex));
	snprintf(ex->init_stage, sizeof(ex->init_stage), "ready");
	snprintf(ex->serdes_sequence, sizeof(ex->serdes_sequence), "native");

	if (env_status && *env_status) {
		fp = fopen(env_status, "r");
	} else {
		snprintf(path, sizeof(path), "/sys/class/net/%s/device/pon_status", netdev);
		fp = fopen(path, "r");
		if (!fp)
			fp = fopen("/sys/kernel/debug/zx279133-pon-hw/status", "r");
		if (!fp)
			fp = fopen("/sys/kernel/debug/zx279133_pon/status", "r");
	}
	if (!fp)
		return;

	while (fgets(line, sizeof(line), fp)) {
		drain_long_line(fp, line);
		parse_sysfs_extra_line(line, ex);
	}
	fclose(fp);
}

#ifdef __linux__
static int i2c_reg_read(int fd, uint8_t addr, uint8_t reg, uint8_t *out, uint16_t len)
{
	struct i2c_msg msgs[2];
	struct i2c_rdwr_ioctl_data rdwr;

	msgs[0].addr = addr;
	msgs[0].flags = 0;
	msgs[0].len = 1;
	msgs[0].buf = &reg;

	msgs[1].addr = addr;
	msgs[1].flags = I2C_M_RD;
	msgs[1].len = len;
	msgs[1].buf = out;

	rdwr.msgs = msgs;
	rdwr.nmsgs = 2;
	return ioctl(fd, I2C_RDWR, &rdwr) < 0 ? -errno : 0;
}

static double mw_to_dbm(double mw)
{
	if (mw <= 0.0001)
		return -40.0;
	return 10.0 * log10(mw);
}
#endif

static bool read_pon_bosa_chip(const char *netdev, char *chip_out, size_t chip_sz)
{
	const char *env_path = getenv("ZTE_PON_BOSA_SYSFS_PATH");
	char path[96], line[512];
	FILE *fp = NULL;
	bool present = false;
	char chip_buf[32] = { 0 };

	if (env_path && *env_path) {
		fp = fopen(env_path, "r");
	} else {
		if (netdev && *netdev) {
			snprintf(path, sizeof(path), "/sys/class/net/%s/pon_bosa", netdev);
			fp = fopen(path, "r");
		}
		if (!fp && (!netdev || strcmp(netdev, "eth0") != 0))
			fp = fopen("/sys/class/net/eth0/pon_bosa", "r");
	}
	if (!fp)
		return false;

	while (fgets(line, sizeof(line), fp)) {
		char *p = line;

		drain_long_line(fp, line);
		while (*p) {
			char *tok, *eq;

			while (*p && isspace((unsigned char)*p))
				p++;
			if (!*p)
				break;
			tok = p;
			while (*p && !isspace((unsigned char)*p))
				p++;
			if (*p)
				*p++ = '\0';
			eq = strchr(tok, '=');
			if (!eq || eq == tok)
				continue;
			*eq++ = '\0';
			if (!strcmp(tok, "present") && !strcmp(eq, "1"))
				present = true;
			else if (!strcmp(tok, "chip") && *eq && strcmp(eq, "none") != 0)
				snprintf(chip_buf, sizeof(chip_buf), "%s", eq);
		}
	}
	fclose(fp);
	if (present && chip_buf[0] && chip_out && chip_sz)
		snprintf(chip_out, chip_sz, "%s", chip_buf);
	return present;
}

static void read_optical_telemetry(const char *netdev, int bus_override,
				   double tx_offset_db, double rx_offset_db,
				   struct pon_optical_telemetry *opt)
{
	char line[256];
	FILE *fp;
	int bus;
	bool has_pon_bosa = false;

	memset(opt, 0, sizeof(*opt));
	opt->calib_bus = -1;
	opt->ddm_tx_offset_db = tx_offset_db;
	opt->ddm_rx_offset_db = rx_offset_db;
	snprintf(opt->chip, sizeof(opt->chip), "zx279133-bosa");
	snprintf(opt->calib_chip, sizeof(opt->calib_chip), "zx279133-bosa");
	snprintf(opt->i2c_bus, sizeof(opt->i2c_bus), "unavailable");
	snprintf(opt->a2_status, sizeof(opt->a2_status), "unavailable");
	snprintf(opt->a2_page, sizeof(opt->a2_page), "unavailable");
	snprintf(opt->apd_lut_head, sizeof(opt->apd_lut_head), "readonly");
	snprintf(opt->calib_source, sizeof(opt->calib_source), "kernel-bosa");
	snprintf(opt->calib_part, sizeof(opt->calib_part), "kernel-bosa");
	snprintf(opt->calib_status, sizeof(opt->calib_status), "kernel_managed");
	opt->calib_bytes = 0U;

	fp = fopen(ZTE_PON_CALIB_STATE, "r");
	if (fp) {
		while (fgets(line, sizeof(line), fp)) {
			char *eq;
			size_t vlen;

			drain_long_line(fp, line);
			eq = strchr(line, '=');
			if (!eq)
				continue;
			*eq++ = '\0';
			vlen = strlen(eq);
			while (vlen > 0 && (eq[vlen - 1] == '\n' || eq[vlen - 1] == '\r'))
				eq[--vlen] = '\0';
			if (!strcmp(line, "calib_status") && *eq)
				snprintf(opt->calib_status, sizeof(opt->calib_status), "%s", eq);
			else if (!strcmp(line, "calib_part") && *eq)
				snprintf(opt->calib_part, sizeof(opt->calib_part), "%.15s", eq);
			else if (!strcmp(line, "calib_bytes") && *eq)
				opt->calib_bytes = (uint32_t)strtoul(eq, NULL, 10);
			else if (!strcmp(line, "calib_bus") && *eq) {
				char *end;
				long value = strtol(eq, &end, 10);

				if (end != eq && !*end && value >= 0 && value < INT_MAX)
					opt->calib_bus = (int)value;
			} else if ((!strcmp(line, "apd_lut_head") || !strcmp(line, "bosa_apd_lut_c0")) && *eq)
				snprintf(opt->apd_lut_head, sizeof(opt->apd_lut_head), "%s", eq);
			else if ((!strcmp(line, "calib_chip") || !strcmp(line, "chip")) && *eq)
				snprintf(opt->calib_chip, sizeof(opt->calib_chip), "%s", eq);
			else if (!strcmp(line, "calib_source") && *eq)
				snprintf(opt->calib_source, sizeof(opt->calib_source), "%s", eq);
			else if (!strcmp(line, "calib_requested_mode") && *eq)
				snprintf(opt->calib_req_mode, sizeof(opt->calib_req_mode), "%s", eq);
			else if (!strcmp(line, "calib_mode_fallback") && *eq)
				opt->calib_mode_fallback = (strcmp(eq, "1") == 0);
		}
		fclose(fp);
	}

	opt->calib_busy = zte_is_calib_lock_active();
	bus = bus_override >= 0 ? bus_override : zte_find_pon_i2c_bus();
	if (bus >= 0) {
		snprintf(opt->i2c_bus, sizeof(opt->i2c_bus), "%d", bus);
		if (bus == opt->calib_bus)
			snprintf(opt->chip, sizeof(opt->chip), "%s", opt->calib_chip);
	}
	has_pon_bosa = read_pon_bosa_chip(netdev, opt->chip, sizeof(opt->chip));
	if (opt->calib_busy)
		return;

#ifdef __linux__
	{
		uint8_t page = 0, a2[10] = { 0 };
		bool have_a2 = false;
		const char *a2_src = "raw";
		bool all_zero = true;
		int i;

		if (has_pon_bosa && zte_read_bosa_ddm_raw(bus, a2, NULL)) {
			have_a2 = true;
			a2_src = "pon_bosa";
			snprintf(opt->a2_page, sizeof(opt->a2_page), "pon_bosa");
		}
		if (!have_a2 && bus >= 0) {
			char dev[32];
			int fd;

			snprintf(dev, sizeof(dev), "/dev/i2c-%d", bus);
			fd = open(dev, O_RDWR | O_CLOEXEC);
			if (fd >= 0) {
				if (i2c_reg_read(fd, 0x51U, 0x7fU, &page, 1U) == 0)
					snprintf(opt->a2_page, sizeof(opt->a2_page), "0x%02x", page);
				if (i2c_reg_read(fd, 0x51U, 0x60U, a2, 10U) == 0)
					have_a2 = true;
				close(fd);
			}
		}
		if (!have_a2 && zte_read_bosa_ddm_raw(bus, a2, NULL)) {
			have_a2 = true;
			a2_src = "hwmon";
			snprintf(opt->a2_page, sizeof(opt->a2_page), "hwmon");
		}
		if (have_a2) {
			for (i = 0; i < 10; i++) {
				if (a2[i] != 0U) {
					all_zero = false;
					break;
				}
			}
			if (all_zero) {
				snprintf(opt->a2_status, sizeof(opt->a2_status), "all-zero");
			} else {
				int16_t temp_raw = (int16_t)(((uint16_t)a2[0] << 8) | a2[1]);
				uint16_t vcc_raw = (uint16_t)(((uint16_t)a2[2] << 8) | a2[3]);
				uint16_t bias_raw = (uint16_t)(((uint16_t)a2[4] << 8) | a2[5]);
				uint16_t tx_raw = (uint16_t)(((uint16_t)a2[6] << 8) | a2[7]);
				uint16_t rx_raw = (uint16_t)(((uint16_t)a2[8] << 8) | a2[9]);

				double tx_mw = (double)tx_raw * 0.0001;
				double rx_mw = (double)rx_raw * 0.0001;

				snprintf(opt->a2_status, sizeof(opt->a2_status),
					 "%s", a2_src);
				opt->valid_ddm = true;
				opt->temp_c = (double)temp_raw / 256.0;
				opt->vcc_v = (double)vcc_raw * 0.0001;
				opt->tx_bias_ma = (double)bias_raw * 0.002;
				opt->tx_power_raw_dbm = mw_to_dbm(tx_mw);
				opt->rx_power_raw_dbm = mw_to_dbm(rx_mw);
				opt->tx_power_dbm = (tx_mw > 0.0001)
					? (opt->tx_power_raw_dbm + opt->ddm_tx_offset_db)
					: opt->tx_power_raw_dbm;
				opt->rx_power_dbm = (rx_mw > 0.0001)
					? (opt->rx_power_raw_dbm + opt->ddm_rx_offset_db)
					: opt->rx_power_raw_dbm;
			}
		}
	}
#else
	(void)has_pon_bosa;
#endif
}

static bool query_pond_ipc(const char *sock_path, const char *cmd,
			   struct zte_strbuf *out)
{
	struct sockaddr_un sun;
	struct timeval tv;
	const char *eff_sock = (sock_path && *sock_path) ? sock_path : ZTE_PON_SOCK_PATH;
	char buf[2048];
	size_t cmd_len, woff = 0;
	int fd;
	ssize_t n;

	if (!cmd || !out || strlen(eff_sock) >= sizeof(sun.sun_path))
		return false;

	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return false;
	tv.tv_sec = 2;
	tv.tv_usec = 0;
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	snprintf(sun.sun_path, sizeof(sun.sun_path), "%s", eff_sock);
	if (connect(fd, (struct sockaddr *)&sun, sizeof(sun)) < 0) {
		close(fd);
		return false;
	}
	cmd_len = strlen(cmd);
	while (woff < cmd_len) {
		ssize_t w = write(fd, cmd + woff, cmd_len - woff);

		if (w > 0) {
			woff += (size_t)w;
			continue;
		}
		if (w < 0 && errno == EINTR)
			continue;
		close(fd);
		return false;
	}
	for (;;) {
		n = read(fd, buf, sizeof(buf) - 1U);
		if (n > 0) {
			buf[n] = '\0';
			sb_puts(out, buf);
			if (out->oom) {
				close(fd);
				return false;
			}
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0) {
			close(fd);
			return false;
		}
		break;
	}
	close(fd);
	if (out->oom || !out->buf)
		return false;
	while (out->len > 0 &&
	       (out->buf[out->len - 1] == '\n' || out->buf[out->len - 1] == '\r')) {
		out->buf[--out->len] = '\0';
	}
	return out->len > 0 && (out->buf[0] == '{' || out->buf[0] == '[');
}

static void append_netdev_json(struct zte_strbuf *sb,
			       const struct pon_netdev_stat *st,
			       bool include_name)
{
	sb_puts(sb, "{");
	if (include_name) {
		sb_puts(sb, "\"name\":");
		sb_put_json_str(sb, st->name);
		sb_puts(sb, ",");
	}
	if (st->mac[0]) {
		sb_puts(sb, "\"mac\":");
		sb_put_json_str(sb, st->mac);
		sb_puts(sb, ",");
	}
	sb_appendf(sb, "\"present\":%s,\"operstate\":",
		   st->present ? "true" : "false");
	sb_put_json_str(sb, st->operstate[0] ? st->operstate : "down");
	sb_appendf(sb,
		   ",\"carrier\":%d,\"rx_packets\":%llu,\"rx_bytes\":%llu,"
		   "\"tx_packets\":%llu,\"tx_bytes\":%llu}",
		   st->carrier,
		   (unsigned long long)st->rx_packets,
		   (unsigned long long)st->rx_bytes,
		   (unsigned long long)st->tx_packets,
		   (unsigned long long)st->tx_bytes);
}

static int open_pon_rdonly(const char *dev_path, struct zte_pon_info *info_out)
{
	int fd = open(dev_path, O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		return -errno;
	if (info_out) {
		memset(info_out, 0, sizeof(*info_out));
		if (ioctl(fd, ZTE_PON_IOC_GET_INFO, info_out) < 0) {
			int err = -errno;

			close(fd);
			return err;
		}
	}
	return fd;
}

static const char *l2br_vlan_act_str(uint8_t act)
{
	switch (act) {
	case ZTE_PON_VLAN_TRANSLATE:
		return "translate";
	case ZTE_PON_VLAN_PUSH_ANI:
		return "push_ani";
	default:
		return "pass";
	}
}

static void format_lan_ports_mask(uint8_t port_mask, uint8_t tag_mask,
				  uint16_t lan_vid, bool vlan_filtered,
				  char *out, size_t out_sz)
{
	size_t off = 0;
	int p;

	if (!out_sz)
		return;
	out[0] = '\0';
	for (p = 1; p <= 6; p++) {
		uint8_t bit = (uint8_t)(1U << p);
		int n;

		if (!(port_mask & bit))
			continue;
		if (tag_mask & bit) {
			n = snprintf(out + off, out_sz - off,
				     vlan_filtered ? "%slan%d:t(%u)" : "%slan%d.%u",
				     off ? "," : "", p, (unsigned int)lan_vid);
		} else {
			n = snprintf(out + off, out_sz - off, "%slan%d",
				     off ? "," : "", p);
		}
		if (n < 0 || (size_t)n >= out_sz - off)
			break;
		off += (size_t)n;
	}
	if (!out[0])
		snprintf(out, out_sz, "-");
}

static bool read_l2br_status(const char *dev_path,
			     struct zte_pon_l2br_status *out)
{
	int fd;
	bool ok;

	memset(out, 0, sizeof(*out));
	fd = open(dev_path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	ok = (ioctl(fd, ZTE_PON_IOC_GET_L2BR, out) == 0);
	close(fd);
	return ok;
}

static void append_l2br_json(struct zte_strbuf *sb,
			     const struct zte_pon_l2br_status *l2,
			     bool supported)
{
	unsigned int k, first = 1;
	uint32_t sdet_in = l2->sdet_pon_in_ok & 0xffffU;
	uint32_t sdet_ok = (l2->sdet_pon_in_ok >> 16) & 0xffffU;
	uint32_t sdet_eop = l2->sdet_pon_eop_out & 0xffffU;
	uint32_t sdet_out = (l2->sdet_pon_eop_out >> 16) & 0xffffU;

	sb_appendf(sb,
		   "{\"supported\":%s,\"version\":%u,\"ppu_armed\":%s,"
		   "\"vid_key_active\":%s,\"active_wan_port\":%u,"
		   "\"active_count\":%u,\"fdb_cache_used\":%u,"
		   "\"fdb_hw_programmed\":%u,\"pon_sta_tx_pkts\":%u,"
		   "\"pon_sta_rx_pkts\":%u,\"sdet_rx_in\":%u,\"sdet_rx_ok\":%u,"
		   "\"sdet_rx_eop\":%u,\"sdet_rx_out\":%u,\"slots\":[",
		   supported ? "true" : "false",
		   (unsigned int)l2->version,
		   l2->ppu_armed ? "true" : "false",
		   l2->vid_key_active ? "true" : "false",
		   (unsigned int)l2->active_wan_port,
		   (unsigned int)l2->active_count,
		   (unsigned int)l2->fdb_cache_used,
		   (unsigned int)l2->fdb_hw_programmed,
		   (unsigned int)l2->pon_sta_tx_pkts,
		   (unsigned int)l2->pon_sta_rx_pkts,
		   (unsigned int)sdet_in, (unsigned int)sdet_ok,
		   (unsigned int)sdet_eop, (unsigned int)sdet_out);
	for (k = 0; k < ZTE_PON_MAX_L2BR_SLOTS; k++) {
		const struct zte_pon_l2br_slot_info *s = &l2->slots[k];
		char lan_str[64];

		if (!s->active)
			continue;
		if (l2->version >= 2U && s->lan_ports[0]) {
			snprintf(lan_str, sizeof(lan_str), "%.63s", s->lan_ports);
		} else {
			format_lan_ports_mask(s->lan_port_mask, s->lan_tag_mask,
					      s->lan_vid, s->vlan_filtered != 0U,
					      lan_str, sizeof(lan_str));
		}
		if (!first)
			sb_puts(sb, ",");
		first = 0;
		sb_appendf(sb, "{\"slot\":%u,\"bridge\":", k);
		sb_put_json_str(sb, s->br_name[0] ? s->br_name : "-");
		sb_puts(sb, ",\"pon_ifname\":");
		sb_put_json_str(sb, s->pon_ifname[0] ? s->pon_ifname : "-");
		sb_puts(sb, ",\"mcast_ifname\":");
		sb_put_json_str(sb, s->mcast_ifname);
		sb_puts(sb, ",\"lan_ports\":");
		sb_put_json_str(sb, lan_str);
		sb_appendf(sb,
			   ",\"vlan_filtered\":%s,\"br_vid\":%u,\"uni_vid\":%u,"
			   "\"wire_vid\":%u,\"mcast_vid\":%u,\"lan_vid\":%u,"
			   "\"vlan_act\":",
			   s->vlan_filtered ? "true" : "false",
			   (unsigned int)s->br_vid,
			   (unsigned int)s->uni_vid,
			   (unsigned int)s->wire_vid,
			   (unsigned int)s->mcast_vid,
			   (unsigned int)s->lan_vid);
		sb_put_json_str(sb, l2br_vlan_act_str(s->vlan_act));
		sb_appendf(sb,
			   ",\"pon_pcp\":%u,\"lan_pcp\":%u,\"gem_id\":%u,"
			   "\"tcont_idx\":%u,\"usch_qid\":%u,"
			   "\"lan_port_mask\":%u,\"lan_tag_mask\":%u,"
			   "\"fdb_learned\":%u,\"fdb_hw_active\":%u,"
			   "\"tx_mon_slot\":%d,\"rx_mon_slot\":%d,"
			   "\"ugem_tx_pkts\":%u,\"ugem_tx_bytes\":%u,"
			   "\"drsmt_rx_pkts\":%u,\"drsmt_rx_bytes\":%u}",
			   (unsigned int)s->pon_pcp,
			   (unsigned int)s->lan_pcp,
			   (unsigned int)s->gem_id,
			   (unsigned int)s->tcont_idx,
			   (unsigned int)s->usch_qid,
			   (unsigned int)s->lan_port_mask,
			   (unsigned int)s->lan_tag_mask,
			   (unsigned int)s->fdb_learned,
			   (unsigned int)s->fdb_hw_active,
			   (int)s->tx_mon_slot, (int)s->rx_mon_slot,
			   (unsigned int)s->ugem_cnt[1],
			   (unsigned int)s->ugem_cnt[0],
			   (unsigned int)s->drsmt_cnt[0],
			   (unsigned int)s->drsmt_cnt[1]);
	}
	sb_puts(sb, "]}");
}

static void print_l2br_human(const struct zte_pon_l2br_status *l2,
			     bool header)
{
	unsigned int k;

	if (header)
		printf("=== ZTE ZX279133 D-13 v2 Optical L2 Bridge Offload ===\n");
	printf("L2 Bridge Offload  : ppu_armed=%u active_bridges=%u fdb_hw=%u/%u wan_port=%u pon_pkts(rx=%u,tx=%u)\n",
	       (unsigned int)l2->ppu_armed,
	       (unsigned int)l2->active_count,
	       (unsigned int)l2->fdb_hw_programmed,
		(unsigned int)l2->fdb_cache_used,
	       (unsigned int)l2->active_wan_port,
	       (unsigned int)l2->pon_sta_rx_pkts,
	       (unsigned int)l2->pon_sta_tx_pkts);
	for (k = 0; k < ZTE_PON_MAX_L2BR_SLOTS; k++) {
		const struct zte_pon_l2br_slot_info *s = &l2->slots[k];
		char lan_str[64];

		if (!s->active)
			continue;
		if (l2->version >= 2U && s->lan_ports[0]) {
			snprintf(lan_str, sizeof(lan_str), "%.63s", s->lan_ports);
		} else {
			format_lan_ports_mask(s->lan_port_mask, s->lan_tag_mask,
					      s->lan_vid, s->vlan_filtered != 0U,
					      lan_str, sizeof(lan_str));
		}
		printf("  L2B Slot[%u]      : %s (%s%s%s <-> %s) uni=%u wire=%u(%s,pcp=%u) gem=%u tcont=%u usch=%u fdb=%u/%u",
		       k, s->br_name[0] ? s->br_name : "-",
		       s->pon_ifname[0] ? s->pon_ifname : "-",
		       s->mcast_ifname[0] ? "+" : "",
		       s->mcast_ifname[0] ? s->mcast_ifname : "",
		       lan_str,
		       (unsigned int)s->uni_vid,
		       (unsigned int)s->wire_vid,
		       l2br_vlan_act_str(s->vlan_act),
		       (unsigned int)s->pon_pcp,
		       (unsigned int)s->gem_id,
		       (unsigned int)s->tcont_idx,
		       (unsigned int)s->usch_qid,
		       (unsigned int)s->fdb_hw_active,
		       (unsigned int)s->fdb_learned);
		if (s->tx_mon_slot >= 0 || s->rx_mon_slot >= 0) {
			printf(" hw_gem(tx=%u/%uB,rx=%u/%uB)",
			       (unsigned int)s->ugem_cnt[1],
			       (unsigned int)s->ugem_cnt[0],
			       (unsigned int)s->drsmt_cnt[0],
			       (unsigned int)s->drsmt_cnt[1]);
		}
		printf("\n");
	}
}

static int cmd_l2br(const char *dev_path, bool as_json)
{
	struct zte_pon_l2br_status l2;
	struct zte_strbuf sb;
	bool ok = read_l2br_status(dev_path, &l2);

	if (as_json) {
		sb_init(&sb, 1024);
		append_l2br_json(&sb, &l2, ok);
		sb_puts(&sb, "\n");
		if (!sb.oom && sb.buf)
			fputs(sb.buf, stdout);
		sb_free(&sb);
		return 0;
	}
	if (!ok) {
		fprintf(stderr, "zte-ponctl: L2 bridge status unavailable on %s\n",
			dev_path);
		return 1;
	}
	print_l2br_human(&l2, true);
	return 0;
}

static bool query_kernel_datapath_json(const char *dev_path, struct zte_strbuf *sb)
{
	struct zte_pon_info info;
	struct zte_pon_diag_snap snap;
	uint32_t i, cnt;
	int fd;

	fd = open_pon_rdonly(dev_path, &info);
	if (fd < 0)
		return false;
	memset(&snap, 0, sizeof(snap));
	if (ioctl(fd, ZTE_PON_IOC_GET_DIAG_SNAP, &snap) < 0) {
		close(fd);
		return false;
	}
	close(fd);

	cnt = snap.flow_count;
	if (cnt > ZTE_PON_MAX_FLOWS)
		cnt = ZTE_PON_MAX_FLOWS;

	sb_appendf(sb, "{\"service_ready\":%s,\"source\":\"kernel\",\"count\":%u,\"candidates\":[",
		   info.service_ready ? "true" : "false",
		   (unsigned int)cnt);
	for (i = 0; i < cnt; i++) {
		const struct zte_pon_diag_flow *f = &snap.flows[i];
		uint16_t compat_vid = (f->uni_vid >= 1U && f->uni_vid <= 4094U) ? f->uni_vid :
				      ((f->ani_vid >= 1U && f->ani_vid <= 4094U) ? f->ani_vid : 4096U);

		if (i > 0)
			sb_puts(sb, ",");
		sb_appendf(sb,
			   "{\"alloc_id\":%u,\"gem_id\":%u,\"tcont\":%u,\"vlan_id\":%u,"
			   "\"uni_vid\":%u,\"ani_vid\":%u,\"vlan_act\":%u,\"vlan_act_str\":",
			   (unsigned int)f->alloc_id,
			   (unsigned int)f->gem_id,
			   (unsigned int)f->tcont_idx,
			   (unsigned int)compat_vid,
			   (unsigned int)f->uni_vid,
			   (unsigned int)f->ani_vid,
			   (unsigned int)f->vlan_act);
		sb_put_json_str(sb, l2br_vlan_act_str(f->vlan_act));
		sb_appendf(sb, ",\"pbit_mask\":255,\"multicast\":%s,\"aes_enable\":%s}",
			   f->multicast ? "true" : "false",
			   f->aes_enable ? "true" : "false");
	}
	sb_puts(sb, "]}");
	return !sb->oom && sb->buf != NULL;
}

static int cmd_status_json(const char *dev_path, const char *pon_cfg_path,
			   const char *sock_path)
{
	struct zte_factory_info fac;
	struct zte_uci_cfg ucfg;
	struct zte_pon_info info;
	struct zte_pon_l2br_status l2st;
	struct zte_pon_epon_info einfo;
	struct pon_sysfs_extra ex;
	struct pon_optical_telemetry opt;
	struct pon_netdev_stat pon_nd, vlans[16];
	struct zte_strbuf sb, pond_sb, dp_sb;
	bool have_drv = false, have_l2br = false, have_epon = false, have_pond, have_dp;
	char onu_id_buf[32], tag_hex[20];
	size_t nvlan, i;
	int fd;

	(void)zte_load_factory_info(&fac, false);
	(void)zte_load_uci_cfg(pon_cfg_path, "/etc/config/zte-pon", &fac, &ucfg);

	memset(&info, 0, sizeof(info));
	memset(&l2st, 0, sizeof(l2st));
	memset(&einfo, 0, sizeof(einfo));
	fd = open_pon_rdonly(dev_path, &info);
	if (fd >= 0) {
		have_drv = true;
		have_l2br = (ioctl(fd, ZTE_PON_IOC_GET_L2BR, &l2st) == 0);
		if (zte_mode_is_epon(info.pon_mode))
			have_epon = (ioctl(fd, ZTE_PON_IOC_GET_EPON_INFO, &einfo) == 0);
		close(fd);
	} else {
		info.pon_mode = ucfg.pon_mode;
		info.loid_auth_status = 0xffU;
	}

	load_sysfs_extra(ucfg.netdev, &ex);
	read_optical_telemetry(ucfg.netdev, ucfg.i2c_bus, ucfg.ddm_tx_offset_db, ucfg.ddm_rx_offset_db, &opt);
	read_netdev_stat(ucfg.netdev, &pon_nd);
	nvlan = collect_pon_vlan_stats(ucfg.netdev, vlans, 16U);

	sb_init(&pond_sb, 1024);
	sb_init(&dp_sb, 1024);
	have_pond = query_pond_ipc(sock_path, "STATUS\n", &pond_sb);
	have_dp = query_pond_ipc(sock_path, "DATAPATH\n", &dp_sb);
	if (!have_dp)
		have_dp = query_kernel_datapath_json(dev_path, &dp_sb);

	if (have_epon && einfo.registered && einfo.assigned_llid != 0xffffU)
		snprintf(onu_id_buf, sizeof(onu_id_buf), "%u (0x%04x)",
			 (unsigned int)einfo.assigned_llid,
			 (unsigned int)einfo.assigned_llid);
	else if (!have_drv || info.onu_id >= 0x3feU)
		snprintf(onu_id_buf, sizeof(onu_id_buf), "-");
	else
		snprintf(onu_id_buf, sizeof(onu_id_buf), "%u (0x%03x)",
			 (unsigned int)info.onu_id, (unsigned int)info.onu_id);
	zte_bytes_to_hex(info.pon_tag, 8U, tag_hex, false);

	sb_init(&sb, 4096);
	sb_puts(&sb, "{\"schema_version\":2,\"driver\":{");
	sb_puts(&sb, "\"present\":");
	sb_puts(&sb, have_drv ? "true" : "false");
	sb_puts(&sb, ",\"mode\":");
	sb_put_json_str(&sb, zte_mode_to_str(info.pon_mode));
	sb_appendf(&sb, ",\"mode_id\":%u", (unsigned int)info.pon_mode);
	sb_puts(&sb, ",\"onu_state\":");
	sb_put_json_str(&sb, have_drv ?
			zte_onu_state_str(info.onu_state, info.pon_mode) : "Driver Unloaded");
	sb_appendf(&sb, ",\"onu_state_num\":%u", (unsigned int)info.onu_state);
	sb_puts(&sb, ",\"initialized\":");
	sb_put_json_str(&sb, info.initialized ? "1" : "0");
	sb_puts(&sb, ",\"init_stage\":");
	sb_put_json_str(&sb, ex.init_stage);
	sb_puts(&sb, ",\"tx_enabled\":");
	sb_put_json_str(&sb, info.tx_enabled ? "1" : "0");
	sb_puts(&sb, ",\"rx_los\":");
	sb_put_json_str(&sb, (!have_drv || info.rx_los) ? "1" : "0");
	sb_puts(&sb, ",\"bosa_opsd\":");
	sb_put_json_str(&sb, info.bosa_opsd ? "1" : "0");
	sb_puts(&sb, ",\"pll_locked\":");
	sb_put_json_str(&sb, info.pll_locked ? "1" : "0");
	sb_puts(&sb, ",\"cdr_locked\":");
	sb_put_json_str(&sb, info.cdr_locked ? "1" : "0");
	sb_puts(&sb, ",\"ds_synced\":");
	sb_put_json_str(&sb, info.ds_synced ? "1" : "0");
	sb_puts(&sb, ",\"keys_derived\":");
	sb_put_json_str(&sb, info.keys_derived ? "1" : "0");
	sb_puts(&sb, ",\"omci_mic_verified\":");
	sb_put_json_str(&sb, info.omci_mic_verified ? "1" : "0");
	sb_puts(&sb, ",\"service_ready\":");
	sb_put_json_str(&sb, info.service_ready ? "1" : "0");
	sb_puts(&sb, ",\"regid_set\":");
	sb_put_json_str(&sb, (ex.regid_set || ucfg.regid[0]) ? "1" : "0");

	if (info.loid_auth_status != 0xffU)
		sb_appendf(&sb, ",\"loid_auth_status\":\"%u\"",
			   (unsigned int)info.loid_auth_status);
	else
		sb_puts(&sb, ",\"loid_auth_status\":\"\"");

	sb_puts(&sb, ",\"onu_id\":");
	sb_put_json_str(&sb, onu_id_buf);
	sb_appendf(&sb, ",\"onu_id_num\":%u,\"flow_count\":%u",
		   (unsigned int)info.onu_id, (unsigned int)info.flow_count);
	sb_appendf(&sb, ",\"eqd\":\"%u\"", (unsigned int)info.eqd);
	sb_appendf(&sb, ",\"ploam_rx_cnt\":\"%u\",\"ploam_tx_cnt\":\"%u\"",
		   (unsigned int)info.ploam_rx_cnt, (unsigned int)info.ploam_tx_cnt);
	sb_puts(&sb, ",\"last_ploam_id\":");
	sb_put_json_str(&sb, ex.last_ploam_id[0] ? ex.last_ploam_id : "-");
	sb_appendf(&sb, ",\"omci_rx_cnt\":\"%u\",\"omci_tx_cnt\":\"%u\"",
		   (unsigned int)info.omci_rx_cnt, (unsigned int)info.omci_tx_cnt);
	sb_appendf(&sb, ",\"fifo_recoveries\":\"%u\",\"omci_fifo_recoveries\":%u",
		   (unsigned int)info.omci_fifo_recoveries,
		   (unsigned int)info.omci_fifo_recoveries);
	sb_appendf(&sb, ",\"deactivate_cnt\":\"%u\",\"disable_sn_cnt\":\"%u\"",
		   (unsigned int)info.deactivate_cnt, (unsigned int)info.disable_sn_cnt);
	sb_appendf(&sb, ",\"o5_stall_recoveries\":%u,\"ugem_omcc_tx_pkts\":%u",
		   (unsigned int)info.o5_stall_recoveries,
		   (unsigned int)info.ugem_omcc_tx_pkts);
	sb_appendf(&sb, ",\"irq_cnt\":%llu,\"sn_burst_tx_cnt\":%u",
		   (unsigned long long)ex.irq_cnt, (unsigned int)ex.sn_burst_tx_cnt);
	sb_appendf(&sb, ",\"key_ctrl_rx\":%u,\"key_report_tx\":%u",
		   (unsigned int)ex.key_ctrl_rx, (unsigned int)ex.key_report_tx);
	sb_appendf(&sb, ",\"active_tx_path\":%u,\"omci_tx_mode\":%u,\"omci_ik_mode\":%u",
		   (unsigned int)info.active_tx_path,
		   (unsigned int)info.omci_tx_mode,
		   (unsigned int)info.omci_ik_mode);
	sb_puts(&sb, ",\"serdes_sequence\":");
	sb_put_json_str(&sb, ex.serdes_sequence);
	sb_puts(&sb, ",\"xgmac_sn_reg\":");
	sb_put_json_str(&sb, ex.xgmac_sn_reg[0] ? ex.xgmac_sn_reg : info.sn);
	sb_puts(&sb, ",\"sn\":");
	sb_put_json_str(&sb, info.sn[0] ? info.sn : ucfg.sn);
	sb_puts(&sb, ",\"loid\":");
	sb_put_json_str(&sb, info.loid[0] ? info.loid : ucfg.loid);
	sb_puts(&sb, ",\"pon_tag\":");
	sb_put_json_str(&sb, tag_hex);
	if (have_epon) {
		char mac_buf[24];

		snprintf(mac_buf, sizeof(mac_buf),
			 "%02x:%02x:%02x:%02x:%02x:%02x",
			 einfo.mac_addr[0], einfo.mac_addr[1],
			 einfo.mac_addr[2], einfo.mac_addr[3],
			 einfo.mac_addr[4], einfo.mac_addr[5]);
		sb_puts(&sb, ",\"epon\":{");
		sb_appendf(&sb, "\"registered\":%s,\"ds_sync\":%s",
			   einfo.registered ? "true" : "false",
			   einfo.ds_sync ? "true" : "false");
		sb_appendf(&sb, ",\"llid_idx\":%u,\"assigned_llid\":%u",
			   (unsigned int)einfo.llid_idx,
			   (unsigned int)einfo.assigned_llid);
		sb_puts(&sb, ",\"mac_addr\":");
		sb_put_json_str(&sb, mac_buf);
		sb_appendf(&sb, ",\"fec_rx_en\":%s,\"fec_tx_en\":%s",
			   einfo.fec_rx_en ? "true" : "false",
			   einfo.fec_tx_en ? "true" : "false");
		sb_appendf(&sb, ",\"churning_active\":%s,\"churning_key_idx\":%u,\"churning_keys_set\":%u",
			   einfo.churning_active ? "true" : "false",
			   (unsigned int)einfo.churning_key_idx,
			   (unsigned int)einfo.churning_keys_set);
		sb_appendf(&sb, ",\"mpcp_rx_disgate\":%u,\"mpcp_rx_norgate\":%u,\"mpcp_rx_register\":%u",
			   (unsigned int)einfo.mpcp_rx_disgate,
			   (unsigned int)einfo.mpcp_rx_norgate,
			   (unsigned int)einfo.mpcp_rx_register);
		sb_appendf(&sb, ",\"mpcp_tx_reg_req\":%u,\"mpcp_tx_reg_ack\":%u,\"mpcp_tx_report\":%u",
			   (unsigned int)einfo.mpcp_tx_reg_req,
			   (unsigned int)einfo.mpcp_tx_reg_ack,
			   (unsigned int)einfo.mpcp_tx_report);
		sb_appendf(&sb, ",\"fec_ok_blocks\":%u,\"fec_corr_cwds\":%u,\"fec_uncorr_blks\":%u,\"rx_crc32_errs\":%u",
			   (unsigned int)einfo.fec_ok_blocks,
			   (unsigned int)einfo.fec_corr_cwds,
			   (unsigned int)einfo.fec_uncorr_blks,
			   (unsigned int)einfo.rx_crc32_errs);
		sb_appendf(&sb, ",\"rx_oam_cnt\":%u,\"tx_oam_cnt\":%u,\"mpcp_nack_cnt\":%u,\"mpcp_dereg_cnt\":%u",
			   (unsigned int)einfo.rx_oam_cnt,
			   (unsigned int)einfo.tx_oam_cnt,
			   (unsigned int)einfo.mpcp_nack_cnt,
			   (unsigned int)einfo.mpcp_dereg_cnt);
		sb_appendf(&sb, ",\"reg_state_reg\":\"0x%08x\",\"dn_sync_reg\":\"0x%08x\",\"los_reg\":\"0x%08x\"",
			   (unsigned int)einfo.reg_state_reg,
			   (unsigned int)einfo.dn_sync_reg,
			   (unsigned int)einfo.los_reg);
		sb_appendf(&sb, ",\"eop_err_cnt\":%u,\"l1_recov_cnt\":%u,\"l2_recov_cnt\":%u",
			   (unsigned int)einfo.eop_err_cnt,
			   (unsigned int)einfo.l1_recov_cnt,
			   (unsigned int)einfo.l2_recov_cnt);
		sb_appendf(&sb, ",\"uopc_pre_gap\":\"0x%08x\",\"uopc_fifo_sel0\":\"0x%08x\",\"red_fec_en\":%u}",
			   (unsigned int)einfo.uopc_pre_gap,
			   (unsigned int)einfo.uopc_fifo_sel0,
			   (unsigned int)einfo.red_fec_en);
	}
	sb_puts(&sb, "}");

	/* Factory section (never expose regid or loid_passwd in status JSON!) */
	sb_puts(&sb, ",\"factory\":{");
	sb_puts(&sb, "\"param_partition\":");
	sb_put_json_str(&sb, fac.param_part[0] ? fac.param_part : "missing");
	sb_puts(&sb, ",\"model\":");
	sb_put_json_str(&sb, fac.model);
	sb_puts(&sb, ",\"hw_ver\":");
	sb_put_json_str(&sb, fac.hw_ver);
	sb_puts(&sb, ",\"sn\":");
	sb_put_json_str(&sb, fac.sn);
	sb_puts(&sb, ",\"vendor_id\":");
	sb_put_json_str(&sb, fac.vendor_id);
	sb_puts(&sb, ",\"vssn\":");
	sb_put_json_str(&sb, fac.vssn);
	sb_puts(&sb, ",\"mac\":");
	sb_put_json_str(&sb, fac.mac);
	sb_appendf(&sb, ",\"has_regid\":%s",
		   fac.regid[0] ? "true" : "false");
	sb_puts(&sb, ",\"loid\":");
	sb_put_json_str(&sb, fac.loid);
	sb_appendf(&sb, ",\"has_loid_password\":%s}",
		   fac.loid_passwd[0] ? "true" : "false");

	/* Optical BOSA / GN28L97 section */
	sb_puts(&sb, ",\"optical\":{");
	sb_puts(&sb, "\"i2c_bus\":");
	sb_put_json_str(&sb, opt.i2c_bus);
	sb_puts(&sb, ",\"chip\":");
	sb_put_json_str(&sb, opt.chip);
	sb_puts(&sb, ",\"calib_bus\":");
	if (opt.calib_bus >= 0)
		sb_appendf(&sb, "%d", opt.calib_bus);
	else
		sb_puts(&sb, "null");
	sb_puts(&sb, ",\"calib_chip\":");
	sb_put_json_str(&sb, opt.calib_chip);
	sb_puts(&sb, ",\"calib_partition\":");
	sb_put_json_str(&sb, opt.calib_part);
	sb_puts(&sb, ",\"calib_status\":");
	sb_put_json_str(&sb, opt.calib_status);
	sb_puts(&sb, ",\"calib_source\":");
	sb_put_json_str(&sb, opt.calib_source);
	sb_puts(&sb, ",\"calib_requested_mode\":");
	sb_put_json_str(&sb, opt.calib_req_mode);
	sb_appendf(&sb, ",\"calib_mode_fallback\":%s",
		   opt.calib_mode_fallback ? "true" : "false");
	sb_appendf(&sb, ",\"calib_bytes\":%u,\"calib_busy\":%s",
		   (unsigned int)opt.calib_bytes,
		   opt.calib_busy ? "true" : "false");
	sb_puts(&sb, ",\"a2_status\":");
	sb_put_json_str(&sb, opt.a2_status);
	sb_puts(&sb, ",\"a2_page\":");
	sb_put_json_str(&sb, opt.a2_page);
	sb_puts(&sb, ",\"apd_lut_head\":");
	sb_put_json_str(&sb, opt.apd_lut_head);
	sb_appendf(&sb, ",\"ddm_tx_offset\":%.2f,\"ddm_rx_offset\":%.2f",
		   opt.ddm_tx_offset_db, opt.ddm_rx_offset_db);
	if (opt.valid_ddm) {
		sb_appendf(&sb,
			   ",\"temp_c\":%.2f,\"vcc_v\":%.3f,\"tx_bias_ma\":%.2f,"
			   "\"tx_power_dbm\":%.2f,\"rx_power_dbm\":%.2f,"
			   "\"tx_power_raw_dbm\":%.2f,\"rx_power_raw_dbm\":%.2f}",
			   opt.temp_c, opt.vcc_v, opt.tx_bias_ma,
			   opt.tx_power_dbm, opt.rx_power_dbm,
			   opt.tx_power_raw_dbm, opt.rx_power_raw_dbm);
	} else {
		sb_puts(&sb,
			",\"temp_c\":null,\"vcc_v\":null,\"tx_bias_ma\":null,"
			"\"tx_power_dbm\":null,\"rx_power_dbm\":null,"
			"\"tx_power_raw_dbm\":null,\"rx_power_raw_dbm\":null}");
	}

	/* Netdevs: native PON netdev + '<pon>.<vid>' VLAN subinterfaces ONLY */
	sb_puts(&sb, ",\"netdevs\":{\"pon\":");
	append_netdev_json(&sb, &pon_nd, true);
	sb_puts(&sb, ",\"vlans\":[");
	for (i = 0; i < nvlan; i++) {
		if (i > 0)
			sb_puts(&sb, ",");
		append_netdev_json(&sb, &vlans[i], true);
	}
	sb_puts(&sb, "]}");

	sb_appendf(&sb, ",\"sysfs\":{\"service_ready\":\"%u\",\"omci_tx_mode\":\"%u\",\"omci_ik_mode\":\"%u\"}",
		   info.service_ready ? 1U : 0U,
		   (unsigned int)info.omci_tx_mode,
		   (unsigned int)info.omci_ik_mode);

	sb_puts(&sb, ",\"pond\":");
	sb_puts(&sb, have_pond ? pond_sb.buf : "null");
	sb_puts(&sb, ",\"datapath\":");
	sb_puts(&sb, have_dp ? dp_sb.buf : "null");
	sb_puts(&sb, ",\"l2br\":");
	append_l2br_json(&sb, &l2st, have_l2br);
	sb_puts(&sb, "}\n");

	if (!sb.oom && sb.buf)
		fputs(sb.buf, stdout);

	sb_free(&sb);
	sb_free(&pond_sb);
	sb_free(&dp_sb);
	zte_secure_zero(&fac, sizeof(fac));
	zte_secure_zero(&ucfg, sizeof(ucfg));
	return 0;
}

static int cmd_status_human(const char *dev_path, const char *pon_cfg_path,
			    const char *sock_path)
{
	struct zte_factory_info fac;
	struct zte_uci_cfg ucfg;
	struct zte_pon_info info;
	struct zte_pon_l2br_status l2st;
	struct zte_pon_epon_info einfo;
	struct pon_sysfs_extra ex;
	struct pon_optical_telemetry opt;
	struct pon_netdev_stat pon_nd, vlans[16];
	struct zte_strbuf pond_sb, dp_sb;
	bool have_l2br, have_epon = false;
	size_t nvlan, i;
	int fd;

	(void)zte_load_factory_info(&fac, false);
	(void)zte_load_uci_cfg(pon_cfg_path, "/etc/config/zte-pon", &fac, &ucfg);

	fd = open_pon_rdonly(dev_path, &info);
	if (fd < 0) {
		fprintf(stderr, "zte-ponctl: %s unavailable (%s)\n",
			dev_path, strerror(-fd));
		zte_secure_zero(&fac, sizeof(fac));
		zte_secure_zero(&ucfg, sizeof(ucfg));
		return 1;
	}
	memset(&l2st, 0, sizeof(l2st));
	memset(&einfo, 0, sizeof(einfo));
	have_l2br = (ioctl(fd, ZTE_PON_IOC_GET_L2BR, &l2st) == 0);
	if (zte_mode_is_epon(info.pon_mode))
		have_epon = (ioctl(fd, ZTE_PON_IOC_GET_EPON_INFO, &einfo) == 0);
	close(fd);

	load_sysfs_extra(ucfg.netdev, &ex);
	read_optical_telemetry(ucfg.netdev, ucfg.i2c_bus, ucfg.ddm_tx_offset_db, ucfg.ddm_rx_offset_db, &opt);
	read_netdev_stat(ucfg.netdev, &pon_nd);
	nvlan = collect_pon_vlan_stats(ucfg.netdev, vlans, 16U);

	printf("=== ZTE ZX279133 Native PON Status (ABI v%u) ===\n",
	       (unsigned int)info.abi_version);
	printf("Model / Factory SN : %s (%s) / %s\n",
	       fac.model[0] ? fac.model : ucfg.equipment_id,
	       fac.hw_ver[0] ? fac.hw_ver : ucfg.hw_ver,
	       fac.sn[0] ? fac.sn : "-");
	printf("PON Mode / State   : %s -> %s (init=%u, tx_laser=%u)\n",
	       zte_mode_to_str(info.pon_mode),
	       zte_onu_state_str(info.onu_state, info.pon_mode),
	       (unsigned int)info.initialized,
	       (unsigned int)info.tx_enabled);
	printf("Signal / SerDes    : LOS=%u OPSD=%u PLL=%u CDR=%u SYNC=%u (%s)\n",
	       (unsigned int)info.rx_los, (unsigned int)info.bosa_opsd,
	       (unsigned int)info.pll_locked, (unsigned int)info.cdr_locked,
	       (unsigned int)info.ds_synced, ex.serdes_sequence);
	if (have_epon) {
		printf("EPON LLID / Reg    : reg=%u llid_idx=%u assigned_llid=0x%04x mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
		       (unsigned int)einfo.registered,
		       (unsigned int)einfo.llid_idx,
		       (unsigned int)einfo.assigned_llid,
		       einfo.mac_addr[0], einfo.mac_addr[1], einfo.mac_addr[2],
		       einfo.mac_addr[3], einfo.mac_addr[4], einfo.mac_addr[5]);
		printf("EPON MPCP Cnts     : DisGate=%u NorGate=%u Reg=%u | RegReq=%u RegAck=%u Report=%u\n",
		       (unsigned int)einfo.mpcp_rx_disgate,
		       (unsigned int)einfo.mpcp_rx_norgate,
		       (unsigned int)einfo.mpcp_rx_register,
		       (unsigned int)einfo.mpcp_tx_reg_req,
		       (unsigned int)einfo.mpcp_tx_reg_ack,
		       (unsigned int)einfo.mpcp_tx_report);
		printf("EPON Sync / FEC    : dn_sync=0x%x llid_ctr=0x%x los=0x%x | FEC rx=%u tx=%u ok=%u corr=%u uncorr=%u crc32=%u\n",
		       (unsigned int)einfo.dn_sync_reg,
		       (unsigned int)einfo.reg_state_reg,
		       (unsigned int)einfo.los_reg,
		       (unsigned int)einfo.fec_rx_en,
		       (unsigned int)einfo.fec_tx_en,
		       (unsigned int)einfo.fec_ok_blocks,
		       (unsigned int)einfo.fec_corr_cwds,
		       (unsigned int)einfo.fec_uncorr_blks,
		       (unsigned int)einfo.rx_crc32_errs);
		printf("EPON OAM / Crypt   : OAM rx=%u tx=%u | churning=%u (idx=%u, keys=%u) nack=%u dereg=%u\n",
		       (unsigned int)einfo.rx_oam_cnt,
		       (unsigned int)einfo.tx_oam_cnt,
		       (unsigned int)einfo.churning_active,
		       (unsigned int)einfo.churning_key_idx,
		       (unsigned int)einfo.churning_keys_set,
		       (unsigned int)einfo.mpcp_nack_cnt,
		       (unsigned int)einfo.mpcp_dereg_cnt);
		printf("EPON Health / UOPC : eop_err=%u l1_recov=%u l2_recov=%u | pre_gap=0x%08x sel0=0x%08x red_fec=%u\n",
		       (unsigned int)einfo.eop_err_cnt,
		       (unsigned int)einfo.l1_recov_cnt,
		       (unsigned int)einfo.l2_recov_cnt,
		       (unsigned int)einfo.uopc_pre_gap,
		       (unsigned int)einfo.uopc_fifo_sel0,
		       (unsigned int)einfo.red_fec_en);
		if (!einfo.registered && einfo.mpcp_rx_disgate > 20U &&
		    einfo.mpcp_tx_reg_req > 10U && einfo.mpcp_tx_reg_ack == 0U) {
			printf("Diagnostic Hint    : DisGate=%u & RegReq=%u active but 0 RegAck from OLT — check (1) 1270nm XG-PON BOSA vs pure 1310nm narrowband OLT filter wavelength mismatch, (2) cloned PON MAC, and (3) OLT LOID/MAC whitelist.\n",
			       (unsigned int)einfo.mpcp_rx_disgate,
			       (unsigned int)einfo.mpcp_tx_reg_req);
		}
	} else {
		printf("ONU-ID / EqD       : %u (%#x) / %u\n",
		       (unsigned int)info.onu_id, (unsigned int)info.onu_id,
		       (unsigned int)info.eqd);
		printf("Active SN / LOID   : %s / %s (auth=%s)\n",
		       info.sn[0] ? info.sn : "-",
		       info.loid[0] ? info.loid : "-",
		       info.loid_auth_status == 0xffU ? "unreported" :
		       zte_auth_meaning_str((int)info.loid_auth_status));
		printf("PLOAM / OMCI Cnts  : PLOAM rx=%u tx=%u | OMCI rx=%u tx=%u ugem_tx=%u mic_ok=%u\n",
		       (unsigned int)info.ploam_rx_cnt, (unsigned int)info.ploam_tx_cnt,
		       (unsigned int)info.omci_rx_cnt, (unsigned int)info.omci_tx_cnt,
		       (unsigned int)info.ugem_omcc_tx_pkts,
		       (unsigned int)info.omci_mic_verified);
	}
	if (have_epon) {
		printf("Active SN / LOID   : %s / %s (auth=%s)\n",
		       info.sn[0] ? info.sn : "-",
		       info.loid[0] ? info.loid : "-",
		       info.loid_auth_status == 0xffU ? "unreported" :
		       zte_auth_meaning_str((int)info.loid_auth_status));
	}
	printf("IRQ / Recoveries   : irq=%llu fifo_recov=%u o5_recov=%u deact=%u dis_sn=%u\n",
	       (unsigned long long)ex.irq_cnt,
	       (unsigned int)info.omci_fifo_recoveries,
	       (unsigned int)info.o5_stall_recoveries,
	       (unsigned int)info.deactivate_cnt,
	       (unsigned int)info.disable_sn_cnt);
	if (opt.valid_ddm) {
		printf("Optical DDM (bus=%s, chip=%s): RX=%.2f dBm TX=%.2f dBm Bias=%.2f mA Temp=%.2f C Vcc=%.3f V",
		       opt.i2c_bus, opt.chip,
		       opt.rx_power_dbm, opt.tx_power_dbm, opt.tx_bias_ma,
		       opt.temp_c, opt.vcc_v);
		if (fabs(opt.ddm_rx_offset_db) >= 0.005 ||
		    fabs(opt.ddm_tx_offset_db) >= 0.005)
			printf(" (offset RX=%+.2f TX=%+.2f dB, raw RX=%.2f TX=%.2f dBm)",
			       opt.ddm_rx_offset_db, opt.ddm_tx_offset_db,
			       opt.rx_power_raw_dbm, opt.tx_power_raw_dbm);
		putchar('\n');
	} else {
		printf("Optical DDM (bus=%s, chip=%s): %s\n",
		       opt.i2c_bus, opt.chip, opt.a2_status);
	}
	if (opt.calib_bus >= 0) {
		printf("Optical calibration (bus=%d, chip=%s): %s",
		       opt.calib_bus, opt.calib_chip, opt.calib_status);
		if (opt.calib_source[0] && strcmp(opt.calib_source, "none") != 0)
			printf(" (src=%s%s)",
			       opt.calib_source,
			       opt.calib_mode_fallback ?
			       ", cross-mode fallback: single-mode XG-PON BOSA" : "");
		printf("\n");
	}
	printf("Datapath / Netdevs : service_ready=%u flows=%u | %s(%s, mac=%s, carrier=%d, rx=%llu, tx=%llu)\n",
	       (unsigned int)info.service_ready,
	       (unsigned int)info.flow_count,
	       pon_nd.name, pon_nd.operstate,
	       pon_nd.mac[0] ? pon_nd.mac : "-",
	       pon_nd.carrier,
	       (unsigned long long)pon_nd.rx_packets,
	       (unsigned long long)pon_nd.tx_packets);
	for (i = 0; i < nvlan; i++) {
		printf("  VLAN Subif       : %s (%s, carrier=%d, rx=%llu, tx=%llu)\n",
		       vlans[i].name, vlans[i].operstate, vlans[i].carrier,
		       (unsigned long long)vlans[i].rx_packets,
		       (unsigned long long)vlans[i].tx_packets);
	}
	if (have_l2br)
		print_l2br_human(&l2st, false);

	sb_init(&pond_sb, 512);
	sb_init(&dp_sb, 512);
	if (query_pond_ipc(sock_path, "STATUS\n", &pond_sb))
		printf("Daemon Status      : %s\n", pond_sb.buf);
	if (query_pond_ipc(sock_path, "DATAPATH\n", &dp_sb))
		printf("Daemon Datapath    : %s\n", dp_sb.buf);
	else if (query_kernel_datapath_json(dev_path, &dp_sb))
		printf("Kernel Datapath    : %s\n", dp_sb.buf);
	sb_free(&pond_sb);
	sb_free(&dp_sb);

	zte_secure_zero(&fac, sizeof(fac));
	zte_secure_zero(&ucfg, sizeof(ucfg));
	return 0;
}

static int send_kernel_cfg(const char *dev_path, const struct zte_pon_config *kcfg)
{
	int fd = open(dev_path, O_RDONLY | O_CLOEXEC);
	int ret = 0;

	if (fd < 0) {
		fprintf(stderr, "zte-ponctl: open %s failed: %s\n",
			dev_path, strerror(errno));
		return 1;
	}
	if (ioctl(fd, ZTE_PON_IOC_SET_CONFIG, kcfg) < 0) {
		fprintf(stderr, "zte-ponctl: ZTE_PON_IOC_SET_CONFIG failed: %s\n",
			strerror(errno));
		ret = 1;
	}
	close(fd);
	return ret;
}

static void notify_pond_reload(const char *sock_path)
{
	struct zte_strbuf resp;

	sb_init(&resp, 128);
	(void)query_pond_ipc(sock_path, "RELOAD\n", &resp);
	sb_free(&resp);
}

static int apply_pon_netdev_mac(const struct zte_factory_info *fac,
				const struct zte_uci_cfg *ucfg,
				bool quiet_missing, bool *changed_out);

static int cmd_apply(const char *dev_path, const char *pon_cfg_path,
		     const char *sock_path, bool force_reinit,
		     const char *override_mode, bool require_sn)
{
	struct zte_factory_info fac;
	struct zte_uci_cfg ucfg;
	struct zte_pon_config kcfg;
	bool mac_changed = false;
	int rc;

	(void)zte_load_factory_info(&fac, false);
	(void)zte_load_uci_cfg(pon_cfg_path, "/etc/config/zte-pon", &fac, &ucfg);

	memset(&kcfg, 0, sizeof(kcfg));
	if (!ucfg.enabled && !override_mode) {
		kcfg.flags = ZTE_PON_CFG_F_STOP_LASER;
		rc = send_kernel_cfg(dev_path, &kcfg);
		notify_pond_reload(sock_path);
		zte_secure_zero(&fac, sizeof(fac));
		zte_secure_zero(&ucfg, sizeof(ucfg));
		return rc;
	}

	if (require_sn && !zte_parse_sn_8b(ucfg.sn, ucfg.sn_bytes)) {
		fprintf(stderr, "zte-ponctl: configure a valid PON serial number or load factory identity\n");
		zte_secure_zero(&fac, sizeof(fac));
		zte_secure_zero(&ucfg, sizeof(ucfg));
		return 1;
	}

	/* Apply custom PON MAC (or restore factory MAC if cleared) before link init */
	(void)apply_pon_netdev_mac(&fac, &ucfg, true, &mac_changed);

	kcfg.pon_mode = override_mode ? zte_mode_from_str(override_mode) : ucfg.pon_mode;
	kcfg.flags = ZTE_PON_CFG_F_SET_MODE | ZTE_PON_CFG_F_SET_TUNING;
	if (force_reinit)
		kcfg.flags |= ZTE_PON_CFG_F_FORCE_REINIT;
	if (mac_changed && !(kcfg.flags & ZTE_PON_CFG_F_FORCE_REINIT) &&
	    zte_mode_is_epon(kcfg.pon_mode)) {
		struct zte_pon_info cur_info;
		int info_fd = open_pon_rdonly(dev_path, &cur_info);

		if (info_fd >= 0) {
			close(info_fd);
			if (zte_mode_is_epon(cur_info.pon_mode) &&
			    cur_info.initialized && !cur_info.rx_los &&
			    cur_info.onu_state >= 5U)
				kcfg.flags |= ZTE_PON_CFG_F_REREGISTER;
		}
	}
	kcfg.omci_tx_mode = ucfg.omci_tx_mode;
	kcfg.omci_ik_mode = ucfg.omci_ik_mode;

	if (ucfg.sn[0] || ucfg.loid[0] || ucfg.loid_passwd[0] || ucfg.regid[0]) {
		kcfg.flags |= ZTE_PON_CFG_F_SET_CRED;
		snprintf(kcfg.sn, sizeof(kcfg.sn), "%s", ucfg.sn);
		snprintf(kcfg.loid, sizeof(kcfg.loid), "%s", ucfg.loid);
		snprintf(kcfg.loid_passwd, sizeof(kcfg.loid_passwd), "%s", ucfg.loid_passwd);
		snprintf(kcfg.regid, sizeof(kcfg.regid), "%s", ucfg.regid);
	}

	rc = send_kernel_cfg(dev_path, &kcfg);
	if (rc == 0)
		notify_pond_reload(sock_path);

	zte_secure_zero(&kcfg, sizeof(kcfg));
	zte_secure_zero(&fac, sizeof(fac));
	zte_secure_zero(&ucfg, sizeof(ucfg));
	return rc;
}

static int cmd_omci_dump(const char *dev_path, bool as_json)
{
	struct zte_pon_omci_cap cap;
	struct zte_strbuf sb;
	uint32_t i;
	int fd;

	fd = open(dev_path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "zte-ponctl: open %s failed: %s\n",
			dev_path, strerror(errno));
		return 1;
	}
	memset(&cap, 0, sizeof(cap));
	if (ioctl(fd, ZTE_PON_IOC_GET_OMCI_CAP, &cap) < 0) {
		fprintf(stderr, "zte-ponctl: ZTE_PON_IOC_GET_OMCI_CAP failed: %s\n",
			strerror(errno));
		close(fd);
		return 1;
	}
	close(fd);

	if (as_json) {
		sb_init(&sb, 4096);
		sb_appendf(&sb, "{\"total_captured\":%u,\"count\":%u,\"frames\":[",
			   (unsigned int)cap.total_captured,
			   (unsigned int)cap.count);
		for (i = 0; i < cap.count && i < ZTE_PON_OMCI_CAP_RING_SIZE; i++) {
			const struct zte_pon_omci_cap_entry *e = &cap.entries[i];
			size_t hex_len = e->len < 64U ? e->len : 64U;
			char hex[132];
			uint16_t tci = 0, cid = 0, eid = 0;
			uint8_t mt = 0, act = 0, dev_id = 0;

			if (hex_len >= 8U) {
				tci = (uint16_t)(((uint16_t)e->pdu[0] << 8) | e->pdu[1]);
				mt = e->pdu[2];
				act = mt & 0x1fU;
				dev_id = e->pdu[3];
				cid = (uint16_t)(((uint16_t)e->pdu[4] << 8) | e->pdu[5]);
				eid = (uint16_t)(((uint16_t)e->pdu[6] << 8) | e->pdu[7]);
			}
			zte_bytes_to_hex(e->pdu, hex_len, hex, false);
			if (i > 0)
				sb_puts(&sb, ",");
			sb_appendf(&sb,
				   "{\"mono_ns\":%llu,\"dir\":\"%s\",\"len\":%u,\"mic_ok\":%s,"
				   "\"tci\":%u,\"dev_id\":\"0x%02x\",\"class_id\":%u,\"me_name\":",
				   (unsigned long long)e->mono_ns,
				   e->dir == 1U ? "RX" : "TX",
				   (unsigned int)e->len,
				   e->mic_ok ? "true" : "false",
				   (unsigned int)tci,
				   (unsigned int)dev_id,
				   (unsigned int)cid);
			sb_put_json_str(&sb, zte_omci_me_name(cid));
			sb_appendf(&sb, ",\"entity_id\":%u,\"action\":%u,\"action_name\":",
				   (unsigned int)eid, (unsigned int)act);
			sb_put_json_str(&sb, zte_omci_action_name(act));
			sb_appendf(&sb, ",\"ak\":%s,\"hex\":",
				   (mt & 0x20U) ? "true" : "false");
			sb_put_json_str(&sb, hex);
			sb_puts(&sb, "}");
		}
		sb_puts(&sb, "]}\n");
		if (!sb.oom && sb.buf)
			fputs(sb.buf, stdout);
		sb_free(&sb);
		return 0;
	}

	printf("=== OMCI Ring Snapshot (captured=%u, showing=%u) ===\n",
	       (unsigned int)cap.total_captured, (unsigned int)cap.count);
	for (i = 0; i < cap.count && i < ZTE_PON_OMCI_CAP_RING_SIZE; i++) {
		const struct zte_pon_omci_cap_entry *e = &cap.entries[i];
		size_t hex_len = e->len < 24U ? e->len : 24U;
		char hex[56];
		uint16_t tci = 0, cid = 0, eid = 0;
		uint8_t mt = 0, act = 0, dev_id = 0;

		if (e->len >= 8U) {
			tci = (uint16_t)(((uint16_t)e->pdu[0] << 8) | e->pdu[1]);
			mt = e->pdu[2];
			act = mt & 0x1fU;
			dev_id = e->pdu[3];
			cid = (uint16_t)(((uint16_t)e->pdu[4] << 8) | e->pdu[5]);
			eid = (uint16_t)(((uint16_t)e->pdu[6] << 8) | e->pdu[7]);
		}
		zte_bytes_to_hex(e->pdu, hex_len, hex, false);
		printf("[%02u] %9.3fs %-2s len=%-3u mic=%u TCI=%#06x dev=%#04x %s%s %s(%u):%#06x %s\n",
		       (unsigned int)i,
		       (double)e->mono_ns / 1e9,
		       e->dir == 1U ? "RX" : "TX",
		       (unsigned int)e->len,
		       (unsigned int)e->mic_ok,
		       (unsigned int)tci,
		       (unsigned int)dev_id,
		       zte_omci_action_name(act),
		       (mt & 0x20U) ? "Resp" : "",
		       zte_omci_me_name(cid),
		       (unsigned int)cid,
		       (unsigned int)eid,
		       hex);
	}
	return 0;
}

static int cmd_diag_snap(const char *dev_path, const char *out_path)
{
	struct zte_pon_diag_snap snap;
	FILE *fp;
	int fd;
	size_t wr;

	fd = open(dev_path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return 1;
	memset(&snap, 0, sizeof(snap));
	if (ioctl(fd, ZTE_PON_IOC_GET_DIAG_SNAP, &snap) < 0) {
		close(fd);
		return 1;
	}
	close(fd);

	if (out_path && strcmp(out_path, "-") != 0) {
		fp = fopen(out_path, "wb");
		if (!fp)
			return 1;
		wr = fwrite(&snap, 1, sizeof(snap), fp);
		fclose(fp);
		return wr == sizeof(snap) ? 0 : 1;
	}
	wr = fwrite(&snap, 1, sizeof(snap), stdout);
	fflush(stdout);
	return wr == sizeof(snap) ? 0 : 1;
}

static int cmd_ddm(const char *pon_cfg_path)
{
	struct zte_uci_cfg ucfg;
	struct pon_optical_telemetry opt;

	(void)zte_load_uci_cfg(pon_cfg_path, "/etc/config/zte-pon", NULL, &ucfg);
	read_optical_telemetry(ucfg.netdev, ucfg.i2c_bus, ucfg.ddm_tx_offset_db, ucfg.ddm_rx_offset_db, &opt);
	zte_secure_zero(&ucfg, sizeof(ucfg));
	printf("chip=%s\ni2c_bus=%s\na2_page=%s\na2_status=%s\n",
	       opt.chip, opt.i2c_bus, opt.a2_page, opt.a2_status);
	if (opt.calib_bus >= 0)
		printf("calib_bus=%d\n", opt.calib_bus);
	else
		printf("calib_bus=unknown\n");
	printf("calib_chip=%s\ncalib_partition=%s\ncalib_status=%s\n"
	       "calib_source=%s\ncalib_requested_mode=%s\ncalib_mode_fallback=%u\n"
	       "calib_bytes=%u\ncalib_busy=%u\napd_lut_head=%s\n"
	       "ddm_tx_offset=%.2f\nddm_rx_offset=%.2f\n",
	       opt.calib_chip, opt.calib_part, opt.calib_status,
	       opt.calib_source,
	       opt.calib_req_mode[0] ? opt.calib_req_mode : "unknown",
	       opt.calib_mode_fallback ? 1U : 0U,
	       (unsigned int)opt.calib_bytes, opt.calib_busy ? 1U : 0U,
	       opt.apd_lut_head, opt.ddm_tx_offset_db, opt.ddm_rx_offset_db);
	if (opt.valid_ddm) {
		printf("temp_c=%.2f\nvcc_v=%.3f\ntx_bias_ma=%.2f\n"
		       "tx_power_dbm=%.2f\nrx_power_dbm=%.2f\n"
		       "tx_power_raw_dbm=%.2f\nrx_power_raw_dbm=%.2f\n",
		       opt.temp_c, opt.vcc_v, opt.tx_bias_ma,
		       opt.tx_power_dbm, opt.rx_power_dbm,
		       opt.tx_power_raw_dbm, opt.rx_power_raw_dbm);
	}
	return 0;
}

static int cmd_factory(bool refresh)
{
	struct zte_factory_info fac;
	int ret = zte_load_factory_info(&fac, refresh);

	if (ret < 0) {
		fprintf(stderr, "zte-ponctl: factory parameter partition unavailable (%s)\n",
			strerror(-ret));
		return 1;
	}
	printf("param_partition=%s\nmodel=%s\nhw_ver=%s\nsn=%s\nvendor_id=%s\n"
	       "vssn=%s\nmac=%s\nregid=%s\nloid=%s\nhas_loid_password=%u\n",
	       fac.param_part, fac.model, fac.hw_ver, fac.sn, fac.vendor_id,
	       fac.vssn, fac.mac, fac.regid[0] ? "***SET***" : "",
	       fac.loid, fac.loid_passwd[0] ? 1U : 0U);
	zte_secure_zero(&fac, sizeof(fac));
	return 0;
}

static void mac_add_offset(const uint8_t base[6], uint32_t offset, uint8_t out[6])
{
	uint32_t nic = ((uint32_t)base[3] << 16) |
		       ((uint32_t)base[4] << 8) |
		       (uint32_t)base[5];

	nic = (nic + offset) & 0x00ffffffU;
	out[0] = base[0];
	out[1] = base[1];
	out[2] = base[2];
	out[3] = (uint8_t)((nic >> 16) & 0xffU);
	out[4] = (uint8_t)((nic >> 8) & 0xffU);
	out[5] = (uint8_t)(nic & 0xffU);
}

static bool netdev_driver_is(const char *ifname, const char * const *allowed,
			     size_t n_allowed)
{
	char path[300], link_buf[256];
	const char *base_name;
	ssize_t n;
	size_t idx;

	snprintf(path, sizeof(path), "/sys/class/net/%s/device/driver", ifname);
	n = readlink(path, link_buf, sizeof(link_buf) - 1);
	if (n <= 0)
		return false;
	link_buf[n] = '\0';
	base_name = strrchr(link_buf, '/');
	base_name = base_name ? base_name + 1 : link_buf;
	for (idx = 0; idx < n_allowed; idx++) {
		if (strcmp(base_name, allowed[idx]) == 0)
			return true;
	}
	return false;
}

static bool find_pon_netdev_name(char *out, size_t out_sz)
{
	static const char * const drv_bases[] = {
		"/sys/bus/platform/drivers/zx279133-pon",
		"/sys/bus/platform/drivers/zx279133-pon-hw",
	};
	static const char * const pon_drvs[] = {
		"zx279133-pon", "zx279133-pon-hw"
	};
	static const char * const eth_drvs[] = { "zx279133-eth" };
	struct stat sb;
	size_t di;

	out[0] = '\0';
	for (di = 0; di < sizeof(drv_bases) / sizeof(drv_bases[0]); di++) {
		DIR *drv_dir = opendir(drv_bases[di]);
		struct dirent *ent;

		if (!drv_dir)
			continue;
		while ((ent = readdir(drv_dir)) != NULL) {
			char net_path[320];
			DIR *net_dir;
			struct dirent *nent;

			if (ent->d_name[0] == '.')
				continue;
			if ((size_t)snprintf(net_path, sizeof(net_path),
					     "%s/%s/net", drv_bases[di],
					     ent->d_name) >= sizeof(net_path))
				continue;
			net_dir = opendir(net_path);
			if (!net_dir)
				continue;
			while ((nent = readdir(net_dir)) != NULL) {
				if (nent->d_name[0] == '.' ||
				    strlen(nent->d_name) >= out_sz)
					continue;
				snprintf(out, out_sz, "%.*s",
					 (int)(out_sz - 1), nent->d_name);
				closedir(net_dir);
				closedir(drv_dir);
				return true;
			}
			closedir(net_dir);
		}
		closedir(drv_dir);
	}
	if (netdev_driver_is("pon", pon_drvs, sizeof(pon_drvs) / sizeof(pon_drvs[0]))) {
		snprintf(out, out_sz, "pon");
		return true;
	}
	/*
	 * SK-D840N exposes the optical PON WAN interface as eth0 (zx279133-eth)
	 * paired with zx279133-pon-hw / /dev/zte-pon.
	 */
	if (stat("/sys/class/net/eth0", &sb) == 0 &&
	    stat("/sys/class/net/pon", &sb) != 0 &&
	    netdev_driver_is("eth0", eth_drvs, 1) &&
	    (stat(ZTE_PON_DEV_PATH, &sb) == 0 ||
	     stat("/sys/bus/platform/drivers/zx279133-pon-hw", &sb) == 0 ||
	     stat("/sys/class/net/eth0/pon_bosa", &sb) == 0 ||
	     stat("/sys/class/net/eth0/pon_serdes", &sb) == 0)) {
		snprintf(out, out_sz, "eth0");
		return true;
	}
	return false;
}

static bool is_dsa_conduit_netdev(const char *ifname)
{
	static const char * const conduit_drvs[] = { "zx279133-lan-conduit" };
	char path[320];
	struct stat sb;

	if (!ifname || !*ifname)
		return false;
	if (strncmp(ifname, "lan-cpu", 7) == 0)
		return true;
	if (netdev_driver_is(ifname, conduit_drvs, 1))
		return true;
	snprintf(path, sizeof(path), "/sys/class/net/%s/dsa/tagging", ifname);
	if (stat(path, &sb) == 0)
		return true;
	return false;
}

static bool is_pon_wan_netdev(const char *ifname, const char *pon_name)
{
	char path[320];
	struct stat sb;

	if (!ifname || !*ifname)
		return false;
	if (pon_name && pon_name[0] && strcmp(ifname, pon_name) == 0)
		return true;
	snprintf(path, sizeof(path), "/sys/class/net/%s/pon_bosa", ifname);
	if (stat(path, &sb) == 0)
		return true;
	snprintf(path, sizeof(path), "/sys/class/net/%s/pon_serdes", ifname);
	if (stat(path, &sb) == 0)
		return true;
	return false;
}

static int parse_lan_index(const char *ifname);

static bool is_dsa_lan_port(const char *ifname)
{
	char path[320];
	struct stat sb;

	if (!ifname || parse_lan_index(ifname) < 1)
		return false;
	snprintf(path, sizeof(path), "/sys/class/net/%s/dsa", ifname);
	if (stat(path, &sb) == 0)
		return true;
	snprintf(path, sizeof(path), "/sys/class/net/%s/phys_switch_id", ifname);
	if (stat(path, &sb) == 0)
		return true;
	return false;
}

static int parse_lan_index(const char *ifname)
{
	const char *p;
	unsigned int val = 0;

	if (strncmp(ifname, "lan", 3) != 0)
		return -1;
	p = ifname + 3;
	if (!*p || *p == '0')
		return -1;
	while (*p) {
		if (!isdigit((unsigned char)*p))
			return -1;
		val = val * 10U + (unsigned int)(*p - '0');
		if (val > 15U)
			return -1;
		p++;
	}
	return (int)val;
}

static int set_iface_mac(int sock, const char *ifname, const uint8_t mac[6],
			 bool *changed)
{
	if (changed)
		*changed = false;
#ifdef __linux__
	{
		struct ifreq ifr;

		memset(&ifr, 0, sizeof(ifr));
		snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
		if (ioctl(sock, SIOCGIFHWADDR, &ifr) == 0 &&
		    memcmp(ifr.ifr_hwaddr.sa_data, mac, 6) == 0)
			return 0;

		memset(&ifr, 0, sizeof(ifr));
		snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
		ifr.ifr_hwaddr.sa_family = ARPHRD_ETHER;
		memcpy(ifr.ifr_hwaddr.sa_data, mac, 6);
		if (ioctl(sock, SIOCSIFHWADDR, &ifr) < 0)
			return -errno;
		if (changed)
			*changed = true;
		return 0;
	}
#else
	(void)sock;
	(void)ifname;
	(void)mac;
	return -EOPNOTSUPP;
#endif
}

static int apply_pon_netdev_mac(const struct zte_factory_info *fac,
				const struct zte_uci_cfg *ucfg,
				bool quiet_missing, bool *changed_out)
{
	uint8_t mac[6];
	char pon_name[32];
	bool has_mac = false, chg = false;
	int sock, ret;

	if (changed_out)
		*changed_out = false;
	if (ucfg && ucfg->pon_mac_set) {
		memcpy(mac, ucfg->pon_mac_bytes, 6U);
		has_mac = true;
	} else if (fac && fac->valid && zte_parse_mac_str(fac->mac, mac)) {
		has_mac = true;
	}
	if (!has_mac)
		return 0;

	if (!find_pon_netdev_name(pon_name, sizeof(pon_name))) {
		if (ucfg && ucfg->netdev[0]) {
			char sys_path[64];
			struct stat sb;

			snprintf(sys_path, sizeof(sys_path), "/sys/class/net/%s",
				 ucfg->netdev);
			if (stat(sys_path, &sb) == 0) {
				snprintf(pon_name, sizeof(pon_name), "%s",
					 ucfg->netdev);
			} else {
				return quiet_missing ? 0 : -ENODEV;
			}
		} else {
			return quiet_missing ? 0 : -ENODEV;
		}
	}

	sock = socket(AF_INET, SOCK_DGRAM, 0);
	if (sock < 0)
		return -errno;
	ret = set_iface_mac(sock, pon_name, mac, &chg);
	close(sock);
	if (ret < 0 && !quiet_missing) {
		fprintf(stderr, "zte-ponctl: set %s MAC failed: %s\n",
			pon_name, strerror(-ret));
	}
	if (ret == 0 && changed_out)
		*changed_out = chg;
	return ret;
}

static bool mac_in_list(const uint8_t cand[6], const uint8_t list[][6],
			size_t count)
{
	size_t i;

	for (i = 0; i < count; i++) {
		if (memcmp(cand, list[i], 6U) == 0)
			return true;
	}
	return false;
}

static int cmd_apply_mac(const char *pon_cfg_path, bool refresh, bool boot_only)
{
	static const char * const lan_drvs[] = {
		"zx279133-switch", "zx279133-eth", "zx279133-sg351-ge"
	};
	struct zte_factory_info fac;
	struct zte_uci_cfg ucfg;
	uint8_t base[6] = { 0 }, mac[6];
	uint8_t used_macs[32][6];
	uint8_t lan_custom_mac[16][6];
	bool lan_has_custom[16] = { 0 };
	uint8_t extra_custom_mac[8][6];
	bool extra_has_custom[8] = { 0 };
	size_t used_cnt = 0;
	bool has_base;
	bool has_miniolt = false;
	char pon_name[32] = { 0 };
	char lan_names[16][32];
	char extra_names[8][32];
	const char *net_cfg = zte_get_net_cfg_path();
	uint32_t spare_off;
	int ret, sock, idx, max_lan_idx = 0, extra_cnt = 0, applied = 0, errors = 0;
	DIR *net_dir;
	struct dirent *ent;

	ret = zte_load_factory_info(&fac, refresh);
	has_base = (ret == 0 && zte_parse_mac_str(fac.mac, base));
	(void)zte_load_uci_cfg(pon_cfg_path, "/etc/config/zte-pon",
			       has_base ? &fac : NULL, &ucfg);

	if (!has_base && !ucfg.pon_mac_set) {
		fprintf(stderr,
			"zte-ponctl: valid factory MAC unavailable in parameter tags (%s)\n",
			ret < 0 ? strerror(-ret) : "invalid MAC");
		zte_secure_zero(&fac, sizeof(fac));
		zte_secure_zero(&ucfg, sizeof(ucfg));
		return 1;
	}
	zte_secure_zero(&fac, sizeof(fac));

	sock = socket(AF_INET, SOCK_DGRAM, 0);
	if (sock < 0) {
		fprintf(stderr, "zte-ponctl: socket failed: %s\n", strerror(errno));
		zte_secure_zero(&ucfg, sizeof(ucfg));
		return 1;
	}

	if (has_base)
		printf("base=%02x:%02x:%02x:%02x:%02x:%02x",
		       base[0], base[1], base[2], base[3], base[4], base[5]);
	else
		printf("base=none");

	if (find_pon_netdev_name(pon_name, sizeof(pon_name))) {
		bool chg = false;
		bool custom_pon = (!boot_only && ucfg.pon_mac_set) ||
				  (!has_base && ucfg.pon_mac_set);

		if (custom_pon)
			memcpy(mac, ucfg.pon_mac_bytes, 6U);
		else
			mac_add_offset(base, 0, mac);
		if (used_cnt < sizeof(used_macs) / sizeof(used_macs[0]))
			memcpy(used_macs[used_cnt++], mac, 6U);
		if (ucfg.pon_mac_set &&
		    !mac_in_list(ucfg.pon_mac_bytes, used_macs, used_cnt) &&
		    used_cnt < sizeof(used_macs) / sizeof(used_macs[0]))
			memcpy(used_macs[used_cnt++], ucfg.pon_mac_bytes, 6U);
		ret = set_iface_mac(sock, pon_name, mac, &chg);
		if (ret == 0) {
			printf(" %s=%02x:%02x:%02x:%02x:%02x:%02x%s",
			       pon_name, mac[0], mac[1], mac[2],
			       mac[3], mac[4], mac[5],
			       custom_pon ? "(custom)" : "");
			applied++;
		} else {
			fprintf(stderr, "\nzte-ponctl: set %s MAC failed: %s\n",
				pon_name, strerror(-ret));
			errors++;
		}
	} else if (ucfg.pon_mac_set &&
		   used_cnt < sizeof(used_macs) / sizeof(used_macs[0])) {
		memcpy(used_macs[used_cnt++], ucfg.pon_mac_bytes, 6U);
	}

	memset(lan_names, 0, sizeof(lan_names));
	memset(extra_names, 0, sizeof(extra_names));
	if (has_base) {
		net_dir = opendir("/sys/class/net");
		if (net_dir) {
			while ((ent = readdir(net_dir)) != NULL) {
				if (ent->d_name[0] == '.' ||
				    strchr(ent->d_name, '.') != NULL)
					continue;
				if (is_pon_wan_netdev(ent->d_name, pon_name))
					continue;
				if (is_dsa_conduit_netdev(ent->d_name))
					continue;
				if (!netdev_driver_is(ent->d_name, lan_drvs,
						      sizeof(lan_drvs) / sizeof(lan_drvs[0])) &&
				    !is_dsa_lan_port(ent->d_name))
					continue;
				if (strcmp(ent->d_name, "mini-olt") == 0) {
					has_miniolt = true;
					continue;
				}
				idx = parse_lan_index(ent->d_name);
				if (idx >= 1 && idx < 16) {
					snprintf(lan_names[idx],
						 sizeof(lan_names[idx]),
						 "lan%d", idx);
					if (idx > max_lan_idx)
						max_lan_idx = idx;
				} else if (extra_cnt < 8) {
					int pos = extra_cnt;

					while (pos > 0 &&
					       strcmp(ent->d_name,
						      extra_names[pos - 1]) < 0) {
						memcpy(extra_names[pos],
						       extra_names[pos - 1],
						       sizeof(extra_names[0]));
						pos--;
					}
					snprintf(extra_names[pos],
						 sizeof(extra_names[pos]),
						 "%.31s", ent->d_name);
					extra_cnt++;
				}
			}
			closedir(net_dir);
		}
	}

	if (!boot_only) {
		for (idx = 1; idx < 16; idx++) {
			if (!lan_names[idx][0])
				continue;
			if (zte_uci_read_netdev_mac(net_cfg, lan_names[idx],
						    lan_custom_mac[idx], NULL)) {
				lan_has_custom[idx] = true;
				if (!mac_in_list(lan_custom_mac[idx], used_macs, used_cnt) &&
				    used_cnt < sizeof(used_macs) / sizeof(used_macs[0]))
					memcpy(used_macs[used_cnt++], lan_custom_mac[idx], 6U);
			}
		}
		for (idx = 0; idx < extra_cnt; idx++) {
			if (zte_uci_read_netdev_mac(net_cfg, extra_names[idx],
						    extra_custom_mac[idx], NULL)) {
				extra_has_custom[idx] = true;
				if (!mac_in_list(extra_custom_mac[idx], used_macs, used_cnt) &&
				    used_cnt < sizeof(used_macs) / sizeof(used_macs[0]))
					memcpy(used_macs[used_cnt++], extra_custom_mac[idx], 6U);
			}
		}
	}

	spare_off = (uint32_t)(max_lan_idx + extra_cnt + 1);
	if (spare_off <= 8U)
		spare_off = 9U;

	for (idx = 1; idx < 16; idx++) {
		bool chg = false;

		if (!lan_names[idx][0])
			continue;
		if (lan_has_custom[idx]) {
			memcpy(mac, lan_custom_mac[idx], 6U);
		} else {
			mac_add_offset(base, (uint32_t)idx, mac);
			while (mac_in_list(mac, used_macs, used_cnt))
				mac_add_offset(base, spare_off++, mac);
			if (used_cnt < sizeof(used_macs) / sizeof(used_macs[0]))
				memcpy(used_macs[used_cnt++], mac, 6U);
		}
		ret = set_iface_mac(sock, lan_names[idx], mac, &chg);
		if (ret == 0) {
			printf(" %s=%02x:%02x:%02x:%02x:%02x:%02x%s",
			       lan_names[idx], mac[0], mac[1], mac[2],
			       mac[3], mac[4], mac[5],
			       lan_has_custom[idx] ? "(custom)" : "");
			applied++;
		} else {
			fprintf(stderr, "\nzte-ponctl: set %s MAC failed: %s\n",
				lan_names[idx], strerror(-ret));
			errors++;
		}
	}

	for (idx = 0; idx < extra_cnt; idx++) {
		bool chg = false;
		uint32_t off = (uint32_t)(max_lan_idx + 1 + idx);

		if (extra_has_custom[idx]) {
			memcpy(mac, extra_custom_mac[idx], 6U);
		} else {
			mac_add_offset(base, off, mac);
			while (mac_in_list(mac, used_macs, used_cnt))
				mac_add_offset(base, spare_off++, mac);
			if (used_cnt < sizeof(used_macs) / sizeof(used_macs[0]))
				memcpy(used_macs[used_cnt++], mac, 6U);
		}
		ret = set_iface_mac(sock, extra_names[idx], mac, &chg);
		if (ret == 0) {
			printf(" %s=%02x:%02x:%02x:%02x:%02x:%02x%s",
			       extra_names[idx], mac[0], mac[1], mac[2],
			       mac[3], mac[4], mac[5],
			       extra_has_custom[idx] ? "(custom)" : "");
			applied++;
		} else {
			fprintf(stderr, "\nzte-ponctl: set %s MAC failed: %s\n",
				extra_names[idx], strerror(-ret));
			errors++;
		}
	}

	if (has_base) {
		uint8_t br_mac[6];
		uint32_t br_off = 8U;

		do {
			mac_add_offset(base, br_off++, br_mac);
			br_mac[0] = (uint8_t)((br_mac[0] | 0x02U) & 0xfeU);
		} while (mac_in_list(br_mac, used_macs, used_cnt));
		printf(" br_lan_la=%02x:%02x:%02x:%02x:%02x:%02x",
		       br_mac[0], br_mac[1], br_mac[2],
		       br_mac[3], br_mac[4], br_mac[5]);
		if (has_miniolt) {
			bool chg = false;

			do {
				mac_add_offset(base, br_off++, mac);
				mac[0] = (uint8_t)((mac[0] | 0x02U) & 0xfeU);
			} while (mac_in_list(mac, used_macs, used_cnt) ||
				 memcmp(mac, br_mac, sizeof(mac)) == 0);
			ret = set_iface_mac(sock, "mini-olt", mac, &chg);
			if (ret == 0) {
				printf(" mini-olt=%02x:%02x:%02x:%02x:%02x:%02x",
				       mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
				applied++;
			} else {
				fprintf(stderr, "\nzte-ponctl: set mini-olt MAC failed: %s\n",
					strerror(-ret));
			}
		}
	}

	printf("\n");
	close(sock);
	zte_secure_zero(&ucfg, sizeof(ucfg));
	if (applied == 0 && errors == 0) {
		fprintf(stderr, "zte-ponctl: no PON/LAN interfaces found\n");
		return 1;
	}
	return errors ? 1 : 0;
}

static int run_uci_cmd(char *const argv[])
{
	pid_t pid = fork();
	int st = 0;

	if (pid < 0)
		return -1;
	if (pid == 0) {
		int nullfd = open("/dev/null", O_WRONLY);

		if (nullfd >= 0) {
			(void)dup2(nullfd, STDOUT_FILENO);
			(void)dup2(nullfd, STDERR_FILENO);
			close(nullfd);
		}
		execvp("uci", argv);
		_exit(127);
	}
	while (waitpid(pid, &st, 0) < 0) {
		if (errno != EINTR)
			return -1;
	}
	return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -1;
}

static int run_uci_capture(char *const argv[], struct zte_strbuf *out)
{
	int pfd[2];
	pid_t pid;
	char buf[1024];
	ssize_t n;
	int st = 0;

	if (pipe(pfd) < 0)
		return -1;
	pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		return -1;
	}
	if (pid == 0) {
		int nullfd = open("/dev/null", O_WRONLY);

		close(pfd[0]);
		(void)dup2(pfd[1], STDOUT_FILENO);
		close(pfd[1]);
		if (nullfd >= 0) {
			(void)dup2(nullfd, STDERR_FILENO);
			close(nullfd);
		}
		execvp("uci", argv);
		_exit(127);
	}
	close(pfd[1]);
	for (;;) {
		n = read(pfd[0], buf, sizeof(buf) - 1U);
		if (n > 0) {
			buf[n] = '\0';
			sb_puts(out, buf);
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		break;
	}
	close(pfd[0]);
	while (waitpid(pid, &st, 0) < 0) {
		if (errno != EINTR)
			return -1;
	}
	if (out->oom)
		return -1;
	return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -1;
}

static void strip_uci_quotes(const char *in, char *out, size_t out_sz)
{
	size_t len;

	if (!out || !out_sz)
		return;
	out[0] = '\0';
	if (!in)
		return;
	len = strlen(in);
	if (len >= 2U && ((in[0] == '\'' && in[len - 1U] == '\'') ||
			  (in[0] == '"' && in[len - 1U] == '"'))) {
		in++;
		len -= 2U;
	}
	if (len >= out_sz)
		len = out_sz - 1U;
	memcpy(out, in, len);
	out[len] = '\0';
}

static bool split_uci_pkg_path(const char *cfg_path, char *dir_out,
			       size_t dir_sz, char *pkg_out, size_t pkg_sz)
{
	const char *slash, *base, *p;

	if (dir_out && dir_sz)
		dir_out[0] = '\0';
	if (pkg_out && pkg_sz)
		pkg_out[0] = '\0';
	if (!cfg_path || !*cfg_path || strcmp(cfg_path, "/etc/config/pon") == 0) {
		snprintf(pkg_out, pkg_sz, "pon");
		return true;
	}
	slash = strrchr(cfg_path, '/');
	if (slash) {
		size_t dlen = (size_t)(slash - cfg_path);

		if (dlen == 0U) {
			snprintf(dir_out, dir_sz, "/");
		} else {
			if (dlen >= dir_sz)
				return false;
			memcpy(dir_out, cfg_path, dlen);
			dir_out[dlen] = '\0';
		}
		base = slash + 1;
	} else {
		snprintf(dir_out, dir_sz, ".");
		base = cfg_path;
	}
	if (!base[0] || strlen(base) >= pkg_sz)
		return false;
	for (p = base; *p; p++) {
		if (*p == '.' || isspace((unsigned char)*p))
			return false;
	}
	snprintf(pkg_out, pkg_sz, "%s", base);
	return true;
}

static int run_uci_pkg_op(const char *confdir, const char *op, const char *arg)
{
	if (confdir && *confdir) {
		char *argv[] = {
			"uci", "-c", (char *)confdir, "-q",
			(char *)op, (char *)arg, NULL
		};

		return run_uci_cmd(argv);
	}
	{
		char *argv[] = {
			"uci", "-q", (char *)op, (char *)arg, NULL
		};

		return run_uci_cmd(argv);
	}
}

static void sb_append_uci_opt_line(struct zte_strbuf *sb, const char *key,
				   const char *val)
{
	const char *p;

	sb_appendf(sb, "\toption %s '", key);
	for (p = val ? val : ""; *p; p++) {
		if (*p == '\r' || *p == '\n')
			continue;
		if (*p == '\'')
			sb_puts(sb, "'\\''");
		else
			sb_appendf(sb, "%c", *p);
	}
	sb_puts(sb, "'\n");
}

static bool parse_line_uci_words(const char *line, char *w0, size_t w0_sz,
				 char *w1, size_t w1_sz,
				 char *w2, size_t w2_sz)
{
	const char *p = line;
	char *outs[3] = { w0, w1, w2 };
	size_t szs[3] = { w0_sz, w1_sz, w2_sz };
	int idx;

	for (idx = 0; idx < 3; idx++) {
		size_t o = 0;
		char quote = 0;

		if (outs[idx] && szs[idx])
			outs[idx][0] = '\0';
		while (*p && isspace((unsigned char)*p))
			p++;
		if (!*p || *p == '#')
			continue;
		if (*p == '\'' || *p == '"')
			quote = *p++;
		while (*p) {
			if (quote) {
				if (*p == quote) {
					p++;
					break;
				}
				if (quote == '"' && *p == '\\' && p[1])
					p++;
			} else if (isspace((unsigned char)*p) || *p == '#') {
				break;
			}
			if (outs[idx] && o + 1U < szs[idx])
				outs[idx][o++] = *p;
			p++;
		}
		if (outs[idx] && szs[idx])
			outs[idx][o] = '\0';
	}
	return w0[0] != '\0';
}

static bool read_full_line(FILE *fp, struct zte_strbuf *line_sb)
{
	char chunk[512];
	bool got_any = false;

	line_sb->len = 0;
	if (line_sb->buf)
		line_sb->buf[0] = '\0';
	while (fgets(chunk, sizeof(chunk), fp)) {
		got_any = true;
		sb_puts(line_sb, chunk);
		if (line_sb->oom || strchr(chunk, '\n') != NULL)
			break;
	}
	return got_any && !line_sb->oom;
}

static int update_uci_file_opt(const char *cfg_path, const char *sec_name,
			       const char *key, const char *alias_del,
			       const char *val, const char *extra_key,
			       const char *extra_val)
{
	struct zte_strbuf out, line_sb;
	char tmp_path[512];
	FILE *fp;
	bool in_target = false, saw_target = false;
	bool wrote_key = false, wrote_extra = false;
	unsigned int attempt;
	int fd = -1, rc = 0;

	if (!cfg_path || !*cfg_path || !sec_name || !*sec_name || !key || !*key)
		return -EINVAL;

	sb_init(&out, 1024);
	sb_init(&line_sb, 512);
	fp = fopen(cfg_path, "r");
	if (fp) {
		while (read_full_line(fp, &line_sb)) {
			char w0[32], w1[64], w2[64];
			const char *line = line_sb.buf ? line_sb.buf : "";

			if (parse_line_uci_words(line, w0, sizeof(w0),
						 w1, sizeof(w1),
						 w2, sizeof(w2))) {
				if (!strcmp(w0, "config")) {
					if (in_target) {
						if (val && !wrote_key) {
							sb_append_uci_opt_line(&out, key, val);
							wrote_key = true;
						}
						if (extra_key && extra_val && !wrote_extra) {
							sb_append_uci_opt_line(&out, extra_key, extra_val);
							wrote_extra = true;
						}
					}
					in_target = (!strcmp(w1, "pon") &&
						     !strcmp(w2, sec_name));
					if (in_target)
						saw_target = true;
				} else if (in_target && !strcmp(w0, "option")) {
					if (!strcmp(w1, key)) {
						if (val && !wrote_key) {
							sb_append_uci_opt_line(&out, key, val);
							wrote_key = true;
						}
						continue;
					}
					if (alias_del && !strcmp(w1, alias_del))
						continue;
					if (extra_key && !strcmp(w1, extra_key)) {
						if (extra_val && !wrote_extra) {
							sb_append_uci_opt_line(&out, extra_key, extra_val);
							wrote_extra = true;
						}
						continue;
					}
				}
			}
			sb_puts(&out, line);
		}
		if (ferror(fp))
			rc = -EIO;
		fclose(fp);
	} else if (errno != ENOENT) {
		rc = -errno;
	}
	if (line_sb.oom)
		rc = -ENOMEM;
	sb_free(&line_sb);
	if (rc != 0) {
		sb_free(&out);
		return rc;
	}

	if (in_target) {
		if ((val && !wrote_key) || (extra_key && extra_val && !wrote_extra)) {
			if (out.len > 0U && out.buf && out.buf[out.len - 1U] != '\n')
				sb_puts(&out, "\n");
		}
		if (val && !wrote_key) {
			sb_append_uci_opt_line(&out, key, val);
			wrote_key = true;
		}
		if (extra_key && extra_val && !wrote_extra) {
			sb_append_uci_opt_line(&out, extra_key, extra_val);
			wrote_extra = true;
		}
	} else if (!saw_target && val) {
		if (out.len > 0U && out.buf && out.buf[out.len - 1U] != '\n')
			sb_puts(&out, "\n");
		sb_appendf(&out, "config pon '%s'\n", sec_name);
		sb_append_uci_opt_line(&out, key, val);
		if (extra_key && extra_val)
			sb_append_uci_opt_line(&out, extra_key, extra_val);
	}

	if (out.oom || !out.buf) {
		sb_free(&out);
		return -ENOMEM;
	}

	for (attempt = 0; attempt < 16U; attempt++) {
		int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%ld.%u",
				 cfg_path, (long)getpid(), attempt);

		if (n < 0 || (size_t)n >= sizeof(tmp_path)) {
			sb_free(&out);
			return -ENAMETOOLONG;
		}
		fd = open(tmp_path,
			  O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
			  0600);
		if (fd >= 0)
			break;
		if (errno != EEXIST) {
			rc = -errno;
			sb_free(&out);
			return rc;
		}
	}
	if (fd < 0) {
		sb_free(&out);
		return -EEXIST;
	}
	{
		size_t off = 0;

		if (fchmod(fd, 0600) != 0)
			rc = -errno;
		while (rc == 0 && off < out.len) {
			ssize_t w = write(fd, out.buf + off, out.len - off);

			if (w < 0) {
				if (errno == EINTR)
					continue;
				rc = -errno;
				break;
			}
			off += (size_t)w;
		}
		if (rc == 0 && fsync(fd) != 0)
			rc = -errno;
		if (close(fd) != 0 && rc == 0)
			rc = -errno;
		if (rc != 0 || rename(tmp_path, cfg_path) != 0) {
			if (rc == 0)
				rc = -errno;
			unlink(tmp_path);
		}
	}
	sb_free(&out);
	return rc;
}

static void ensure_file_mode_0600(const char *path)
{
#ifdef __linux__
	struct stat st;
	int fd;

	if (!path || !*path)
		return;
	fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0)
		return;
	if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode))
		(void)fchmod(fd, 0600);
	close(fd);
#else
	if (path && *path)
		(void)chmod(path, 0600);
#endif
}

static void persist_uci_netdev_mac(const char *pon_cfg_path,
				   const char *ifname, const char *norm_mac)
{
	struct zte_strbuf dump;
	const char *net_cfg_path = zte_get_net_cfg_path();
	char net_dir[512] = { 0 }, net_pkg[64] = { 0 };
	bool custom_net = split_uci_pkg_path(net_cfg_path, net_dir,
					     sizeof(net_dir), net_pkg,
					     sizeof(net_pkg)) &&
			  net_dir[0] != '\0';
	const char *eff_net_pkg = custom_net ? net_pkg : "network";
	char dev_secs[8][96], if_secs[8][96];
	size_t ndev = 0, nif = 0, i;
	char cur_sec[96] = { 0 }, cur_type[32] = { 0 };
	char cur_name[64] = { 0 }, cur_dev[64] = { 0 };
	char expr[2048], pkg_prefix[72];
	size_t pfx_len;
	int show_rc;

	snprintf(pkg_prefix, sizeof(pkg_prefix), "%s.", eff_net_pkg);
	pfx_len = strlen(pkg_prefix);

	sb_init(&dump, 2048);
	if (custom_net) {
		char *show_argv[] = {
			"uci", "-c", net_dir, "-q", "show", (char *)eff_net_pkg, NULL
		};
		show_rc = run_uci_capture(show_argv, &dump);
	} else {
		char *show_argv[] = { "uci", "-q", "show", "network", NULL };
		show_rc = run_uci_capture(show_argv, &dump);
	}
	if (show_rc == 0 && dump.buf) {
		char *p = dump.buf;

		while (*p) {
			char *nl = strchr(p, '\n');
			char *eq;

			if (nl)
				*nl = '\0';
			if (strncmp(p, pkg_prefix, pfx_len) == 0 &&
			    (eq = strchr(p + pfx_len, '=')) != NULL) {
				char lhs[96], rhs[128];
				size_t lsz = (size_t)(eq - (p + pfx_len));
				char *dot;

				if (lsz >= sizeof(lhs))
					lsz = sizeof(lhs) - 1U;
				memcpy(lhs, p + pfx_len, lsz);
				lhs[lsz] = '\0';
				strip_uci_quotes(eq + 1, rhs, sizeof(rhs));
				dot = strchr(lhs, '.');
				if (!dot) {
					if (!strcmp(cur_type, "device") &&
					    !strcmp(cur_name, ifname) && ndev < 8U)
						snprintf(dev_secs[ndev++], sizeof(dev_secs[0]), "%s", cur_sec);
					else if (!strcmp(cur_type, "interface") &&
						 !strcmp(cur_dev, ifname) && nif < 8U)
						snprintf(if_secs[nif++], sizeof(if_secs[0]), "%s", cur_sec);
					snprintf(cur_sec, sizeof(cur_sec), "%s", lhs);
					snprintf(cur_type, sizeof(cur_type), "%s", rhs);
					cur_name[0] = '\0';
					cur_dev[0] = '\0';
				} else if (cur_sec[0] != '\0') {
					const char *opt = dot + 1;

					*dot = '\0';
					if (!strcmp(lhs, cur_sec)) {
						if (!strcmp(opt, "name"))
							snprintf(cur_name, sizeof(cur_name), "%s", rhs);
						else if (!strcmp(opt, "device") ||
							 (!strcmp(opt, "ifname") && !cur_dev[0])) {
							size_t ti = 0;

							while (rhs[ti] && !isspace((unsigned char)rhs[ti]) &&
							       ti + 1U < sizeof(cur_dev)) {
								cur_dev[ti] = rhs[ti];
								ti++;
							}
							cur_dev[ti] = '\0';
						}
					}
				}
			}
			if (!nl)
				break;
			p = nl + 1;
		}
		if (!strcmp(cur_type, "device") && !strcmp(cur_name, ifname) && ndev < 8U)
			snprintf(dev_secs[ndev++], sizeof(dev_secs[0]), "%s", cur_sec);
		else if (!strcmp(cur_type, "interface") && !strcmp(cur_dev, ifname) && nif < 8U)
			snprintf(if_secs[nif++], sizeof(if_secs[0]), "%s", cur_sec);
	}
	sb_free(&dump);

	if (norm_mac && *norm_mac) {
		if (ndev > 0U) {
			for (i = 0; i + 1U < ndev; i++) {
				snprintf(expr, sizeof(expr), "%s.%s.macaddr",
					 eff_net_pkg, dev_secs[i]);
				(void)run_uci_pkg_op(custom_net ? net_dir : NULL,
						     "delete", expr);
			}
			snprintf(expr, sizeof(expr), "%s.%s.macaddr=%s",
				 eff_net_pkg, dev_secs[ndev - 1U], norm_mac);
			(void)run_uci_pkg_op(custom_net ? net_dir : NULL,
					     "set", expr);
		} else {
			int add_rc;

			if (custom_net) {
				char *add_argv[] = {
					"uci", "-c", net_dir, "-q", "add",
					(char *)eff_net_pkg, "device", NULL
				};
				add_rc = run_uci_cmd(add_argv);
			} else {
				char *add_argv[] = {
					"uci", "-q", "add", "network", "device", NULL
				};
				add_rc = run_uci_cmd(add_argv);
			}
			if (add_rc == 0) {
				snprintf(expr, sizeof(expr), "%s.@device[-1].name=%s",
					 eff_net_pkg, ifname);
				(void)run_uci_pkg_op(custom_net ? net_dir : NULL,
						     "set", expr);
				snprintf(expr, sizeof(expr), "%s.@device[-1].macaddr=%s",
					 eff_net_pkg, norm_mac);
				(void)run_uci_pkg_op(custom_net ? net_dir : NULL,
						     "set", expr);
			}
		}
	} else {
		for (i = 0; i < ndev; i++) {
			snprintf(expr, sizeof(expr), "%s.%s.macaddr",
				 eff_net_pkg, dev_secs[i]);
			(void)run_uci_pkg_op(custom_net ? net_dir : NULL,
					     "delete", expr);
		}
	}

	for (i = 0; i < nif; i++) {
		snprintf(expr, sizeof(expr), "%s.%s.macaddr",
			 eff_net_pkg, if_secs[i]);
		(void)run_uci_pkg_op(custom_net ? net_dir : NULL,
				     "delete", expr);
	}

	{
		char active_sec[64] = { 0 };
		char confdir[512] = { 0 }, pkg[64] = { 0 };

		(void)zte_uci_detect_pon_section(pon_cfg_path, active_sec,
						 sizeof(active_sec), NULL);
		if (split_uci_pkg_path(pon_cfg_path, confdir, sizeof(confdir),
				       pkg, sizeof(pkg))) {
			static const char * const mac_keys[] = {
				"mac_address", "macaddr", "pon_mac"
			};
			size_t ki;

			for (ki = 0; ki < sizeof(mac_keys) / sizeof(mac_keys[0]); ki++) {
				snprintf(expr, sizeof(expr), "%s.%s.%s",
					 pkg, active_sec, mac_keys[ki]);
				(void)run_uci_pkg_op(confdir, "delete", expr);
			}
			(void)run_uci_pkg_op(confdir, "commit", pkg);
			ensure_file_mode_0600((pon_cfg_path && *pon_cfg_path) ?
					      pon_cfg_path : "/etc/config/pon");
		} else if (pon_cfg_path && *pon_cfg_path) {
			(void)update_uci_file_opt(pon_cfg_path, active_sec,
						  "mac_address", "macaddr", NULL,
						  "pon_mac", NULL);
		}
		(void)run_uci_pkg_op(custom_net ? net_dir : NULL,
				     "commit", eff_net_pkg);
	}
}

static void run_ubus_net_reload(void)
{
	char *argv[] = { "ubus", "call", "network", "reload", NULL };
	pid_t pid = fork();
	int st = 0;

	if (pid < 0)
		return;
	if (pid == 0) {
		int nullfd = open("/dev/null", O_WRONLY);

		if (nullfd >= 0) {
			(void)dup2(nullfd, STDOUT_FILENO);
			(void)dup2(nullfd, STDERR_FILENO);
			close(nullfd);
		}
		execvp("ubus", argv);
		_exit(127);
	}
	while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
		;
}

static bool is_all_hex_len(const char *s, size_t expected_len)
{
	size_t i;

	if (!s || strlen(s) != expected_len)
		return false;
	for (i = 0; i < expected_len; i++) {
		if (!isxdigit((unsigned char)s[i]))
			return false;
	}
	return true;
}

static bool is_valid_printable_cred(const char *s, size_t max_len)
{
	size_t i, n;

	if (!s)
		return false;
	n = strlen(s);
	if (n > max_len)
		return false;
	for (i = 0; i < n; i++) {
		unsigned char c = (unsigned char)s[i];

		if (c < 0x20U || c > 0x7eU)
			return false;
	}
	return true;
}

static bool is_valid_regid_val(const char *s)
{
	size_t n, i;

	if (!s)
		return false;
	n = strlen(s);
	if (n == 0U)
		return true;
	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
		size_t hlen = n - 2U;

		if (hlen < 2U || hlen > 72U || (hlen % 2U) != 0U)
			return false;
		for (i = 2U; i < n; i++) {
			if (!isxdigit((unsigned char)s[i]))
				return false;
		}
		return true;
	}
	if (n == 72U && is_all_hex_len(s, 72U))
		return true;
	return is_valid_printable_cred(s, 36U);
}

static int persist_uci_pon_opt(const char *pon_cfg_path,
			       const char *uci_key, const char *val)
{
	char active_sec[64] = { 0 };
	char confdir[512] = { 0 }, pkg[64] = { 0 };
	char expr[384];
	char regid_hex72[73] = { 0 };
	bool has_luci_keys = false;
	const char *alias_del = NULL;
	const char *extra_key = NULL;
	const char *extra_val = NULL;
	const char *store_val = val ? val : "";
	const char *eff_path = (pon_cfg_path && *pon_cfg_path) ?
			       pon_cfg_path : "/etc/config/pon";
	int rc;

	(void)zte_uci_detect_pon_section(eff_path, active_sec,
					 sizeof(active_sec), &has_luci_keys);
	if (!active_sec[0])
		snprintf(active_sec, sizeof(active_sec), "pon");

	if (!strcmp(uci_key, "serial_number"))
		alias_del = "sn";
	else if (!strcmp(uci_key, "loid_password"))
		alias_del = "loid_passwd";
	else if (!strcmp(uci_key, "registration_id")) {
		alias_del = "regid";
		if (!strcmp(active_sec, "pon") || has_luci_keys) {
			if (store_val[0] == '0' &&
			    (store_val[1] == 'x' || store_val[1] == 'X')) {
				const char *hexp = store_val + 2;
				size_t hlen = strlen(hexp);

				if (hlen >= 2U && hlen <= 72U &&
				    (hlen % 2U) == 0U &&
				    is_all_hex_len(hexp, hlen)) {
					memcpy(regid_hex72, hexp, hlen);
					memset(regid_hex72 + hlen, '0', 72U - hlen);
					regid_hex72[72] = '\0';
					store_val = regid_hex72;
					extra_key = "registration_id_format";
					extra_val = "hex";
				} else {
					extra_key = "registration_id_format";
					extra_val = "text";
				}
			} else if (is_all_hex_len(store_val, 72U)) {
				extra_key = "registration_id_format";
				extra_val = "hex";
			} else if (store_val[0]) {
				extra_key = "registration_id_format";
				extra_val = "text";
			}
		}
	}

	if (split_uci_pkg_path(eff_path, confdir, sizeof(confdir),
			       pkg, sizeof(pkg))) {
		int n = snprintf(expr, sizeof(expr), "%s.%s=pon", pkg, active_sec);

		if (n > 0 && (size_t)n < sizeof(expr) &&
		    run_uci_pkg_op(confdir, "set", expr) == 0) {
			int op_rc = 0;

			n = snprintf(expr, sizeof(expr), "%s.%s.%s=%s",
				     pkg, active_sec, uci_key, store_val);
			if (n < 0 || (size_t)n >= sizeof(expr))
				op_rc = -ENAMETOOLONG;
			else
				op_rc = run_uci_pkg_op(confdir, "set", expr);
			if (op_rc == 0 && alias_del) {
				n = snprintf(expr, sizeof(expr), "%s.%s.%s",
					     pkg, active_sec, alias_del);
				if (n > 0 && (size_t)n < sizeof(expr))
					(void)run_uci_pkg_op(confdir, "delete", expr);
			}
			if (op_rc == 0 && extra_key && extra_val) {
				n = snprintf(expr, sizeof(expr), "%s.%s.%s=%s",
					     pkg, active_sec, extra_key, extra_val);
				if (n < 0 || (size_t)n >= sizeof(expr))
					op_rc = -ENAMETOOLONG;
				else
					op_rc = run_uci_pkg_op(confdir, "set", expr);
			}
			if (op_rc == 0)
				op_rc = run_uci_pkg_op(confdir, "commit", pkg);
			zte_secure_zero(expr, sizeof(expr));
			zte_secure_zero(regid_hex72, sizeof(regid_hex72));
			if (op_rc == 0) {
				ensure_file_mode_0600(eff_path);
				return 0;
			}
		}
	}

	rc = update_uci_file_opt(eff_path, active_sec, uci_key, alias_del,
				 store_val, extra_key, extra_val);
	if (rc == 0)
		ensure_file_mode_0600(eff_path);
	zte_secure_zero(expr, sizeof(expr));
	zte_secure_zero(regid_hex72, sizeof(regid_hex72));
	return rc;
}

static int cmd_cred_update(const char *dev_path, const char *pon_cfg_path,
			   const char *sock_path, const char *field,
			   const char *new_val)
{
	struct zte_factory_info fac;
	struct zte_uci_cfg ucfg;
	struct zte_pon_info info;
	struct zte_pon_config kcfg;
	const char *uci_key = NULL;
	bool need_rereg = false;
	int fd, rc;

	if (!strcmp(field, "mac") || !strcmp(field, "pon-mac") ||
	    !strcmp(field, "macaddr")) {
		char pon_name[32], sys_path[64], cur_mac[32] = { 0 };
		uint8_t mac[6];
		char norm_upper[24] = { 0 }, norm_lower[24] = { 0 };
		bool mac_changed = false;

		(void)zte_load_factory_info(&fac, false);
		(void)zte_load_uci_cfg(pon_cfg_path, "/etc/config/zte-pon",
				       &fac, &ucfg);
		if (!find_pon_netdev_name(pon_name, sizeof(pon_name)))
			snprintf(pon_name, sizeof(pon_name), "%s",
				 ucfg.netdev[0] ? ucfg.netdev : "eth0");
		if (!new_val) {
			snprintf(sys_path, sizeof(sys_path),
				 "/sys/class/net/%s/address", pon_name);
			(void)read_first_line(sys_path, cur_mac,
					      sizeof(cur_mac));
			printf("%s\n",
			       cur_mac[0] ? cur_mac :
			       (ucfg.pon_mac_set ? ucfg.pon_mac :
				(fac.mac[0] ? fac.mac : "-")));
			zte_secure_zero(&fac, sizeof(fac));
			zte_secure_zero(&ucfg, sizeof(ucfg));
			return 0;
		}
		if (!new_val[0] || !strcasecmp(new_val, "factory") ||
		    !strcasecmp(new_val, "default") || !strcasecmp(new_val, "auto")) {
			persist_uci_netdev_mac(pon_cfg_path, pon_name, "");
			ucfg.pon_mac_set = false;
			ucfg.pon_mac[0] = '\0';
		} else {
			if (!zte_parse_mac_str(new_val, mac)) {
				fprintf(stderr,
					"zte-ponctl: invalid unicast MAC '%s'\n",
					new_val);
				zte_secure_zero(&fac, sizeof(fac));
				zte_secure_zero(&ucfg, sizeof(ucfg));
				return 1;
			}
			snprintf(norm_upper, sizeof(norm_upper),
				 "%02X:%02X:%02X:%02X:%02X:%02X",
				 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
			snprintf(norm_lower, sizeof(norm_lower),
				 "%02x:%02x:%02x:%02x:%02x:%02x",
				 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
			persist_uci_netdev_mac(pon_cfg_path, pon_name, norm_upper);
			memcpy(ucfg.pon_mac_bytes, mac, 6U);
			snprintf(ucfg.pon_mac, sizeof(ucfg.pon_mac), "%s", norm_lower);
			ucfg.pon_mac_set = true;
		}
		rc = apply_pon_netdev_mac(&fac, &ucfg, false, &mac_changed);
		if (rc == 0) {
			run_ubus_net_reload();
			if (mac_changed) {
				fd = open_pon_rdonly(dev_path, &info);
				if (fd >= 0) {
					close(fd);
					if (zte_mode_is_epon(info.pon_mode) &&
					    info.initialized && !info.rx_los &&
					    info.onu_state >= 5U) {
						struct zte_pon_config rcfg = {
							.flags = ZTE_PON_CFG_F_REREGISTER,
						};

						(void)send_kernel_cfg(dev_path, &rcfg);
					}
				}
			}
			notify_pond_reload(sock_path);
		}
		zte_secure_zero(&fac, sizeof(fac));
		zte_secure_zero(&ucfg, sizeof(ucfg));
		return rc == 0 ? 0 : 1;
	}

	if (!new_val) {
		fd = open_pon_rdonly(dev_path, &info);
		if (fd < 0)
			return 1;
		close(fd);
		if (!strcmp(field, "sn"))
			printf("%s\n", info.sn);
		else if (!strcmp(field, "loid"))
			printf("%s\n", info.loid);
		else
			printf("configured\n");
		return 0;
	}

	if (!strcmp(field, "sn")) {
		uint8_t sn8[8];

		if (new_val[0] && !zte_parse_sn_8b(new_val, sn8)) {
			fprintf(stderr,
				"zte-ponctl: invalid SN '%s' (expect 12-char ASCII+Hex or 16-char Hex)\n",
				new_val);
			return 1;
		}
		uci_key = "serial_number";
		need_rereg = true;
	} else if (!strcmp(field, "loid")) {
		if (!is_valid_printable_cred(new_val, 24U)) {
			fprintf(stderr,
				"zte-ponctl: invalid LOID (expect <=24 printable ASCII chars, no control chars)\n");
			return 1;
		}
		uci_key = "loid";
		need_rereg = true;
	} else if (!strcmp(field, "loid-password")) {
		if (!is_valid_printable_cred(new_val, 12U)) {
			fprintf(stderr,
				"zte-ponctl: invalid LOID password (expect <=12 printable ASCII chars, no control chars)\n");
			return 1;
		}
		uci_key = "loid_password";
		need_rereg = true;
	} else if (!strcmp(field, "regid")) {
		if (!is_valid_regid_val(new_val)) {
			fprintf(stderr,
				"zte-ponctl: invalid Registration ID (expect <=36 printable ASCII, 72 hex, or 0x + even 2..72 hex)\n");
			return 1;
		}
		uci_key = "registration_id";
		need_rereg = true;
	}

	/* Persist to unified /etc/config/pon first so SSH and LuCI stay 100% in sync */
	if (uci_key) {
		int prc = persist_uci_pon_opt(pon_cfg_path, uci_key, new_val);

		if (prc != 0) {
			fprintf(stderr,
				"zte-ponctl: failed to persist %s to %s: %s\n",
				uci_key,
				(pon_cfg_path && *pon_cfg_path) ?
				pon_cfg_path : "/etc/config/pon",
				strerror(-prc));
			return 1;
		}
	}

	(void)zte_load_factory_info(&fac, false);
	(void)zte_load_uci_cfg(pon_cfg_path, "/etc/config/zte-pon", &fac, &ucfg);
	memset(&kcfg, 0, sizeof(kcfg));
	kcfg.flags = ZTE_PON_CFG_F_SET_CRED;
	if (need_rereg)
		kcfg.flags |= ZTE_PON_CFG_F_REREGISTER;
	snprintf(kcfg.sn, sizeof(kcfg.sn), "%s", ucfg.sn);
	snprintf(kcfg.loid, sizeof(kcfg.loid), "%s", ucfg.loid);
	snprintf(kcfg.loid_passwd, sizeof(kcfg.loid_passwd), "%s", ucfg.loid_passwd);
	snprintf(kcfg.regid, sizeof(kcfg.regid), "%s", ucfg.regid);

	if (!strcmp(field, "sn"))
		snprintf(kcfg.sn, sizeof(kcfg.sn), "%s", new_val);
	else if (!strcmp(field, "loid"))
		snprintf(kcfg.loid, sizeof(kcfg.loid), "%s", new_val);
	else if (!strcmp(field, "loid-password"))
		snprintf(kcfg.loid_passwd, sizeof(kcfg.loid_passwd), "%s", new_val);
	else if (!strcmp(field, "regid"))
		snprintf(kcfg.regid, sizeof(kcfg.regid), "%s", new_val);

	rc = send_kernel_cfg(dev_path, &kcfg);
	if (rc == 0)
		notify_pond_reload(sock_path);
	zte_secure_zero(&kcfg, sizeof(kcfg));
	zte_secure_zero(&fac, sizeof(fac));
	zte_secure_zero(&ucfg, sizeof(ucfg));
	return rc;
}

static int cmd_watch(const char *dev_path, int secs)
{
	int s;

	printf("%-4s %-16s %-6s %-13s %-13s %-10s %-5s\n",
	       "SEC", "STATE", "ONU_ID", "PLOAM_RX/TX", "OMCI_RX/TX", "UGEM_PKT", "READY");
	for (s = 0; s < secs; s++) {
		struct zte_pon_info info;
		int fd = open_pon_rdonly(dev_path, &info);

		if (fd < 0)
			return 1;
		close(fd);
		printf("%-4d %-16s %-6u %6u/%-6u %6u/%-6u %-10u %-5u\n",
		       s + 1,
		       zte_onu_state_str(info.onu_state, info.pon_mode),
		       (unsigned int)info.onu_id,
		       (unsigned int)info.ploam_rx_cnt,
		       (unsigned int)info.ploam_tx_cnt,
		       (unsigned int)info.omci_rx_cnt,
		       (unsigned int)info.omci_tx_cnt,
		       (unsigned int)info.ugem_omcc_tx_pkts,
		       (unsigned int)info.service_ready);
		fflush(stdout);
		if (s + 1 < secs)
			sleep(1);
	}
	return 0;
}

static uint32_t ieee_crc32_le(const uint8_t *buf, size_t len)
{
	uint32_t crc = 0xffffffffU;
	size_t i;
	int b;

	for (i = 0; i < len; i++) {
		crc ^= (uint32_t)buf[i];
		for (b = 0; b < 8; b++)
			crc = (crc & 1U) ? ((crc >> 1) ^ 0xedb88320U) : (crc >> 1);
	}
	return ~crc;
}

/*
 * Exact GN28L96.ko (f7005mv3/rootfs/kmodule/GN28L96.ko .rodata+0x010..0x390)
 * per-page write predicates (true = write byte, false = skip read-only/live):
 *  - A2_lower_mask   (Page 0x00, 0x00..0x7f): 104 B
 *  - A2_upper_mask   (Page 0x00, 0x80..0xff): 124 B
 *  - A2_table80_mask (Page 0x80, 0x80..0xff): 128 B (+ 0xa1 = 0x00)
 *  - A2_table81_mask (Page 0x81, 0x80..0xff): 113 B
 *  - A2_table82_mask (Page 0x82, 0x80..0xff): 128 B
 *  - A2_table83_mask (Page 0x83, 0x80..0xff):  96 B (odd 0x81..0xbf + 0xc0..0xff)
 *  - A2_table84_mask (Page 0x84, 0x80..0xff):  64 B (even 0x80..0xfe, >> 2)
 *  - A2_table85_mask (Page 0x85, 0x80..0xff):  64 B (even 0x80..0xbe, even 0xc0..0xfe >> 1)
 *  - A2_table86_mask (Page 0x86, 0x80..0xff):  32 B (even 0x80..0xbe, >> 5)
 */
static bool gn28l96_lower_writable(uint8_t reg)
{
	if (reg >= 0x80U)
		return false;
	if ((reg >= 0x5cU && reg <= 0x5eU) ||
	    (reg >= 0x60U && reg <= 0x6dU) ||
	    reg == 0x72U || reg == 0x77U || reg >= 0x7bU)
		return false;
	return true;
}

static bool gn28l96_upper_writable(uint8_t reg)
{
	return reg >= 0x80U &&
	       reg != 0xfaU && reg != 0xfbU &&
	       reg != 0xfeU && reg != 0xffU;
}

static bool gn28l96_page81_writable(uint8_t reg)
{
	if (reg < 0x84U)
		return false;
	if (reg == 0x88U ||
	    (reg >= 0x95U && reg <= 0x97U) ||
	    reg == 0xb8U ||
	    reg == 0xf6U || reg == 0xf7U ||
	    reg == 0xfaU || reg == 0xfbU ||
	    reg == 0xfeU || reg == 0xffU)
		return false;
	return true;
}

static unsigned int gn28l96_count_a2_writes(void)
{
	unsigned int n = 128U + 96U + 64U + 64U + 32U + 128U + 1U;
	int r;

	for (r = 0x00; r <= 0x7f; r++)
		if (gn28l96_lower_writable((uint8_t)r))
			n++;
	for (r = 0x80; r <= 0xff; r++) {
		if (gn28l96_page81_writable((uint8_t)r))
			n++;
		if (gn28l96_upper_writable((uint8_t)r))
			n++;
	}
	return n;
}

/*
 * Exact GN28L95.ko (g7615-ct/kmodule/GN28L95.ko .rodata+0x1c8 & +0x2d8)
 * non-zero write masks for init_GN25L95() @ 0x24f8:
 *  - Tables 4, 5, 6 (128 B each), 7 (64 odd B), 8 (64 odd B), 9 (6 B),
 *    10 (32 odd B at 0xc1..0xff)
 *  - A2 Lower (Page 0x02, 0x00..0x7f, 104 B; saves/clears/restores 0xc4,
 *    masks reg 0x6e with 0x40)
 *  - A2 Table 2 (Page 0x02, 0x80..0xff, 102 B)
 *  - Commit: 0x51:0x94 = 0x45, 200 ms 0x6e BIT(6) pulse, Page 0x02 0x88 = 0x6a.
 * Total A2 writes (excluding optional A0 EEPROM): 756 B.
 */
static const uint8_t gn28l95_a2_lower_mask[128] = {
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0xff,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40, 0x6b,
	0xff, 0xc0, 0xf0, 0xff, 0xff, 0xc0, 0x00, 0x00,
	0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00,
};

static const uint8_t gn28l95_table2_mask[128] = {
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0xff, 0x1f, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0x00, 0xff, 0xff, 0xc0,
	0xff, 0xc0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0xff,
	0xff, 0xff, 0x0f, 0xff, 0xff, 0xff, 0xff, 0x7f,
	0xff, 0xff, 0xff, 0xff, 0x80, 0xff, 0x0f, 0x0f,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0xff, 0x00, 0x8d, 0xff, 0xff, 0xff, 0xff, 0xe7,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0x00, 0x00, 0xff, 0xff, 0x00, 0x00, 0xff, 0xff,
};

static bool str_contains_ci(const char *hay, const char *needle)
{
	size_t nlen;

	if (!hay || !needle || !*needle)
		return false;
	nlen = strlen(needle);
	for (; *hay; hay++) {
		size_t i;

		for (i = 0; i < nlen; i++) {
			unsigned char a = (unsigned char)hay[i];
			unsigned char b = (unsigned char)needle[i];

			if (!a || tolower(a) != tolower(b))
				break;
		}
		if (i == nlen)
			return true;
	}
	return false;
}

static bool is_gn28l95_blob(const char *blob_path, const uint8_t blob[1024])
{
	const char *base = strrchr(blob_path, '/');

	base = base ? (base + 1) : blob_path;
	if (str_contains_ci(base, "gn28l95") ||
	    str_contains_ci(base, "gn25l95"))
		return true;
	if (memcmp(&blob[0x28], "GN28L95", 7U) == 0 ||
	    memcmp(&blob[0x28], "GN25L95", 7U) == 0)
		return true;
	return false;
}

static unsigned int gn28l95_count_a2_writes(void)
{
	unsigned int n = 128U + 128U + 128U + 64U + 64U + 6U + 32U;
	int i;

	for (i = 0; i < 128; i++) {
		if (gn28l95_a2_lower_mask[i])
			n++;
		if (gn28l95_table2_mask[i])
			n++;
	}
	return n;
}

#ifdef __linux__
static int i2c_write_delay(int fd, uint16_t addr, uint8_t *buf, uint16_t len,
			   useconds_t delay_us)
{
	struct i2c_msg msg = {
		.addr = addr,
		.flags = 0,
		.len = len,
		.buf = buf,
	};
	struct i2c_rdwr_ioctl_data rdwr = {
		.msgs = &msg,
		.nmsgs = 1,
	};
	int attempt;

	for (attempt = 0; attempt < 3; attempt++) {
		if (ioctl(fd, I2C_RDWR, &rdwr) >= 0) {
			if (delay_us > 0)
				usleep(delay_us);
			return 0;
		}
		usleep(1000);
	}
	return -errno;
}

static int i2c_write_reg_delay(int fd, uint16_t addr, uint8_t reg,
			       uint8_t val, useconds_t delay_us)
{
	uint8_t buf[] = { reg, val };

	return i2c_write_delay(fd, addr, buf, sizeof(buf), delay_us);
}

static int gn28l96_select_page(int fd, uint8_t page, useconds_t settle_us)
{
	return i2c_write_reg_delay(fd, 0x51U, 0x7fU, page, settle_us);
}

static bool gn28l96_detect_chip_name(int fd, char *out, size_t out_sz,
				    uint8_t *saved_page)
{
	uint8_t raw[8] = { 0 };
	size_t i, pos = 0;
	int ret, restore_ret;

	snprintf(out, out_sz, "GN28L96");
	if (i2c_reg_read(fd, 0x51U, 0x7fU, saved_page, 1U) != 0)
		return false;
	ret = gn28l96_select_page(fd, 0xffU, 5000U);
	if (!ret)
		ret = i2c_reg_read(fd, 0x51U, 0x80U, raw, 7U);
	restore_ret = gn28l96_select_page(fd, *saved_page, 5000U);
	if (ret || restore_ret)
		return false;

	for (i = 0; i < 7U && pos + 1U < out_sz; i++) {
		if (raw[i] >= 0x21U && raw[i] <= 0x7eU)
			out[pos++] = (char)raw[i];
	}
	if (pos != 7U) {
		snprintf(out, out_sz, "GN28L96");
		return false;
	}
	out[pos] = '\0';
	return true;
}

static bool gn28l97_luts_match(int fd, const uint8_t blob[1024])
{
	uint8_t bias[8], apd[4];

	return gn28l96_select_page(fd, 0x82U, 5000U) == 0 &&
	       i2c_reg_read(fd, 0x51U, 0x80U, bias, sizeof(bias)) == 0 &&
	       memcmp(bias, blob + 0x300, sizeof(bias)) == 0 &&
	       gn28l96_select_page(fd, 0x83U, 5000U) == 0 &&
	       i2c_reg_read(fd, 0x51U, 0xc0U, apd, sizeof(apd)) == 0 &&
	       memcmp(apd, blob + 0x3c0, sizeof(apd)) == 0;
}

static bool gn28l96_blob_matches(int fd, const uint8_t blob[1024])
{
	uint8_t p80[32], p81[9], a2_60[10];

	if (!gn28l97_luts_match(fd, blob))
		return false;
	if (gn28l96_select_page(fd, 0x80U, 5000U) != 0 ||
	    i2c_reg_read(fd, 0x51U, 0x80U, p80, sizeof(p80)) != 0 ||
	    memcmp(p80, blob + 0x200, sizeof(p80)) != 0)
		return false;
	if (gn28l96_select_page(fd, 0x81U, 5000U) != 0 ||
	    i2c_reg_read(fd, 0x51U, 0x8cU, p81, sizeof(p81)) != 0 ||
	    memcmp(p81, blob + 0x28c, sizeof(p81)) != 0)
		return false;
	if (gn28l96_select_page(fd, 0x00U, 5000U) != 0 ||
	    i2c_reg_read(fd, 0x51U, 0x60U, a2_60, sizeof(a2_60)) != 0)
		return false;
	/* Reject dark-TX (-40 dBm / 0x0000) or dead Temp/Vcc even if marker==0x6a */
	if ((a2_60[0] | a2_60[1] | a2_60[2] | a2_60[3]) == 0U ||
	    (a2_60[6] | a2_60[7]) == 0U)
		return false;
	return true;
}
#endif

/*
 * Program F7005MV3 / homologous Semtech GN28L96 / GN28L97 / GN25L95 binary
 * BOSA calibration image per OEM GN28L96.ko (init_GN25L95 @ 0x149c):
 *  - Accepts 1,028 B (1,024 B payload + IEEE 802.3 CRC32_LE) or 1,024 B
 *    default fallback (bobdefault_*.bin / BOB_GN28L96_*.bin).
 *  - Tolerates 0x50 NACK on EEPROM-less GN28L96/GN28L97 BOSAs.
 *  - Unpacks Pages 0x82..0x86 LUTs, A2 Lower, Page 0x81, Page 0x80 (+0xa1=0),
 *    and Page 0x00 Upper in exact OEM sequence with 200 ms 0x6e BIT(6) pulse,
 *    0x81:0x88=0x6a calibration marker, and 0x81:0x8d=0x01 MCU enable.
 */
static void fill_bin_calib_res(struct zte_pon_bin_calib_res *res,
			       const char *chip, bool already, uint32_t wrote,
			       const uint8_t apd_head[4],
			       const uint8_t a2_60[10])
{
	if (!res)
		return;
	memset(res, 0, sizeof(*res));
	snprintf(res->chip, sizeof(res->chip), "%s",
		 chip && *chip ? chip : "GN28L96");
	res->already_calibrated = already;
	res->wrote = wrote;
	if (apd_head)
		memcpy(res->apd_head, apd_head, 4U);
	if (a2_60)
		memcpy(res->a2_60, a2_60, 10U);
}

static int acquire_calib_lock(void)
{
#ifdef __linux__
	struct stat st;
	int fd, rc;

	(void)mkdir("/var/lock", 0755);
	fd = open(ZTE_PON_CALIB_LOCK,
		  O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0)
		return -errno;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		close(fd);
		return -EINVAL;
	}
	do {
		rc = flock(fd, LOCK_EX | LOCK_NB);
	} while (rc < 0 && errno == EINTR);
	if (rc < 0) {
		int err = (errno == EWOULDBLOCK || errno == EAGAIN) ?
			  -EBUSY : -errno;

		close(fd);
		return err;
	}
	if (ftruncate(fd, 0) == 0) {
		char pid_buf[32];
		int n = snprintf(pid_buf, sizeof(pid_buf), "%ld\n",
				 (long)getpid());

		if (n > 0) {
			ssize_t w;

			do {
				w = write(fd, pid_buf, (size_t)n);
			} while (w < 0 && errno == EINTR);
		}
	}
	return fd;
#else
	return 0;
#endif
}

static void release_calib_lock(int lock_fd)
{
#ifdef __linux__
	if (lock_fd >= 0) {
		(void)flock(lock_fd, LOCK_UN);
		close(lock_fd);
	}
#else
	(void)lock_fd;
#endif
}

static int cmd_calibrate_bin_locked(const char *blob_path, int bus, bool force,
				    struct zte_pon_bin_calib_res *res_out)
{
	uint8_t blob[1029];
	uint32_t expected_crc = 0, actual_crc;
	bool gn28l97_blob;
	FILE *fp;
	size_t nread;

	if (res_out)
		memset(res_out, 0, sizeof(*res_out));

	if (!blob_path || !*blob_path) {
		fprintf(stderr, "zte-ponctl: calibrate-bin requires <blob_path> [bus]\n");
		return 1;
	}
	if (bus < 0)
		bus = zte_find_pon_i2c_bus();
	if (bus < 0)
		bus = 0;

	fp = fopen(blob_path, "rb");
	if (!fp) {
		fprintf(stderr, "zte-ponctl: cannot open %s: %s\n",
			blob_path, strerror(errno));
		return 1;
	}
	nread = fread(blob, 1, sizeof(blob), fp);
	fclose(fp);
	if (nread != 1028U && nread != 1024U) {
		fprintf(stderr,
			"zte-ponctl: invalid BOSA blob size %zu (expected 1028 or 1024)\n",
			nread);
		return 1;
	}

	actual_crc = ieee_crc32_le(blob, 1024U);
	gn28l97_blob = memcmp(blob + 0x28, "GN28L97", 7U) == 0;
	if (nread == 1028U) {
		expected_crc = (uint32_t)blob[1024] |
			       ((uint32_t)blob[1025] << 8) |
			       ((uint32_t)blob[1026] << 16) |
			       ((uint32_t)blob[1027] << 24);
		if (actual_crc != expected_crc) {
			fprintf(stderr,
				"zte-ponctl: BOSA blob CRC32 mismatch (got 0x%08x, expected 0x%08x)\n",
				actual_crc, expected_crc);
			return 1;
		}
	}
	if (gn28l97_blob && res_out)
		snprintf(res_out->chip, sizeof(res_out->chip), "GN28L97");

	if (!gn28l97_blob && is_gn28l95_blob(blob_path, blob)) {
#ifdef __linux__
		char i2c_dev[32];
		int fd, ret = 0, r;
		unsigned int wrote = 0;
		bool a0_present = false;
		uint8_t marker = 0, probe_a0 = 0, saved_c4 = 0;
		uint8_t a2_60[10] = { 0 };
		uint8_t apd_head[4] = { 0 };

		snprintf(i2c_dev, sizeof(i2c_dev), "/dev/i2c-%d", bus);
		fd = open(i2c_dev, O_RDWR | O_CLOEXEC);
		if (fd < 0) {
			fprintf(stderr, "zte-ponctl: open %s failed: %s\n",
				i2c_dev, strerror(errno));
			return 1;
		}

		/* Unlock GN28L95 password registers (0x7b..0x7e = 0xff) */
		for (r = 0x7b; r <= 0x7e && !ret; r++)
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)r,
						  0xffU, 3000U);

		/*
		 * Mode-aware idempotency guard: Page 0x02 reg 0x88 == 0x6a AND
		 * burst-mode driver regs 0x8c..0x99 match the target GPON/EPON blob
		 * (all GN28L95 GPON vs EPON factory pairs differ across 0x8c..0x99).
		 */
		if (!ret && !force &&
		    gn28l96_select_page(fd, 0x02U, 5000U) == 0 &&
		    i2c_reg_read(fd, 0x51U, 0x88U, &marker, 1U) == 0 &&
		    marker == 0x6aU) {
			uint8_t mode_sig[14] = { 0 };
			bool mode_matches = false;

			if (i2c_reg_read(fd, 0x51U, 0x8cU, mode_sig,
					 sizeof(mode_sig)) == 0) {
				mode_matches = true;
				for (r = 0x0c; r <= 0x19; r++) {
					uint8_t m = gn28l95_table2_mask[r];

					if (m && ((mode_sig[r - 0x0c] & m) !=
						  (blob[0x200 + r] & m))) {
						mode_matches = false;
						break;
					}
				}
			}
			if (mode_matches) {
				if (gn28l96_select_page(fd, 0x06U, 5000U) == 0)
					(void)i2c_reg_read(fd, 0x51U, 0xc0U,
							   apd_head, sizeof(apd_head));
				(void)gn28l96_select_page(fd, 0x02U, 5000U);
				(void)i2c_reg_read(fd, 0x51U, 0x60U, a2_60, sizeof(a2_60));
				close(fd);
				fill_bin_calib_res(res_out, "GN28L95", true,
						   gn28l95_count_a2_writes(),
						   apd_head, a2_60);
				printf("calib_status=already_calibrated\ncalib_bus=%d\n"
				       "calib_chip=GN28L95\ncalib_crc32=0x%08x\ncalib_bytes=%u\n"
				       "apd_lut_head=0x%02x 0x%02x 0x%02x 0x%02x\n"
				       "calib_a2_60=0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x\n",
				       bus, actual_crc, gn28l95_count_a2_writes(),
				       apd_head[0], apd_head[1], apd_head[2], apd_head[3],
				       a2_60[0], a2_60[1], a2_60[2], a2_60[3], a2_60[4],
				       a2_60[5], a2_60[6], a2_60[7], a2_60[8], a2_60[9]);
				return 0;
			}
		}

		/* 1. Optional A0h (0x50:0x00..0xff); skip NACK on EEPROM-less BOSA */
		if (!ret && i2c_reg_read(fd, 0x50U, 0x00U, &probe_a0, 1U) == 0) {
			a0_present = true;
			for (r = 0; r < 256 && !ret; r++) {
				ret = i2c_write_reg_delay(fd, 0x50U, (uint8_t)r,
							  blob[r], 10000U);
				if (!ret)
					wrote++;
			}
		}

		/* 2. Table 0x04 (128 B <- blob[0x280..0x2ff], all 0xff) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x04U, 5000U);
		for (r = 0; r < 128 && !ret; r++) {
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)(0x80 + r),
						  blob[0x280 + r], 3000U);
			if (!ret)
				wrote++;
		}

		/* 3. Table 0x05 (128 B <- blob[0x300..0x37f], mask {ff,c0} all non-zero) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x05U, 5000U);
		for (r = 0; r < 128 && !ret; r++) {
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)(0x80 + r),
						  blob[0x300 + r], 3000U);
			if (!ret)
				wrote++;
		}

		/* 4. Table 0x06 (128 B <- blob[0x380..0x3ff], all non-zero) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x06U, 5000U);
		for (r = 0; r < 128 && !ret; r++) {
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)(0x80 + r),
						  blob[0x380 + r], 3000U);
			if (!ret)
				wrote++;
		}
		if (!ret)
			(void)i2c_reg_read(fd, 0x51U, 0xc0U,
					   apd_head, sizeof(apd_head));

		/* 5. Table 0x07 (64 odd B <- blob[0x300 + r], mask {00,3f}) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x07U, 5000U);
		for (r = 1; r < 128 && !ret; r += 2) {
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)(0x80 + r),
						  blob[0x300 + r], 3000U);
			if (!ret)
				wrote++;
		}

		/* 6. Table 0x08 (64 odd B <- blob[0x280 + r], mask {00,3f}) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x08U, 5000U);
		for (r = 1; r < 128 && !ret; r += 2) {
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)(0x80 + r),
						  blob[0x280 + r], 3000U);
			if (!ret)
				wrote++;
		}

		/* 7. Table 0x09 (6 B <- blob[0x238..0x23d]) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x09U, 5000U);
		for (r = 0; r < 6 && !ret; r++) {
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)(0x80 + r),
						  blob[0x238 + r], 3000U);
			if (!ret)
				wrote++;
		}

		/* 8. Table 0x0a (32 odd B at 0xc1..0xff <- blob[0x380 + r]) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x0aU, 5000U);
		for (r = 65; r < 128 && !ret; r += 2) {
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)(0x80 + r),
						  blob[0x380 + r], 3000U);
			if (!ret)
				wrote++;
		}

		/* 9. A2 Lower (Page 0x02, save/clear/restore 0xc4, 104 B) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x02U, 5000U);
		if (!ret) {
			(void)i2c_reg_read(fd, 0x51U, 0xc4U, &saved_c4, 1U);
			usleep(5000U);
			ret = i2c_write_reg_delay(fd, 0x51U, 0xc4U, 0x00U, 3000U);
		}
		for (r = 0x00; r <= 0x7f && !ret; r++) {
			uint8_t v = blob[0x100 + r];

			if (!gn28l95_a2_lower_mask[r])
				continue;
			if (r == 0x6e)
				v &= 0x40U;
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)r, v, 3000U);
			if (!ret)
				wrote++;
		}
		if (!ret)
			ret = i2c_write_reg_delay(fd, 0x51U, 0xc4U, saved_c4, 3000U);

		/* 10. Table 0x02 (Page 0x02, 0x80..0xff <- blob[0x200..0x27f], 102 B) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x02U, 5000U);
		for (r = 0; r < 128 && !ret; r++) {
			if (!gn28l95_table2_mask[r])
				continue;
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)(0x80 + r),
						  blob[0x200 + r], 3000U);
			if (!ret)
				wrote++;
		}

		/* 11. OEM post-calibration commit: 0x94=0x45, 200 ms 0x6e BIT(6), 0x02:0x88=0x6a */
		if (!ret)
			ret = i2c_write_reg_delay(fd, 0x51U, 0x94U, 0x45U, 3000U);
		if (!ret) {
			uint8_t cur6e = 0;

			(void)i2c_reg_read(fd, 0x51U, 0x6eU, &cur6e, 1U);
			ret = i2c_write_reg_delay(fd, 0x51U, 0x6eU,
						  (uint8_t)(cur6e | 0x40U), 3000U);
			if (!ret) {
				usleep(200000U);
				ret = i2c_write_reg_delay(fd, 0x51U, 0x6eU,
							  (uint8_t)(cur6e & ~0x40U),
							  3000U);
			}
		}
		if (!ret)
			ret = gn28l96_select_page(fd, 0x02U, 5000U);
		if (!ret)
			ret = i2c_write_reg_delay(fd, 0x51U, 0x88U, 0x6aU, 50000U);
		if (!ret)
			(void)i2c_reg_read(fd, 0x51U, 0x60U, a2_60, sizeof(a2_60));

		close(fd);
		if (ret) {
			fprintf(stderr, "zte-ponctl: GN28L95 binary I2C write failed: %s\n",
				strerror(-ret));
			return 1;
		}

		fill_bin_calib_res(res_out, "GN28L95", false, wrote,
				   apd_head, a2_60);
		printf("calib_status=applied\ncalib_bus=%d\ncalib_chip=GN28L95\n"
		       "calib_a0_eeprom=%u\ncalib_crc32=0x%08x\ncalib_bytes=%u\n"
		       "apd_lut_head=0x%02x 0x%02x 0x%02x 0x%02x\n"
		       "calib_a2_60=0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x\n",
		       bus, a0_present ? 1U : 0U, actual_crc, wrote,
		       apd_head[0], apd_head[1], apd_head[2], apd_head[3],
		       a2_60[0], a2_60[1], a2_60[2], a2_60[3], a2_60[4],
		       a2_60[5], a2_60[6], a2_60[7], a2_60[8], a2_60[9]);
		return 0;
#else
		(void)force;
		fill_bin_calib_res(res_out, "GN28L95", false,
				   gn28l95_count_a2_writes(),
				   &blob[0x3c0], NULL);
		printf("calib_status=verified-host\ncalib_bus=%d\ncalib_chip=GN28L95\n"
		       "calib_crc32=0x%08x\ncalib_bytes=%u\n"
		       "apd_lut_head=0x%02x 0x%02x 0x%02x 0x%02x\n",
		       bus, actual_crc, gn28l95_count_a2_writes(),
		       blob[0x3c0], blob[0x3c1], blob[0x3c2], blob[0x3c3]);
		return 0;
#endif
	}

#ifdef __linux__
	{
		static const uint8_t unlock_seq[5] = {
			0x5dU, 0x2cU, 0x6aU, 0xc9U, 0x8bU,
		};
		char i2c_dev[32], chip_name[16];
		int fd, ret = 0, r;
		unsigned int wrote = 0;
		bool a0_present = false;
		uint8_t marker = 0, probe_a0 = 0;
		uint8_t saved_page;
		uint8_t a2_60[10] = { 0 };
		uint8_t apd_head[4] = { 0 };

		snprintf(i2c_dev, sizeof(i2c_dev), "/dev/i2c-%d", bus);
		fd = open(i2c_dev, O_RDWR | O_CLOEXEC);
		if (fd < 0) {
			fprintf(stderr, "zte-ponctl: open %s failed: %s\n",
				i2c_dev, strerror(errno));
			return 1;
		}

		bool chip_detected = gn28l96_detect_chip_name(fd, chip_name,
							   sizeof(chip_name),
							   &saved_page);
		if (gn28l97_blob && (!chip_detected || strcmp(chip_name, "GN28L97"))) {
			fprintf(stderr, "zte-ponctl: cannot verify GN28L97 optical chip on %s\n",
				i2c_dev);
			close(fd);
			return 1;
		}
		/*
		 * Mode- & dark-TX-aware idempotency guard for GN28L96 & GN28L97:
		 * Require Page 0x81 reg 0x88 == 0x6a AND matching Bias/APD/Page80/Page81
		 * target GPON/EPON parameters AND non-zero TX power (A2h 0x66..0x67).
		 */
		if (!force &&
		    gn28l96_select_page(fd, 0x81U, 5000U) == 0 &&
		    i2c_reg_read(fd, 0x51U, 0x88U, &marker, 1U) == 0 &&
		    marker == 0x6aU && gn28l96_blob_matches(fd, blob) &&
		    gn28l96_select_page(fd, 0x81U, 5000U) == 0 &&
		    i2c_write_reg_delay(fd, 0x51U, 0x8dU, 0x01U, 10000U) == 0) {
			if (gn28l96_select_page(fd, 0x83U, 5000U) == 0)
				(void)i2c_reg_read(fd, 0x51U, 0xc0U,
						   apd_head, sizeof(apd_head));
			(void)gn28l96_select_page(fd, 0x00U, 5000U);
			(void)i2c_reg_read(fd, 0x51U, 0x60U, a2_60, sizeof(a2_60));
			close(fd);
			fill_bin_calib_res(res_out, chip_name, true,
					   gn28l96_count_a2_writes(),
					   apd_head, a2_60);
			printf("calib_status=already_calibrated\ncalib_bus=%d\n"
			       "calib_chip=%s\ncalib_crc32=0x%08x\ncalib_bytes=%u\n"
			       "apd_lut_head=0x%02x 0x%02x 0x%02x 0x%02x\n"
			       "calib_a2_60=0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x\n",
			       bus, chip_name, actual_crc,
			       gn28l96_count_a2_writes(),
			       apd_head[0], apd_head[1], apd_head[2], apd_head[3],
			       a2_60[0], a2_60[1], a2_60[2], a2_60[3], a2_60[4],
			       a2_60[5], a2_60[6], a2_60[7], a2_60[8], a2_60[9]);
			return 0;
		}

		/* 1. GN28L97 accepts the four password bytes in a single write. */
		if (gn28l97_blob) {
			uint8_t password[] = { 0x7bU, 0xffU, 0xffU, 0xffU, 0xffU };

			ret = i2c_write_delay(fd, 0x51U, password, sizeof(password), 200000U);
		} else {
			for (r = 0; r < 5 && !ret; r++)
				ret = i2c_write_reg_delay(fd, 0x51U,
							  (uint8_t)(0x7bU + r),
							  unlock_seq[r], 3000U);
			if (!ret)
				usleep(200000U);
		}

		/* 2. A0h (0x50:0x00..0xff): probe first; skip NACK on EEPROM-less BOSA */
		if (!ret && i2c_reg_read(fd, 0x50U, 0x00U, &probe_a0, 1U) == 0) {
			a0_present = true;
			for (r = 0; r < 256 && !ret; r++) {
				ret = i2c_write_reg_delay(fd, 0x50U, (uint8_t)r,
							  blob[r], 10000U);
				if (!ret)
					wrote++;
			}
		}

		/* 3. Page 0x82: Bias + Modulation LUTs (128 B <- blob[0x300..0x37f]) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x82U, 5000U);
		for (r = 0x80; r <= 0xff && !ret; r++) {
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)r,
						  blob[0x300 + (r - 0x80)], 3000U);
			if (!ret)
				wrote++;
		}

		/* 4. Page 0x83: odd 0x81..0xbf + all 0xc0..0xff (96 B <- blob[0x380..0x3ff]) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x83U, 5000U);
		for (r = 0x80; r <= 0xff && !ret; r++) {
			if (r < 0xc0 && ((r & 1) == 0))
				continue;
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)r,
						  blob[0x380 + (r - 0x80)], 3000U);
			if (!ret)
				wrote++;
		}
		if (!ret)
			(void)i2c_reg_read(fd, 0x51U, 0xc0U,
					   apd_head, sizeof(apd_head));

		/* 5. Page 0x84: even 0x80..0xfe (64 B <- blob[0x300 + off] >> 2) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x84U, 5000U);
		for (r = 0x80; r <= 0xfe && !ret; r += 2) {
			uint8_t v = (uint8_t)(blob[0x300 + (r - 0x80)] >> 2);

			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)r, v, 3000U);
			if (!ret)
				wrote++;
		}

		/* 6. Page 0x85: even 0x80..0xbe + even 0xc0..0xfe >> 1 (64 B) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x85U, 5000U);
		for (r = 0x80; r <= 0xfe && !ret; r += 2) {
			uint8_t v = blob[0x380 + (r - 0x80)];

			if (r >= 0xc0)
				v >>= 1;
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)r, v, 3000U);
			if (!ret)
				wrote++;
		}

		/* 7. Page 0x86: even 0x80..0xbe (32 B <- blob[0x380 + off] >> 5) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x86U, 5000U);
		for (r = 0x80; r <= 0xbe && !ret; r += 2) {
			uint8_t v = (uint8_t)(blob[0x380 + (r - 0x80)] >> 5);

			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)r, v, 3000U);
			if (!ret)
				wrote++;
		}

		/* 8. A2 Lower (Page 0x00, 0x00..0x7f <- blob[0x100..0x17f], 104 B) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x00U, 5000U);
		for (r = 0x00; r <= 0x7f && !ret; r++) {
			uint8_t v = blob[0x100 + r];

			if (!gn28l96_lower_writable((uint8_t)r))
				continue;
			if (r == 0x6e)
				v &= 0x40U;
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)r, v, 3000U);
			if (!ret)
				wrote++;
		}

		/* 9. Page 0x81 (0x80..0xff <- blob[0x280..0x2ff], 113 B) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x81U, 5000U);
		for (r = 0x80; r <= 0xff && !ret; r++) {
			if (!gn28l96_page81_writable((uint8_t)r))
				continue;
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)r,
						  blob[0x280 + (r - 0x80)], 3000U);
			if (!ret)
				wrote++;
		}

		/* 10. Page 0x80 (0x80..0xff <- blob[0x200..0x27f], 128 B) + 0xa1 = 0x00 */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x80U, 5000U);
		for (r = 0x80; r <= 0xff && !ret; r++) {
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)r,
						  blob[0x200 + (r - 0x80)], 3000U);
			if (!ret)
				wrote++;
		}
		if (!ret) {
			ret = i2c_write_reg_delay(fd, 0x51U, 0xa1U, 0x00U, 3000U);
			if (!ret)
				wrote++;
		}

		/* 11. Page 0x00 Upper (0x80..0xff <- blob[0x180..0x1ff], 124 B) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x00U, 5000U);
		for (r = 0x80; r <= 0xff && !ret; r++) {
			if (!gn28l96_upper_writable((uint8_t)r))
				continue;
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)r,
						  blob[0x180 + (r - 0x80)], 3000U);
			if (!ret)
				wrote++;
		}

		/* 12. 200 ms soft-reset pulse (0x6e BIT(6)) + 0x81:0x88=0x6a + lock + I2c_mod=1 */
		if (!ret) {
			uint8_t cur6e = 0;

			(void)i2c_reg_read(fd, 0x51U, 0x6eU, &cur6e, 1U);
			ret = i2c_write_reg_delay(fd, 0x51U, 0x6eU,
						  (uint8_t)(cur6e | 0x40U), 3000U);
			if (!ret) {
				usleep(200000U);
				ret = i2c_write_reg_delay(fd, 0x51U, 0x6eU,
							  (uint8_t)(cur6e & ~0x40U),
							  3000U);
			}
		}
		if (!ret && gn28l97_blob && !gn28l97_luts_match(fd, blob)) {
			fprintf(stderr, "zte-ponctl: GN28L97 Bias/APD LUT readback mismatch\n");
			ret = -EIO;
		}
		if (!ret)
			ret = gn28l96_select_page(fd, 0x81U, 5000U);
		if (!ret)
			ret = i2c_write_reg_delay(fd, 0x51U, 0x88U, 0x6aU, 3000U);
		if (!ret)
			ret = gn28l96_select_page(fd, 0x02U, 5000U);
		if (!ret)
			ret = gn28l96_select_page(fd, 0x00U, 5000U);
		for (r = 0x7b; r <= 0x7e && !ret; r++)
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)r, 0xffU, 3000U);
		if (!ret)
			ret = gn28l96_select_page(fd, 0x81U, 10000U);
		if (!ret)
			ret = i2c_write_reg_delay(fd, 0x51U, 0x8dU, 0x01U, 10000U);
		if (!ret) {
			(void)gn28l96_select_page(fd, 0x00U, 50000U);
			(void)i2c_reg_read(fd, 0x51U, 0x60U, a2_60, sizeof(a2_60));
		}

		if (ret && gn28l97_blob && gn28l96_select_page(fd, saved_page, 5000U))
			fprintf(stderr, "zte-ponctl: cannot restore GN28L97 page 0x%02x\n",
				saved_page);
		close(fd);
		if (ret) {
			fprintf(stderr, "zte-ponctl: BOSA binary I2C write failed: %s\n",
				strerror(-ret));
			return 1;
		}

		fill_bin_calib_res(res_out, chip_name, false, wrote,
				   apd_head, a2_60);
		printf("calib_status=applied\ncalib_bus=%d\ncalib_chip=%s\n"
		       "calib_a0_eeprom=%u\ncalib_crc32=0x%08x\ncalib_bytes=%u\n"
		       "apd_lut_head=0x%02x 0x%02x 0x%02x 0x%02x\n"
		       "calib_a2_60=0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x\n",
		       bus, chip_name, a0_present ? 1U : 0U, actual_crc, wrote,
		       apd_head[0], apd_head[1], apd_head[2], apd_head[3],
		       a2_60[0], a2_60[1], a2_60[2], a2_60[3], a2_60[4],
		       a2_60[5], a2_60[6], a2_60[7], a2_60[8], a2_60[9]);
		return 0;
	}
#else
	(void)force;
	const char *chip_name = gn28l97_blob ? "GN28L97" : "GN28L96";
	fill_bin_calib_res(res_out, chip_name, false,
			   gn28l96_count_a2_writes(),
			   &blob[0x3c0], NULL);
	printf("calib_status=verified-host\ncalib_bus=%d\ncalib_chip=%s\n"
	       "calib_crc32=0x%08x\ncalib_bytes=%u\n"
	       "apd_lut_head=0x%02x 0x%02x 0x%02x 0x%02x\n",
	       bus, chip_name, actual_crc, gn28l96_count_a2_writes(),
	       blob[0x3c0], blob[0x3c1], blob[0x3c2], blob[0x3c3]);
	return 0;
#endif
}

static int cmd_calibrate_bin_ex(const char *blob_path, int bus, bool force,
				struct zte_pon_bin_calib_res *res_out)
{
	int lock_fd, rc;

	lock_fd = acquire_calib_lock();
	if (lock_fd < 0) {
		fprintf(stderr,
			"zte-ponctl: BOSA calibration lock %s unavailable: %s\n",
			ZTE_PON_CALIB_LOCK, strerror(-lock_fd));
		return 1;
	}
	rc = cmd_calibrate_bin_locked(blob_path, bus, force, res_out);
	release_calib_lock(lock_fd);
	return rc;
}

static int cmd_calibrate_bin(const char *blob_path, int bus, bool force)
{
	return cmd_calibrate_bin_ex(blob_path, bus, force, NULL);
}

int zte_ponctl_calibrate_bin_run(const char *blob_path, int bus, bool force,
				 struct zte_pon_bin_calib_res *res_out)
{
	return cmd_calibrate_bin_ex(blob_path, bus, force, res_out);
}

static int run_calib_script(bool force)
{
	(void)force;
	/*
	 * SK-D840N manages the optical BOSA through the in-kernel zx279133-bosa
	 * driver on i2c-0 and has no stock JFFS2 wlan/usercfg LUT partition.
	 */
	printf("calib_status=kernel_managed\n"
	       "calib_source=zx279133-bosa\n"
	       "note=Use 'zte-ponctl calibrate-bin <blob>' only with an explicit calibration file.\n");
	return 0;
}

static void print_usage(FILE *out)
{
	fprintf(out,
		"Usage: zte-ponctl <command> [options]\n"
		"Commands:\n"
		"  status [--json|-j]       Show full PON status (human or JSON)\n"
		"  status-json              Emit <2ms structured telemetry JSON\n"
		"  apply [--reinit] [--require-sn]  Apply UCI / factory PON config\n"
		"  reregister               Trigger PLOAM / LOID re-registration\n"
		"  init | reinit [mode]     Initialize or force-reinit PON MAC/SerDes\n"
		"  laser <on|off> | stop    Enable or shut down BOSA TX laser\n"
		"  omci-dump [--json|-j]    Dump last 32 OMCI PDUs from /dev/zte-pon\n"
		"  diag-snap [out.bin]      Dump opaque binary hardware diagnostic snapshot\n"
		"  ddm | i2c                Read Semtech GN28L96/GN28L97 optical DDM telemetry\n"
		"  factory [--refresh]      Read parameter tags TAGH0201 factory identity\n"
		"  apply-mac [--boot] [--refresh]  Apply PON MAC (+0), lan1..lanN (+1..+N), extra GE (+N+1), br-lan LA\n"
		"  calibrate | recalibrate  Program GN28L96/GN28L97 BOSA LUTs\n"
		"  calibrate-bin [--force] <blob> [bus]  Program 1028B/1024B binary BOSA image\n"
		"  datapath | gemport       Show active OMCI T-CONT/GEM/VLAN flows\n"
		"  l2br [--json|-j]         Show D-13 v2 pure-L2 optical bridge offload status\n"
		"  sn|mac|loid|loid-password|regid [val]  Get or set credential\n"
		"  watch [secs]             Monitor live PON counters (default 15s)\n"
		"Options:\n"
		"  -d, --dev <path>         PON device path (default /dev/zte-pon)\n"
		"  -c, --config <path>      UCI PON config path (default /etc/config/pon)\n"
		"  -s, --sock <path>        zte-pond IPC socket path\n"
		"  -V, --version            Show version information\n"
		"  -h, --help               Show this help message\n");
}

#ifdef ZTE_CORE_MULTICALL
int zte_ponctl_main(int argc, char **argv)
#else
int main(int argc, char **argv)
#endif
{
	const char *env_cfg = getenv("ZTE_PON_CFG_PATH");
	const char *env_sock = getenv("ZTE_PON_SOCK_PATH");
	const char *dev_path = ZTE_PON_DEV_PATH;
	const char *pon_cfg_path = (env_cfg && *env_cfg) ? env_cfg : "/etc/config/pon";
	const char *sock_path = (env_sock && *env_sock) ? env_sock : ZTE_PON_SOCK_PATH;
	const char *sub = "status";
	const char *arg1 = NULL;
	const char *arg2 = NULL;
	bool json_flag = false;
	bool reinit_flag = false;
	bool refresh_flag = false;
	bool require_sn = false;
	bool boot_flag = false;
	int i, pos = 0;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-j") || !strcmp(argv[i], "--json")) {
			json_flag = true;
		} else if (!strcmp(argv[i], "--reinit") || !strcmp(argv[i], "--force")) {
			reinit_flag = true;
		} else if (!strcmp(argv[i], "--refresh")) {
			refresh_flag = true;
		} else if (!strcmp(argv[i], "--require-sn")) {
			require_sn = true;
		} else if (!strcmp(argv[i], "--boot")) {
			boot_flag = true;
		} else if (!strcmp(argv[i], "--raw")) {
			/* Binary raw output is default for diag-snap */
		} else if ((!strcmp(argv[i], "-d") || !strcmp(argv[i], "--dev")) && i + 1 < argc) {
			dev_path = argv[++i];
		} else if ((!strcmp(argv[i], "-c") || !strcmp(argv[i], "--config")) && i + 1 < argc) {
			pon_cfg_path = argv[++i];
		} else if ((!strcmp(argv[i], "-s") || !strcmp(argv[i], "--sock")) && i + 1 < argc) {
			sock_path = argv[++i];
		} else if (!strcmp(argv[i], "-V") || !strcmp(argv[i], "--version")) {
			printf("zte-ponctl %s\n", ZTE_POND_VERSION);
			return 0;
		} else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
			print_usage(stdout);
			return 0;
		} else if (pos == 0) {
			sub = argv[i];
			pos++;
		} else if (pos == 1) {
			arg1 = argv[i];
			pos++;
		} else if (pos == 2) {
			arg2 = argv[i];
			pos++;
		}
	}

	if (!strcmp(sub, "status-json"))
		return cmd_status_json(dev_path, pon_cfg_path, sock_path);
	if (!strcmp(sub, "l2br-json"))
		return cmd_l2br(dev_path, true);
	if (!strcmp(sub, "l2br"))
		return cmd_l2br(dev_path, json_flag);
	if (!strcmp(sub, "status"))
		return json_flag ?
		       cmd_status_json(dev_path, pon_cfg_path, sock_path) :
		       cmd_status_human(dev_path, pon_cfg_path, sock_path);
	if (!strcmp(sub, "apply") || !strcmp(sub, "configure"))
		return cmd_apply(dev_path, pon_cfg_path, sock_path, reinit_flag, NULL, require_sn);
	if (!strcmp(sub, "init"))
		return cmd_apply(dev_path, pon_cfg_path, sock_path, false, arg1, require_sn);
	if (!strcmp(sub, "reinit"))
		return cmd_apply(dev_path, pon_cfg_path, sock_path, true, arg1, require_sn);
	if (!strcmp(sub, "reregister") || !strcmp(sub, "register")) {
		struct zte_pon_config kcfg = { .flags = ZTE_PON_CFG_F_REREGISTER };

		return send_kernel_cfg(dev_path, &kcfg);
	}
	if (!strcmp(sub, "stop")) {
		struct zte_pon_config kcfg = { .flags = ZTE_PON_CFG_F_STOP_LASER };

		return send_kernel_cfg(dev_path, &kcfg);
	}
	if (!strcmp(sub, "laser")) {
		if (arg1 && (!strcasecmp(arg1, "off") || !strcmp(arg1, "0"))) {
			struct zte_pon_config kcfg = { .flags = ZTE_PON_CFG_F_STOP_LASER };

			return send_kernel_cfg(dev_path, &kcfg);
		}
		return cmd_apply(dev_path, pon_cfg_path, sock_path, false, NULL, require_sn);
	}
	if (!strcmp(sub, "omci-dump"))
		return cmd_omci_dump(dev_path, json_flag);
	if (!strcmp(sub, "diag-snap"))
		return cmd_diag_snap(dev_path, arg1);
	if (!strcmp(sub, "ddm") || !strcmp(sub, "i2c") || !strcmp(sub, "optical") ||
	    !strcmp(sub, "unlock"))
		return cmd_ddm(pon_cfg_path);
	if (!strcmp(sub, "factory"))
		return cmd_factory(refresh_flag);
	if (!strcmp(sub, "apply-mac") || !strcmp(sub, "apply_mac"))
		return cmd_apply_mac(pon_cfg_path, refresh_flag, boot_flag);
	if (!strcmp(sub, "calibrate"))
		return run_calib_script(reinit_flag);
	if (!strcmp(sub, "recalibrate"))
		return run_calib_script(true);
	if (!strcmp(sub, "calibrate-bin"))
		return cmd_calibrate_bin(arg1, arg2 ? atoi(arg2) : -1, reinit_flag);
	if (!strcmp(sub, "datapath") || !strcmp(sub, "gemport")) {
		struct zte_strbuf dp;

		sb_init(&dp, 512);
		if (query_pond_ipc(sock_path, "DATAPATH\n", &dp) ||
		    query_kernel_datapath_json(dev_path, &dp))
			printf("%s\n", dp.buf);
		else
			printf("{\"service_ready\":false,\"count\":0,\"candidates\":[]}\n");
		sb_free(&dp);
		return 0;
	}
	if (!strcmp(sub, "mib") || !strcmp(sub, "mib-dump")) {
		struct zte_strbuf mb;

		sb_init(&mb, 2048);
		if (query_pond_ipc(sock_path, "MIB\n", &mb))
			printf("%s\n", mb.buf);
		else
			printf("{\"mib_count\":0,\"error\":\"zte-pond_unreachable\"}\n");
		sb_free(&mb);
		return 0;
	}
	if (!strcmp(sub, "dump")) {
		(void)cmd_status_human(dev_path, pon_cfg_path, sock_path);
		return cmd_omci_dump(dev_path, false);
	}
	if (!strcmp(sub, "sn") || !strcmp(sub, "mac") ||
	    !strcmp(sub, "pon-mac") || !strcmp(sub, "macaddr") ||
	    !strcmp(sub, "loid") || !strcmp(sub, "loid-password") ||
	    !strcmp(sub, "regid"))
		return cmd_cred_update(dev_path, pon_cfg_path, sock_path, sub, arg1);
	if (!strcmp(sub, "watch"))
		return cmd_watch(dev_path, arg1 ? atoi(arg1) : 15);

	print_usage(stderr);
	return 1;
}
