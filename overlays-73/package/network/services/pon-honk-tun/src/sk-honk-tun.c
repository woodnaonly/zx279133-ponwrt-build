// SPDX-License-Identifier: GPL-2.0-only
/* Opt-in lab bridge. One authorized tuple, no policy/routing changes outside
 * the two exclusively owned TUNs. Not a direct Honk UDP session injector. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <linux/bpf.h>
#include <linux/if_tun.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "packet.h"

#define IN "skhonk0"
#define RET "skhret0"
#define NFT "/usr/sbin/nft"
#define RETRY_MS 500
static volatile sig_atomic_t stop, stats;
static unsigned long long forward_count, reply_count, rejected, errors;
static void sighandler(int sig)
{
	if (sig == SIGUSR1)
		stats = 1;
	else
		stop = 1;
}

static uint64_t millis(void)
{
	struct timespec t;
	if (clock_gettime(CLOCK_MONOTONIC, &t) != 0)
		abort();
	return (uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void report(void)
{
	fprintf(stderr, "sk-honk-tun requests=%llu replies=%llu rejected=%llu errors=%llu\n",
		forward_count, reply_count, rejected, errors);
}

static int open_tun(const char *name)
{
	struct ifreq req = { .ifr_flags = IFF_TUN | IFF_NO_PI | IFF_TUN_EXCL };
	strcpy(req.ifr_name, name);
	int fd = open("/dev/net/tun", O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (fd >= 0 && ioctl(fd, TUNSETIFF, &req) == 0 && !strcmp(name, req.ifr_name))
		return fd;
	if (fd >= 0)
		close(fd);
	return -1;
}

static bool up(const char *name)
{
	struct ifreq req = {0};
	strcpy(req.ifr_name, name);
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return false;
	req.ifr_mtu = SK_MTU;
	bool ok = ioctl(fd, SIOCSIFMTU, &req) == 0 && ioctl(fd, SIOCGIFFLAGS, &req) == 0;
	req.ifr_flags |= IFF_UP;
	ok = ok && ioctl(fd, SIOCSIFFLAGS, &req) == 0;
	close(fd);
	return ok;
}

static bool on_lan(const char *lan, const struct flow *flow)
{
	struct ifaddrs *list;
	if (getifaddrs(&list))
		return false;
	bool ok = false;
	for (struct ifaddrs *a = list; a; a = a->ifa_next) {
		if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET)
			continue;
		uint32_t local = ntohl(((struct sockaddr_in *)a->ifa_addr)->sin_addr.s_addr);
		if (local == flow->client || local == flow->remote) {
			ok = false;
			break;
		}
		if (strcmp(a->ifa_name, lan) || !(a->ifa_flags & IFF_UP) ||
		    (a->ifa_flags & IFF_LOOPBACK) || !a->ifa_netmask)
			continue;
		uint32_t mask = ntohl(((struct sockaddr_in *)a->ifa_netmask)->sin_addr.s_addr);
		if (mask && (local & mask) == (flow->client & mask) &&
		    (flow->client & ~mask) != 0 && (flow->client | mask) != UINT32_MAX)
			ok = true;
	}
	freeifaddrs(list);
	return ok;
}

/* Only run nft on a bounded transaction, never interpolate a shell command. */
static bool nft(const char *rules)
{
	int fds[2], status;
	if (pipe2(fds, O_CLOEXEC))
		return false;
	pid_t pid = fork();
	if (!pid) {
		if (dup2(fds[0], STDIN_FILENO) < 0)
			_exit(126);
		close(fds[0]);
		close(fds[1]);
		char *const argv[] = { NFT, "-f", "-", NULL };
		char *const env[] = { "PATH=/usr/sbin:/usr/bin:/sbin:/bin", NULL };
		execve(NFT, argv, env);
		_exit(127);
	}
	close(fds[0]);
	ssize_t n = pid > 0 ? write(fds[1], rules, strlen(rules)) : -1;
	close(fds[1]);
	if (pid < 0)
		return false;
	while (waitpid(pid, &status, 0) < 0)
		if (errno != EINTR)
			return false;
	return n == (ssize_t)strlen(rules) && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

/* A TUN write returning success does NOT prove interception. Refuse any
 * remaining IP on IN before forwarding; the independent return device may
 * forward only exact reverse tuples to the designated client LAN. No allow
 * rule in this table can overrule the deployment's firewall. */
static int guards(char *buf, size_t size, const char *src, unsigned sport,
		  const char *dst, const char *lan)
{
	return snprintf(buf, size,
		"create table inet sk_honk_lab\n"
		"add chain inet sk_honk_lab pre { type filter hook prerouting priority -310; policy accept; }\n"
		"add rule inet sk_honk_lab pre iifname \"" IN "\" drop\n"
		"add rule inet sk_honk_lab pre iifname \"" RET "\" ip saddr %s ip daddr %s udp sport 443 udp dport %u return\n"
		"add rule inet sk_honk_lab pre iifname \"" RET "\" drop\n"
		"add chain inet sk_honk_lab input { type filter hook input priority -310; policy accept; }\n"
		"add rule inet sk_honk_lab input iifname \"" RET "\" drop\n"
		"add chain inet sk_honk_lab sk_forward { type filter hook forward priority -310; policy accept; }\n"
		"add rule inet sk_honk_lab sk_forward oifname \"" RET "\" drop\n"
		"add rule inet sk_honk_lab sk_forward iifname \"%s\" oifname \"" IN "\" ip saddr %s ip daddr %s udp sport %u udp dport 443 return\n"
		"add rule inet sk_honk_lab sk_forward oifname \"" IN "\" drop\n"
		"add rule inet sk_honk_lab sk_forward iifname \"" RET "\" oifname \"%s\" ip saddr %s ip daddr %s udp sport 443 udp dport %u return\n"
		"add rule inet sk_honk_lab sk_forward iifname \"" RET "\" drop\n"
		"add chain inet sk_honk_lab out { type filter hook output priority -310; policy accept; }\n"
		"add rule inet sk_honk_lab out oifname \"" IN "\" drop\n"
		"add rule inet sk_honk_lab out oifname \"" RET "\" drop\n",
		dst, src, sport, lan, src, dst, sport, lan, dst, src, sport);
}

static int bpf_call(enum bpf_cmd cmd, union bpf_attr *a)
{
	return syscall(SYS_bpf, cmd, a, sizeof(*a));
}

/* A name is a readiness check, not an authentication primitive. The isolated
 * lab must verify the stock ELF and its active policy before producer start. */
static bool hook(unsigned idx, unsigned type, const char *name)
{
	uint32_t id = 0, link = 0;
	union bpf_attr a = {0};
	a.query.target_ifindex = idx;
	a.query.attach_type = type;
	a.query.prog_ids = (uintptr_t)&id;
	a.query.link_ids = (uintptr_t)&link;
	a.query.prog_cnt = 1;
	if (!idx || bpf_call(BPF_PROG_QUERY, &a) < 0)
		return false;
	if (!name)
		return a.query.prog_cnt == 0;
	if (a.query.prog_cnt != 1 || !id || !link)
		return false;
	memset(&a, 0, sizeof(a));
	a.prog_id = id;
	int fd = bpf_call(BPF_PROG_GET_FD_BY_ID, &a);
	if (fd < 0)
		return false;
	struct bpf_prog_info info = {0};
	memset(&a, 0, sizeof(a));
	a.info.bpf_fd = fd;
	a.info.info = (uintptr_t)&info;
	a.info.info_len = sizeof(info);
	bool ok = bpf_call(BPF_OBJ_GET_INFO_BY_FD, &a) == 0 &&
		info.type == BPF_PROG_TYPE_SCHED_CLS && info.id == id &&
		!strncmp(info.name, name, sizeof(info.name));
	close(fd);
	return ok;
}

/* The reader owns the only FD. A stale map pin has no authority on its own;
 * require the expected shape and an active stock-core admission flag. */
static bool admitted(void)
{
	union bpf_attr a = {0};
	a.pathname = (uintptr_t)"/sys/fs/bpf/DATAPATH_STATE_MAP";
	a.file_flags = BPF_F_RDONLY;
	int fd = bpf_call(BPF_OBJ_GET, &a);
	if (fd < 0)
		return false;
	struct bpf_map_info m = {0};
	memset(&a, 0, sizeof(a));
	a.info.bpf_fd = fd;
	a.info.info = (uintptr_t)&m;
	a.info.info_len = sizeof(m);
	bool ok = bpf_call(BPF_OBJ_GET_INFO_BY_FD, &a) == 0 &&
		m.type == BPF_MAP_TYPE_ARRAY && m.key_size == 4 &&
		m.value_size == 4 && m.max_entries == 1;
	uint32_t key = 0, state = 0;
	memset(&a, 0, sizeof(a));
	a.map_fd = fd;
	a.key = (uintptr_t)&key;
	a.value = (uintptr_t)&state;
	ok = ok && bpf_call(BPF_MAP_LOOKUP_ELEM, &a) == 0 && state == 1;
	close(fd);
	return ok;
}

/* Wire contract in 630-sk-honk-post-policy-rx.patch. No other device FD. */
struct sk_honk_v1 {
	uint32_t src, dst;
	uint16_t sport, dport;
	uint32_t ifindex;
};
#define SK_HONK_SET _IOW(0xb7, 0x61, struct sk_honk_v1)
_Static_assert(sizeof(struct sk_honk_v1) == 16, "unexpected SK ioctl ABI");

static bool enrollment(int fd, const struct flow *f, unsigned idx)
{
	struct sk_honk_v1 request = {0};
	if (f) {
		request.src = htonl(f->client);
		request.dst = htonl(f->remote);
		request.sport = htons(f->sport);
		request.dport = htons(443);
		request.ifindex = idx;
	}
	return ioctl(fd, SK_HONK_SET, &request) == 0;
}

static int pump(int in, int ret, const struct flow *f, const char *lan, bool xdp,
		bool *enrolled)
{
	uint8_t buf[SK_MTU + 1];
	unsigned idx = if_nametoindex(IN), back = if_nametoindex(RET), li = if_nametoindex(lan);
	uint64_t until = 0, next = 0, start = millis();
	bool ready = false;
	struct pollfd p[] = {{in, POLLIN, 0}, {ret, POLLIN, 0}};
	while (!stop) {
		uint64_t now = millis();
		if (stats) {
			stats = 0;
			report();
		}
		if (now >= next) {
			bool ok = li && li == if_nametoindex(lan) && idx == if_nametoindex(IN) &&
				back == if_nametoindex(RET) && on_lan(lan, f) &&
				hook(idx, BPF_TCX_INGRESS, "lan_ingress_l3") &&
				hook(idx, BPF_TCX_EGRESS, "wan_egress_l3") &&
				hook(if_nametoindex("dae0"), BPF_TCX_INGRESS, "dae0_ingress") &&
				hook(back, BPF_TCX_INGRESS, NULL) &&
				hook(back, BPF_TCX_EGRESS, NULL) && admitted();
			if (!ok && (ready || now - start > 120000)) {
				fprintf(stderr, "SK_HONK_STOP missing TCX/LAN readiness\n");
				return 1;
			}
			if (!ready && ok) {
				if (xdp) {
					if (!enrollment(in, f, idx)) {
						perror("SK_HONK_SET rejected; no XDP enrollment");
						return 1;
					}
					*enrolled = true;
					fprintf(stderr, "SK_HONK_XDP_ENROLLED fd=%d\n", in);
				}
				ready = true;
				fprintf(stderr, "SK_HONK_HOOKS_READY\n");
			}
			next = now + RETRY_MS;
		}
		int rc = poll(p, 2, RETRY_MS);
		if (rc < 0 && errno == EINTR)
			continue;
		if (rc < 0 || (p[0].revents & ~POLLIN) || p[1].revents) {
			fprintf(stderr, "SK_HONK_STOP unexpected TUN event in=%x ret=%x\n",
				p[0].revents, p[1].revents);
			return 1;
		}
		if (!rc)
			continue;
		ssize_t n = read(in, buf, sizeof(buf));
		if (n < 0 && (errno == EINTR || errno == EAGAIN))
			continue;
		if (n <= 0)
			return 1;
		now = millis();
		enum direction d = ready ? classify(f, buf, (size_t)n, now, until) : REJECT;
		if (d == REJECT) {
			rejected++;
			continue;
		}
		/* Never split, duplicate or retry a datagram after an ambiguous I/O. */
		if (write(d == TO_HONK ? in : ret, buf, n) != n) {
			errors++;
			return 1;
		}
		if (d == TO_HONK) {
			forward_count++;
			until = now + SK_REPLY_MS;
		} else {
			reply_count++;
		}
	}
	return 0;
}

int main(int argc, char **argv)
{
	struct flow f;
	char rules[2048];
	if (argc != 7 || (strcmp(argv[1], "--run") && strcmp(argv[1], "--run-xdp") &&
	    strcmp(argv[1], "--check")) ||
	    !parse_flow(&f, argv[2], argv[3], argv[4], argv[5]) ||
	    !*argv[6] || strlen(argv[6]) >= IFNAMSIZ ||
	    strspn(argv[6], "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") != strlen(argv[6]) ||
	    !strcmp(argv[6], "lo") || !strcmp(argv[6], IN) || !strcmp(argv[6], RET) ||
	    !strncmp(argv[6], "dae0", 4)) {
		fprintf(stderr, "usage: sk-honk-tun --check|--run|--run-xdp CLIENT SPORT REMOTE 443 LAN_IF\n");
		return 2;
	}
	int n = guards(rules, sizeof(rules), argv[2], f.sport, argv[4], argv[6]);
	if (n < 0 || (size_t)n >= sizeof(rules))
		return 1;
	if (!strcmp(argv[1], "--check")) {
		puts(rules);
		return 0;
	}
	if (geteuid() || !on_lan(argv[6], &f)) {
		fprintf(stderr, "root and an on-link, non-local LAN client are required\n");
		return 1;
	}
	signal(SIGPIPE, SIG_IGN);
	signal(SIGINT, sighandler);
	signal(SIGTERM, sighandler);
	signal(SIGUSR1, sighandler);
	int in = open_tun(IN), ret = open_tun(RET);
	if (in < 0 || ret < 0 || !nft(rules)) {
		fprintf(stderr, "cannot create exclusive TUNs and private deny guards\n");
		return 1;
	}
	int rc = 1;
	bool enrolled = false;
	if (up(IN) && up(RET)) {
		fprintf(stderr, "SK_HONK_LINKS_UP\n");
		rc = pump(in, ret, &f, argv[6], !strcmp(argv[1], "--run-xdp"), &enrolled);
	}
	if (enrolled && !enrollment(in, NULL, 0)) {
		perror("SK_HONK_SET disarm; closing owner FD");
		rc = 1;
	}
	close(in);
	close(ret);
	report();
	if (!nft("delete table inet sk_honk_lab\n")) {
		fprintf(stderr, "verify orphaned sk_honk_lab table in the lab\n");
		rc = 1;
	}
	return rc;
}
