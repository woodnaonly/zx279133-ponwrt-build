/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SK_HONK_PACKET_H
#define SK_HONK_PACKET_H
#include <arpa/inet.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define SK_MTU 1500
#define SK_REPLY_MS 5000
struct flow {
	uint32_t client, remote; /* host order */
	uint16_t sport;
};
enum direction { REJECT, TO_HONK, TO_CLIENT };

static uint16_t be16(const uint8_t *p)
{
	return ((uint16_t)p[0] << 8) | p[1];
}

static uint32_t be32(const uint8_t *p)
{
	return ((uint32_t)be16(p) << 16) | be16(p + 2);
}

/* Only RFC1918 clients; authorize a single IP, not its containing subnet. */
static bool client_address(uint32_t a)
{
	return a >> 24 == 10 || a >> 20 == 0xac1 || a >> 16 == 0xc0a8;
}

static bool remote_address(uint32_t a)
{
	/* Exclude special-use, local, reserved, documentation and Fake-IP space.
	 * This is not proof that the selected destination is reachable/trusted. */
	return !client_address(a) && (a >> 24) != 0 && (a >> 24) != 127 &&
	       (a >> 24) < 224 && (a >> 22) != 0x191 && (a >> 16) != 0xa9fe &&
	       (a >> 8) != 0xc00000 && (a >> 8) != 0xc00002 &&
	       (a >> 8) != 0xc05863 && (a >> 17) != 0x6309 &&
	       (a >> 8) != 0xc63364 && (a >> 8) != 0xcb0071;
}

static bool parse_flow(struct flow *f, const char *src, const char *sp,
		       const char *dst, const char *dp)
{
	struct in_addr a, b;
	if (inet_pton(AF_INET, src, &a) != 1 || inet_pton(AF_INET, dst, &b) != 1 ||
	    !*sp || strlen(sp) > 5 || sp[0] == '0' ||
	    strspn(sp, "0123456789") != strlen(sp) || strcmp(dp, "443"))
		return false;
	unsigned long port = strtoul(sp, NULL, 10);
	if (port < 1024 || port > 65535 || port == 1900 || port == 5353 || port == 5355)
		return false;
	f->client = ntohl(a.s_addr);
	f->remote = ntohl(b.s_addr);
	f->sport = (uint16_t)port;
	return client_address(f->client) && remote_address(f->remote);
}

static uint32_t sum16(const uint8_t *p, size_t n)
{
	uint32_t sum = 0;
	while (n > 1) {
		sum += be16(p);
		p += 2;
		n -= 2;
	}
	return n ? sum + ((uint32_t)p[0] << 8) : sum;
}

static bool checksum_ok(uint32_t sum)
{
	while (sum >> 16)
		sum = (sum & 65535u) + (sum >> 16);
	return sum == 65535u;
}

/* Reject truncated reads, options, fragments, zero/partial/bad checksums,
 * wrong tuples, unsolicited or expired replies. No address translation. */
static enum direction classify(const struct flow *f, const uint8_t *p, size_t n,
			       uint64_t now, uint64_t until)
{
	if (n <= 28 || n > SK_MTU || p[0] != 0x45 || be16(p + 2) != n ||
	    (be16(p + 6) & 0xbfff) || p[8] < 2 || p[9] != 17 ||
	    be16(p + 24) != n - 20 || !be16(p + 26) ||
	    !checksum_ok(sum16(p, 20)) ||
	    !checksum_ok(sum16(p + 12, 8) + 17 + (n - 20) + sum16(p + 20, n - 20)))
		return REJECT;
	uint32_t src = be32(p + 12), dst = be32(p + 16);
	uint16_t sp = be16(p + 20), dp = be16(p + 22);
	if (src == f->client && dst == f->remote && sp == f->sport && dp == 443)
		return TO_HONK;
	if (now < until && src == f->remote && dst == f->client &&
	    sp == 443 && dp == f->sport)
		return TO_CLIENT;
	return REJECT;
}
#endif
