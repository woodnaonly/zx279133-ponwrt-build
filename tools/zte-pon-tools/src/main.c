/* SPDX-License-Identifier: GPL-2.0-only */
#include "zte_pond.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define ZTE_IPC_CLIENT_TIMEOUT_MS 50ULL
#define ZTE_IPC_SEND_TIMEOUT_MS   250ULL

static volatile sig_atomic_t g_stop_flag = 0;
static volatile sig_atomic_t g_reload_flag = 0;

static void on_signal(int sig)
{
	if (sig == SIGHUP)
		g_reload_flag = 1;
	else
		g_stop_flag = 1;
}

static uint64_t epoch_now_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_REALTIME, &ts) != 0)
		return zte_mono_ms();
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static const char *normalize_event_kind(const char *type)
{
	if (!type)
		return "lifecycle";
	if (!strcmp(type, "me332") || !strcmp(type, "security"))
		return "security";
	if (!strcmp(type, "auth") || !strcmp(type, "authentication"))
		return "authentication";
	if (!strcmp(type, "init") || !strcmp(type, "state") ||
	    !strcmp(type, "datapath") || !strcmp(type, "reload"))
		return "lifecycle";
	return type;
}

static __attribute__((format(printf, 4, 0))) void
zte_pond_log_event_v(struct zte_pond_ctx *ctx, int prio,
		     const char *type, const char *fmt, va_list ap)
{
	struct zte_pond_event *ev;

	if (!ctx || !type || !fmt)
		return;
	ctx->event_seq++;
	if (ctx->event_seq == 0U)
		ctx->event_seq = 1U;
	ev = &ctx->events[(ctx->event_seq - 1U) % ZTE_MAX_EVENTS];
	ev->seq = ctx->event_seq;
	ev->ts_ms = epoch_now_ms();
	snprintf(ev->type, sizeof(ev->type), "%s", normalize_event_kind(type));

	vsnprintf(ev->detail, sizeof(ev->detail), fmt, ap);

	syslog(prio, "[%s] %s", ev->type, ev->detail);
}

void zte_pond_log_event_prio(struct zte_pond_ctx *ctx, int prio,
			     const char *type, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	zte_pond_log_event_v(ctx, prio, type, fmt, ap);
	va_end(ap);
}

void zte_pond_log_event(struct zte_pond_ctx *ctx, const char *type,
			const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	zte_pond_log_event_v(ctx, LOG_INFO, type, fmt, ap);
	va_end(ap);
}

#ifdef __linux__
#include <net/if.h>
#include <net/if_arp.h>
#endif

static bool read_live_netdev_mac(const char *ifname, uint8_t mac_out[6])
{
	char path[128], line[64];
	FILE *fp;

	if (!ifname || !*ifname || !mac_out)
		return false;
	snprintf(path, sizeof(path), "/sys/class/net/%s/address", ifname);
	fp = fopen(path, "r");
	if (!fp)
		return false;
	if (fgets(line, sizeof(line), fp) &&
	    zte_parse_mac_str(line, mac_out)) {
		fclose(fp);
		return true;
	}
	fclose(fp);
	return false;
}

static void load_local_mac(struct zte_pond_ctx *ctx)
{
	/*
	 * Always prefer the live kernel netdev MAC (updated by netifd, ip link,
	 * or zte-ponctl) so OMCI ME 134/46/47 and EPON OAM c7/0001 reflect the
	 * actual on-wire MAC address.
	 */
	if (read_live_netdev_mac(ctx->cfg.netdev, ctx->local_mac))
		return;
	if (ctx->cfg.pon_mac_set) {
		memcpy(ctx->local_mac, ctx->cfg.pon_mac_bytes, 6U);
		return;
	}
	if (ctx->fac.mac[0] && zte_parse_mac_str(ctx->fac.mac, ctx->local_mac))
		return;
	ctx->local_mac[0] = 0x02U;
	ctx->local_mac[1] = 0x27U;
	ctx->local_mac[2] = 0x91U;
	ctx->local_mac[3] = 0x33U;
	ctx->local_mac[4] = 0x00U;
	ctx->local_mac[5] = 0x01U;
}

static void fill_cfg_file_stat(const char *path, struct zte_cfg_file_stat *out)
{
	struct stat st;

	memset(out, 0, sizeof(*out));
	if (!path || !*path || stat(path, &st) != 0)
		return;
	out->valid = true;
	out->dev = st.st_dev;
	out->ino = st.st_ino;
	out->mtime_sec = st.st_mtime;
#if defined(__APPLE__)
	out->mtime_nsec = st.st_mtimespec.tv_nsec;
#else
	out->mtime_nsec = st.st_mtim.tv_nsec;
#endif
}

static bool cfg_stat_equal(const struct zte_cfg_file_stat *a,
			   const struct zte_cfg_file_stat *b)
{
	if (a->valid != b->valid)
		return false;
	if (!a->valid)
		return true;
	return a->dev == b->dev && a->ino == b->ino &&
	       a->mtime_sec == b->mtime_sec && a->mtime_nsec == b->mtime_nsec;
}

static void snapshot_uci_mac_state(struct zte_pond_ctx *ctx,
				   const char *pon_cfg_path)
{
	fill_cfg_file_stat(pon_cfg_path ? pon_cfg_path : "/etc/config/pon",
			   &ctx->pon_cfg_stat);
	fill_cfg_file_stat(zte_get_net_cfg_path(), &ctx->net_cfg_stat);
	ctx->prev_uci_mac_set = ctx->cfg.pon_mac_set;
	if (ctx->cfg.pon_mac_set)
		memcpy(ctx->prev_uci_mac, ctx->cfg.pon_mac_bytes, 6U);
	else
		memset(ctx->prev_uci_mac, 0, sizeof(ctx->prev_uci_mac));
}

static void apply_live_iface_mac(const char *ifname, const uint8_t mac[6])
{
#ifdef __linux__
	struct ifreq ifr;
	int sock;

	if (!ifname || !*ifname || !mac)
		return;
	sock = socket(AF_INET, SOCK_DGRAM, 0);
	if (sock < 0)
		return;
	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
	if (ioctl(sock, SIOCGIFHWADDR, &ifr) != 0 ||
	    memcmp(ifr.ifr_hwaddr.sa_data, mac, 6U) != 0) {
		memset(&ifr, 0, sizeof(ifr));
		snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
		ifr.ifr_hwaddr.sa_family = ARPHRD_ETHER;
		memcpy(ifr.ifr_hwaddr.sa_data, mac, 6U);
		(void)ioctl(sock, SIOCSIFHWADDR, &ifr);
	}
	close(sock);
#else
	(void)ifname;
	(void)mac;
#endif
}

static void log_cfg_warnings(struct zte_pond_ctx *ctx)
{
	if (ctx->cfg.enh_psk_invalid)
		zte_pond_log_event_prio(
			ctx, LOG_WARNING, "security",
			"WARNING: invalid enh_sec_psk ignored (use 'sn_sn', 'zero', or 32-char hex); using sn_sn");
	if (ctx->cfg.pon_mac_invalid)
		zte_pond_log_event_prio(
			ctx, LOG_WARNING, "config",
			"WARNING: invalid macaddr ignored (must be unicast XX:XX:XX:XX:XX:XX); using factory MAC");
}

static void ensure_parent_dir(const char *path)
{
	char tmp[256];
	char *p;
	size_t n;

	if (!path || !path[0])
		return;
	n = strlen(path);
	if (n >= sizeof(tmp))
		return;
	memcpy(tmp, path, n + 1U);
	p = strrchr(tmp, '/');
	if (!p || p == tmp)
		return;
	*p = '\0';
	for (p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			(void)mkdir(tmp, 0755);
			*p = '/';
		}
	}
	(void)mkdir(tmp, 0755);
}

static int open_ipc_server(const char *sock_path, dev_t *out_dev, ino_t *out_ino)
{
	struct sockaddr_un sun;
	struct stat st;
	int fd, fl;

	if (out_dev)
		*out_dev = 0;
	if (out_ino)
		*out_ino = 0;
	if (!sock_path || !*sock_path || strlen(sock_path) >= sizeof(sun.sun_path))
		return -ENAMETOOLONG;

	ensure_parent_dir(sock_path);
	unlink(sock_path);
	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return -errno;

	fl = fcntl(fd, F_GETFL, 0);
	if (fl >= 0)
		fcntl(fd, F_SETFL, fl | O_NONBLOCK);
	fcntl(fd, F_SETFD, FD_CLOEXEC);

	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	snprintf(sun.sun_path, sizeof(sun.sun_path), "%s", sock_path);

	if (bind(fd, (struct sockaddr *)&sun, sizeof(sun)) < 0) {
		int err = -errno;

		close(fd);
		return err;
	}
	chmod(sock_path, 0600);
	if (listen(fd, 8) < 0) {
		int err = -errno;

		close(fd);
		unlink(sock_path);
		return err;
	}
	if (stat(sock_path, &st) == 0) {
		if (out_dev)
			*out_dev = st.st_dev;
		if (out_ino)
			*out_ino = st.st_ino;
	}
	return fd;
}

static void ensure_ipc_server_alive(struct zte_pond_ctx *ctx,
				    const char *sock_path, uint64_t now_ms)
{
	struct stat st;
	bool need_rebind = false;

	if (now_ms < ctx->next_sock_check_ms)
		return;
	ctx->next_sock_check_ms = now_ms + 2000ULL;

	if (ctx->sock_fd < 0) {
		need_rebind = true;
	} else if (stat(sock_path, &st) != 0 ||
		   (ctx->sock_ino != 0 &&
		    (st.st_dev != ctx->sock_dev || st.st_ino != ctx->sock_ino))) {
		need_rebind = true;
	}
	if (!need_rebind)
		return;

	if (ctx->sock_fd >= 0) {
		close(ctx->sock_fd);
		ctx->sock_fd = -1;
	}
	ctx->sock_fd = open_ipc_server(sock_path, &ctx->sock_dev, &ctx->sock_ino);
	if (ctx->sock_fd >= 0)
		zte_pond_log_event(ctx, "init", "IPC socket %s ready", sock_path);
}

static void push_auth_state_to_kernel(struct zte_pond_ctx *ctx)
{
	uint32_t st;

	if (!ctx->auth_status_dirty || ctx->pon_fd < 0)
		return;
	ctx->auth_status_dirty = false;
	st = (ctx->auth_status >= 0) ? (uint32_t)ctx->auth_status : 0xffU;
	(void)ioctl(ctx->pon_fd, ZTE_PON_IOC_SET_AUTH_STATE, &st);
}

static void push_datapath_to_kernel(struct zte_pond_ctx *ctx)
{
	struct zte_pon_datapath dp;

	if (ctx->pon_fd < 0)
		return;

	if (!zte_mode_is_epon(ctx->cfg.pon_mode))
		zte_omci_resolve_flows(ctx);

	memset(&dp, 0, sizeof(dp));
	if (ctx->channel_available) {
		dp.count = ctx->flow_count;
		dp.service_ready = ctx->service_ready ? 1U : 0U;
		if (dp.count > 0U)
			memcpy(dp.flows, ctx->flows, dp.count * sizeof(dp.flows[0]));
	}

	if (ioctl(ctx->pon_fd, ZTE_PON_IOC_SET_DATAPATH, &dp) == 0) {
		if (dp.service_ready)
			snprintf(ctx->backend_state, sizeof(ctx->backend_state), "ready");
		else if (ctx->channel_available)
			snprintf(ctx->backend_state, sizeof(ctx->backend_state),
				 zte_mode_is_epon(ctx->cfg.pon_mode) ? "oam_auth" : "provisioning");
		zte_pond_log_event(ctx, "datapath",
				   "Applied %u flow(s), service_ready=%u",
				   (unsigned int)dp.count,
				   (unsigned int)dp.service_ready);
	} else {
		zte_pond_log_event_prio(ctx, LOG_ERR, "datapath",
					"Failed to apply %u flow(s): %s",
					(unsigned int)dp.count,
					strerror(errno));
	}
	ctx->datapath_dirty = false;
}

static void pon_leds_update_net(struct zte_pond_ctx *ctx);

static bool write_sysfs_str(const char *dir, const char *attr, const char *val)
{
	char path[224];
	int fd;
	size_t len;
	ssize_t n;

	if (!dir || !*dir || !attr || !val)
		return false;
	if ((size_t)snprintf(path, sizeof(path), "%s/%s", dir, attr) >= sizeof(path))
		return false;
	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	len = strlen(val);
	n = write(fd, val, len);
	close(fd);
	return n == (ssize_t)len;
}

static const char *led_classdev_name(const char *dir)
{
	const char *slash;

	if (!dir || !*dir)
		return "";
	slash = strrchr(dir, '/');
	return slash ? slash + 1 : dir;
}

static bool led_uevent_matches_of_node(const char *led_name, const char *role)
{
	char path[224];
	char buf[512];
	char suffix[48];
	int fd;
	ssize_t n;
	size_t suf_len;
	char *p;

	if ((size_t)snprintf(path, sizeof(path), "/sys/class/leds/%s/uevent",
			     led_name) >= sizeof(path))
		return false;
	if ((size_t)snprintf(suffix, sizeof(suffix), "/led-%s", role) >= sizeof(suffix))
		return false;
	suf_len = strlen(suffix);

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	n = read(fd, buf, sizeof(buf) - 1U);
	close(fd);
	if (n <= 0)
		return false;
	buf[n] = '\0';

	p = buf;
	while (*p) {
		char *nl = strchr(p, '\n');
		size_t len;

		if (nl)
			*nl = '\0';
		len = strlen(p);
		while (len > 0U && (p[len - 1U] == '\r' || p[len - 1U] == ' '))
			p[--len] = '\0';
		if (strncmp(p, "OF_FULLNAME=", 12U) == 0 &&
		    len >= 12U + suf_len &&
		    strcmp(p + (len - suf_len), suffix) == 0)
			return true;
		if (!nl)
			break;
		p = nl + 1;
	}
	return false;
}

static void find_led_dir_role(const char *role, char *out, size_t out_sz)
{
	DIR *dir;
	struct dirent *ent;
	char suffix[48];
	size_t suf_len;
	char fallback[160];

	if (!out || out_sz == 0U)
		return;
	out[0] = '\0';
	if (!role || !*role)
		return;
	if ((size_t)snprintf(suffix, sizeof(suffix), ":%s", role) >= sizeof(suffix))
		return;
	suf_len = strlen(suffix);
	fallback[0] = '\0';

	dir = opendir("/sys/class/leds");
	if (!dir)
		return;
	while ((ent = readdir(dir)) != NULL) {
		size_t nlen = strlen(ent->d_name);

		if (ent->d_name[0] == '.')
			continue;
		if (led_uevent_matches_of_node(ent->d_name, role)) {
			if ((size_t)snprintf(out, out_sz, "/sys/class/leds/%s",
					     ent->d_name) < out_sz)
				break;
			out[0] = '\0';
		}
		if (!fallback[0] && nlen > suf_len &&
		    strcmp(ent->d_name + (nlen - suf_len), suffix) == 0) {
			if ((size_t)snprintf(fallback, sizeof(fallback),
					     "/sys/class/leds/%s",
					     ent->d_name) >= sizeof(fallback))
				fallback[0] = '\0';
		}
	}
	closedir(dir);

	if (!out[0] && fallback[0])
		(void)snprintf(out, out_sz, "%s", fallback);
}

static void pon_leds_init(struct zte_pond_ctx *ctx)
{
	find_led_dir_role("pon", ctx->led_pon_dir, sizeof(ctx->led_pon_dir));
	find_led_dir_role("los", ctx->led_los_dir, sizeof(ctx->led_los_dir));
	find_led_dir_role("net", ctx->led_net_dir, sizeof(ctx->led_net_dir));
	ctx->led_pon_mode = -1;
	ctx->led_los_mode = -1;
	ctx->led_net_mode = -1;
	ctx->led_pon_uci_owned = false;
	ctx->led_los_uci_owned = false;
	ctx->led_net_uci_owned = false;
	ctx->next_led_own_check_ms = 0;
}

/*
 * Yield any LED explicitly configured in /etc/config/system (via LuCI LED
 * configuration or manual UCI `config led` + `option sysfs`), and re-claim it
 * automatically if the user deletes that UCI section later.
 */
static void pon_leds_refresh_ownership(struct zte_pond_ctx *ctx,
				       uint64_t now_ms, bool force)
{
	const char *pon_name = led_classdev_name(ctx->led_pon_dir);
	const char *los_name = led_classdev_name(ctx->led_los_dir);
	const char *net_name = led_classdev_name(ctx->led_net_dir);
	FILE *fp;
	char line[256];
	bool in_led = false;

	if (!pon_name[0] && !los_name[0] && !net_name[0])
		return;
	if (!force && now_ms < ctx->next_led_own_check_ms)
		return;
	ctx->next_led_own_check_ms = now_ms + 30000ULL;

	ctx->led_pon_uci_owned = false;
	ctx->led_los_uci_owned = false;
	ctx->led_net_uci_owned = false;

	fp = fopen("/etc/config/system", "re");
	if (!fp)
		return;

	while (fgets(line, sizeof(line), fp)) {
		char *p = line;

		if (!strchr(line, '\n') && !feof(fp)) {
			int ch;

			while ((ch = fgetc(fp)) != '\n' && ch != EOF)
				;
		}
		while (*p == ' ' || *p == '\t')
			p++;
		if (*p == '\0' || *p == '#' || *p == '\n' || *p == '\r')
			continue;

		if (strncmp(p, "config", 6U) == 0 &&
		    (p[6] == ' ' || p[6] == '\t')) {
			p += 6;
			while (*p == ' ' || *p == '\t')
				p++;
			in_led = (strncmp(p, "led", 3U) == 0 &&
				  (p[3] == '\0' || p[3] == ' ' || p[3] == '\t' ||
				   p[3] == '\n' || p[3] == '\r'));
			continue;
		}

		if (!in_led)
			continue;

		if (strncmp(p, "option", 6U) == 0 &&
		    (p[6] == ' ' || p[6] == '\t')) {
			char *val;
			char quote = '\0';
			size_t vlen;

			p += 6;
			while (*p == ' ' || *p == '\t')
				p++;
			if (strncmp(p, "sysfs", 5U) != 0 ||
			    (p[5] != ' ' && p[5] != '\t'))
				continue;
			p += 5;
			while (*p == ' ' || *p == '\t')
				p++;
			if (*p == '\'' || *p == '"') {
				quote = *p++;
				val = p;
				while (*p && *p != quote)
					p++;
				*p = '\0';
			} else {
				val = p;
				while (*p && *p != ' ' && *p != '\t' &&
				       *p != '\n' && *p != '\r' && *p != '#')
					p++;
				*p = '\0';
			}
			vlen = strlen(val);
			if (vlen == 0U)
				continue;
			if (pon_name[0] && strcmp(val, pon_name) == 0)
				ctx->led_pon_uci_owned = true;
			if (los_name[0] && strcmp(val, los_name) == 0)
				ctx->led_los_uci_owned = true;
			if (net_name[0] && strcmp(val, net_name) == 0)
				ctx->led_net_uci_owned = true;
		}
	}
	fclose(fp);
}

static void pon_led_apply_one(struct zte_pond_ctx *ctx, const char *dir,
			      int8_t want_mode, int8_t *cur_mode,
			      bool uci_owned)
{
	if (!dir || !*dir)
		return;
	if (uci_owned) {
		if (*cur_mode != -2) {
			zte_pond_log_event(ctx, "led",
					   "%s is UCI-configured, yielded",
					   led_classdev_name(dir));
			*cur_mode = -2;
		}
		return;
	}
	if (want_mode == *cur_mode)
		return;

	if (want_mode == 1) {
		if (write_sysfs_str(dir, "trigger", "timer")) {
			(void)write_sysfs_str(dir, "delay_on", "250");
			(void)write_sysfs_str(dir, "delay_off", "250");
		} else {
			(void)write_sysfs_str(dir, "trigger", "none");
			(void)write_sysfs_str(dir, "brightness", "1");
		}
	} else {
		(void)write_sysfs_str(dir, "trigger", "none");
		(void)write_sysfs_str(dir, "brightness",
				      want_mode == 2 ? "1" : "0");
	}
	*cur_mode = want_mode;
}

static void pon_leds_apply(struct zte_pond_ctx *ctx, int8_t pon_mode,
			   int8_t los_mode, int8_t net_mode)
{
	bool want_change;

	if (!ctx->led_pon_dir[0] && !ctx->led_los_dir[0] && !ctx->led_net_dir[0])
		return;

	want_change = (ctx->led_pon_dir[0] && pon_mode != ctx->led_pon_mode) ||
		      (ctx->led_los_dir[0] && los_mode != ctx->led_los_mode) ||
		      (ctx->led_net_dir[0] && net_mode != ctx->led_net_mode);
	pon_leds_refresh_ownership(ctx, zte_mono_ms(), want_change);

	pon_led_apply_one(ctx, ctx->led_pon_dir, pon_mode, &ctx->led_pon_mode,
			  ctx->led_pon_uci_owned);
	pon_led_apply_one(ctx, ctx->led_los_dir, los_mode, &ctx->led_los_mode,
			  ctx->led_los_uci_owned);
	pon_led_apply_one(ctx, ctx->led_net_dir, net_mode, &ctx->led_net_mode,
			  ctx->led_net_uci_owned);
}

static void pon_leds_update_net(struct zte_pond_ctx *ctx)
{
	int8_t net_mode;

	if (!ctx->led_net_dir[0])
		return;
	net_mode = (ctx->channel_available && ctx->service_ready) ? 2 : 0;
	pon_leds_refresh_ownership(ctx, zte_mono_ms(),
				   net_mode != ctx->led_net_mode);
	pon_led_apply_one(ctx, ctx->led_net_dir, net_mode, &ctx->led_net_mode,
			  ctx->led_net_uci_owned);
}

static bool oam_engine_enabled(const struct zte_pond_ctx *ctx)
{
	return ctx && ctx->cfg.enabled &&
	       zte_mode_is_epon(ctx->cfg.pon_mode) &&
	       strcasecmp(ctx->cfg.oam_profile, "off") != 0;
}

static void try_open_oam_socket(struct zte_pond_ctx *ctx, uint64_t now_ms)
{
	if (!oam_engine_enabled(ctx) ||
	    ctx->oam_fd >= 0 || now_ms < ctx->next_oam_open_ms)
		return;
	if (zte_oam_open_socket(ctx) == 0)
		ctx->next_oam_open_ms = 0;
	else
		ctx->next_oam_open_ms = now_ms + 1000ULL;
}

static void maybe_reregister_epon_mac(struct zte_pond_ctx *ctx, uint64_t now_ms)
{
	struct zte_pon_info info;
	struct zte_pon_config rcfg;

	if (!ctx->cfg.enabled || ctx->pon_fd < 0 ||
	    !zte_mode_is_epon(ctx->cfg.pon_mode) ||
	    now_ms < ctx->next_epon_rereg_ms)
		return;
	memset(&info, 0, sizeof(info));
	if (ioctl(ctx->pon_fd, ZTE_PON_IOC_GET_INFO, &info) < 0)
		return;
	if (!zte_mode_is_epon(info.pon_mode) || !info.initialized ||
	    info.rx_los)
		return;
	/*
	 * If state_seq changed since last sync, zte-ponctl already triggered
	 * ZTE_PON_CFG_F_REREGISTER after programming the new netdev MAC.
	 */
	if (info.onu_state >= 5U && info.state_seq != ctx->last_state_seq) {
		memcpy(ctx->epon_reg_mac, ctx->local_mac, 6U);
		ctx->epon_reg_mac_valid = true;
		return;
	}
	if (info.onu_state >= 5U && ctx->epon_reg_mac_valid &&
	    memcmp(ctx->epon_reg_mac, ctx->local_mac, 6U) == 0)
		return;

	memset(&rcfg, 0, sizeof(rcfg));
	rcfg.flags = ZTE_PON_CFG_F_REREGISTER;
	if (ioctl(ctx->pon_fd, ZTE_PON_IOC_SET_CONFIG, &rcfg) == 0) {
		memcpy(ctx->epon_reg_mac, ctx->local_mac, 6U);
		ctx->epon_reg_mac_valid = true;
		ctx->next_epon_rereg_ms = now_ms + 3000ULL;
		zte_pond_log_event_prio(
			ctx, LOG_NOTICE, "state",
			"EPON MAC changed to %02x:%02x:%02x:%02x:%02x:%02x (state=%u), triggered EMAC soft-reset re-registration",
			ctx->local_mac[0], ctx->local_mac[1], ctx->local_mac[2],
			ctx->local_mac[3], ctx->local_mac[4], ctx->local_mac[5],
			(unsigned int)info.onu_state);
	}
}

static void sync_kernel_state(struct zte_pond_ctx *ctx)
{
	struct zte_pon_info info;
	bool is_epon;
	int8_t los_mode, pon_mode, net_mode;

	if (ctx->pon_fd < 0)
		return;
	if (ioctl(ctx->pon_fd, ZTE_PON_IOC_GET_INFO, &info) < 0)
		return;

	ctx->last_state_seq = info.state_seq;
	if (info.initialized && ctx->cfg.pon_mode != info.pon_mode) {
		bool was_epon = zte_mode_is_epon(ctx->cfg.pon_mode);
		bool now_epon = zte_mode_is_epon(info.pon_mode);

		ctx->cfg.pon_mode = info.pon_mode;
		snprintf(ctx->cfg.mode_str, sizeof(ctx->cfg.mode_str), "%s",
			 zte_mode_to_str(info.pon_mode));
		if (was_epon != now_epon) {
			ctx->channel_available = false;
			ctx->service_ready = false;
			ctx->flow_count = 0;
			ctx->auth_status = -1;
			ctx->auth_status_dirty = false;
			if (now_epon) {
				ctx->mib_count = 0;
				zte_oam_reset_state(ctx);
				ctx->next_oam_open_ms = 0;
			} else {
				zte_oam_close_socket(ctx);
				zte_omci_mib_reset(ctx);
			}
			zte_pond_log_event_prio(
				ctx, LOG_NOTICE, "state",
				"Synced live kernel PON mode -> %s",
				ctx->cfg.mode_str);
		}
	}
	is_epon = zte_mode_is_epon(info.pon_mode);

	if (is_epon) {
		bool mpcp_up = info.initialized && !info.rx_los &&
			       info.onu_state >= 5U;
		bool no_signal = info.rx_los || !info.ds_synced;

		if (mpcp_up) {
			pon_mode = 2;
			los_mode = 0;
		} else if (no_signal) {
			pon_mode = 0;
			los_mode = 1;
		} else {
			pon_mode = info.initialized ? 1 : 0;
			los_mode = 0;
		}

		if (mpcp_up) {
			struct zte_pon_epon_info ei;
			bool fast_rereg = false;
			uint32_t prev_ack = ctx->last_epon_reg_ack;
			uint32_t prev_dereg = ctx->last_epon_dereg_cnt;

			memset(&ei, 0, sizeof(ei));
			if (ioctl(ctx->pon_fd, ZTE_PON_IOC_GET_EPON_INFO, &ei) == 0) {
				if (ctx->last_onu_state >= 5U &&
				    ctx->last_epon_cnt_valid &&
				    (ei.mpcp_tx_reg_ack != ctx->last_epon_reg_ack ||
				     ei.mpcp_dereg_cnt != ctx->last_epon_dereg_cnt))
					fast_rereg = true;
				ctx->last_epon_reg_ack = ei.mpcp_tx_reg_ack;
				ctx->last_epon_dereg_cnt = ei.mpcp_dereg_cnt;
				ctx->last_epon_cnt_valid = true;
			}
			if (ctx->last_onu_state < 5U) {
				load_local_mac(ctx);
				memcpy(ctx->epon_reg_mac, ctx->local_mac, 6U);
				ctx->epon_reg_mac_valid = true;
				ctx->next_oam_open_ms = 0;
			}
			try_open_oam_socket(ctx, zte_mono_ms());
			if (ctx->last_onu_state < 5U) {
				ctx->service_ready = false;
				ctx->flow_count = 0;
				zte_oam_reset_state(ctx);
				ctx->epon_o5_since_ms = zte_mono_ms();
				ctx->auth_status = -1;
				ctx->auth_status_dirty = false;
				snprintf(ctx->backend_state,
					 sizeof(ctx->backend_state),
					 "oam_discovery");
				zte_pond_log_event_prio(
					ctx, LOG_NOTICE, "state",
					"EPON MPCP link up (llid_idx=%u), awaiting OAM discovery",
					(unsigned int)info.onu_id);
			} else if (fast_rereg) {
				ctx->channel_available = false;
				ctx->service_ready = false;
				ctx->flow_count = 0;
				ctx->auth_status = -1;
				ctx->auth_status_dirty = false;
				zte_oam_reset_state(ctx);
				ctx->epon_o5_since_ms = zte_mono_ms();
				push_datapath_to_kernel(ctx);
				snprintf(ctx->backend_state,
					 sizeof(ctx->backend_state),
					 "oam_discovery");
				zte_pond_log_event_prio(
					ctx, LOG_NOTICE, "state",
					"EPON fast MPCP re-registration (reg_ack=%u->%u, dereg=%u->%u), resetting OAM",
					(unsigned int)prev_ack,
					(unsigned int)ctx->last_epon_reg_ack,
					(unsigned int)prev_dereg,
					(unsigned int)ctx->last_epon_dereg_cnt);
			} else if (!ctx->backend_state[0] ||
				   strcmp(ctx->backend_state, "starting") == 0 ||
				   strcmp(ctx->backend_state, "waiting_link") == 0) {
				snprintf(ctx->backend_state,
					 sizeof(ctx->backend_state),
					 "oam_discovery");
			}
		} else {
			ctx->epon_reg_mac_valid = false;
			ctx->last_epon_cnt_valid = false;
			ctx->epon_o5_since_ms = 0;
			if (ctx->channel_available || ctx->last_onu_state >= 5U ||
			    ctx->oam_remote_seen) {
				ctx->channel_available = false;
				ctx->service_ready = false;
				ctx->flow_count = 0;
				ctx->auth_status = -1;
				ctx->auth_status_dirty = false;
				zte_oam_reset_state(ctx);
				push_datapath_to_kernel(ctx);
				zte_pond_log_event_prio(ctx, LOG_WARNING, "state",
							"EPON MPCP link down");
			}
			snprintf(ctx->backend_state, sizeof(ctx->backend_state),
				 "waiting_link");
		}
		ctx->last_onu_state = info.onu_state;
		ctx->last_onu_id = info.onu_id;
		net_mode = (mpcp_up &&
			    (ctx->service_ready || info.service_ready)) ? 2 : 0;
		pon_leds_apply(ctx, pon_mode, los_mode, net_mode);
		return;
	}

	/*
	 * Judge optical loss from both SerDes rx_los and downstream frame sync:
	 * with the fiber unplugged, ZX279133 SerDes CDR can lock onto noise so
	 * rx_los stays 0 while ds_synced drops to 0.
	 */
	if (info.onu_state == 5U) {
		pon_mode = 2;
		los_mode = 0;
	} else if (info.onu_state == 7U) {
		pon_mode = 0;
		los_mode = (info.rx_los || !info.ds_synced) ? 1 : 2;
	} else if (info.rx_los || !info.ds_synced) {
		pon_mode = 0;
		los_mode = 1;
	} else {
		pon_mode = 1;
		los_mode = 0;
	}

	if (info.onu_state == 5U) {
		if (!ctx->channel_available || ctx->last_onu_id != info.onu_id) {
			ctx->channel_available = true;
			ctx->last_onu_state = 5U;
			ctx->last_onu_id = info.onu_id;
			ctx->auth_status = -1;
			ctx->auth_status_dirty = false;
			zte_omci_mib_reset(ctx);
			snprintf(ctx->backend_state, sizeof(ctx->backend_state), "provisioning");
			zte_pond_log_event_prio(ctx, LOG_NOTICE, "state",
						"Entered O5 Operation (ONU-ID=%u, EqD=%u)",
						(unsigned int)info.onu_id,
						(unsigned int)info.eqd);
		}
	} else {
		if (ctx->channel_available || ctx->last_onu_state == 5U) {
			ctx->channel_available = false;
			ctx->service_ready = false;
			ctx->flow_count = 0;
			ctx->active_alloc_id = 0;
			ctx->active_gem_id = 0;
			ctx->auth_status = -1;
			ctx->auth_status_dirty = false;
			zte_omci_mib_reset(ctx);
			snprintf(ctx->backend_state, sizeof(ctx->backend_state), "waiting_o5");
			push_datapath_to_kernel(ctx);
			zte_pond_log_event_prio(ctx, LOG_WARNING, "state",
						"Left O5 -> state O%u",
						(unsigned int)info.onu_state);
		} else if (!ctx->backend_state[0]) {
			snprintf(ctx->backend_state, sizeof(ctx->backend_state), "waiting_o5");
		}
		ctx->last_onu_state = info.onu_state;
		ctx->last_onu_id = info.onu_id;
	}

	net_mode = (ctx->channel_available &&
		    (ctx->service_ready || info.service_ready)) ? 2 : 0;
	pon_leds_apply(ctx, pon_mode, los_mode, net_mode);
}

static bool write_omci_pdu(struct zte_pond_ctx *ctx, const uint8_t *buf,
			   size_t len, const char *kind)
{
	ssize_t w;

	if (!ctx || ctx->pon_fd < 0 || !buf || len == 0U)
		return false;
	do {
		w = write(ctx->pon_fd, buf, len);
	} while (w < 0 && errno == EINTR);
	if (w < 0 || (size_t)w != len) {
		zte_pond_log_event_prio(ctx, LOG_ERR, "omci",
					"Failed to write OMCI %s (%zuB): %s",
					kind, len,
					w < 0 ? strerror(errno) : "short write");
		return false;
	}
	ctx->tx_messages++;
	return true;
}

static bool read_self_process_start(char *out, size_t out_sz)
{
	FILE *fp;
	char buf[1024];
	size_t n;
	char *rp, *p;
	unsigned int idx = 0;

	if (!out || out_sz < 2U)
		return false;
	out[0] = '\0';
	fp = fopen("/proc/self/stat", "r");
	if (!fp)
		return false;
	n = fread(buf, 1, sizeof(buf) - 1U, fp);
	fclose(fp);
	buf[n] = '\0';
	rp = strrchr(buf, ')');
	if (!rp)
		return false;
	p = rp + 1;
	while (*p) {
		char *tok;

		while (*p == ' ' || *p == '\t')
			p++;
		if (!*p)
			break;
		tok = p;
		while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r')
			p++;
		if (idx == 19U) {
			size_t tlen = (size_t)(p - tok);

			if (tlen == 0U || tlen >= out_sz)
				return false;
			memcpy(out, tok, tlen);
			out[tlen] = '\0';
			return true;
		}
		idx++;
	}
	return false;
}

static long long boottime_now_s(void)
{
	struct timespec ts;
#ifdef CLOCK_BOOTTIME
	if (clock_gettime(CLOCK_BOOTTIME, &ts) == 0)
		return (long long)ts.tv_sec;
#endif
	if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
		return (long long)ts.tv_sec;
	return 0;
}

static void publish_status_json(struct zte_pond_ctx *ctx,
				const char *status_path)
{
	struct zte_strbuf sb;
	char proc_start[64] = { 0 };
	char tmp_path[256];
	int fd;
	size_t off = 0;
	bool is_epon, cfg_valid, id_cfg, oam_en;
	const char *oam_disc;

	if (!ctx || !status_path || !*status_path)
		return;
	if ((size_t)snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%ld",
			     status_path, (long)getpid()) >= sizeof(tmp_path))
		return;

	(void)read_self_process_start(proc_start, sizeof(proc_start));
	is_epon = zte_mode_is_epon(ctx->cfg.pon_mode);
	oam_en = oam_engine_enabled(ctx);
	cfg_valid = !ctx->cfg.pon_mac_invalid && !ctx->cfg.enh_psk_invalid;
	id_cfg = ctx->cfg.sn[0] != '\0' || ctx->cfg.loid[0] != '\0' ||
		 ctx->cfg.regid[0] != '\0';
	oam_disc = !oam_en ? "disabled" :
		   (ctx->oam_discovery_complete ? "complete" :
		    (ctx->oam_remote_stable ? "negotiating" : "idle"));

	sb_init(&sb, 1024);
	sb_appendf(&sb,
		   "{\"schema\":1,\"pid\":%ld,\"process_start\":",
		   (long)getpid());
	sb_put_json_str(&sb, proc_start);
	sb_appendf(&sb,
		   ",\"updated_s\":%lld"
		   ",\"enabled\":%s"
		   ",\"configuration_valid\":%s"
		   ",\"identity_configured\":%s"
		   ",\"engine_ready\":%s"
		   ",\"omci_engine_ready\":%s"
		   ",\"oam_engine_ready\":%s"
		   ",\"transport_ready\":%s"
		   ",\"service_ready\":%s"
		   ",\"backend_state\":",
		   boottime_now_s(),
		   ctx->cfg.enabled ? "true" : "false",
		   cfg_valid ? "true" : "false",
		   id_cfg ? "true" : "false",
		   (ctx->cfg.enabled && ctx->pon_fd >= 0) ? "true" : "false",
		   (ctx->cfg.enabled && !is_epon && ctx->pon_fd >= 0) ? "true" : "false",
		   (oam_en && (ctx->pon_fd >= 0 || ctx->oam_fd >= 0)) ? "true" : "false",
		   ctx->channel_available ? "true" : "false",
		   ctx->service_ready ? "true" : "false");
	sb_put_json_str(&sb, ctx->backend_state);
	sb_puts(&sb, ",\"pon_mode\":");
	sb_put_json_str(&sb, ctx->cfg.mode_str);
	sb_puts(&sb, ",\"active_mode\":");
	sb_put_json_str(&sb, zte_mode_to_str(ctx->cfg.pon_mode));
	sb_puts(&sb, ",\"mode_error\":0,\"oam_operator\":");
	sb_put_json_str(&sb, ctx->cfg.oam_profile);
	sb_puts(&sb, ",\"oam_discovery\":");
	sb_put_json_str(&sb, oam_disc);
	sb_appendf(&sb, ",\"oam_ctc_version\":%u,\"oam_auth\":",
		   (unsigned int)(oam_en ? ctx->oam_ctc_version : 0U));
	sb_put_json_str(&sb, oam_en ? zte_auth_meaning_str(ctx->auth_status) : "disabled");
	sb_appendf(&sb,
		   ",\"oam_rx_frames\":%llu,\"oam_tx_frames\":%llu"
		   ",\"omci_rx_frames\":%llu,\"omci_tx_frames\":%llu"
		   ",\"error\":%d,\"kernel_identity_error\":0}\n",
		   (unsigned long long)(is_epon ? ctx->rx_messages : 0ULL),
		   (unsigned long long)(is_epon ? ctx->tx_messages : 0ULL),
		   (unsigned long long)(!is_epon ? ctx->rx_messages : 0ULL),
		   (unsigned long long)(!is_epon ? ctx->tx_messages : 0ULL),
		   (ctx->cfg.enabled && ctx->pon_fd < 0) ? ENOENT : 0);

	if (!sb.oom && sb.buf) {
		ensure_parent_dir(status_path);
		fd = open(tmp_path,
			  O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW,
			  0644);
		if (fd >= 0) {
			struct stat st;
			bool ok = true, have_stat = false;

			if (fchmod(fd, 0644) != 0)
				ok = false;
			while (ok && off < sb.len) {
				ssize_t w = write(fd, sb.buf + off, sb.len - off);

				if (w > 0) {
					off += (size_t)w;
					continue;
				}
				if (w < 0 && errno == EINTR)
					continue;
				ok = false;
				break;
			}
			if (ok && fstat(fd, &st) == 0)
				have_stat = true;
			if (close(fd) != 0)
				ok = false;
			if (!ok || rename(tmp_path, status_path) != 0) {
				unlink(tmp_path);
			} else if (have_stat) {
				ctx->status_dev = st.st_dev;
				ctx->status_ino = st.st_ino;
			}
		}
	}
	sb_free(&sb);
}

static void drain_omci_channel(struct zte_pond_ctx *ctx)
{
	uint8_t rx_buf[ZTE_PON_OMCI_MAX_PDU + 16];
	uint8_t tx_buf[ZTE_PON_OMCI_MAX_PDU + 16];

	if (ctx->pon_fd < 0)
		return;

	for (;;) {
		ssize_t n = read(ctx->pon_fd, rx_buf, sizeof(rx_buf));
		size_t tx_len = 0;
		uint8_t rx_dev_id;

		if (n < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (n == 0)
			break;

		if (zte_mode_is_epon(ctx->cfg.pon_mode)) {
			if (oam_engine_enabled(ctx)) {
				zte_oam_process_frame(ctx, rx_buf, (size_t)n);
				push_auth_state_to_kernel(ctx);
			}
			continue;
		}

		if (!ctx->channel_available) {
			ctx->channel_available = true;
			ctx->last_onu_state = 5U;
			snprintf(ctx->backend_state, sizeof(ctx->backend_state), "provisioning");
		}

		rx_dev_id = (n >= 4 && rx_buf[3] == 0x0bU) ? 0x0bU : 0x0aU;
		if (zte_omci_handle_pdu(ctx, rx_buf, (size_t)n,
					tx_buf, sizeof(tx_buf), &tx_len) == 0 &&
		    tx_len > 0U) {
			/*
			 * Push ME 332 MSK BEFORE sending Set Response so kernel
			 * omci_ik_defer_pkts (0=immediate, 1=after SetResp, 2=after SetResp+AVC1)
			 * counts from the Set Response packet with exact cycle precision.
			 */
			if (ctx->esc_pending_msk_push) {
				struct zte_pon_msk msk_req;
				int msk_rc;

				memset(&msk_req, 0, sizeof(msk_req));
				memcpy(msk_req.msk, ctx->esc_pending_msk, 16U);
				msk_req.ik_mode = ctx->cfg.omci_ik_mode;
				msk_rc = ioctl(ctx->pon_fd, ZTE_PON_IOC_SET_MSK,
					       &msk_req);
				{
					int msk_err = (msk_rc < 0) ? errno : 0;

					zte_secure_zero(&msk_req, sizeof(msk_req));
					zte_secure_zero(ctx->esc_pending_msk,
							sizeof(ctx->esc_pending_msk));
					ctx->esc_pending_msk_push = false;
					if (msk_rc < 0) {
						size_t res_off = (tx_len >= 11U && tx_buf[3] == 0x0bU) ? 10U : 8U;

						zte_omci_rollback_me332_msk(ctx);
						if (tx_len > res_off)
							tx_buf[res_off] = 0x01U; /* OMCI_RES_PROC_ERROR */
						if (ctx->last_tx.valid)
							ctx->last_tx.result = 0x01U;
						zte_pond_log_event_prio(
							ctx, LOG_ERR, "me332",
							"ZTE_PON_IOC_SET_MSK failed: %s (returning OMCI processing error)",
							strerror(msk_err));
					}
				}
			}

			(void)write_omci_pdu(ctx, tx_buf, tx_len, "response");

			while (ctx->test_res_count > 0U) {
				size_t tr_len = zte_omci_pop_test_result_pdu(ctx,
									     tx_buf,
									     sizeof(tx_buf));
				if (tr_len == 0U)
					break;
				(void)write_omci_pdu(ctx, tx_buf, tr_len, "test_result");
			}

			while (ctx->avc_count > 0U) {
				size_t avc_len = zte_omci_pop_avc_pdu(ctx, rx_dev_id,
								      tx_buf,
								      sizeof(tx_buf));
				if (avc_len == 0U)
					break;
				(void)write_omci_pdu(ctx, tx_buf, avc_len, "avc");
			}
		}

		push_auth_state_to_kernel(ctx);
	}
}

static void reload_runtime_cfg(struct zte_pond_ctx *ctx, const char *pon_cfg_path)
{
	struct zte_uci_cfg new_cfg;
	char old_netdev[sizeof(ctx->cfg.netdev)];
	char old_loid[sizeof(ctx->cfg.loid)];
	char old_loid_passwd[sizeof(ctx->cfg.loid_passwd)];
	char old_oam_profile[sizeof(ctx->cfg.oam_profile)];
	char old_epon_auth_mode[sizeof(ctx->cfg.epon_auth_mode)];
	uint8_t old_mac[6];
	bool auth_cfg_changed;

	snprintf(old_netdev, sizeof(old_netdev), "%s", ctx->cfg.netdev);
	snprintf(old_loid, sizeof(old_loid), "%s", ctx->cfg.loid);
	snprintf(old_loid_passwd, sizeof(old_loid_passwd), "%s", ctx->cfg.loid_passwd);
	snprintf(old_oam_profile, sizeof(old_oam_profile), "%s", ctx->cfg.oam_profile);
	snprintf(old_epon_auth_mode, sizeof(old_epon_auth_mode), "%s", ctx->cfg.epon_auth_mode);
	memcpy(old_mac, ctx->local_mac, 6U);
	(void)zte_load_factory_info(&ctx->fac, false);
	(void)zte_load_uci_cfg(pon_cfg_path, "/etc/config/zte-pon",
			       &ctx->fac, &new_cfg);
	ctx->cfg = new_cfg;
	zte_secure_zero(&new_cfg, sizeof(new_cfg));
	load_local_mac(ctx);
	snapshot_uci_mac_state(ctx, pon_cfg_path);

	auth_cfg_changed = strcmp(old_loid, ctx->cfg.loid) != 0 ||
			   strcmp(old_loid_passwd, ctx->cfg.loid_passwd) != 0 ||
			   strcmp(old_oam_profile, ctx->cfg.oam_profile) != 0 ||
			   strcmp(old_epon_auth_mode, ctx->cfg.epon_auth_mode) != 0;
	zte_secure_zero(old_loid_passwd, sizeof(old_loid_passwd));

	if (!oam_engine_enabled(ctx)) {
		zte_oam_close_socket(ctx);
		zte_oam_reset_state(ctx);
		ctx->next_oam_open_ms = 0;
	} else if (strcmp(old_netdev, ctx->cfg.netdev) != 0) {
		zte_oam_close_socket(ctx);
		ctx->next_oam_open_ms = 0;
	}
	if (ctx->cfg.enabled && zte_mode_is_epon(ctx->cfg.pon_mode)) {
		bool mac_changed = memcmp(old_mac, ctx->local_mac, 6U) != 0;

		if (mac_changed) {
			maybe_reregister_epon_mac(ctx, zte_mono_ms());
		} else if (auth_cfg_changed || ctx->auth_status >= 2) {
			struct zte_pon_config rcfg;

			ctx->auth_status = -1;
			ctx->auth_status_dirty = false;
			memset(&rcfg, 0, sizeof(rcfg));
			rcfg.flags = ZTE_PON_CFG_F_REREGISTER;
			if (ctx->pon_fd >= 0 &&
			    ioctl(ctx->pon_fd, ZTE_PON_IOC_SET_CONFIG, &rcfg) == 0) {
				ctx->next_epon_rereg_ms = zte_mono_ms() + 3000ULL;
				zte_pond_log_event_prio(
					ctx, LOG_NOTICE, "reload",
					"EPON auth config updated (auth_mode=%s, loid=%s), cancelled silence and triggered re-registration",
					ctx->cfg.epon_auth_mode,
					ctx->cfg.loid[0] ? "set" : "empty");
			}
		}
		if (ctx->oam_fd < 0) {
			ctx->next_oam_open_ms = 0;
			try_open_oam_socket(ctx, zte_mono_ms());
		}
	}

	if (!zte_mode_is_epon(ctx->cfg.pon_mode)) {
		if (!ctx->channel_available) {
			zte_omci_mib_reset(ctx);
		} else {
			zte_omci_refresh_identity(ctx);
			ctx->datapath_dirty = true;
		}
	} else {
		ctx->mib_count = 0;
	}

	zte_pond_log_event(ctx, "reload",
			   "Reloaded config (mode=%s, sn=%s, mac=%02x:%02x:%02x:%02x:%02x:%02x, auth_mode=%s, loid=%s)",
			   ctx->cfg.mode_str,
			   ctx->cfg.sn[0] ? ctx->cfg.sn : "-",
			   ctx->local_mac[0], ctx->local_mac[1], ctx->local_mac[2],
			   ctx->local_mac[3], ctx->local_mac[4], ctx->local_mac[5],
			   ctx->cfg.epon_auth_mode,
			   ctx->cfg.loid[0] ? "set" : "empty");
	log_cfg_warnings(ctx);
	ctx->next_status_write_ms = 0;
}

static void poll_uci_and_live_mac(struct zte_pond_ctx *ctx,
				  const char *pon_cfg_path, uint64_t now_ms)
{
	struct zte_cfg_file_stat cur_pon_st, cur_net_st;
	uint8_t live_mac[6];

	if (now_ms < ctx->next_mac_poll_ms)
		return;
	ctx->next_mac_poll_ms = now_ms + 1000ULL;

	fill_cfg_file_stat(pon_cfg_path ? pon_cfg_path : "/etc/config/pon",
			   &cur_pon_st);
	fill_cfg_file_stat(zte_get_net_cfg_path(), &cur_net_st);
	if (!cfg_stat_equal(&cur_pon_st, &ctx->pon_cfg_stat) ||
	    !cfg_stat_equal(&cur_net_st, &ctx->net_cfg_stat)) {
		struct zte_uci_cfg new_cfg;
		bool uci_mac_chg;

		ctx->pon_cfg_stat = cur_pon_st;
		ctx->net_cfg_stat = cur_net_st;
		(void)zte_load_uci_cfg(pon_cfg_path, "/etc/config/zte-pon",
				       &ctx->fac, &new_cfg);
		uci_mac_chg = (new_cfg.pon_mac_set != ctx->prev_uci_mac_set) ||
			      (new_cfg.pon_mac_set &&
			       memcmp(new_cfg.pon_mac_bytes, ctx->prev_uci_mac, 6U) != 0);
		ctx->prev_uci_mac_set = new_cfg.pon_mac_set;
		if (new_cfg.pon_mac_set)
			memcpy(ctx->prev_uci_mac, new_cfg.pon_mac_bytes, 6U);
		else
			memset(ctx->prev_uci_mac, 0, sizeof(ctx->prev_uci_mac));

		ctx->cfg.pon_mac_set = new_cfg.pon_mac_set;
		ctx->cfg.pon_mac_invalid = new_cfg.pon_mac_invalid;
		memcpy(ctx->cfg.pon_mac_bytes, new_cfg.pon_mac_bytes, 6U);
		snprintf(ctx->cfg.pon_mac, sizeof(ctx->cfg.pon_mac), "%s",
			 new_cfg.pon_mac);

		/*
		 * Ensure unclaimed PON netdev (before WAN interface creation)
		 * still receives UCI MAC edits or clear-to-factory immediately
		 * when edited in LuCI Network -> Devices.
		 */
		if (uci_mac_chg && ctx->cfg.enabled) {
			uint8_t want_mac[6];
			bool have_want = false;

			if (new_cfg.pon_mac_set) {
				memcpy(want_mac, new_cfg.pon_mac_bytes, 6U);
				have_want = true;
			} else if (ctx->fac.valid &&
				   zte_parse_mac_str(ctx->fac.mac, want_mac)) {
				have_want = true;
			}
			if (have_want)
				apply_live_iface_mac(ctx->cfg.netdev, want_mac);
		}
		zte_secure_zero(&new_cfg, sizeof(new_cfg));
	}

	if (read_live_netdev_mac(ctx->cfg.netdev, live_mac) &&
	    memcmp(live_mac, ctx->local_mac, 6U) != 0) {
		memcpy(ctx->local_mac, live_mac, 6U);
		zte_pond_log_event(ctx, "config",
				   "Synced live PON MAC %02x:%02x:%02x:%02x:%02x:%02x",
				   live_mac[0], live_mac[1], live_mac[2],
				   live_mac[3], live_mac[4], live_mac[5]);
		if (zte_mode_is_epon(ctx->cfg.pon_mode)) {
			maybe_reregister_epon_mac(ctx, now_ms);
			sync_kernel_state(ctx);
		} else if (ctx->channel_available) {
			zte_omci_refresh_identity(ctx);
		} else {
			zte_omci_mib_reset(ctx);
		}
	}
}

static void handle_ipc_accept(struct zte_pond_ctx *ctx, const char *pon_cfg_path)
{
	int cfd, fl;
	char req[128];
	size_t rlen = 0;
	uint64_t deadline;
	struct zte_strbuf sb;

	if (ctx->sock_fd < 0)
		return;
	cfd = accept(ctx->sock_fd, NULL, NULL);
	if (cfd < 0)
		return;

	fl = fcntl(cfd, F_GETFL, 0);
	if (fl >= 0)
		(void)fcntl(cfd, F_SETFL, fl | O_NONBLOCK);
	(void)fcntl(cfd, F_SETFD, FD_CLOEXEC);

	deadline = zte_mono_ms() + ZTE_IPC_CLIENT_TIMEOUT_MS;
	while (rlen < sizeof(req) - 1U) {
		ssize_t n = read(cfd, req + rlen, sizeof(req) - 1U - rlen);

		if (n > 0) {
			rlen += (size_t)n;
			if (memchr(req, '\n', rlen) != NULL)
				break;
			continue;
		}
		if (n == 0)
			break;
		if (errno == EINTR)
			continue;
		if (errno == EAGAIN || errno == EWOULDBLOCK) {
			uint64_t now = zte_mono_ms();
			struct pollfd pfd;
			int rem, pr;

			if (now >= deadline)
				break;
			rem = (int)(deadline - now);
			pfd.fd = cfd;
			pfd.events = POLLIN;
			pfd.revents = 0;
			pr = poll(&pfd, 1, rem);
			if (pr < 0 && errno == EINTR)
				continue;
			if (pr <= 0)
				break;
			continue;
		}
		break;
	}
	if (rlen == 0U) {
		close(cfd);
		return;
	}
	req[rlen] = '\0';
	while (rlen > 0U &&
	       (req[rlen - 1U] == '\n' || req[rlen - 1U] == '\r' ||
		req[rlen - 1U] == ' '))
		req[--rlen] = '\0';

	sb_init(&sb, 1024);
	if (!strcasecmp(req, "STATUS")) {
		zte_pond_format_status_json(ctx, &sb);
	} else if (!strcasecmp(req, "DATAPATH")) {
		zte_pond_format_datapath_json(ctx, &sb);
	} else if (!strcasecmp(req, "MIB")) {
		zte_pond_format_mib_json(ctx, &sb);
	} else if (!strncasecmp(req, "EVENTS", 6) &&
		   (req[6] == '\0' || req[6] == ' ')) {
		uint32_t after = 0;
		bool invalid_after = false;

		if (req[6] == ' ') {
			const char *arg = req + 7;
			char *end = NULL;
			unsigned long long v;

			while (*arg == ' ' || *arg == '\t')
				arg++;
			if (*arg == '\0') {
				after = 0;
			} else if (*arg < '0' || *arg > '9') {
				invalid_after = true;
			} else {
				errno = 0;
				v = strtoull(arg, &end, 10);
				if (errno == ERANGE || v > UINT32_MAX ||
				    end == arg ||
				    (*end != '\0' && *end != ' ' && *end != '\t'))
					invalid_after = true;
				else
					after = (uint32_t)v;
			}
		}
		if (invalid_after)
			sb_puts(&sb, "[]");
		else
			zte_pond_format_events_json(ctx, after, &sb);
	} else if (!strcasecmp(req, "RELOAD")) {
		reload_runtime_cfg(ctx, pon_cfg_path);
		sb_puts(&sb, "{\"ok\":true}");
	} else {
		sb_puts(&sb, "{\"error\":\"unknown_command\"}");
	}

	sb_puts(&sb, "\n");
	if (!sb.oom && sb.buf) {
		size_t off = 0;
		uint64_t send_deadline = zte_mono_ms() + ZTE_IPC_SEND_TIMEOUT_MS;

		while (off < sb.len) {
			ssize_t w = send(cfd, sb.buf + off, sb.len - off,
					 MSG_NOSIGNAL);

			if (w > 0) {
				off += (size_t)w;
				continue;
			}
			if (w < 0 && errno == EINTR)
				continue;
			if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
				uint64_t now = zte_mono_ms();
				struct pollfd pfd;
				int rem, pr;

				if (now >= send_deadline)
					break;
				rem = (int)(send_deadline - now);
				pfd.fd = cfd;
				pfd.events = POLLOUT;
				pfd.revents = 0;
				pr = poll(&pfd, 1, rem);
				if (pr < 0 && errno == EINTR)
					continue;
				if (pr <= 0)
					break;
				continue;
			}
			break;
		}
	}
	sb_free(&sb);
	close(cfd);
}

/* --- Built-in zte-pondctl UNIX socket client --- */
static int run_pondctl_client(int argc, char **argv)
{
	const char *env_sock = getenv("ZTE_PON_SOCK_PATH");
	const char *sock_path = (env_sock && *env_sock) ? env_sock : ZTE_PON_SOCK_PATH;
	const char *cmd = "status";
	uint32_t after_seq = 0;
	struct sockaddr_un sun;
	struct timeval tv;
	char req[64], buf[4096];
	size_t req_len, woff = 0;
	int fd, i;
	ssize_t n;

	for (i = 1; i < argc; i++) {
		if ((!strcmp(argv[i], "--sock") || !strcmp(argv[i], "-s")) && i + 1 < argc) {
			sock_path = argv[++i];
		} else if ((!strcmp(argv[i], "--line") || !strcmp(argv[i], "-l")) && i + 1 < argc) {
			i++; /* Tolerate retired --line argument silently */
		} else if (!strcmp(argv[i], "--after") && i + 1 < argc) {
			after_seq = (uint32_t)strtoul(argv[++i], NULL, 10);
		} else if (!strcmp(argv[i], "--ctl")) {
			continue;
		} else if (argv[i][0] != '-') {
			cmd = argv[i];
		}
	}

	if (!strcasecmp(cmd, "status"))
		snprintf(req, sizeof(req), "STATUS\n");
	else if (!strcasecmp(cmd, "datapath"))
		snprintf(req, sizeof(req), "DATAPATH\n");
	else if (!strcasecmp(cmd, "mib") || !strcasecmp(cmd, "mib-dump"))
		snprintf(req, sizeof(req), "MIB\n");
	else if (!strcasecmp(cmd, "events"))
		snprintf(req, sizeof(req), "EVENTS %u\n", (unsigned int)after_seq);
	else if (!strcasecmp(cmd, "reload"))
		snprintf(req, sizeof(req), "RELOAD\n");
	else {
		fprintf(stderr, "Usage: zte-pondctl <status|datapath|mib|events|reload> [--after N]\n");
		return 1;
	}

	if (!sock_path || strlen(sock_path) >= sizeof(sun.sun_path)) {
		fprintf(stderr, "IPC socket path too long\n");
		return 1;
	}

	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return 1;
	tv.tv_sec = 2;
	tv.tv_usec = 0;
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	snprintf(sun.sun_path, sizeof(sun.sun_path), "%s", sock_path);
	if (connect(fd, (struct sockaddr *)&sun, sizeof(sun)) < 0) {
		close(fd);
		return 1;
	}

	req_len = strlen(req);
	while (woff < req_len) {
		ssize_t w = write(fd, req + woff, req_len - woff);

		if (w > 0) {
			woff += (size_t)w;
			continue;
		}
		if (w < 0 && errno == EINTR)
			continue;
		close(fd);
		return 1;
	}
	for (;;) {
		n = read(fd, buf, sizeof(buf));
		if (n > 0) {
			if (fwrite(buf, 1, (size_t)n, stdout) != (size_t)n)
				break;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0) {
			close(fd);
			return 1;
		}
		break;
	}
	fflush(stdout);
	close(fd);
	return 0;
}

#ifdef ZTE_CORE_MULTICALL
int zte_pond_main(int argc, char **argv)
#else
int main(int argc, char **argv)
#endif
{
	const char *prog = strrchr(argv[0], '/');
	const char *env_cfg = getenv("ZTE_PON_CFG_PATH");
	const char *env_sock = getenv("ZTE_PON_SOCK_PATH");
	const char *env_status = getenv("ZTE_PON_STATUS_JSON_PATH");
	const char *pon_cfg_path = (env_cfg && *env_cfg) ? env_cfg : "/etc/config/pon";
	const char *dev_path = ZTE_PON_DEV_PATH;
	const char *sock_path = (env_sock && *env_sock) ? env_sock : ZTE_PON_SOCK_PATH;
	const char *status_path = (env_status && *env_status) ? env_status : ZTE_PON_STATUS_JSON;
	const char *legacy_id_path = ZTE_PON_LEGACY_IDENTITY;
	bool do_migrate = false;
	struct zte_pond_ctx *ctx;
	struct sigaction sa;
	int i;

	g_stop_flag = 0;
	g_reload_flag = 0;
	prog = prog ? prog + 1 : argv[0];
	if (strstr(prog, "pondctl") != NULL ||
	    (argc > 1 && strcmp(argv[1], "--ctl") == 0))
		return run_pondctl_client(argc, argv);

	for (i = 1; i < argc; i++) {
		if ((!strcmp(argv[i], "-c") || !strcmp(argv[i], "--config")) && i + 1 < argc)
			pon_cfg_path = argv[++i];
		else if ((!strcmp(argv[i], "-d") || !strcmp(argv[i], "--dev")) && i + 1 < argc)
			dev_path = argv[++i];
		else if ((!strcmp(argv[i], "-s") || !strcmp(argv[i], "--sock")) && i + 1 < argc)
			sock_path = argv[++i];
		else if (!strcmp(argv[i], "--status-file") && i + 1 < argc)
			status_path = argv[++i];
		else if (!strcmp(argv[i], "--legacy-identity") && i + 1 < argc)
			legacy_id_path = argv[++i];
		else if (!strcmp(argv[i], "--migrate"))
			do_migrate = true;
		else if (!strcmp(argv[i], "-v") || !strcmp(argv[i], "--version")) {
			printf("zte-pond %s\n", ZTE_POND_VERSION);
			return 0;
		}
	}

	if (do_migrate) {
		int mrc = zte_migrate_legacy_identity(pon_cfg_path, legacy_id_path);

		if (mrc != 0) {
			fprintf(stderr, "zte-pond --migrate failed: %s\n",
				strerror(-mrc));
			return 1;
		}
		return 0;
	}

	ctx = calloc(1, sizeof(*ctx));
	if (!ctx)
		return 1;
	ctx->pon_fd = -1;
	ctx->sock_fd = -1;
	ctx->oam_fd = -1;
	ctx->auth_status = -1;

	openlog("zte-pond", LOG_PID | (isatty(STDERR_FILENO) ? LOG_PERROR : 0),
		LOG_DAEMON);

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);

	(void)zte_load_factory_info(&ctx->fac, false);
	(void)zte_load_uci_cfg(pon_cfg_path, "/etc/config/zte-pon",
			       &ctx->fac, &ctx->cfg);
	load_local_mac(ctx);
	snapshot_uci_mac_state(ctx, pon_cfg_path);
	pon_leds_init(ctx);
	if (!zte_mode_is_epon(ctx->cfg.pon_mode))
		zte_omci_mib_reset(ctx);
	else
		ctx->mib_count = 0;
	zte_oam_reset_state(ctx);
	ctx->subif_vlan_hash = zte_pon_scan_subif_hash(ctx->cfg.netdev);
	snprintf(ctx->backend_state, sizeof(ctx->backend_state),
		 ctx->cfg.enabled ? "starting" : "disabled");

	ctx->sock_fd = open_ipc_server(sock_path, &ctx->sock_dev, &ctx->sock_ino);
	if (ctx->sock_fd < 0)
		zte_pond_log_event_prio(ctx, LOG_ERR, "init",
					"IPC socket %s failed: %s",
					sock_path, strerror(-ctx->sock_fd));
	ctx->next_sock_check_ms = zte_mono_ms() + 2000ULL;

	zte_pond_log_event_prio(ctx, LOG_NOTICE, "init",
				"zte-pond v%s started (mode=%s, dev=%s)",
				ZTE_POND_VERSION, ctx->cfg.mode_str, dev_path);
	log_cfg_warnings(ctx);
	publish_status_json(ctx, status_path);
	ctx->next_status_write_ms = zte_mono_ms() + 2000ULL;

	while (!g_stop_flag) {
		struct pollfd pfds[3];
		nfds_t nfds = 0;
		int pon_slot = -1, sock_slot = -1, oam_slot = -1;
		int timeout_ms = 1000;
		uint64_t now_ms;

		if (g_reload_flag) {
			g_reload_flag = 0;
			reload_runtime_cfg(ctx, pon_cfg_path);
			publish_status_json(ctx, status_path);
			ctx->next_status_write_ms = zte_mono_ms() + 2000ULL;
		}

		if (ctx->cfg.enabled && ctx->pon_fd < 0) {
			ctx->pon_fd = open(dev_path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
			if (ctx->pon_fd >= 0) {
				sync_kernel_state(ctx);
				drain_omci_channel(ctx);
			}
		} else if (!ctx->cfg.enabled &&
			   (ctx->pon_fd >= 0 || ctx->oam_fd >= 0)) {
			if (ctx->pon_fd >= 0) {
				struct zte_pon_config scfg;

				memset(&scfg, 0, sizeof(scfg));
				scfg.flags = ZTE_PON_CFG_F_STOP_LASER;
				if (ioctl(ctx->pon_fd, ZTE_PON_IOC_SET_CONFIG, &scfg) < 0)
					zte_pond_log_event_prio(
						ctx, LOG_WARNING, "laser",
						"ZTE_PON_CFG_F_STOP_LASER failed on disable: %s",
						strerror(errno));
				close(ctx->pon_fd);
				ctx->pon_fd = -1;
			}
			zte_oam_close_socket(ctx);
			ctx->next_oam_open_ms = 0;
			ctx->channel_available = false;
			ctx->service_ready = false;
			pon_leds_apply(ctx, 0, 0, 0);
			snprintf(ctx->backend_state, sizeof(ctx->backend_state), "disabled");
			ctx->next_status_write_ms = 0;
		}

		now_ms = zte_mono_ms();
		poll_uci_and_live_mac(ctx, pon_cfg_path, now_ms);
		if (oam_engine_enabled(ctx))
			try_open_oam_socket(ctx, now_ms);
		else if (ctx->oam_fd >= 0)
			zte_oam_close_socket(ctx);
		ensure_ipc_server_alive(ctx, sock_path, now_ms);
		if (ctx->pon_fd >= 0 && now_ms >= ctx->next_led_poll_ms) {
			ctx->next_led_poll_ms = now_ms + 1000ULL;
			sync_kernel_state(ctx);
		}
		if (ctx->datapath_dirty) {
			if (now_ms >= ctx->datapath_due_ms) {
				push_datapath_to_kernel(ctx);
				pon_leds_update_net(ctx);
			} else {
				int rem = (int)(ctx->datapath_due_ms - now_ms);

				if (rem < timeout_ms)
					timeout_ms = rem;
			}
		}

		/* Poll for dynamic pon.<V> netifd VLAN subinterface creation (PUSH_ANI <-> PASS) */
		if (ctx->channel_available && !zte_mode_is_epon(ctx->cfg.pon_mode) &&
		    now_ms >= ctx->next_subif_poll_ms) {
			uint32_t nh = zte_pon_scan_subif_hash(ctx->cfg.netdev);

			ctx->next_subif_poll_ms = now_ms + 1000ULL;
			if (nh != ctx->subif_vlan_hash) {
				ctx->subif_vlan_hash = nh;
				ctx->datapath_dirty = true;
				ctx->datapath_due_ms = now_ms + 50ULL;
			}
		}

		if (ctx->pon_fd >= 0) {
			pon_slot = (int)nfds;
			pfds[nfds].fd = ctx->pon_fd;
			pfds[nfds].events = POLLIN | POLLPRI;
			pfds[nfds].revents = 0;
			nfds++;
		}
		if (ctx->sock_fd >= 0) {
			sock_slot = (int)nfds;
			pfds[nfds].fd = ctx->sock_fd;
			pfds[nfds].events = POLLIN;
			pfds[nfds].revents = 0;
			nfds++;
		}
		if (ctx->oam_fd >= 0) {
			oam_slot = (int)nfds;
			pfds[nfds].fd = ctx->oam_fd;
			pfds[nfds].events = POLLIN;
			pfds[nfds].revents = 0;
			nfds++;
		}

		if (poll(pfds, nfds, timeout_ms) < 0) {
			if (errno == EINTR)
				continue;
			usleep(100000);
			continue;
		}

		if (pon_slot >= 0) {
			short rev = pfds[pon_slot].revents;

			if (rev & (POLLHUP | POLLERR | POLLNVAL)) {
				close(ctx->pon_fd);
				ctx->pon_fd = -1;
				ctx->channel_available = false;
				ctx->service_ready = false;
				pon_leds_apply(ctx, 0, 0, 0);
			} else {
				if (rev & POLLPRI)
					sync_kernel_state(ctx);
				if (rev & POLLIN)
					drain_omci_channel(ctx);
			}
		}

		if (oam_slot >= 0) {
			short rev = pfds[oam_slot].revents;
			int rx_rc = 0;

			if (rev & POLLIN) {
				rx_rc = zte_oam_handle_rx(ctx);
				push_auth_state_to_kernel(ctx);
			}
			if ((rev & (POLLERR | POLLHUP | POLLNVAL)) || rx_rc < 0) {
				zte_oam_close_socket(ctx);
				ctx->next_oam_open_ms = zte_mono_ms() + 1000ULL;
			}
		}

		if (sock_slot >= 0) {
			short rev = pfds[sock_slot].revents;

			if (rev & POLLIN)
				handle_ipc_accept(ctx, pon_cfg_path);
			if (rev & (POLLERR | POLLHUP | POLLNVAL)) {
				if (ctx->sock_fd >= 0) {
					close(ctx->sock_fd);
					ctx->sock_fd = -1;
				}
				ctx->next_sock_check_ms = 0;
			}
		}

		if (oam_engine_enabled(ctx))
			zte_oam_periodic(ctx, zte_mono_ms());

		now_ms = zte_mono_ms();
		if (now_ms >= ctx->next_status_write_ms) {
			publish_status_json(ctx, status_path);
			ctx->next_status_write_ms = now_ms + 2000ULL;
		}
	}

	if (status_path && *status_path && ctx->status_ino != 0) {
		struct stat st;

		/* Only remove status_path if it still belongs to this process instance. */
		if (lstat(status_path, &st) == 0 &&
		    st.st_dev == ctx->status_dev &&
		    st.st_ino == ctx->status_ino)
			unlink(status_path);
	}
	pon_leds_apply(ctx, 0, 0, 0);
	zte_oam_close_socket(ctx);
	if (ctx->sock_fd >= 0) {
		struct stat st;

		close(ctx->sock_fd);
		/* Only remove sock_path if it still belongs to this process instance. */
		if (stat(sock_path, &st) == 0 &&
		    (ctx->sock_ino == 0 ||
		     (st.st_dev == ctx->sock_dev && st.st_ino == ctx->sock_ino)))
			unlink(sock_path);
	}
	if (ctx->pon_fd >= 0)
		close(ctx->pon_fd);

	zte_secure_zero(&ctx->cfg, sizeof(ctx->cfg));
	zte_secure_zero(&ctx->fac, sizeof(ctx->fac));
	zte_secure_zero(ctx->esc_pending_msk, sizeof(ctx->esc_pending_msk));
	free(ctx);
	closelog();
	return 0;
}
