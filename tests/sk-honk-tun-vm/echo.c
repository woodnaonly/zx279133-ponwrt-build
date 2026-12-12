// SPDX-License-Identifier: GPL-2.0-only
/* Offline initramfs test fixture only: no proxy forwarding or external sockets.
 * The guest cannot reach the Internet and no process binds outside loopback
 * except the dedicated client in its own closed network namespace. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
static void check(int ok, const char *where)
{
	if (!ok) {
		perror(where);
		exit(1);
	}
}
static struct sockaddr_in addr(const char *ip, int port)
{
	struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port)};
	check(inet_pton(AF_INET, ip, &a.sin_addr) == 1, "ip");
	return a;
}
static int bound(int type, const char *ip, int port)
{
	struct sockaddr_in a = addr(ip, port);
	int fd = socket(AF_INET, type, 0);
	check(fd >= 0 && bind(fd, (struct sockaddr *)&a, sizeof(a)) == 0, "bind");
	return fd;
}
static void serve(int conn)
{
	uint8_t buf[1800];
	alarm(120);
	ssize_t greeting = recv(conn, buf, 2, MSG_WAITALL);
	if (!greeting)
		return; /* TCP-only health check */
	check(greeting == 2 && buf[0] == 5, "greeting");
	size_t count = buf[1];
	check(count && recv(conn, buf, count, MSG_WAITALL) == (ssize_t)count &&
	      memchr(buf, 0, count), "auth");
	check(write(conn, "\005\000", 2) == 2, "write");
	check(recv(conn, buf, 4, MSG_WAITALL) == 4 && buf[0] == 5 && buf[2] == 0, "request");
	if (buf[1] != 3)
		return;
	count = buf[3] == 1 ? 6 : buf[3] == 4 ? 18 : 0;
	check(count && recv(conn, buf, count, MSG_WAITALL) == (ssize_t)count, "addr");
	int sock = bound(SOCK_DGRAM, "127.0.0.1", 0);
	struct sockaddr_in relay;
	socklen_t len = sizeof(relay);
	check(getsockname(sock, (struct sockaddr *)&relay, &len) == 0, "sockname");
	uint8_t answer[10] = {5,0,0,1,127,0,0,1,0,0};
	memcpy(answer + 8, &relay.sin_port, 2);
	check(write(conn, answer, 10) == 10, "reply");
	fprintf(stderr, "ASSOCIATE_OK\n");
	/* Optional QUIC fixture: the only relay is a fixed loopback endpoint. */
	const uint8_t dest[] = {0,0,0,1,1,1,1,1,1,187};
	int local = bound(SOCK_DGRAM, "127.0.0.1", 0);
	struct sockaddr_in target = addr("127.0.0.1", 5443), client = {0};
	check(connect(local, (struct sockaddr *)&target, sizeof(target)) == 0, "loopback");
	int quic = access("/opt/quic-sk", X_OK) == 0;
	struct pollfd p[] = {{conn, POLLIN, 0}, {sock, POLLIN, 0}, {local, POLLIN, 0}};
	while (poll(p, 3, 60000) > 0 && !p[0].revents) {
		if (p[2].revents) {
			ssize_t r = recv(local, buf + 10, sizeof(buf) - 10, 0);
			if (r > 0 && r <= 1472 && quic && client.sin_port) {
				memcpy(buf, dest, sizeof(dest));
				check(sendto(sock, buf, r + 10, 0, (struct sockaddr *)&client,
					     sizeof(client)) == r + 10, "quic-reply");
			}
		}
		if (!(p[1].revents & POLLIN))
			continue;
		struct sockaddr_in peer;
		len = sizeof(peer);
		ssize_t n = recvfrom(sock, buf, sizeof(buf), 0, (struct sockaddr *)&peer, &len);
		const uint8_t dns[] = {0,0,0,1,127,0,0,1,0,53};
		if (n > 26 && n < 1024 && !memcmp(buf, dns, sizeof(dns))) {
			/* Answer Honk's own localhost health probe inside the guest. */
			size_t end = 22;
			while (end < (size_t)n && buf[end] && buf[end] <= 63)
				end += 1 + buf[end];
			if (end + 5 > (size_t)n || buf[end] != 0)
				continue;
			end += 5;
			buf[12] = 0x81;
			buf[13] = 0x80;
			buf[16] = 0;
			buf[17] = 1;
			memset(buf + 18, 0, 4);
			const uint8_t rr[] = {0xc0,12,0,1,0,1,0,0,0,30,0,4,1,1,1,1};
			memcpy(buf + end, rr, sizeof(rr));
			end += sizeof(rr);
			check(sendto(sock, buf, end, 0, (struct sockaddr *)&peer, len) == (ssize_t)end, "dns");
			fprintf(stderr, "HEALTH_DNS_ANSWER\n");
			continue;
		}
		if (quic && n > 10 && n <= 1482 && !memcmp(buf, dest, 10)) {
			if (!client.sin_port) {
				client = peer;
				fprintf(stderr, "SOCKS_QUIC original=1.1.1.1:443\n");
			}
			if (peer.sin_port == client.sin_port && peer.sin_addr.s_addr == client.sin_addr.s_addr)
				check(send(local, buf + 10, n - 10, 0) == n - 10, "quic-out");
			continue;
		}
		if (n != 1210 || memcmp(buf, dest, sizeof(dest)) ||
		    memcmp(buf + 10, "sk-udp-test", 11))
			continue;
		fprintf(stderr, "SOCKS_ECHO original=1.1.1.1:443 seq=%u len=1200\n", buf[21]);
		buf[10] = 'R';
		check(sendto(sock, buf, n, 0, (struct sockaddr *)&peer, len) == n, "sendto");
	}
}
static void dns_query(void)
{
	int fd = bound(SOCK_DGRAM, "10.81.0.2", 0);
	struct sockaddr_in dest = addr("10.81.0.1", 1053);
	check(connect(fd, (struct sockaddr *)&dest, sizeof(dest)) == 0, "dns-connect");
	const uint8_t query[] = {0x55,0x88,1,0,0,1,0,0,0,0,0,0,
		4,'h','o','n','k',4,'t','e','s','t',0,0,1,0,1};
	check(send(fd, query, sizeof(query), 0) == sizeof(query), "dns-query");
	struct pollfd p = {fd, POLLIN, 0};
	check(poll(&p, 1, 3000) == 1, "dns-timeout");
	uint8_t reply[4096];
	ssize_t n = recv(fd, reply, sizeof(reply), 0);
	check(n >= (ssize_t)sizeof(query)+16 && reply[0] == 0x55 && reply[1] == 0x88 &&
	      (reply[2] & 0x80) && !(reply[3] & 0x0f) && reply[7] == 1 &&
	      !memcmp(reply + n - 4, "\001\001\001\001", 4), "dns-response");
	fprintf(stderr, "HONK_DNS honk.test A 1.1.1.1\n");
	close(fd);
}
static int client(void)
{
	int fd = bound(SOCK_DGRAM, "10.81.0.2", 45123);
	struct sockaddr_in remote = addr("1.1.1.1", 443);
	check(connect(fd, (struct sockaddr *)&remote, sizeof(remote)) == 0, "connect");
	for (int i = 1; i <= 3; i++) {
		uint8_t data[1200] = "sk-udp-test";
		data[11] = i;
		check(send(fd, data, sizeof(data), 0) == sizeof(data), "udp-send");
		struct pollfd p = {fd, POLLIN, 0};
		check(poll(&p, 1, 12000) == 1, "udp-timeout");
		uint8_t reply[1500];
		data[0] = 'R';
		check(recv(fd, reply, sizeof(reply), 0) == sizeof(data) &&
		      !memcmp(data, reply, sizeof(data)), "udp-reply");
		fprintf(stderr, "CLIENT_REPLY original=1.1.1.1:443 seq=%u len=1200\n", i);
	}
	struct pollfd p = {fd, POLLIN, 0};
	check(poll(&p, 1, 500) == 0, "duplicate");
	return 0;
}
int main(int argc, char **argv)
{
	FILE *fp = fopen("/proc/cmdline", "r");
	char cmdline[4096];
	check(fp && fgets(cmdline, sizeof(cmdline), fp) && strstr(cmdline, "sk_honk_test=1"),
	      "offline test guest required");
	fclose(fp);
	if (argc == 2 && !strcmp(argv[1], "dns")) {
		dns_query();
		return 0;
	}
	if (argc == 2 && !strcmp(argv[1], "client"))
		return client();
	if (argc != 2 || strcmp(argv[1], "server"))
		return 2;
	signal(SIGCHLD, SIG_IGN);
	signal(SIGPIPE, SIG_IGN);
	int fd = bound(SOCK_STREAM, "127.0.0.1", 11080);
	check(listen(fd, 8) == 0, "listen");
	fprintf(stderr, "ECHO_READY\n");
	for (;;) {
		int conn = accept(fd, NULL, NULL);
		check(conn >= 0, "accept");
		pid_t pid = fork();
		check(pid >= 0, "fork");
		if (!pid) {
			close(fd);
			serve(conn);
			_exit(0);
		}
		close(conn);
	}
}
